// SPDX-License-Identifier: GPL-2.0-only
//! Port of `TTSModel` from `pocket_tts/models/tts_model.py`, on the streaming primitives of
//! xn-ptts: loading a config's weights, conditioning on a voice, and generating audio chunk by
//! chunk while a second thread decodes it.

use crate::rng::NoiseRng;
use crate::text::{TextOptions, prepare_text_prompt, split_into_best_sentences};
use crate::tokenizer::{SharedTokenizer, Tokenizer};
use safetensors::{Dtype, SafeTensors};
use anyhow::{Context, Result, bail};
use ptts::flow_lm::{FlowLMState, StepInput};
use ptts::transformer::{LayerAttentionState, StreamingMHAState, StreamingTransformerState};
use ptts::tts_model::{TTSConfig, TTSModel, TTSState};
use std::collections::HashMap;
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use xn::{BackendQ, Tensor, WithDTypeF};

/// The backends this binary runs on: the CPU, with f32 or int8 weights.
pub trait CpuBackend: BackendQ<B = xn::CpuDevice> {}
impl<Q: BackendQ<B = xn::CpuDevice>> CpuBackend for Q {}

const TOKENS_PER_SECOND_ESTIMATE: f64 = 3.0;
const GEN_SECONDS_PADDING: f64 = 2.0;
/// EOS is ignored on the first frames: before speech starts, the EOS logit of some voices can
/// cross the threshold, and a short text then ends before the word is spoken.
const MIN_FRAMES_BEFORE_EOS: usize = 6;

#[derive(serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Config {
    engine: TTSConfig,
    temperature: f32,
    text: TextOptions,
    frames_after_eos: Option<usize>,
}

/// The flow LM state after a voice prompt, which every generation starts from.
pub struct VoiceState<Q: CpuBackend> {
    transformer_state: StreamingTransformerState<Q::T, Q::B>,
}

impl<Q: CpuBackend> VoiceState<Q> {
    /// Positions the prompt fills.
    pub fn len(&self) -> usize {
        match self.transformer_state.layer_states.first() {
            Some(LayerAttentionState::FlowLm(state)) => state.current_end,
            _ => 0,
        }
    }
}

pub struct TtsModel<Q: CpuBackend> {
    config: Config,
    model: TTSModel<Q>,
    tokenizer: Arc<Tokenizer>,
    rng: Mutex<NoiseRng>,
}

impl<Q: CpuBackend> TtsModel<Q> {
    pub fn load(config_path: &Path) -> Result<Self> {
        let config: Config = serde_json::from_slice(&std::fs::read(config_path)?)?;
        let flow = &config.engine.flow_lm;
        let codec = &config.engine.mimi;
        anyhow::ensure!(flow.num_heads != 0 && flow.num_layers != 0 &&
            flow.attn_dim.unwrap_or(flow.d_model) % flow.num_heads == 0,
            "Invalid transformer dimensions");
        anyhow::ensure!(codec.sample_rate != 0 && codec.frame_rate.is_finite() &&
            codec.frame_rate > 0.0 && config.temperature.is_finite() &&
            config.temperature >= 0.0, "Invalid synthesis parameters");
        let tokenizer_path = config_path.with_file_name("tokenizer.json");
        let tokenizer = Arc::new(Tokenizer::load(flow.n_bins,
            tokenizer_path.to_str().context("Tokenizer path is not UTF-8")?, "json")?);
        let weights = config_path.with_file_name("model.safetensors");
        let vb = xn::nn::VB::load_with_key_map(&[weights], xn::CPU, |name: &str| {
            ptts::loader::remap_key(name).map(|name| if name == "flow_lm.bos_before_voice" {
                "flow_lm.condition_provider.conditioners.speaker_wavs.sink".to_owned()
            } else { name })
        })?;
        let model = TTSModel::<Q>::load(&vb.root(),
            Box::new(SharedTokenizer(tokenizer.clone())), &config.engine, &HashMap::new())?;
        let rng = Mutex::new(NoiseRng::new(config.temperature, None)?);
        Ok(Self { config, model, tokenizer, rng })
    }

    pub fn sample_rate(&self) -> usize {
        self.config.engine.mimi.sample_rate
    }

