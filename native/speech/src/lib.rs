// SPDX-License-Identifier: GPL-2.0-only
//! Resident speech generation with per-utterance cancellation and borrowed PCM.
mod model;
mod rng;
mod text;
mod tokenizer;

use std::ffi::{CStr, c_char, c_int, c_void};
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::sync::atomic::{AtomicBool, Ordering};
type Backend = xn::Unquantized<f32, xn::CpuDevice>;
type Sink = extern "C" fn(*mut c_void, *const f32, usize, u32) -> c_int;

pub struct Speech {
    model: model::TtsModel<Backend>,
    voice: model::VoiceState<Backend>,
    busy: AtomicBool,
    failed: AtomicBool,
}

unsafe fn string<'a>(value: *const c_char) -> anyhow::Result<&'a str> {
    anyhow::ensure!(!value.is_null(), "Missing string");
    Ok(unsafe { CStr::from_ptr(value) }.to_str()?)
}
unsafe fn error(out: *mut c_char, capacity: usize, message: &str) {
    if out.is_null() || capacity == 0 { return; }
    let n = message.len().min(capacity - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(message.as_ptr(), out.cast::<u8>(), n);
        *out.add(n) = 0;
    }
}

// Model and request handles remain live until generation and callbacks return.
// A request is single-use; cancel is safe before entry and during generation.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn snag_speech_open(
    config_path: *const c_char, voice_path: *const c_char,
    out: *mut c_char, capacity: usize,
) -> *mut Speech {
    let result = catch_unwind(AssertUnwindSafe(|| -> anyhow::Result<Speech> {
        let path = unsafe { string(config_path)? };
        let voice_path = unsafe { string(voice_path)? };
        anyhow::ensure!(voice_path.ends_with(".safetensors"), "Expected precomputed voice state");
        let model = model::TtsModel::<Backend>::load(std::path::Path::new(path))?;
        let voice = model.import_state(std::path::Path::new(voice_path))?;
        Ok(Speech { model, voice, busy: AtomicBool::new(false), failed: AtomicBool::new(false) })
    }));
    match result {
        Ok(Ok(speech)) => Box::into_raw(Box::new(speech)),
        Ok(Err(e)) => { unsafe { error(out, capacity, &format!("{e:#}")) }; std::ptr::null_mut() }
        Err(_) => { unsafe { error(out, capacity, "Speech initialization panicked") }; std::ptr::null_mut() }
    }
}

pub struct SpeechRequest {
    cancelled: AtomicBool,
    used: AtomicBool,
}
#[unsafe(no_mangle)]
pub extern "C" fn snag_speech_request_new() -> *mut SpeechRequest {
    Box::into_raw(Box::new(SpeechRequest {
        cancelled: AtomicBool::new(false), used: AtomicBool::new(false),
    }))
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn snag_speech_request_free(request: *mut SpeechRequest) {
    if !request.is_null() { drop(unsafe { Box::from_raw(request) }); }
}

// 0 = completed at EOS, 1 = cancelled, -1 = error. PCM is borrowed for the callback
// only. Sink >0 cancels, <0 fails. No callbacks remain after this returns.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn snag_speech_generate(
    handle: *mut Speech, request: *mut SpeechRequest, input: *const c_char,
    sink: Option<Sink>, opaque: *mut c_void,
    out: *mut c_char, capacity: usize,
) -> c_int {
    let Some(speech) = (unsafe { handle.as_ref() }) else {
        unsafe { error(out, capacity, "Missing speech handle") }; return -1;
    };
    let Some(request) = (unsafe { request.as_ref() }) else {
        unsafe { error(out, capacity, "Missing speech request") }; return -1;
    };
    let Some(sink) = sink else {
        unsafe { error(out, capacity, "Missing PCM sink") }; return -1;
    };
    if speech.failed.load(Ordering::Acquire) ||
       speech.busy.compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire).is_err() {
        unsafe { error(out, capacity, "Speech handle is failed or busy") }; return -1;
    }
    if request.used.swap(true, Ordering::AcqRel) {
        speech.busy.store(false, Ordering::Release);
        unsafe { error(out, capacity, "Speech request was already consumed") }; return -1;
    }
    if request.cancelled.load(Ordering::Acquire) {
        speech.busy.store(false, Ordering::Release);
        return 1;
    }
    let opaque = opaque as usize;
    let result = catch_unwind(AssertUnwindSafe(|| -> anyhow::Result<()> {
        let input = unsafe { string(input)? };
        anyhow::ensure!(!input.trim().is_empty(), "Empty speech text");
        let mut callback = |pcm: &[f32]| -> anyhow::Result<()> {
            anyhow::ensure!(!request.cancelled.load(Ordering::Acquire), "Speech cancelled");
            anyhow::ensure!(pcm.iter().all(|v| v.is_finite()), "Nonfinite PCM");
            let status = sink(opaque as *mut c_void, pcm.as_ptr(), pcm.len(),
                              speech.model.sample_rate() as u32);
            anyhow::ensure!(status >= 0, "PCM sink failed");
            if status > 0 {
                request.cancelled.store(true, Ordering::Release);
                anyhow::bail!("Speech cancelled")
            }
            Ok(())
        };
        speech.model.generate_audio_stream(&speech.voice, input, 50, None,
                                           &request.cancelled, &mut callback)
    }));
    let status = match result {
        Err(_) => {
            speech.failed.store(true, Ordering::Release);
            unsafe { error(out, capacity, "Speech generation panicked") }; -1
        }
        Ok(_) if request.cancelled.load(Ordering::Acquire) => 1,
        Ok(Ok(())) => 0,
        Ok(Err(e)) => { unsafe { error(out, capacity, &format!("{e:#}")) }; -1 }
    };
    speech.busy.store(false, Ordering::Release);
    status
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn snag_speech_cancel(request: *mut SpeechRequest) {
    if let Some(request) = unsafe { request.as_ref() } {
        request.cancelled.store(true, Ordering::Release);
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn snag_speech_close(handle: *mut Speech) {
    if !handle.is_null() { drop(unsafe { Box::from_raw(handle) }); }
}