    pub fn import_state(&self, path: &Path) -> Result<VoiceState<Q>> {
        let bytes = std::fs::read(path)?;
        let file = SafeTensors::deserialize(&bytes)?;
        let flow = &self.config.engine.flow_lm;
        let heads = flow.num_kv_heads.unwrap_or(flow.num_heads);
        let dimension = flow.attn_dim.unwrap_or(flow.d_model) / flow.num_heads;
        let mut layer_states = Vec::with_capacity(flow.num_layers);
        for i in 0..flow.num_layers {
            let module = format!("transformer.layers.{i}.self_attn");
            let cache = file.tensor(&format!("{module}/cache"))?;
            let [2, 1, capacity, h, d] = *cache.shape() else {
                bail!("Voice cache must have shape [2, 1, time, heads, dimension]")
            };
            anyhow::ensure!(h == heads && d == dimension, "Voice cache dimensions differ from model");
            let used = if let Ok(offset) = file.tensor(&format!("{module}/offset")) {
                anyhow::ensure!(offset.shape() == [1], "Voice offset must have one value");
                let value = match offset.dtype() {
                    Dtype::I64 => i64::from_le_bytes(offset.data().try_into()?),
                    Dtype::I32 => i32::from_le_bytes(offset.data().try_into()?) as i64,
                    _ => bail!("Voice offset must be an integer"),
                };
                usize::try_from(value).context("Negative voice offset")?
            } else if let Ok(current) = file.tensor(&format!("{module}/current_end")) {
                current.shape().first().copied().unwrap_or(0)
            } else { capacity };
            anyhow::ensure!(used <= capacity, "Voice offset exceeds cache capacity");
            let per_position = h.checked_mul(d).context("Voice dimensions overflow")?;
            let plane = capacity.checked_mul(per_position).context("Voice cache overflow")?;
            let take = |first: usize| -> Result<Tensor<Q::T, Q::B>> {
                let count = used * per_position;
                let width = cache.dtype().size();
                let data = &cache.data()[first * width..(first + count) * width];
                let values = match cache.dtype() {
                    Dtype::F32 => data.chunks_exact(4).map(|v|
                        Q::T::from_f32(f32::from_le_bytes(v.try_into().unwrap()))).collect(),
                    Dtype::BF16 => data.chunks_exact(2).map(|v| Q::T::from_f32(f32::from_bits(
                        (u16::from_le_bytes(v.try_into().unwrap()) as u32) << 16))).collect(),
                    Dtype::F16 => data.chunks_exact(2).map(|v| Q::T::from_f32(
                        half::f16::from_le_bytes(v.try_into().unwrap()).to_f32())).collect(),
                    _ => bail!("Voice cache must use floating-point values"),
                };
                Ok(Tensor::from_vec(values, (1, used, h, d), self.model.device())?)
            };
            layer_states.push(LayerAttentionState::FlowLm(StreamingMHAState {
                k_cache: take(0)?, v_cache: take(plane)?, current_end: used,
            }));
        }
        Ok(VoiceState { transformer_state: StreamingTransformerState { layer_states } })
    }

    fn estimate_max_gen_len(&self, token_count: usize) -> usize {
        let gen_len_sec = token_count as f64 / TOKENS_PER_SECOND_ESTIMATE + GEN_SECONDS_PADDING;
        (gen_len_sec * self.config.engine.mimi.frame_rate).ceil() as usize
    }

    /// Port of `generate_audio_stream`: splits the text into chunks and generates them one after
    /// the other from the voice state, calling `on_chunk` with the audio as it is decoded.
    /// Setting `stop` ends the generation early.
    pub fn generate_audio_stream(
        &self,
        voice: &VoiceState<Q>,
        text_to_generate: &str,
        max_tokens: usize,
        frames_after_eos: Option<usize>,
        stop: &AtomicBool,
        on_chunk: &mut (dyn FnMut(&[f32]) -> Result<()> + Send),
    ) -> Result<()> {
        let frames_after_eos = frames_after_eos.or(self.config.frames_after_eos);
        // This is a very simplistic way of handling long texts, as in the Python package.
        let chunks = split_into_best_sentences(
            self.tokenizer.as_ref(),
            text_to_generate,
            max_tokens,
            &self.config.text,
        )?;
        for chunk in chunks {
            if stop.load(Ordering::Relaxed) {
                break;
            }
            let (text, frames_after_eos_guess) = prepare_text_prompt(&chunk, &self.config.text)?;
            let frames = frames_after_eos.unwrap_or(frames_after_eos_guess + 2);
            self.generate_short_text(voice, &text, frames, stop, on_chunk)?;
        }
        Ok(())
    }

    fn generate_short_text(
        &self,
        voice: &VoiceState<Q>,
        text: &str,
        frames_after_eos: usize,
        stop: &AtomicBool,
        on_chunk: &mut (dyn FnMut(&[f32]) -> Result<()> + Send),
    ) -> Result<()> {
        let tokens = self.tokenizer.encode(text)?;
        let max_gen_len = self.estimate_max_gen_len(tokens.len());
        let seq_budget = voice.len() + tokens.len() + max_gen_len;
        let transformer_state = voice.transformer_state.with_seq_budget(seq_budget)?;
        let mut state = TTSState {
            flow_lm_state: FlowLMState {
                transformer_state,
                conditions: None,
            },
        };

        let t_generating = Instant::now();
        let start = Instant::now();
        self.model.prompt_text(&mut state, &tokens)?;
        log::info!("Prompting text took {} ms", start.elapsed().as_millis());

        let sample_rate = self.sample_rate();
        // One producer frame meets one decoder frame; blocked sinks cannot grow a latent queue.
        let (latent_tx, latent_rx) = std::sync::mpsc::sync_channel::<Tensor<Q::T, Q::B>>(0);
        let (generated, decoded) = std::thread::scope(|s| {
            let decoder = s.spawn(move || self.decode_worker(latent_rx, on_chunk));
            let generated = self.autoregressive_generation(
                &mut state,
                max_gen_len,
                frames_after_eos,
                &latent_tx,
                stop,
            );
            // Closes the stream, also on error, so that the decoder finishes.
            drop(latent_tx);
            let decoded = decoder
                .join()
                .unwrap_or_else(|_| Err(anyhow::anyhow!("the decoder panicked")));
            (generated, decoded)
        });
        generated?;
        let total_samples = decoded?;

        let audio_ms = total_samples * 1000 / sample_rate;
        let generation_ms = t_generating.elapsed().as_millis().max(1) as usize;
        log::info!(
            "Generated: {audio_ms} ms of audio in {generation_ms} ms so {:.2}x faster than real-time",
            audio_ms as f64 / generation_ms as f64
        );
        Ok(())
    }

    fn autoregressive_generation(
        &self,
        state: &mut TTSState<Q>,
        max_gen_len: usize,
        frames_after_eos: usize,
        latent_tx: &std::sync::mpsc::SyncSender<Tensor<Q::T, Q::B>>,
        stop: &AtomicBool,
    ) -> Result<()> {
        let mut previous: Option<Tensor<Q::T, Q::B>> = None;
        let mut eos_step = None;
        let mut step_times = Vec::new();
        let mut reached_max_len = true;
        for generation_step in 0..max_gen_len {
            if stop.load(Ordering::Relaxed) {
                reached_max_len = false;
                break;
            }
            let start = Instant::now();
            let input = match &previous {
                None => StepInput::Bos { batch: 1 },
                Some(latent) => StepInput::Latent(latent),
            };
            let (latent, is_eos) = {
                let mut rng = self.rng.lock().unwrap_or_else(|e| e.into_inner());
                self.model.generate_step(state, input, &mut *rng)?
            };
            if is_eos && eos_step.is_none() && generation_step >= MIN_FRAMES_BEFORE_EOS {
                eos_step = Some(generation_step);
            }
            if eos_step.is_some_and(|eos_step| generation_step >= eos_step + frames_after_eos) {
                reached_max_len = false;
                break;
            }
            // A closed channel means the decoder stopped on an error, which it reports.
            if latent_tx.send(latent.clone()).is_err() {
                reached_max_len = false;
                break;
            }
            previous = Some(latent);
            step_times.push(start.elapsed().as_millis());
        }
        if reached_max_len {
            bail!("Generation reached maximum length without EOS")
        }
        if !step_times.is_empty() {
            let mean = step_times.iter().sum::<u128>() / step_times.len() as u128;
            log::info!("Average generation step time: {mean} ms");
        }
        Ok(())
    }

    /// Decodes one latent at a time and hands its PCM to the sink before receiving another.
    fn decode_worker(
        &self,
        latent_rx: std::sync::mpsc::Receiver<Tensor<Q::T, Q::B>>,
        on_chunk: &mut (dyn FnMut(&[f32]) -> Result<()> + Send),
    ) -> Result<usize> {
        let mut mimi_state = self.model.init_mimi_state(1)?;
        // A fresh Mimi decoder state puts a small step in its first samples, heard as a click at
        // the start of every chunk: fade the first 5 ms in.
        let fade_len = self.sample_rate() / 200;
        let mut fade_in = true;
        let mut total = 0;
        while let Ok(latent) = latent_rx.recv() {
            let audio = self.model.decode_latent(&latent, &mut mimi_state)?;
            let mut pcm = audio.to_vec()?;
            if fade_in {
                let n = fade_len.min(pcm.len());
                for (i, sample) in pcm[..n].iter_mut().enumerate() {
                    *sample *= if fade_len > 1 {
                        i as f32 / (fade_len - 1) as f32
                    } else {
                        0.0
                    };
                }
                fade_in = false;
            }
            total += pcm.len();
            on_chunk(&pcm)?;
        }
        Ok(total)
    }
}
