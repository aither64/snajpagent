<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Changelog

## Unreleased

- Keep managed chat history available after the agent inspects an image.
  You can send another message and read both replies in the same chat.

- Let managed viewers show verified older messages when they cannot verify the
  latest history. If one Direct message is unresolved, its saved position must
  match a verified batch boundary at or after the displayed history.

- Managed leads now check for existing goals before proposing a new one. They
  get a reminder to finish available work before blocking their current goal.

- Let an idle selectable gateway session prepare to stop after same-account
  subscription renewal when its original protected history verifies.

- Support whole-room reconnect with a compatible managed Team supervisor.
  The same sessions keep their drafts, goals and saved history.

- Linux supervisors can offer several tools to a managed session. Each
  tool has its own channel and can return text or a JSON object. If a
  reply goes missing, the other tools remain available.

- Keep protected Team history available when an automatic checkpoint
  follows the start of compaction.

- Preserve the protected conversation across a verified provider failure in
  a fixed-gateway managed Team. A later successful turn can carry that
  history through ordinary Prepare and Restore.

- Let managed teams recover from an early disconnect or a temporary rejection
  on their primary gateway without repeating completed tools.

- With operator consent, a managed Update can pause active goals and interrupt
  the current protected turn on its original owner. The owner must close the
  turn, collect its commands and verify the journal before restart.

- Run the existing `make check` suite with `make tests` as well.

- Keep pending calls on their current provider during overload or credit
  exhaustion. Set `[agent] max_turn_retries_overloaded` and
  `max_turn_retries_overlimit` independently. Both default to 0 (unlimited).

- Retain the model discovery connection across nested requests.

- Keep retries from growing with provider-private reasoning from responses that
  produced no user-visible output or tool call. This also applies after resume.

- Discover loaded context windows, model maxima and reasoning options when
  refreshing the `lmstudio` model catalog. Budget against the loaded instance
  by default, even when the model advertises a larger maximum.

- Keep shared project visits and skill arguments out of independent goal turns
  after a policy stop. Each continuing goal can select its own skills.

- Resume at home if a temporary project disappeared while the session was idle,
  even when the previous task had a skill loaded.

- Keep read-only mode and pinned guidance on one-shot `/retry` after a failed
  query. Escaped `//retry` starts a new request with literal text.

- Bind a reactivated skill to the current unfinished goals. Restore the original
  guidance after project visits and read-only queries, including after a retry.
  Omit expired goal bindings from `/skills` and unload counts.

- Set `protocol_version` to start MCP discovery with an initialization
  handshake on servers that require it. Set `public_client = true` for a
  registered public PKCE client when the issuer lists only confidential clients.

- Show the requested tier and the provider's reported tier in `/status` and
  flag a mismatch without treating the reported label as proof of routing.

- Apply model and context changes while a turn is waiting for running commands.
  The new selection takes effect without restarting the commands.

- Check model catalog support for Ultrafast instead of confirming it for a model
  that does not advertise it. Retain the selection across model switches without
  sending Ultrafast to a model known not to support it.

- Continue from durable history when the provider rejects a fitted request
  again without establishing a tighter input limit. This also applies after
  resuming a session with a recorded rejection.

- Add `./configure --minimal` for a text-first source build and fix linking
  when the Vim workspace is disabled.

- Recover from durable history when a model, endpoint or account switch would
  rewind an encrypted checkpoint during automatic compaction. Large archives
  no longer trigger repeated compaction of older history.

- Fix native session creation on Windows. The session journal is published
  under its final ID before the first provider turn. Skills discovery checks
  state-directory permissions and stops at the drive root outside Git projects.

- Hold an automatic goal that receives a policy stop while unrelated goals
  continue, including after a session restart. `/goal` shows the blocker.
  Policy refusals also close ordinary turns, including turns with active commands.
  Steering and retry cannot reopen a refused turn.

- Keep retrying a temporary fallback failure before output with cancellable
  backoff when automatic retry is enabled. Switching to fallback leaves the
  turn retry budget intact across restart.

- Show masked plain messages entered through Attach on a qualified managed
  lead after a verified timer schedule.

- Keep protected Team Room history readable after verified scheduled work
  while keeping timer prompts private.

- Recover managed Team Room history after a verified compaction of earlier turns.

- Show the selected protected objective after verified scheduled work.

- Keep managed gateway lead History readable after verified scheduled work
  while keeping timer prompts private.

- Show the selected objective in protected managed gateway goal details
  before the first compaction.

- Show verified Team instructions and authored channel messages in a
  selected managed peer's masked public History.

- Include verified commands and file paths in paired managed History tool
  details when they pass display masking and fit the page budget.

- Keep masked public History readable after a model-facing response correction.

- Show tool starts, finishes and per-turn counts in paired managed History.
  The counts include running calls and completed public assistant messages.

- Keep masked managed gateway Messages readable after an accepted operator
  Steer during follow-up work.

- Recover masked public Team room history from a verified managed lead
  journal after first-turn compaction.

- Keep completed public messages visible in managed gateway History during
  first-turn compaction with Team activity.

- Preserve protected managed History across provider-hosted search.

- Include verified event times in protected History pages for the supervisor.

- Keep the current context and continue the active goal if the native API-key
  endpoint rejects an invalid proactive compaction request.

- Accept Direct on an idle owner while scheduled work is still in the future.

- Let an opted-in managed lead create or amend a goal from the exact
  direct request, including in a later response or alongside other tools.
  Automatic creation skips wording that exactly matches an unfinished goal.

- Accept a new Direct message after a failed turn closes on the idle owner.

- Keep automatic goal maintenance available for a fresh Direct on managed Solo
  and fixed gateway Full owners after a provider failure with intact live proof.

- Let a supervisor start a managed Fork with ordered, independent inherited
  conversations for the lead and each peer. Solo Direct keeps its existing
  IRC control when starting from inherited history.

- Show a masked direct input while a qualified managed Team peer is working,
  including during protected compaction.

- Keep protected History and follow-up messages available when a managed Team
  compacts its first turn between responses.

- Record a private native startup witness for managed recovery after host loss.

- Keep earlier shared Team messages readable in protected room history during
  an open response on supervised subscription and fallback sessions.

- Keep protected History, follow-up messages and teamwork available after
  hosted search in a managed Team.

- Finish due checkpoint upkeep before publishing the idle state after a
  managed turn, so the next Send can use the current journal watermark.

- Allow supervisors to change the model and reasoning effort of a qualified
  managed Team lead within its original provider profile.

- Managed leads with a fixed provider can resume after an immediate file
  message when Snajpagent can verify the original references and restore
  the masks.

- Keep long turns available in protected History and Resume when tool markers
  would otherwise fill the turn.

- On Linux, new managed sessions can reuse an older Codex login for subscription
  access or fallback when the original login lock is available.

- Start fixed managed sessions on a Codex subscription with optional Daybreak.
  The owner verifies the model and reasoning effort against the current
  account before inference. If the catalog check stops an unsent turn,
  History retains the masked input. Pause any active goal before sending a
  new message when access returns. Fixed subscription sessions decline
  terminal `/ro` and IRC compaction.

- Manage goals through the lead of a supervised IRC team. Supervisors can
  opt in to automatic goal maintenance from direct requests to the lead.

- Set token budgets for managed goals and read their recorded usage.

- Support supervisor-controlled IRC for fresh managed sessions on Linux.
  In supervised rooms, mention the agent to start or steer shared work.
  Direct messages to an agent can get a private reply. Operators can reopen
  their own saved queries after disconnecting on supported key-only sessions.
  A managed v2 owner can also use native paired contact rooms with exact
  channel targets and independent histories.

- Allow a Linux supervisor to provide one tool to a new managed session.

- Start supervised IRC peers with fixed instructions. Hold the lead's first
  turn while the supervisor joins the room, and retain protected history for
  peers that have yet to run a turn.

- Let supervisors read protected IRC history on supported managed sessions.

- Let a version 2 IRC supervisor join several managed sessions to one room
  and release or reconnect a member independently.

- Managed IRC teams can use a fixed Daybreak subscription fallback for
  eligible gateway failures. Shared requests return to the gateway after
  the failed call is retried.

- Fix Ctrl-C on plain POSIX terminals so it interrupts `/compact` while the
  command checks model limits.

- Return to the live prompt when entering INSERT from workspace history. The
  editor receives any queued keystrokes once the prompt is visible.

- In managed sessions launched with `--allow-primary-selection`, choose
  the provider, model and effort for the next turn. The launcher can pair
  two API-key profiles or an API-key profile and a Codex subscription.
  The launcher can also select a subscription fallback for an unavailable
  API-key provider.

- With two selectable profiles, an SV/1 client can require the observed
  settings and uninterrupted history protection before sending the next input.

- A supervisor can now stop an idle managed session at a verified journal
  boundary and resume it there without repeating the first prompt.
  Protected history remains available across successive managed restarts.

- Supervisors can check the exact idle journal boundary of covered managed
  Startup peers and resumed owners through SV/1. Full teams require current
  Room RUN, and held Update owners refuse the readiness check.

- Qualified managed owners can finish an admitted turn while a supervisor
  holds new turn admission through an unbound SV/1 Update reservation.

- Let supervisors seal and reopen a fixed-provider forked session even before
  its first local turn. Protected history retains the inherited exchange across
  restarts.

- Restore credential protection for goal fields, queue text and new private
  inputs when a managed direct session restarts from a verified cut.

- Start a separate managed session from one verified exchange without repeating
  the original request.

- Read the protected prompt and a preview of the committed reply over SV/1.

- Submit a new question over SV/1 once the original owner confirms that the
  cancelled turn has ended.

- Resume sessions from deeply nested directories. Hosted IRC rooms shorten
  long working-directory topics without changing the working directory.

- Request the Ultrafast service tier with `/fast ultra` without changing the model
  or reasoning effort. `/fast on` selects regular Fast.

- Fix Office document conversion on POSIX systems when LibreOffice creates
  symbolic links in its private font cache.

- Follow goal status and turn counts over SV/1 in managed sessions.

- Hold goal changes while a supervisor updates the session’s policy.

- On ordinary native owners, read a goal’s full wording and dependencies by
  ID over SV/1. Replace an unlocked, unfinished goal using the observed
  goal-set revision.

- Select the next-turn provider, model and effort at an exact idle SV/1
  revision. The live owner retains an applied receipt for changes and
  verified no-ops.

- Provide a private managed history reader for bounded pages from a verified
  live or stopped session journal.

- Expose the active native turn ID over SV/1 and accept steering and cancellation
  intent addressed to that exact turn.

- Admit idle workspace Queue requests to the future-turn queue. Workspace
  Submit and Queue keep any unfinished terminal queue edit open.

- Share one stored provider login and OAuth renewal across managed owners with
  separate dotdirs by passing `--auth-dir`.

- Enable Daybreak on a configured ChatGPT subscription fallback for eligible
  service outages when the account catalog lists support for the model and effort.

- Keep CoreAudio duplex startup input out of the capture buffer until the audio
  device has started. Loss after startup still stops voice.

- Keep active goals retrying after provider credit or usage limits when auto-retry
  is enabled. Refill credit to continue the same turn; retry diagnostics stay
  out of the model conversation.

- Continue ordinary responses when proactive native compaction is unavailable.
  A request that cannot fit can recover from durable history instead.

- Preserve the file extension when a native download lands under a unique name
  because the destination already exists.

- Try rebuilt requests after capacity-driven compaction instead of immediately
  starting another speculative summary. Exact counts and provider rejections
  still allow further fitting when needed.

- In debug mode, retain raw microphone and rendered playback audio locally in
  the session directory, with timestamps and recording status in the journal.

- Keep resident voice listening if the provider rejects a host-only background
  update as missing input. The rejected update is not retried.

- Show the primary failure during automatic model fallback. Preserve usable
  diagnostics for malformed provider responses without exposing raw payloads.

- Deliver resident voice results directly when an admission receipt has not
  gone to the provider. The same queued turn's ordinary output stays available
  as context without starting a competing reply.

- Keep native voice work-admission notices out of the conversation stream.
  Completed results still reach the voice service under the original call ID.

- Do not use prior response usage to reject a smaller history recovery request.
  Exact counts and provider capacity errors still enforce the context limit.

- Preserve the primary model's checkpoint across automatic fallback calls.
  An incompatible fallback uses retained history after the checkpoint instead
  of restoring the archive or replacing the primary checkpoint.

- Discard all unfinished native voice turns on microphone mute, so older
  partial turns cannot block background context or later submit coding work.
  Already admitted work remains independent of mute.

- Recover live checkpoint publication after a failed history-index write.
  Verify and rebuild the missing index suffix during retry, preserving the
  frozen checkpoint and canonical journal acknowledgements.

- Add an opt-in resident-owner idle case for a first status question after a
  retained 35-second prefix, checking source identity and complete reply audio.

- Preserve quiet local-recognition continuations as source-identified acoustic
  windows, retaining provisional words and complete audio until semantic admission.

- Let the echo filter validate an absent path, retiring learned playback estimates
  that would otherwise introduce speech-like input after microphone speech ends.

- Let correlated resident voice replies resolve an interrupted answer after work
  admission or refusal, while keeping background updates and action permissions separate.

- Add a quiet-interruption case to full-owner resident voice evaluation, checking
  observed speech overlap, source identity and exact retained-audio disposition.

- Extend opt-in full-owner voice evaluation to resident conversation, separate
  recognition providers and stored login, with fresh-session isolation and
  complete generated-audio checks.

- Keep provider errors and retry diagnostics in the operator rollout and session
  journal. Exclude them from model requests, compaction and model history reads.
  A provider usage or spend limit stops automatic retries and pauses active goals.

- Acquire cold echo paths through causal fitting and preserve quiet input with
  linear cancellation. Reset resident speech-detector state at acoustic boundaries
  while retaining cumulative uncommitted source and stale-decision protection.
  Initialize FFTW plans without benchmarking on the voice-start path.

- Add locked native Nix development shells for Linux and macOS, including the
  patched media, terminal and voice dependencies. Test and propose weekly
  `nixos-26.11` development-lock updates through GitHub Actions.

- Preserve bounded converters' executable aliases so multicall tools receive
  their selected command name.

- Limit proactive compaction to one successful checkpoint before an ordinary
  model request. This keeps a restored archive from delaying replies through
  repeated soft-threshold compactions. Confirmed overflow still fits in stages.

- Allow an explicit transcription provider for resident voice, separate from its
  conversation provider. The default route is unchanged; startup identifies both
  destinations, and each request uses its own provider credentials.

- Keep quiet microphone input before playback independent of device callback
  size. Reference activity now follows the echo processor's frame clock instead
  of applying later playback to earlier input within a large callback.

- Release provider transcription's temporary raw audio snapshot after lossless
  encoding, reducing retained memory during uploads and response waits. Original
  uncommitted audio remains available for corrections.

- Keep optional voice updates from blocking replies to the voice model's requests.
  Correlated replies can release an unfinished native input turn while optional
  speech waits for a safe boundary.

- Close completed pinned commands' output writers after capture drains, while
  preserving retained status and inspectable output. Long-lived sessions can
  keep completed jobs without exhausting their file descriptors. Skills settings
  inspection now reports file-open failures separately from privacy violations.

- Keep native sender reports on the capture callback clock when queued microphone
  audio is delayed, preserving packet positions and muted intervals.

- Fit a smaller native compaction source after a silent request timeout instead
  of repeatedly restarting the same summary through transport and turn recovery.
  Preserve the previous checkpoint and journal, show the original timeout, and
  fail explicitly when no smaller source is possible. Keep active goals intact
  while returning control to the prompt after that irreducible failure.

- Derive residual echo from the adaptive filter's echo estimate, preserving quiet
  input that was attenuated because microphone DC removal counted as echo.

- Keep resident speech generation and playback moving while capture remains
  queued. Submit available speech chunks through the existing output queue,
  preserving input-driven pauses and source-freshness checks.

- Report ALSA capture overruns and fatal read/wait errors through the capture-loss
  path. Preserve temporary read retries and explicit stop without publishing a
  negative error code as a frame count. Playback underrun recovery is unchanged.

- Retain the resident voice stop record during immediate application exit after
  readiness, including an already-reported capture failure.

- Service resident voice controls between capture batches so a sustained input
  backlog cannot defer mute, off or attachment-loss handling until the queue drains.

- Exclude muted input retained in backend conversion, duplex and fixed-callback
  buffers when microphone forwarding resumes. Preserve fresh samples, capture
  clock phase and ongoing reply playback across the boundary.
- Keep resident voice device-failure handling active while the microphone is
  muted. Report capture loss and stop the owner without waiting for unmute.

- Detect discontinuities in valid CoreAudio capture sample timestamps. Stop voice
  through the existing capture-loss path before missing or repeated intervals can
  appear as contiguous source. Reset the comparison when the device starts.

- Prevent a superseded resident draft from holding a completed work result after
  delayed source acceptance. Preserve valid new input and the accepted request's
  follow-up reads.

- Report CoreAudio input-read and capture-buffer allocation failures through the
  capture-loss path. Stop voice before accepting later input as a continuous
  stream across the missing samples.

- Clear resident previews when their matching final transcript is queued. Report
  transcript-queue failure before consuming recognized source.

- Size asynchronous playback caches in client-rate frames. Avoid excess prefetch
  beyond a pause when the device rate is higher than the voice stream's rate.

- Preserve duplex output order when rate or channel conversion needs multiple
  backend writes. Scale initial capture padding to the client sample rate so it
  cannot exceed the resampled ring's capacity.

- Settle completed resident playback when new input races the final audio callback.
  Release an empty pause so the next reply can play, while preserving pauses with
  queued speech. Read the completion cursor at the callback control boundary.

- Stop voice with an explicit capture-loss error when the asynchronous backend
  cannot retain microphone input. Report the backend failure instead of silently
  continuing with missing samples and apparently contiguous positions.

- Silence unwritten duplex playback intervals when asynchronous capture runs
  short. Preserve the converted prefix and queued speech instead of exposing
  stale backend-buffer contents. Portable builds include the miniaudio correction;
  native builds require the documented dependency patch.

- Wake resident voice for new completed public working output at a safe turn
  boundary. Updates during playback coalesce without interrupting the answer;
  routine internal events do not trigger an assessment.

- Apply registered-secret filtering to local resident recognition before it enters
  diagnostics, conversation history or working-model admission. Retained audio is
  unchanged; provider transcription uses the same text-filtering boundary.

- Add explicit provider transcription for resident voice. Full uncommitted audio
  snapshots use the configured transcription endpoint; cancellation and stale-source
  checks remain active. Local recognition stays the default.
- Initialize the resident speech detector before streaming so reused memory cannot
  suppress the first input checkpoint.
- Correct resident recognition's no-speech probabilities by reading fresh
  start-of-transcription logits for each window, including decoder text prefixes.
- Keep context-capacity failures on the selected model. Fit oversized history in
  advancing compaction stages before retrying, including after a binding change
  or tool result. Use the current text estimate for proactive compaction when
  exact counting is unavailable; preserve explicit context failures and ordinary
  provider-error fallback.

- Preserve quiet microphone input during playback by disabling generic noise
  attenuation. Echo cancellation and residual-echo suppression remain enabled.

- Include experimental resident voice support in the portable Linux x86-64 and
  macOS 11 builds, with pinned offline dependencies and packaged license notices.
  Model assets and conversation-provider selection remain explicit.
- Add an experimental resident voice owner behind explicit build and audio
  configuration settings. Recognition and synthesis run locally, while the
  configured voice conversation uses the existing session owner for work.
  Retain unheard PCM across interruption and capture mute, preserve pending work
  results, and reject superseded recognized source without inventing final input.
  Continue requested session and history inspections while playback is paused,
  so their results can resolve the interruption without stranding the answer.
  Keep working updates in a bounded rolling view beside the retained voice dialogue.
  Add a 32k input budget with labelled exact or estimated accounting and same-model
  native compaction of completed history, preserving provisional input verbatim.
  Reuse acknowledged audio storage while preserving pending corrections and
  absolute source positions.
  Encode provider-recognition snapshots as lossless FLAC, preserving full source
  beyond the plain-WAV upload boundary. Keep the existing encoded-byte limit and
  cancel encoding without uploading partial files.
  Cancel obsolete recognition and decision requests when input changes, retaining
  complete uncommitted audio and unseen working results. Counting and compaction
  also yield to changed input.
  Forward recognition cancellation through the native computation scheduler so
  shutdown does not wait for a complete encoder pass.
  Supply the speech detector's required preceding samples across streaming calls,
  preserving its model weights and thresholds.
  Preserve the caller's process environment during speech initialization,
  including failed model loads.

- Add opt-in native speech library builds and file-only lifecycle checks, with
  pinned engine sources, local tensor I/O and selected-model tokenization.
  Add a pinned public asset preparation command with matching model and voice
  state, checksum verification, source records and license notices.

- Continue with automatic token accounting when the optional Responses count
  endpoint returns a structured HTTP 404, including DeepSeek's error format.
  Preserve strict preflight and explicit missing-model failures.

- Accept exact gateway keepalive records throughout a Responses stream without
  ending or replaying the response.
- Snapshot delivered frames and clear queued voice playback at one device callback
  boundary, keeping callback progress consistent with the interruption cursor.
- Keep public Realtime working-model receipts attached to their originating voice
  tool call while later conversation continues.

- Preserve the owning session's routing identity when creating or renewing native
  voice calls, so providers can apply their existing session-affinity policy.

- Stop local voice audio before completing native session shutdown, retain the
  finalization receipt and usage, and report unconfirmed remote closure without
  admitting late speech or work during cleanup.

- Add an opt-in full-application voice replay through the real idle scheduler and
  working HTTP result path, with synthetic file audio and retained private evidence.

- Preserve native reply audio received before playback starts, and connect the
  control socket before starting native media.
- Decline empty native delegations without ending voice or submitting work.
- Keep buffering and expiry notices in the UI and journal, without feeding them
  back into the voice conversation as working-model updates.
- Honor native voice session closure immediately, retain its final reason and
  usage, and stop further input or automatic reconnects from that closed session.
  Preserve queued reply audio on normal closure and discard it on policy stops.

- Include paused or blocked goals and policy stops in voice startup and live
  state, so retained unfinished work can be distinguished from running work.
- Check every macOS universal-binary slice without treating architecture headings
  as library dependencies.
- Use session-owner startup context, working-progress publication and frame
  serialization in the opt-in native voice evaluator, preserving quoted history
  roles and cancellation during sends.
- Keep native background updates queued when reply audio arrives before its
  first assistant-turn metadata. Preserve the separate correlated-result path.
- Give the native voice provider conversational turn ownership while streaming
  processed microphone and reply audio continuously. Remove the local speech
  gate, destructive reply hold and extra 180 ms classifier delay. Keep capture
  privacy and echo processing, and deliver correlated work results independently
  of delayed final input transcription.

- Preserve raw duplex microphone samples while the speaker and echo tail are
  idle, so capture filtering cannot suppress quiet first questions. Keep echo
  processing during playback and preserve the same audio delay across transitions.
- Keep voice handoffs focused on spoken source and the labelled paraphrase;
  carry voice role and approval rules in the working model's standing instructions.
- Play native replies and retain their captions independently of input ASR,
  including when the provider answers without emitting an input transcript.
  Preserve queued reply audio when the first working-model result arrives.
- Dispatch fresh voice steering when its retained working turn is idle, including
  saved input that has not entered a request before resume. Preserve paused-goal
  automation and explain policy-stopped or paused-goal turns that remain idle.
- Preserve host-data labels when encoding live voice updates, historical
  observations and working-document path lists as JSON.
- Send native startup snapshots as host context rather than fresh user input,
  preserving the original speaker roles inside quoted history.
- Defer native background updates while an identified input awaits completion,
  including the quiet interval before its first answer. Correlated work results
  remain serviceable when final transcription depends on them.
- Preserve identified partial native transcripts at handoff without waiting for
  final ASR or repeating accepted work when the final transcript arrives.
- Keep identified native captions live between work admission and final ASR,
  without replaying handoffs or accumulating another partial-source buffer.
- Filter registered secrets from outbound voice tool replies and work results,
  including escaped values and credentials crossing excerpt boundaries.
- Keep steering acceptance silent until its working-model outcome, preserving
  correlation across deferred delivery. Public progress updates no longer schedule
  spoken replies.
- Recover voice capacity by renewing from retained recent dialogue and current
  working state. Remove independent summary requests and stop repeated rejection
  of an unchanged startup context.
- Coalesce native working updates at voice turn boundaries, omit unchanged cycle
  state and repeated voice transcripts, and retain a bounded recent working view
  with full history available on demand.
- Retain quieter native speech through local detection while preserving the
  confirmation interval, onset buffer and quiet release. Name the pinned voice
  detector source archive so native and cross-platform builds can unpack it.
- Send native queued-work acknowledgements as silent background context, while
  retaining spoken results. Exercise both messages in the live voice evaluations.
- Add opt-in native voice evaluations with synthetic inputs, bounded calls and
  retained transcripts, media counters and explicit qualification gaps.
- Tell voice to listen silently through interruptions and retain the complete
  delegated request. Evaluate intervening acknowledgements and lost action text.
- Suppress residual echo while the filter learns; confirm native speech before
  opening input, with a 180 ms onset buffer and the existing soft-ending release.
- Keep background native context on its explicit developer channel. Send public
  working messages and state without streaming raw journal bookkeeping.
- Follow newest caption words at terminal width and show saved voice steering
  once in the rollout. Delegate work addressed to voice and omit routine filler.
- Defer working-model speech while native local input is active. Native remote
  generation still has no qualified pause or audible-position truncation control.
- Reconnect voice after normal or temporary-service WebSocket closure. Report
  close codes and specific framing errors; keep policy and protocol failures fatal.

- Deliver the native voice contract through its effective developer-item path.
  Use a bounded recent-history preview and recover missing context through the
  existing working model instead of claiming that no earlier conversation exists.
- Detect native interruption locally without waiting for delayed provider words.
  Require 100 ms of classified speech above a noise floor; reject quiet residue
  and brief clicks, retain microphone capture, and resume after local quiet.
- Clear finalized native caption previews by audio timestamps, including corrected
  ASR text, while preserving later utterances and rejecting late preview mirrors.

- Let voice retrieve earlier spoken conversation and working-model requests and
  replies through read-only history tools. Public typed calls and explicit native
  read envelopes return directly from the host. Older pages and long records
  remain retrievable; ordinary native recall delegates to the working model.
- Add opt-in `--debug` voice journal diagnostics for media timing, queues and turn
  boundaries. Each new or resumed owner requires the flag; normal launches keep
  detailed diagnostics off.

- Keep the native startup preview in one labelled context document, preserving
  speaker labels. Large separate item lists could create a call whose
  follow-up WebSocket attachment failed with HTTP 404. Report sideband failures
  separately from call creation and public Realtime connection failures.

- Exercise large native startup uploads through TLS 1.3 with backpressure and
  session tickets, with and without diagnostics, and verify full journal retention.

- Restore earlier dialogue and working-model requests/replies when starting
  native voice, followed by current state. Use the provider's startup-history
  field; keep archive replay out of the live context channel. Preserve speaker
  roles, unfinished reply labels and credential filtering.
- Suppress unsolicited startup speech and captions until fresh user speech
  or new working-model output arrives. Keep capture off during preparation,
  with keyboard input and microphone controls available.
- Route voice requests directly to the working model, without an intermediate
  reasoning conversation. Restrict voice tools to working-model inspection,
  submission, steering and cancellation; send incoming work output to voice.
  Identify the working model in snapshots and distinguish its actual results
  from requested or guessed text. Native client delegation admits work before
  a delayed final ASR transcript, preventing a client/provider handoff deadlock.
- Disable native delegation filler and exclude changing status prompts from
  live voice context. Define silent waiting and the two-model split explicitly.
- Keep native media independent of transcript message boundaries. Late or false
  user-turn announcements no longer cut off queued speech, and completed text
  no longer ends audio that is still arriving. Keep the silent-startup guard and
  public Realtime interruption controls. Explicit cancellation retires queued RTP.
- Suppress residual speaker echo and room noise before voice recognition.
- Keep routine tool activity out of live voice narration. Offer meaningful
  updates through `voice_output`, which waits for a speaking user to finish.
- Adapt voice playback buffering to the size of the first confirmed underrun.
- Keep rollout Enter as steering even when its prompt snapshot predates the active
  turn. Tab and `/queue` remain explicit future-turn controls.
- Run armed queued user input after Ctrl-C settles the interrupted turn, while
  pausing goals. Keep queue inspection and other terminal commands responsive
  when retained work cannot advance.

## 0.99.9 — November 8, 2026

- Keep frontend history reads compatible with legacy BSD directory APIs.

- Keep workspace-send polling compatible with the Windows socket API.

- Preserve bounded prompt fields on older BSD systems without `strnlen`.

- Scope the Curl/Mbed TLS patch to application libraries, retaining the pinned
  CMake and LLVM build-tool cache.

- Keep monitor sort validation and workspace terminal resizing compatible with
  32-bit Linux and the PPC64LE musl ioctl ABI.

- List the remote terminal wrapper and session monitor in short command-line help.

- Refresh introductory and build documentation for direct MCP execution,
  home-directory recovery and native session storage.

- Use a configured `/fallback` once for a failed provider API call, including
  recognized policy-refusal codes such as `cyber_policy`, `content_filter`,
  `content_policy_violation` and `misalignment_policy_violation`. Eligible
  cyber-policy clarification runs before fallback; the next call returns to
  the primary model.

- Retain structured refusal diagnostics, including gateway error-type metadata.
  Provider-specific policy/safety families outside the named refusal list remain
  terminal. Without an eligible configured fallback, policy rejections stop
  automatic retries and pause active goals while leaving inspection available.

- Remove the MCP per-call approval queue and its pending/approve/deny commands.
  Enabled, non-denied tools dispatch directly; read-only filtering and uncertain
  outcome reporting remain. Existing allow_tools settings still load.

- Keep interactive owners open after command, input-admission and turn failures.
  Hold automatic work for explicit recovery. Give timer admission its own receipt
  time so an earlier idle command cannot trigger a native reducer rejection.

- Tell the model when the host automatically falls back to the home directory.
  The notice explains the unavailable path, replacement directory and preserved
  state, survives resume and compaction, and clears after explicit navigation.

- Automatically move an unavailable saved working directory home and save the
  change for resume. Bound POSIX directory checks to one second so a stalled
  filesystem is abandoned once instead of delaying every model request.
  Refresh home guidance while retaining global/explicit documentation roots,
  goals and running commands.

- Use native macOS fonts directly when the implicit Fontconfig configuration is
  absent, keeping PDF rendering quiet while preserving diagnostics for explicit
  or malformed font configurations.

- Continue an oversized smaller-model turn through durable-history recovery when
  native compaction is temporarily rate limited. Keep current input and earlier
  tool results, and retain the previous context when manual compaction fails.

- Rebuild stale native history indexes on resume. Recover a zero-filled retained
  output tail from its verified prefix while preserving the damaged original.

- Apply idle host controls such as `/compact` without starting armed goals or
  reporting an already handled command as unknown.

- Offer a local confirmation when interactive resume finds an occupied classic
  terminal. Confirming moves control to the new terminal while the session owner,
  work and draft continue; ordinary attachment still refuses an occupied session.

- Restore native checkpoints written with core section version 5 instead of
  rejecting them as unavailable during session resume.

- Preserve native session attachments across macOS sleep by measuring session transport
  deadlines with awake time. Closing a local terminal releases its attachment while the
  session owner continues, so the session can be reattached without restarting it.

- Keep the Linux production terminal dependency's pkg-config include path relative
  so Nix accepts the generated dependency metadata.

- Restore linked PDF builds against Poppler 24's legacy stream and null-object
  APIs, and select Poppler 25.10's newer stream and null-object APIs for macOS.

- Batch Mosh title-state downloads in 512-byte source blocks while retaining
  120-byte checked title frames and 256-byte workstation input bursts. Add
  integrity and frame-count coverage for the long-latency path, and preserve
  protocol-looking bracketed paste as literal text after drop ownership release.
  The delayed fixture measured roughly 11.04 s after the change versus 14.41–14.51 s
  before it.

- Keep workspace-disabled builds compiling by guarding frontend-only draft
  snapshots. Cover the disabled-workspace UI in the existing lean compile check.

- Retain multiple independent persistent goals. List all with `/goal`, pause or
  resume all unfinished goals, and target individual lifecycle changes by ID.
  Continue while any goal is active; retain every state across recovery and fork.
  Allow an explicitly requested continuation after an existing goal has blocked,
  preserving that goal's dependency and state across resume.
  Default new goal wording to 4096 UTF-8 bytes without invalidating saved wording.
- Add independent timer IDs, listing, replacement and cancellation, plus a
  recurring flag. Admit each wakeup atomically and coalesce missed intervals.

- Fix Windows stored-login inspection, reuse and logout by opening the state
  directory with permission to query its owner and ACL. Keep credential privacy
  checks intact, including for Unicode profile paths.

- Keep a live native session visible in session lists while its owner appends
  verified journal entries. Publish cached list metadata only after a stable read.

- Limit automatic model fallback to the failed API call. Return to the primary
  model and context window for the next call, including tool continuations in
  the same turn and resume. Separate primary calls can fall back independently.

- Allow a model switch to continue after one proactive compaction in a long
  turn instead of compacting the same rebuilt request repeatedly. Reset that
  request boundary only after a provider response completes.

- Preserve unrouted chat drafts when leaving INSERT and refuse navigation that
  would discard their frontend. Recover rejected private messages to their
  frozen recipient after a nickname change. Keep rejection feedback
  visible in the originating pane. Allow Escape while local command feedback waits
  for its paused owner, preserving ordered receipts and subsequent typeahead.
  Position clicked Unicode drafts through the shared terminal editor. Preserve
  saved pane verbosity and held-history state; keep history scans responsive
  while another pane streams output.

- Run each attached POSIX workspace pane through its own ordinary terminal
  frontend, with one controller connection per session. Retain each command echo
  once and preserve local `/verbose` settings across subsequent owner frames.
  Retain the input-time prompt, view and exact destination through owner admission.
  Capture the addressed owner's connection scopes for cross-session commands.
  Preserve typing sent with a new split and restore refused command-chain drafts.
  Retain pane output across whole-terminal handoffs and share its current draft
  with the ordinary terminal. Save editor drafts before explicit detach and exit.
  Keep refused attachments idle until explicit retry; retain captured input for tool yield.
  Retain dictation controls and captions; acknowledge the painted capture prompt before audio.
  Preserve the standalone prompt,
  editor and rendering inside the pane; use `:history` for retained transcript
  navigation and selection. Checkpoint ordinary editor drafts on workspace writes
  and autosave, preserving the previous file when the frontend cannot reply.
  Retain cancelled drafts across reattachment and wait for owner receipts before
  detaching. Report uncertain feedback after a connection failure.
  Retain startup input across workspace saves and recover it as unsent text.
  Keep private-query selection in the ordinary frontend, save its actual route,
  and preserve newer source typing when a command receipt selects a conversation.
  Read terminal scrollback with gg/G, row/page motions and the mouse wheel;
  keep the displayed rows in place while new output arrives.
  Share draft undo across split frontends; clear undo at submission and adoption.
  Copy dragged terminal cells with complete Unicode graphemes and soft-wrap joins.

- Display fenced code as literal, optionally colored contents. Hide fence
  labels and decorative frames so terminal selections copy the contents directly.

- Add **New session** as the first workspace session-picker entry. Press Enter
  to create a session; the entry stays available while filtering or loading.

- Remove the unmeasurable prefill-speed column and Prometheus gauge. Keep
  decode speed and token totals, and convert saved monitor layouts on load.

- Keep the last complete `snajpagent top` table visible while changed journals
  await metadata verification, including after a failed refresh.

- Replace the same-argument snapshot when explicitly reactivating an updated skill.
  Unload all bindings of one skill by name or qualified ID, including bindings
  retained across retry and resume. Shared names across different skill IDs
  continue to require a qualified ID.

- Make workspace `:q` and `:q!` close only the focused pane, preserving drafts
  and running agents. Use `:qa` to detach the whole workspace or `:qa!` to stop
  its controlled sessions and exit.

- Populate the workspace session picker from cached metadata while verifying
  changed journals in the background. Show preparation text when a cold picker
  has no rows yet, and keep cached rows usable when an owner is unresponsive.

- Add `snajpagent optimize [--dotdir DIR]` for serial, lossless offline session
  upgrades and Zstandard block compression. Skip running sessions on stderr;
  resume optimized history directly and append raw blocks during ordinary runs.
  Preserve exact legacy source bytes in verified `.jsonl.zst` archives and
  recover interrupted journal/index/checkpoint publication under the writer lock.

- Add `snajpagent send SESSION_ID -- "prompt"` and piped-input support for running
  sessions. The semantic socket preserves terminal control and drafts, reports
  final admission or model-free discard, and leaves uncertain outcomes explicit.

- Add `/model none` and `-m none` for local controls and IRC without model
  activity. Model-bound input is discarded, automatic model work waits, and the
  selection survives resume, including with no configured provider.

- Stop requiring replies to unavailable IRC conversations after reconnect,
  peer departure or channel membership replacement. Preserve the original
  undelivered target and exact private/channel routing boundaries on resume.

- Add session-owned pinned PTY jobs with explicit saved resume hooks and model
  start, inspection, input and stop controls. `/r` lists active calls before jobs;
  `/r k|kill ID` and all four `-a|--all` forms stop commands and disable hooks.

- Add GNU-top-style sorting, reverse order, help, PID/signal prompts, delay editing,
  field management, sort highlighting, color and resume-command display to
  `snajpagent top`. `X` adjusts widths or enables automatic growth; `W` saves
  defaults in the selected config, with explicit CLI options taking precedence.

- Display concise human-readable skill command reports by default; preserve
  explicit CLI `--json` and model tool results. Summarize MCP tool catalogs.

- Add `skills` tool action `deactivate` alongside `activate` so the model can load
  and unload task guidance.

- Show a green lifecycle bullet when `/skills clear [ID]` unloads skill bindings.
  Clearing an inactive selection reports that no skills were unloaded.

- Accept up to 1,024 remote IRC client connections per hosted server (512 paired
  agent/operator sessions), in addition to the host's local identities. Preserve
  membership across larger saved rooms. Full servers send an IRC error; clients
  show the rejection once per outage and distinguish handshakes from retries.

- Calibrate context-meter estimates from measured input usage. Learned text density
  carries across compaction and matching cached-model resumes; `/status` shows the
  density and sample count. Exact usage remains authoritative, and encrypted or
  image payloads stay out of text calibration.

- Interpret token-named local output controls as estimated tokens using learned
  model density. This includes `max_output_tokens`, `max_output_approx_tokens`
  and `tool_output_approx_tokens`; byte-named controls and provider-native token
  limits keep their units. Replace byte-valued `[tool] max_output_tokens` settings
  with `tool_output_bytes` when migrating an existing configuration.

- Use kernel-managed asynchronous disk writeback throughout the application so
  command input, view switching, rendering and request handling never wait for a
  disk flush. The newest tail is best effort; session resume restores the last
  verified prefix when a final journal suffix is incomplete or corrupt.

- Keep progress in the existing activity indicators. Compaction leaves only its
  final green `Compacted` bullet; real failure reasons and outcomes remain visible.

- Shrink compaction history when native request tools or other envelope fields
  exceed the local byte limit. Stop irreducible local retries without disabling
  recovery from transient provider failures.

- Show loaded skills by name and qualified ID with `/skills`, including a clear
  empty state. Refresh policy before the summary to retire revoked bindings.

- Keep `/fast` confirmations to `Fast mode: ON` or `Fast mode: OFF`.

- Display the final word as soon as its message completes, including while the
  provider continues streaming tool arguments or other response items.

- Show current settings for bare `/fast`, `/retry auto` and `/voice` commands.
  Explicit `on` or `off` changes fast service and retry policy; inspecting a
  configured default keeps it eligible for configuration reload.

- Show newly loaded skills with the same green lifecycle bullet as compaction,
  including prompt references, explicit selection and model activation.

- Keep monitor backfill away from metrics-backed journals, including actively
  appended conversations. Show their live counters immediately without repeated
  history verification; historical sessions still load in the background.

- Publish idle attachment-state changes before the owner metrics sampling deadline,
  keeping session listings current after controllers attach or detach, including
  signalled classic-view exits and broken terminal connections.

- Cache verified session display metadata for fast listing, name and last-session
  discovery. Rebuild stale metadata for old writers while preserving authoritative
  resume recovery and locking. Draw the interactive monitor immediately, backfill
  cold metadata off the terminal loop, and support a 0.2-second redraw interval
  independently of owner metrics sampling. Report failed metadata publication
  and retry it on explicit refresh.

- Complete the interactive `snajpagent top` view: keep selection with its session
  across refreshes, scroll it into view, and fit terminal rows without wrapping.
  Bind termination confirmation to the named session and process-start identity;
  verify the current writer-lock owner before signalling it. Add real PTY and
  owner-lifecycle regressions, and document the monitor in the getting-started guide.

- Leave saved IRC chat text for explicit `/history` instead of printing the
  backlog on resume or client catch-up. In chat, history reads the selected
  channel or private query; live messages and restored model context remain
  available.

- Keep workstation clipboard publication exactly once when rapid terminal polls
  repeat an already-accepted background publication request.

- Restore the selected chat/rollout view when restarting a saved session. Save
  view and operator-verbosity changes immediately for interrupted-process resume;
  `--view chat|rollout` overrides the saved view on interactive startup. Reuse
  unchanged resume arguments without allocating or copying a replacement list.

- Preserve pending IRC reply reminders and output corrections through active-turn
  compaction and resume. Keep these inputs outside the summary until the next
  response consumes them, avoiding repeated local snapshot-validation failures.

- Reuse unchanged host facts through native original-text references while
  preserving complete historical snapshots and changed-fact provider input.

- Show automatic recovery as consecutive yellow retry status lines, with one
  diagnostic for a terminal failure.

- Store tool-output excerpts only once when their exact bytes already occur in
  the same result's model text. Native result references preserve the original
  transcript, byte accounting and older journal readability without a session
  size quota.

- Keep prices and unmatched shell-style dollar words literal in prompts. Restrict
  skill shorthand to the discovered catalog and keep interactive sessions open
  when an explicit skill selection is unavailable.

- Reuse compatible provider HTTP/1.1 connections across session tool cycles,
  token counting and compaction, while retaining TLS verification and safe
  replacement of closed or interrupted connections. Connection reuse requires
  libcurl 7.80 or later so retries remain controlled by the configured policy.

- Add temporary `work_context` project roles with atomic cwd, guidance and skill
  changes. Preserve the broader assignment, model, running commands and parent
  guidance across navigation, direct switches, compaction and resume; native goals
  are optional. Leave returns to the original directory and retires visit guidance.

- Discover portable skills from project and configured roots with canonical alias
  deduplication and deterministic precedence. Load supporting resources on demand;
  retain activated instruction snapshots through retry and resume. Remove skill
  approval, revocation, enable/disable, ban and inspection-only controls. Keep
  list/show/activate/refresh and atomic local/Git package management.

- Yield workstation sends and receives after the configured tool wait while
  their transfer continues in the background. Keep pending exports until digest
  and final EXIT acknowledgement, and retain completed uploads before replaying
  keyboard input. Cancellation, disconnect and shutdown release the terminal.

- Keep new turns usable when the saved working directory disappears or becomes
  a file. Retain global and explicit guidance, report the unavailable cwd to the
  model, and allow an absolute `cd` to recover without silently changing paths.

- Add repeatable `-dl LABEL` documentation-root labels after `-d DIR`. Preserve
  labels in active-turn metadata, model context and resume options while keeping
  unlabeled instruction metadata compatible with existing journals.

- Keep `/context` advice tied to the selected input budget and automatic
  compaction threshold. A measured input below both limits no longer reports
  that the next request will compact first; add coverage for the 272000/450000/
  405000-token case.

- Export private per-session Prometheus metrics under the dotdir and add
  `snajpagent top` for attachment states, process/session token totals, rates,
  turn selection and live-owner termination. Stored sessions remain read-only.

- Carry native file-drop input ownership through stock Mosh's retained title
  state. Workstation drops upload attachments and preserve the draft; releasing
  input keeps local paths literal in other programs.

- Reject provider totals smaller than their known input and output components,
  including reasoning when aggregate output is missing, before admitting tool
  calls. Preserve valid partial usage and historical journal decoding.
- Preserve completed output-only or reasoning-only usage in rebuilt estimated
  context meters when input usage and exact preflight are unavailable, while
  retaining later user/tool context after the measured response span.

- Keep reported reasoning tokens in live and rebuilt context meters when aggregate
  output usage is absent. Estimate the visible remainder; a reported output total
  takes precedence and is not counted twice.

- Mark completed context meters as estimated when output usage is absent, even
  with no visible output. Keep provider-reported zero output as known usage.

- Retain a completed response's exact input count in the context preview when
  provider input usage is absent. Reload and resume keep this count under the
  same continuation binding; provider usage takes precedence when reported.

- Release parent-directory descriptors after native file writes and edits, including
  rejected edits. Long sessions retain descriptor capacity for later files and TLS.

- Preserve compatible input-only usage in the context preview after reload and
  resume. Estimate unmeasured visible output while excluding encrypted payloads;
  keep the meter marked as an estimate.

- Report `/context` advice as a prior measurement reaching an active limit.
  Keep the next request's accounting authoritative, including an exact count
  that fits and skips compaction.

- Resume request preparation when a deferred configuration reload interrupts
  pre-response compaction. Retain previous context and remeasure with the reloaded
  settings instead of reporting a compaction failure.

- Align the context and architecture contracts and manual checkpoint reference
  with current native storage, retaining the legacy JSONL recovery rules.

- Validate the measured input request's continuation binding for automatic
  compaction, status and context-selection advice. Account or API-key changes
  leave incompatible usage historical while exact preflight remains authoritative.

- Keep hard-budget preparation state to one successful checkpoint per response
  cycle, then use the measured recovery projection.

- Fit compaction sources while their byte budget keeps decreasing, including
  prefixes that need more than eight reductions. Stop on an irreducible source
  and retain the prior context when fitting fails.

- Reuse display usage only under the completed response's continuation binding.
  After an account or API-key change, estimate the rebuilt request instead of
  applying a measurement of the earlier encrypted context.

- Label original-history restoration when a selected provider binding cannot
  reuse encrypted compaction. Preserve the restored facts and completed tool
  results under the existing exact-count and request-body limits.

- Bind idle context previews to the selected provider, model, endpoint and
  credential snapshot. Refresh the preview after configuration reload so an
  incompatible encrypted summary cannot make the next-request meter look smaller.
  Preview construction stays offline.

- Select compaction sources by their wire limit and actual capacity checks.
  Remove byte/token-ratio cuts and the extra ratio-triggered condensation of
  readable summaries; retain exact-count and provider-rejection recovery.

- Keep request-byte estimates out of token-budget compaction after a model
  switch restores archived history. Exact counts, compatible provider usage,
  provider capacity rejections and request-body limits retain their checks.
  Explain a limiting saved catalog input window in `/context`, with an explicit
  `/model cache` refresh action. Suppress automatic-compaction advice when that
  policy is off.

- Accept advertised input ceilings above a model's default working window when
  they fit its published maximum. Keep `/context max` and resumed model caches
  usable while applying genuine input ceilings and output reservations to the
  selected request budget.

- Continue eligible saved work after an initial interactive-resume prompt is
  submitted. An unmentioned startup message in IRC chat view preserves its
  conversation route while the restored active goal resumes automatically.

- Preserve native compaction's selected reasoning effort and foreground tool
  catalog, including model-advertised Responses-v2 compact API parameters.
  Count the same native request prefix at the input-token boundary. Retain
  the complete returned native context window and preserve source context and
  error identity on failure. Configured native compaction uses its real endpoint
  without silent text-summary fallback.

- Include secret-filtered provider failure reasons in IRC-summary warnings so
  transport failures can be distinguished from main-context capacity triggers.
  Omit truncated and parser-derived excerpts before filtering can shorten a
  clipped buffer. Keep HTTP summary warnings to status only. Record diagnostics
  retain numeric shape and a hash, with complete reasons filtered without
  delimiter slicing, so credential fragments and JSON-escaped secrets stay out
  of failure warnings. Apply the full captured protection set before the first
  filter to protect overlapping provider and tool secrets.

- Keep macOS terminal output progressing after active workspace-to-classic
  attachment when PTY readiness reporting lags. Retain bounded backpressure and
  acknowledge only bytes actually written.

- Retain the foreground tool-schema prefix in full-context IRC summary requests
  while disabling tool selection. Background summaries remain unable to execute
  tools and preserve original context when a provider returns a tool call.

- Keep streamed output running when a workspace controller detaches or disconnects.
  A later terminal attachment restores the retained output and prompt. Keep
  headless session shutdown from writing a resume hint to the host terminal.

- Keep input available after a local verbosity change arrives during earlier
  command output. Do not wait for an engine acknowledgement of a local command.

- Report agent and operator IRC membership separately after resume. Mark
  retained private-query IDs available or unavailable against the live
  connection generation, sharing that check with pending replies and sends.
  Preserve renamed identities, additional channels and exact private routing.

- Allow the model to rewrite unlocked paused and blocked goals while preserving
  their state, blocker, wait destination and parent lineage. Resume remains an
  explicit action.

- Accept exact private-query NOTICE replies so informational exchanges can end
  without mandatory PRIVMSG acknowledgement loops. Preserve channel reply,
  recipient, connection and delivery-state checks.

- Split native voice context updates into ordered UTF-8-safe frames within the
  provider's append limit. Long progress updates and delegation replies keep
  their text and correlation without overflowing the outgoing message queue.

- Save default, maximum and numeric context selections through one capacity
  resolution, using the selected total window for model/context commands and
  reports. Unknown windows retain the prior settings.

- Group IRC send receipts into one tool result after a short interruptible wait.
  Preserve failures, uncertain delivery and server text corrections; compaction
  refreshes room state without recopying message and receipt history.

- Project only changed host facts, keeping unchanged goal/work-note text once
  through tool cycles and checkpoint resume. Keep IRC admission payloads once,
  and retain distinct identical messages and complete durable history.

- Keep the context prompt anchored to completed input/output usage between requests
  and after resume. Add newly projected text without treating encrypted reasoning
  size as token growth; retain independent strict request accounting.

- Preserve large TLS 1.3 upload bodies under backpressure by keeping bundled
  mbedTLS session-ticket notifications internal.

- Accept approximate command-output token budgets in global/per-model
  `tool_output_approx_tokens` and command `max_output_approx_tokens`, converting
  once at four UTF-8 bytes per approximate token. Retain byte limits, legacy
  saved-call semantics and complete durable output paging.

- Load private provider CA bundles from `DOTDIR/ca/NAME.pem` when SSL_CERT_FILE
  is unset, sharing verified trust across counting, model discovery, responses,
  compaction and audio connections.

- Name command-output settings by their units: `[tool] tool_output_bytes` bounds
  model excerpts and `display_output_bytes` bounds terminal output. Preserve old
  setting aliases, saved result limits and complete durable output paging.

- Preserve uncovered history when a model switch moves a compaction boundary
  backward. Resume repairs incomplete retained history from the original journal,
  keeping tool calls paired with their results.

- Wait for correction when restored model/context settings exceed cached limits,
  retaining unfinished work without repeated retries. One-shot mode exits with
  the validation error. Validate inherited context before switching models.

- Save a cached advertised maximum with `/model SELECTOR:max s|save` or
  `/context max s|save`, storing its token count as the model's context default.

- Resume compacted IRC turns whose input includes already admitted catch-up
  messages. Recover their verified journal sources and retain them on save;
  keep newly admitted catch-up out of later pending input batches. Rebuild a
  missing or empty history index so resumed history remains readable.

- Apply model changes immediately during automatic retry backoff, preserving
  the unfinished turn and goal status while updating the request and prompt.

- Display native IRC channel sends once, using the admitted room event while
  retaining send delivery state. Repeated equal messages remain separate.
- Recover a request over the 32 MiB wire bound through bounded compaction and
  current-turn history recovery, including switches from an incompatible opaque
  summary. Check restored histories against the selected context estimate before
  upload even below the wire bound. Stop unchanged retries if the recovery
  envelope itself cannot fit.

- Configure `/fallback SELECTOR [save|s]` for automatic authorized cyber-model
  routing after a terminal `cyber_policy` error. The fallback finishes the turn,
  survives unfinished-turn resume and appears immediately in the prompt; the
  following turn uses the primary. `/fallback off` disables future switches.

- Select a model and its context window with `provider/model/effort:context`,
  including startup, resume, numbered rows and enabled model tools. Numeric
  selections and cached maxima with `save` write both defaults in one
  configuration replacement.

- Restore mention highlighting for routed IRC messages in live and replayed chat.

- Remove unselected empty channel tabs after their connection is removed, while
  retaining drafts and the selected conversation.

- Exclude encrypted continuation size from streaming context estimates; use
  provider usage when the response completes.

- Replay shared-room IRC history once when the agent joins before the operator,
  keeping live messages available through the agent during later operator reconnects.

- Recognize fully static Linux executables in dependency checks while retaining
  the provider-library checks for dynamic builds.

- Compute release artifact checksums with Python 3.9 and later.

- Deliver paged command reports to voice once after paging finishes, preserving
  their retained history.

- Reserve sufficient stack for direct session startup, turns and shutdown on
  hosts with small default thread stacks.

- Show newer retained output in a workspace pane's HOLD prompt while preserving
  the selected history range.

- Resume sessions with older interrupted responses whose streamed text falls
  outside the current checkpoint. Retrieve missing verified history and report
  replay errors before exiting.

- Preserve complete workspace prompts and history-search labels through typing
  and mouse cursor placement, including long session names and search queries.

- Chain slash commands and workspace Ex commands with semicolons, quoted or
  escaped literals, ordered dispatch, error/exit boundaries and completion after
  separators. Keep one entered line and semantic receipt; preserve separate file reports.

- Refresh context percentages immediately after compaction and during streamed
  text and tool arguments. Mark display estimates with `~`;
  completed provider usage includes the response's output tokens. Standalone
  prompts and workspace panes share the owner's meter and measured budget guards.

- Show routine IRC pending/written/acknowledged receipts at verbosity 1 and above
  in live conversations, replay and workspace panes. Verbosity 0 retains message
  bodies, failed or uncertain sends and server-text corrections.

- Keep Windows redirected input responsive while waiting for an OAuth callback,
  and retain nanosecond file-change checks on supported BSD targets.
  Keep native checkpoint and conversion builds compatible with 32-bit and older
  BSD targets.

- Add native MCP tools over current and initialized Streamable HTTP, with
  registered-client OAuth/PKCE, private credentials, catalog notifications and
  immutable tool contracts across turn resume. Inspect servers with `/mcp` and
  filter tools through local deny and read-only policies.
  Preserve structured receipts and large results; report uncertain effects
  without automatic mutation retries.

- Rebuild cached response context when previously deferred input is admitted.
  Direct and IRC steering carry into the next turn without an active-turn
  projection error or repeated retries.

- Bound the recent verbatim messages retained by streamed Codex compaction.
  Repeated compactions no longer accumulate the entire user-role history beside
  each encrypted summary. Complete original messages remain in session history.

- Keep safe provider retries running when active-goal recovery receives IRC
  background traffic that is still waiting for its admission boundary.

- Accept large Responses completion records, including encrypted reasoning,
  within the existing 64 MiB stream budget.

- Preserve deferred input across compaction and turn boundaries. Native resume
  recovers pending inputs omitted from older checkpoint context recipes.

- Preserve the final Mosh screen and reconnect command by default in remote mode.
  Workspace detach places following output below its panes.

- Keep the prompt ready after accepting a deferred control, preserving command
  order and EOF before a queued configuration editor starts.

- Refresh conversation counts and new chats after owner updates arrive while
  workspace terminal output is stalled.

- Keep shared IRC input and retained command output available in builds with
  Vim support omitted.

- Allow simultaneous native session startup to wait for the short publication
  lock instead of failing one owner when creating several workspace sessions.

- Queue workspace session shutdown behind an outgoing owner request, so `:q!`
  completes without requiring another attempt while draft synchronization sends.

- Share standalone conversation order with workspace Tab and buffer navigation;
  connection logs enter the cycle after being opened and shared rooms appear once.

- Keep input buffered through an IRC conversation reopen until the owner confirms
  readiness, so fast replies use the new channel membership after a rejoin.

- Start bounded document helpers on macOS with a checked physical-memory limit;
  its large reserved address space no longer makes every helper exit before exec.
  Direct Office workers enforce the same limit independently of their parent.

- Retain the current activity indicator when a workspace submits a command;
  an old owner display frame no longer leaves a spinner on idle command lines.

- Keep tool-detail newlines in terminal cursor bookkeeping and clear the held
  tool spinner when its timer expires, including while the session is idle.

- Make `/verbose` reformat the submitting workspace pane and report its own level,
  sharing standalone command parsing and preserving other panes' settings.

- Retry a failed turn from its workspace pane without switching terminals.
  Active retries keep using the session's safe request boundary.

- Keep native session names and workspace conversation selection available while
  the running session appends to its journal. Read-only snapshots retain their
  verified boundary throughout lookup.

- Use streamed native compaction for ChatGPT/Codex credentials, including login
  detection, retained user instructions and encrypted context restoration. Preserve
  covered history across binding changes and refuse incomplete plaintext reduction.
  Preserve API compact endpoints and report the provider error on a fallback.

- Preserve the original IRC messages of an active turn across compaction and
  checkpoint recovery. Recover older checkpoint references from their saved
  admission receipt. Saving after resume also works when the derived history
  index has been removed.

- Resume native sessions when later IRC admissions reference messages omitted
  from a compacted checkpoint. Recover all required messages and adjacent records
  in one verified journal pass, including when the derived history index is absent.
  Retain those sources across subsequent checkpoints and resumes.

- Let turns with deferred steering finish while retaining queued input for the
  next turn, including when an IRC reply remains outstanding.

- Keep context settings together in /status. List IRC channel ops first and show
  room op/non-op totals, including members omitted from an abbreviated list.
  Track compound op changes such as +oo and -o+o.

- Preserve command output across journal-write failures and acknowledge saved
  chunks even when terminal presentation fails. Report the underlying journal
  error and stop retrying a failed terminal until the session is resumed.

- Retain ordered session display operations for workspace replay through the
  standalone renderer, including submitted labels, command output and notices.
  Preserve streamed source positions through Markdown and wrapping, filter
  protected values across partial fragments, and share prompt spacing.
  Preserve cancelled drafts with their prompt and literal `^C` in scrollback.
  Route completion choices and cancelled drafts to their originating conversation,
  including private queries, and keep them available after workspace resume.
- Restore older workspace history positions in their original journal coordinates,
  including search, copying, resizing and verbosity changes. G returns to the
  current retained display history.
- Keep held positions in retained output after changing configured secrets,
  including redactions spanning streamed fragments and workspace detach/resume.
- Keep conversation read positions in journal coordinates so background, held
  and detached views retain their unread counts.
- Refresh live panes on owner output notifications. Anchored history loads include
  following output so `gg` fills the pane. A retention write failure reports its
  cause while preserving the last valid output boundary and session input.

- Fix native checkpoint failures after the last tool in a streamed response
  finishes. Completed commentary and tool results remain available on resume.

- Isolate piped command tools from the session's controlling terminal so child
  programs cannot leave terminal input assigned to an exited process group.

- Session prompts share the standalone builder and carry workspace identity and
  control guidance. Per-session workspace status bars are removed; the global
  command line shows Vim mode and notices.

- Compact IRC conversation labels follow the available channel/query tabs. Selected
  chats omit repeated route prefixes, and model-owned chats explain that they are
  being viewed through the model's identity.

- Use session for one agent run and workspace for its saved pane layout.
  `:workspace detach` / `:workspace d` saves and leaves the whole workspace;
  `:session detach` / `:session d` / `:detach` releases only the focused session.
  `:w` saves the workspace; `:q` / `:x` / `:wq` save and detach it.
  `:q!` stops all controlled workspace sessions through normal shutdown, retains
  the layout and drafts, and exits. `:session quit` stops the focused session.
- Apply bracketed paste through the shared terminal editor, normalize CR to LF,
  cancel unfinished paste with Ctrl-C and preserve UTF-8 at the draft limit.
  Keep its valid received prefix in cancelled scrollback and preserve the active
  turn when the paste has no completed text yet.
  Insert a completed paste in one edit, including in the middle of a large draft.
- Receive workstation drops from a workspace pane through the existing terminal
  transfer, preserving its unsent draft. Support the `trz` launch alias.
  Reject unsupported `trz -d` / `/receive -d` before starting a handshake.
- Keep owner sockets progressing when terminal output is backpressured, and
  retain cancellation while an earlier owner request is still being written.

- Share standalone key handling with workspace INSERT: slash-command and mention
  completion, prompt history/reverse search, whole-draft clearing, cancellation
  and active-turn queueing. Preserve queued intent through workspace resume in
  snapshot version14; older workspace snapshots remain readable.
- Move prompt animation and repaint timing into shared terminal code. Advance
  the owner prompt timestamp after semantic submission and show active state
  when attaching to older owners. Preserve whole graphemes during input movement
  and deletion in both interfaces.
- Flow the prompt after short pane output and use the standalone editor's draft
  viewport, including tall multiline drafts. Preserve the cursor through focus,
  resize and workspace resume.

- Restore the Network chat heading in command help, including addressed chats
  and private conversations.

- Apply the existing byte bound to native-storage compaction output, preserving
  summaries with more than128 retained items through checkpoint and resume.

- Preserve counted row navigation across cold history pages when a saved cursor
  lies beyond the first forward page.

- Reduce source-position lookup work during whole-history searches while
  preserving formatted-text anchors and Unicode matching. Reuse the verified
  page boundary when opening a match, avoiding a second read and render.

- Preserve live FOLLOW when clicking into an attached pane to type. Text dragging
  and scrolling still hold history for navigation and selection.

- Preserve summarized IRC steering during active-turn compaction and resumed
  context reconstruction; response requests still validate their steering snapshot.

- Restore rejected input to its original conversation tab when the selected tab
  changes during dispatch, preserving the newly selected tab's draft.

- Keep native session admission, conversion, recovery and journal-tail scratch
  off small worker stacks, including parallel conversion and session-list loading
  in statically linked Linux builds.

- Use logical record boundaries for workspace history paging across legacy and
  native journals, including empty panes and inline command output. Resolve
  converted tool previews through canonical native record ranges.
- Restore provider source rows by verified batch during native checkpoint reads,
  avoiding repeated hashing of shared batches; honor reader cancellation. Reverse
  history paging also authenticates each shared batch once while preserving
  individual record membership checks.

- Preserve Escape mode changes when a tunnel or multiplexer batches Escape
  with the following control key.

- Retain navigation typed before a requested report or history view finishes
  loading. Keep cancellation, pane switching and local prompt editing responsive
  independently of reader work and owner draft acknowledgements.

- Keep submitted prompts, commands and command output in workspace scrollback;
  submission follows new output and commands leave INSERT ready for typing.
  Retain command positions across workspace resume (snapshot version13).
- Use confirmed Mosh rendering for direct remote workspace launches by default,
  preventing speculative edits from shifting neighboring panes. Explicit Mosh
  prediction settings remain available.

- Keep visible workspace history when scrolling reaches pages containing only
  hidden bookkeeping at either end of the transcript.
- Click an attached writable pane to enter INSERT; drag transcript text for
  VISUAL selection. Support i/a/I/A from history and identify NORMAL, INSERT,
  VISUAL and COMMAND-LINE consistently in the focused status bar and help.

- Place the focused workspace cursor at its prompt immediately in FOLLOW,
  including restore, pane navigation and resize. Keep history selection at its
  source cursor. Use a white status bar for the active pane and light blue for
  inactive panes.

- Keep the normal session prompt visible in every workspace pane. Share the
  standalone composer for colors, wrapping and mouse hits; current owners supply
  live prompt configuration, model, context and activity state.
- Focus empty or loading panes immediately on click. Support Vim window moves
  with Ctrl-W and letters, arrows or Ctrl-held directions; keep movement on the
  requested split axis and allow it during a pending history read.

- Restore IRC membership across saved connection and channel boundaries so a
  peer can reuse a nickname after reconnecting without blocking session resume.

- Render workspace transcripts with the standalone Markdown and tool formatter,
  including wrapping, tables, colors and verbosity. New views default to level0.
  Keep IRC traffic in its channel/query views. Saved scroll positions, search
  and visual selections follow the original text through formatting changes.

- Restore transcript workspaces without scanning unrelated session journals.
  Show session names first in pane status bars to identify narrow splits.
  Open retained channel views during reconnect before the server resends its
  channel-prefix settings.

- Keep background pane history and report loads pending when resize, focus, or
  catalogue refresh gives another request priority. Every pane finishes loading.

- Add `:session detach` and `:session d` to save and leave a native workspace
  while all agents continue. Wait for saved drafts and detach acknowledgements,
  then print the resume command. Tab/Shift-Tab complete colon commands and options.

- Fill Vim history panes after enlarging the terminal and across journal page
  boundaries. Add semantic colors, visible split separators and full-width
  status bars, respecting `[ui] color` and `NO_COLOR`.

- Convert stopped legacy session collections in bounded parallel workers with
  `snajpagent convert`. Retain original journals, rebuild derived snapshots from
  canonical history, skip locked writers, continue independent failures and
  publish native selection last. Interrupted retention can be repaired by rerunning
  the command; native already-current checks preserve canonical bytes.

- Present committed native responses and deferred view repaint through typed
  sources pinned to their commit boundary, including voice observations and
  collected command stdout/stderr.

- Account for expanded single-copy text in native history page budgets, retaining
  complete large events and exact cursors for search and viewport loading.

- Read exhaustive native history through captured read-only prefixes during later
  appends, while keeping full stopped-journal reconstruction exclusively locked
  and source-stable.

- Keep native checkpoint restoration scratch owners off small worker stacks during
  catalog reads, preserving cancellation and atomic adoption.

- Recover a lost native provider cache from its canonical checkpoint and bounded
  suffix, preserving committed state when required data is unavailable or repair
  is cancelled.

- Name the session's actual journal in model history hints and command-output
  references. Native history hints direct inspection through read_session_history
  and read_tool_output.

- Create new persisted sessions through the verified native four-file factory,
  including a receipt-pinned first checkpoint. Existing legacy sessions retain
  their format on resume.

- Add a provisional four-file native creation backend with verified checkpoint
  closure, receipt-ordered publication and ownership-preserving failure handling.
  Recognize empty reserved checkpoint slots during bounded recovery.

- Preserve explicit automatic-retry overrides in typed native session records and
  checkpoints. Older checkpoints inherit configuration when no override was saved.

- Allow checkpoint access plans to prove missing seed locations through the
  derived cache beneath an independently verified frontier. Checkpoint publication
  uses its matching cache frontier for old and suffix source locations, preserving
  canonical checks while avoiding repeated batch walks for large command output.
  Unavailable old membership and corrupt selected cache rows fail explicitly.

- Emit derived index-cache bytes while seeding a prepared native session. The
  returned cache is tied to the independently verified frontier; failed seeding
  preserves the original session and the caller's output buffer.

- Preserve explicit blocked-goal wait channels in native records and checkpoint
  references. Older blockers without a channel keep their unspecified wait;
  earlier checkpoint layouts remain readable for the state they can represent.

- Preserve derived IRC activity in typed native checkpoint metadata. Older core
  layouts retain an explicit missing-activity state. Native routed records accept
  connection-scoped notices under the live validator's rules.

- Add prepared-session native seeding with verified semantic state, committed
  provider capture and writer provenance. Seeding reads provisional bytes in
  memory and preserves their original owner; default creation remains JSONL.

- Encode routed IRC observations in a typed native record, preserving connection
  generation, conversation identity, actions, delivery state, membership and
  captured reply targets. Historical source projection accepts both IRC event
  schemas. Native checkpoints retain the connection/conversation directory
  through canonical event references, including private observations.

- Open existing native sessions through bounded checkpoint admission, retaining
  provider capture, working provenance and verified index frontier. Native
  journals take precedence over legacy sidecars; malformed native storage stops
  recovery. Read-only lookup retains no writer worker and detects source races.
  Reopening restores the canonical checkpoint receipt clock; building native
  provider context preserves the acknowledged journal sequence.

- Retain owning native checkpoint access, authenticated slot order and the
  verified current Merkle frontier during bounded admission, supporting writer
  provenance reconstruction without a lifetime replay.

- Restore native process scan cursors during bounded checkpoint admission and
  suffix resume from verified start/collection sources, preserving imported
  write_stdin process identity and leaving execution ownership with the live host.

- Read explicit full native semantic history through strict replay at the
  acknowledged frontier, providing genuine post-event core state and preserving
  provisional callback failures without JSONL parsing or live-state replacement.
- Read native process/output suffixes through verified exact batch cuts, keeping
  NULL-state callbacks, full-suffix positive-return behavior and unavailable
  historical-source failures consistent with their existing contract.

- Dispatch native reverse history through pinned acknowledged queries, preserving
  sequence bounds, byte paging, optional metadata and callback stop behavior
  without JSONL boundary assumptions.

- Traverse native forward history at exact batch cuts, preserving accepted-prefix
  cursor progress and callback stop behavior while proving unavailable old rows
  against the independent acknowledged frontier.

- Resolve unavailable historical native point sources through query-specific
  canonical membership proofs under the acknowledged frontier, without treating
  derived-cache data as authority or replaying the old prefix.

- Read incremental native voice snapshots through verified forward history,
  resolving adopted begin sequences to exact batch cuts and proving missing old
  sources against the independent acknowledged frontier. Preserve imported/live
  provenance, honest unavailable failures and already owning observation caches.

- Resume native record traversal at exact decoded batch cuts, without fabricated
  per-record hashes or JSONL offsets, through the existing bounded suffix reader.

- Reconstruct native writer input, queue and open-response provenance from pinned
  checkpoint sources, preserving declaration offsets and fragment spans with
  atomic cancellation and unavailable-source handling.

- Attach derived history-index custody through live native sessions using their
  acknowledged frontier, preserving successful semantic commits and effects when
  cache writes fail and retaining independent cache failure status.

- Append derived native history-index entries through the journal I/O owner after
  durable commits, checking the independently established forest frontier and
  reporting cache failures separately from canonical acknowledgements.

- Read native IRC context sources through acknowledged checkpoint custody and
  bounded canonical point projection, including typed checkpoint lookup markers.

- Apply the established automatic checkpoint cadence to configured native
  sessions while preserving closure-event exclusions and retained transaction
  retry ordering.

- Publish checkpoints for explicitly bound native sessions through their existing
  I/O owner, staging canonical receipt adoption and moving usable access custody
  only after durable ACK while retaining exact publication/receipt retries.

- Install owning accepted working-set custody on native sessions for subsequent
  checkpoint capture, preserving caller directory ownership and failure-atomic
  setup without advancing the acknowledged journal frontier.

- Return owning prepared checkpoint access bytes with successful publication,
  preserving caller buffers across pending work and failed retries while keeping
  usable checkpoint custody behind canonical receipt acknowledgement.

- Freeze native checkpoint queries and pinned old-access storage with the same
  acknowledged core/provider boundary, preserving request inputs independently
  of the producer and provider cache.

- Prepare frozen native checkpoint access sections on the existing I/O owner
  before creating images, keeping source failures pre-publication and explicit
  retries pinned to the captured inputs.

- Separate native checkpoint dependency-query capture from canonical source I/O,
  preserving the pinned working-set and bounded-suffix closure rules.

- Freeze native core and provider checkpoint sections at the same acknowledged
  frontier, retaining owned origins and index state. An absent provider cache
  fails capture rather than emitting a partial image; access closure and image
  publication remain separate integration work.

- Retain IRC sleep, wake and context-summary settings and boundaries in native
  history and checkpoints, including older blocks without the added IRC state.

- Retain explicit service-tier changes in native metadata and checkpoints,
  including older eleven-slot text dictionaries without a saved override.

- Stage native checkpoint origins with each live transaction. Replay and the
  commit owner share declaration, queue-edit, call-time directory and unsettled
  process rules; only durable ACK exposes the new origins and frontier.

- Preserve explicit credential-reload controls in native event payloads and
  checkpoint metadata, with six-slot checkpoint compatibility for older drafts.
- Capture native voice-import starts from the acknowledged destination cursor.
  Adoption verifies the import identity, source boundary, original cursor and
  durability-acknowledged copy count; abandoned archive records remain inert.
- Produce native tool/process result ranges from captured process and durable
  session cursors while preserving presentation offsets. Stale or conflicting
  coordinates fail before I/O; result adoption remains durability-gated.
- Connect native session commits to the single I/O owner with private reducer,
  producer and frontier staging. Durable ACK alone adopts state and invokes the
  commit observer; failed writes retain frozen admission data for exact retry.
  Native backend selection and creation/recovery activation remain pending.
- Preserve owning process storage when session-state cloning fails before its
  process vector allocation.

- Extract native input, queue and public-output reference production from the
  verified importer for reuse by staged engine transactions. Cloned working provenance
  owns independent metadata and retains only pending-input, queue and open-response
  sources. Application backend activation remains pending.

- Advance native logical batch frontiers without a temporary heap table when
  derived-cache output is absent. Preserve canonical and turn validation,
  atomic tree replacement and separate optional cache geometry checks. Runtime
  integration remains pending.

- Transfer optional ownership of the exact decoded native batch with its
  durable acknowledgement, including internally constructed receipts. Pending
  and failed acknowledgements preserve the caller's buffer; successful transfer
  survives later submissions and close. Engine frontier integration remains
  pending.
- Bind native checkpoint file publication to a canonical receipt committed by
  the same I/O owner. Advance usable slots only after journal durability ACK,
  choose replacement by verified receipt order, and retain exact failed requests
  for paced retry. Engine/backend integration remains pending.
- Admit native checkpoints from the discovered physical tail, canonical receipt
  order and receipt-bounded images through joint state-only suffix restoration.
  Preserve output owners on failure and report open-tail bytes without repair.
  Application backend integration and live closure maintenance remain pending.
- Expose verified canonical receipt ordinals for native checkpoint-slot selection;
  cross-slot recency follows journal order rather than image generation claims.
- Retain canonical IRC admission sources and their next-row lookup discriminators
  in native snapshot access closure, including original non-input metadata.
- Reconstruct native checkpoint core/provider state from pinned sources, then
  reduce an exact bounded suffix and retain current historical IRC lookup before
  joint adoption. Runtime backend wiring and live closure maintenance remain pending.
- Select native checkpoint access locations from current core/provider roots and
  required original fields, voice starts, response spans and graph transforms.
  Capture deduplicates canonical locations with bounded batch scratch and atomic
  output ownership. Live closure maintenance and runtime admission remain pending.
- Read native provider-recipe events directly from canonical checkpoint sources,
  including original input/voice fields and selected response-fragment spans.
  Preserve scope, item, first-field and offset checks while assembling fresh
  provider arrays atomically, with cancellation between source rows. Complete
  closure capture and runtime admission remain pending.
- Native core snapshot assembly propagates pinned access through graph, process,
  voice, epoch and payload readers. Graph transforms and retained response
  fragments use selected old batches and the newer contiguous suffix; mandatory
  old point sources fail without lifetime fallback. Runtime integration remains
  pending.
- A cancellable native checkpoint range iterator reads listed old working-set
  records by physical batch and newer suffix records contiguously. It checks
  exact canonical positions, kinds and typed turn counts; callers stage visited
  state until successful closure validation. Runtime integration remains pending.
- Native checkpoint input, queue and steering readers use pinned working-set
  locations for accepting receipts and their original literal fields, including
  queued voice ASR/request provenance. Missing
  old locations fail without a lifetime-history fallback; the independent
  prefix oracle retains its unindexed path. Runtime integration remains pending.

- Print a copyable return command when detaching a native session or leaving a
  saved workspace. Use the current full ID and shell-quote custom state paths.
  Workspace `:detach` shows `:attach SESSION_ID` after the owner releases control.

- Keep interactive commands alive when a model reply asks for input. Wait for
  operator input or command completion without model retries, retain output,
  and continue with the same handles. `/yield` and Ctrl-C remain available.

- Default to `less -FX` so reports and files that fit on one screen return
  automatically and remain visible. Explicit pager arguments are preserved.

- Read retained tool output through verified recent journal records, stopping
  when the requested window is complete instead of replaying the whole session.

- Classic prompts omit unread counts and hide the destination label for a single
  operator channel without queries. Multiple destinations and agent read-only
  conversations keep their labels.

- Add default-on automatic retry control through `[agent] retry_auto` and saved
  `/retry auto` toggles or `/retry auto on|off`. Disabling stops transport and
  turn retries at the next retry boundary; healthy responses finish. Status
  identifies the effective value and whether it comes from configuration or
  the session. Explicit `/retry` remains available.

- Keep provider recovery running when ordinary IRC chat arrives during a turn
  with a paused or blocked goal. Buffered chat remains pending; direct mentions
  and queued work retain their normal handoff.

- Reduce CPU use when preparing IRC context from long session histories. Seek
  past unrelated checkpoint bodies while verifying selected records and their
  hash chain.

- Fix 32-bit compilation of Vim history offset bounds while preserving 64-bit
  source coordinates.

- Keep other Vim panes refreshing during a long history search, copy or cursor
  motion. Canceling the scan preserves live-pane reads and their output.

- Require an explicit wait channel when a model blocks a goal. Preserve it in
  goal notices, status, history and restored context; name the operator only for
  an explicit operator wait and show timer scheduling separately.

- Start Vim workspace owners through portable POSIX process primitives,
  including BSD targets whose SDK predates posix_spawn. Preserve terminal modes,
  independent owner lifetime and explicit retry after an executable-start failure.

- Apply a pending provider/model switch before checking credentials when
  continuing a failed or resumed turn. A broken login for the previous provider
  no longer prevents recovery through another configured provider.

- Recognize Windows Escape key events even when the console supplies no
  translated character, including leaving the Vim composer's Insert mode.

- Fix Windows directory rescans through a held handle, allowing named Vim
  workspaces to check name uniqueness and save their state.

- Wire a single Windows live agent into the Vim workspace through a private
  semantic channel. Closing panes retains its engine and drafts; explicit quit
  ends it before workspace exit. Unsupported detach and multi-agent controls
  report their platform limitation.

- Document Vim file-transfer recovery after reconnecting to Screen or tmux,
  with permanent SSH/Mosh tests for retained drafts and an explicit upload retry.

- Close the workstation upload picker when its transport exits and restore the
  terminal without another keypress. Vim resume preserves the newer draft and
  previously retained attachments without repeating the interrupted command.

- Reopen Vim IRC queries and channel selections on the current connection after
  reconnect. Message-bearing commands keep their original route. Retained bodies
  can be copied into an explicitly reopened conversation for manual retry.

- Return to the Vim workspace after upload selection, file preparation or
  cancellation. /attachments and /detach show retained reports in the workspace;
  received files stay with their session until the next private submission.

- Route qualified Vim IRC commands to another attached session's owner. Preserve
  that owner's draft and return selection or recovery to the originating composer.
  A session controlled elsewhere remains read-only. Version 12 workspaces retain
  forwarded submissions and read earlier formats without replaying uncertain sends.
  Show completed detach only after the owner acknowledges release of its controller.

- Preserve newly read command prefixes when terminal resizing redraws a prompt
  while output is blocked.

- Group the Vim conversation directory by session and endpoint, with unread
  counts, connection state and last message time. Read markers advance after
  the focused FOLLOW pane paints its tail; HOLD, background panes and terminal
  focus loss preserve unread messages. Version 11 workspaces retain read positions
  across resume and accept earlier snapshots. Older owners expose unknown counts.

- Keep the presentation state off the UI thread stack so opening private
  conversations remains reliable in static Linux builds.

- Add connection views at SESSION/ENDPOINT/, a shared /connections directory,
  and scoped /whois and /nick commands. Retain both identities' server notices
  outside model context and private chats. Connection drafts require an explicit
  target; opened classic connection tabs and Vim splits preserve their scope.
  Keep the accepted operator identity usable after a refused nick change.
  Version 10 workspaces retain connection routes and read earlier snapshots.

- Restore typed IRC channel history with server-advertised prefixes beyond #,
  preserving checkpoint membership and replay cursors. Keep received channel
  actions distinct from ordinary messages in live traffic and history.

- Complete nicknames from the selected channel or private query, following the
  server's case rules and current membership. Keep full completion rosters when
  status output is abbreviated. Unmatched mentions let classic Tab cycle views;
  Vim INSERT Ctrl-N/Ctrl-P cycles matching mentions in the current composer.

- Expose the built-in IRC room through channel tabs, Vim panes and scoped
  operator/model commands. Preserve drafts, private isolation and exact
  membership across PART/rejoin; resume retains join intent. Keep hosted public
  actions in history and read both routed and legacy IRC checkpoint entries.

- Add operator channel conversations to classic tabs and Vim panes. /join, /part,
  /chat, /names, /topic, /msg, /notice and /me preserve exact operator membership.
  Channel and DM drafts remain separate through Tab/Shift-Tab and workspace resume.
  Public channel history spans local identities; private history stays isolated.
  Qualified buffer addresses accept saved session names and select operator buffers.

- Preserve exact channel reply targets through admission, checkpoint and resume.
  Requests list outstanding replies with their original connection and membership;
  unrelated rooms, notices, failed sends and replacement memberships leave them
  pending. Admit agent-only channel traffic and keep shared-channel input single.

- Preserve final terminal output on graceful exit and detach when a previous
  frame's acknowledgement arrives while more output is waiting in the private PTY.

- Select exact joined agent channels with channel:ID or endpoint/#room in
  irc_send and irc_topic; irc_state lists those IDs. Pin sends to the provider
  request's membership, reject routes replaced during a request, and support
  channel actions and notices. Numeric/all destinations retain default-room
  behavior; additional channel context requires an explicit destination.

- Keep session-list snapshots off the history worker stack so the Vim workspace
  opens and attaches sessions in static Linux builds.

- Allow redirected output to /dev/null on macOS, where poll reports that valid
  device as unavailable. Keep failures for closed and read-only descriptors.
  Restore object iteration for builds using the local Jansson ABI declarations;
  exercise those declarations against the system runtime during make check.

- Admit a confirmed operator channel send once, using the server's final text.
  Retain receipt input through checkpoint/resume and include its delivery state
  in model context. Pending, failed, uncertain and agent sends stay outside input;
  NOTICE receipts add context without starting a reply. External writes without
  receipts remain explicitly unconfirmed; native catch-up supplies its public
  event. Hosted channel sends use their canonical public event for admission.

- Correlate IRC query and channel sends through negotiated labeled responses,
  including nested/interleaved batches, ACKs, errors, NOTICE and actions. Keep
  UTF-8 chunks within the line budget and cancel safely when capabilities or
  membership change. Retain server-revised text and show its correction in both
  classic and Vim conversations; ordinary receipt rows display without repeating
  the pending body. Direct chats and their Tab cycle remain available without Vim.
  Fix GCC build diagnostics in terminal cleanup and Vim input/document handling,
  and preserve complete workspace error messages.

- Share IRC frame construction between private queries and the external channel
  owner API. Validate channel membership on every write, preserve UTF-8 line
  boundaries and record pending/written/failed/uncertain chunk outcomes. Cancel
  unwritten messages only in the departed channel; close a partially written
  frame's connection without replay.

- Restore external channel join intent and conversation identity across session
  resume. Keep local membership metadata outside model input and channel replay.
  Add owner-validated channel selection/JOIN and PART/NAMES/TOPIC actions with
  membership tokens, rejecting old routes after PART, KICK or reconnect.

- Track external IRC channel membership, topics and names separately on each
  connection. Keep other channels connected after PART, KICK or a channel error;
  rejoin retained channels after a disconnect. Retain complete live member lists
  while abbreviating oversized status summaries. Use the advertised nickname
  mapping when detecting agent mentions.

- Add Vim private conversation buffers with separate drafts, undo histories and
  pending submissions while sharing one owner controller. `/query` opens the
  originating window; `:buffers`, `:buffer`, `:bn`/`:bp` and addressed splits
  select known conversations. Agent queries are read-only. Query history,
  search and visual copy stay within the selected conversation. Version8
  workspaces retain these routes and accept earlier rollout snapshots. Preserve
  immediate selection after search while its matched viewport loads.

- Extend the semantic owner with private-query routes, separate revisioned
  drafts and route-bound receipts. Reject stale recipients after nick or
  connection changes. Admit private input during provider work without model
  steering; retain query metadata while a frontend is attached. Scoped `/query`
  returns a window selection, and `/msg`, `/notice`, `/me` use captured routes.
  Classic focus and drafts remain independent. Reject messages consisting only
  of empty or stripped lines without clearing their drafts or claiming admission.
  Channel panes remain in progress.

- Add shared operator query commands: `/query` opens or selects a private tab,
  `/msg` and `/notice` send without changing focus, and `/me` sends a private
  action. Support quoted endpoint/nick and same-session qualified addresses,
  exact conversation selectors and endpoint case mapping. Capture known peers
  and connection generations at submission; reject stale recipients and restore
  unsent commands. Bare query addresses require an unambiguous endpoint.
  Channel addressing/actions remain in progress.

- Keep opened private chats in the classic Tab cycle, with separate drafts,
  unread indicators and conversation-scoped buffered output. Shift-Tab cycles
  backwards with a draft present. Incoming traffic preserves focus; operator
  replies keep their captured recipient and agent query composers are read-only.
  Show private message bodies once, with separate send-state receipts.
  Resume restores query tabs, and retained history remains available through
  `/history`. Vim exposes these conversations through buffers and splits.

- Enable session-bound operator and agent IRC queries. Agent DMs enter model
  context with exact reply provenance; operator DMs remain outside provider
  input and model history. Private NOTICE, history and nickname changes add
  context without demanding a reply. Resume restores pending reply obligations.
  Extend `irc_send` with explicit query IDs and endpoint/nick addresses, private
  actions and request-time recipient validation. Vim query buffers retain
  conversation-scoped history and drafts.

- Add owner-validated private IRC send handles and separate frame queues, with
  durable chunk IDs and pending/written/acknowledged/failed/uncertain outcomes.
  Respect external line budgets and UTF-8 boundaries; cancel stale recipients
  and retain uncertainty across disconnection without replaying private sends.
  Native server echoes correlate in wire order. External unlabeled writes remain
  unconfirmed.

- Relay private messages between registered IRC peers, with negotiated sender
  echoes, silent NOTICE failures and private-body exclusion from channel replay
  and raw traces. Add session-bound operator/agent query receive paths, verified
  nickname continuity and resumed connection generations.
  Negotiate the capabilities an endpoint advertises before ending registration;
  preserve earlier capabilities across subsequent requests.

- Add the recipient-aware IRC event codec for direct-message integration,
  with strict legacy separation, delivery states and operator-query exclusion
  from model projection and model-facing history reads. Retain conversation
  identities in revision-3 checkpoints and show recipient/identity labels in
  history views.

- Copy explicit Vim yanks to the workstation clipboard, with asynchronous
  validation/publication, checked remote chunks, retries and retained result
  receipts. Preserve the register on external failure and serialize newer yanks.
  Use plain-text native macOS publication or fixed-argument Wayland/X11 helpers;
  select native, explicit unconfirmed OSC 52 or off through [terminal] clipboard.
  Keep protocol replies out of commands and publish only at the outer wrapper.

- Place Vim workspace cursors at the clicked grapheme, select transcript/report
  text by dragging, scroll the hovered window without taking keyboard focus,
  and resize splits by dragging separators. Preserve split proportions on resume.
  Toggle terminal selection with :set mouse/nomouse and restore mouse modes
  through exit, suspension and classic handoff.

- Extend counted Vim history motions and numbered gg/G across retained pages,
  preserving columns for wrapped-row movement. Cancel a distant move without
  losing its original viewport; keep fast key sequences ordered through navigation
  and yanks. Treat redaction placeholders as single cursor units and finish anchor
  reloads without repeatedly reading the same page. Paste rectangular registers
  into draft columns with tab expansion, short-line padding and one undo group.

- Select Vim transcript/report text by character, line or rectangle and yank into
  the shared workspace register. Keep logical line breaks, Unicode graphemes and
  redaction across stored fragments. Pin the selected history boundary, stream
  large copies into private files, and preserve the old register on cancellation
  or failure. Paste into the local composer for editing before submission.

- Search complete Vim transcripts and reports with /, ?, n/N and local /search.
  Keep source positions across pages and reflow, report progress and wraparound,
  cancel without interrupting the model, and offer explicit Unicode case folding.
  Searches use the selected verbosity and keep query text outside model context.

- Reconcile completed/corrected response text across Vim history pages. Preserve
  each page's source ranges, add only the unstreamed terminal tail, retain
  unconfirmed fragments after failure, and update unfinished responses when the
  committed history grows. Reuse resolved responses while paging through them.

- Preserve Vim transcript/report positions through redaction, binary escaping,
  page-prefix changes and reflow. Restore temporarily hidden anchors when detail
  returns; accept earlier saved workspace positions. Mask protected-value fragments
  at public-response page boundaries, including output left unconfirmed by failure.

- Resolve historical tool names and arguments across source-page boundaries.
  Level 2 recovers decoded, redacted output previews from retained references;
  cancellable reads preserve the displayed page and its source position.

- Discover retained command reports after owner restart through a private ordered
  catalogue. Load it in the background for `:reports` and `:report`, preserve
  live notifications and saved references, and recover incomplete final appends.
- Open `/cat PATH` as an immutable workspace file snapshot, independent of pager
  settings. Stream the copy with cancellation, retain earlier versions after
  source changes, and keep file bytes outside model context. Classic `/cat`
  continues to use the configured pager.

- Retain deferred Vim command completion reports separately from admission.
  Reconnect replays reports from the live owner, preserving newer drafts and
  the selected window. Report IDs prevent duplicates; output stays outside
  model context.
- Preserve classic command output when attaching during a deferred workspace
  operation, and restore that operation's report after nested commands finish.

- Return Vim terminal commands /config and /send to the workspace after
  their editor or transfer finishes. Retain deferred configuration output
  in the command report and preserve a replacement terminal attachment.

- Hand terminal-required workspace commands to a bound native attachment using
  their saved request and owner identity. Preserve classic and workspace drafts,
  gate following input on admission, and deduplicate command references.
  Workspace resume leaves uncertain handoffs for explicit :classic or :recover.
  /s d returns from the command's terminal to the workspace.

- Add the development `vm` workspace frontend with named layout persistence,
  session/workspace pickers, Vim-style splits and focus, metadata filtering,
  mouse input, paged retained transcripts, retrospective verbosity and terminal
  restoration. Transcript anchors and FOLLOW/HOLD state survive workspace resume.
  Idle live-history observation avoids rereading unchanged checkpoints or repainting.
  Attach with `:attach`, edit and submit plain rollout prompts,
  and share each session's draft/controller across splits. Saved submissions
  retain their request IDs until durable receipts arrive; reconnect queries
  receipts without resending prompts. Drafts survive detach and workspace resume.
  `:close` preserves owners; `:q`/`:qa` request normal shutdown with draft guards.

- Open supported slash-command results as retained workspace report buffers.
  Add `:reports` and `:report [ID]`, saved report positions, splits and navigation.
  Read private reports in the background with length/digest verification and
  secret redaction. Preserve newer typing and loaded text after source errors.
  Show FAST in attached transcript status when priority service is selected.

- Add semantic command receipts and private immutable reports in the owner
  backend, including exactly-once `/fast` dispatch across reconnects. Command
  echoes and immediate results stay outside model context. Preserve reports
  across owner restart and remove them with explicit session deletion.
  Commands needing terminal input return a typed handoff requirement.

- Add asynchronous agent creation with `:new [NAME]` and explicit resume through
  picker Enter, `:session [ID]` and `vm --session ID`. Reuse live owners and retain
  normal saved-session recovery. Startup reports failures in the workspace,
  preserves other windows and survives frontend loss. Saved-workspace restoration
  leaves stopped owners stopped and never replays launch requests.

- Add `:classic [SESSION_ID]` for full-terminal attachment from a workspace,
  including existing owners without semantic support. Flush workspace drafts
  before attachment; `/s d` returns and reconnects the saved views. Preserve
  queued input through failed attachment and retain uncertain saved input for
  explicit recovery as an unsent draft.
  Keep input raw across terminal handoffs so long incoming pastes remain intact.

- Preserve characters following multibyte text when classic prompt redraws
  process another input batch. Complete UTF-8 decoding before entering redraw.

- Add counted Vim composer motions, logical and wrapped-line navigation,
  delete/change/yank operators, line opening, a workspace paste register and
  per-draft undo/redo. Literal paste is one edit. Submission and adopted owner
  text start a new undo history. Show the attached owner's model, effort and
  working/idle state in the window status.

- Add the optional native semantic owner endpoint with shared classic/workspace
  controller arbitration, committed-tail observation, plain-input admission,
  reconnect receipts, cancellation and distinct detach/quit controls. Durable
  receipts reference the existing journal format.

- Retain revisioned rollout drafts in the native owner across controller changes.
  Draft edits leave session/model history unchanged. Revision-aware submission
  clears only its admitted draft; newer edits survive. Workspaces reconcile saved
  and owner copies, retain conflicts for `:draft local` / `:draft owner`, and
  acknowledge the final edit before clean detach, switch or suspend.

- Bound history-reader memory when browsing across large context checkpoints.
  Preserve complete event verification and retained session history.

- Observe live workspace history through the owner's committed journal position
  without taking control. Preserve the pinned journal across attach/detach and canceled reads,
  distinguish committed history from snapshots, and retain a newer snapshot
  while an older owner notification catches up.

- Recover interrupted provider streams containing only private reasoning, and
  preserve validated completed responses when the connection loses its HTTP
  terminator. Keep partial text and tool activity outside transport replay.
  Report elapsed time and stream progress when an incomplete response disconnects.

- Keep provider turns, managed processes and IRC running while a pager is open.
  Retain new output until the pager exits, then show it before the current prompt.
  Queue model-requested downloads while the pager owns the terminal.

- Resolve retained IRC inputs with verified journal lookups. Avoid replaying
  the complete journal for each missing source, which can stall request
  preparation and delay hosted IRC delivery in long-running sessions.

- Default interactive reports and `/cat` to `less -X` when less is available
  and `$PAGER` is unset or simply `less`. Keep explicit pager arguments and
  disabled paging unchanged.

- Add model tools `irc_sleep` for timed IRC delivery with mention/message-count
  wakeups, and `irc_compact` for asynchronous IRC context summaries using the
  current model and context. Preserve the complete operator transcript and new
  arrivals; retain original context on failure. Settings survive resume.

- Add `/fast` to toggle priority service with explicit ON/OFF feedback, status
  reporting and resume persistence while preserving model and reasoning effort.

- Keep entered slash commands visible with their submitted prompt immediately,
  including `/configure` while the engine is busy, without duplicate echoes
  when commands finish or switch views.

- Make `/nick NICK` rename the operator identity and retain its accepted name
  on resume. Reject hosted nickname collisions and display server refusals;
  keep model renames available through the `irc_nick` tool.

- Include the saved model cache in `/configure`, with rollback on invalid cache
  data. Retain file-based redaction secrets until explicit reload, and use the
  owner's credential snapshot for offline voice handoff checks.

- Request the current Codex model catalog so GPT-6 models remain available
  in model selection with ChatGPT device and Enterprise access-token logins.

- Keep each running owner's provider credentials until an explicit `/configure`
  reload or restart. Reload saved settings and credentials at a safe request
  boundary while preserving session model selection; failed reloads retain the
  working settings. Allow method-specific credential files alongside legacy
  logins still used by older running binaries.

- Authenticate Enterprise Codex personal access tokens with `login codex
  --with-access-token`, including workspace validation, private storage and
  native Codex request routing.

- Transfer files through remote tmux with checked framing, current client-tty
  selection and unchanged tmux options. Support short panes, concurrent pane
  output, cancellation, reattachment and stock Mosh; reject ambiguous clients.
  Native attachment profiles now carry tmux server/pane metadata.
- Display completed bracketed pastes immediately when native input batches end
  with the paste terminator, without waiting for another keypress.

- Preserve attached/detached status when listing owners started by older binaries.
  Read-only queries support previous status protocols within one shared deadline.
  Unavailable attachment status appears as running, after confirmed attached and
  detached sessions and before stored sessions.

- Keep the cursor in place when a delayed prompt-history refresh returns the
  same recalled entry, preserving multiline Up/Down navigation.

- Resume hosted IRC sessions after local nickname changes, including when
  networking is disabled on resume. Report the journal sequence when an IRC
  event cannot be restored.

- Add typed native-storage replay, canonical field references and paired
  core/provider checkpoint building blocks with legacy-data conversion tests.
  Preserve IRC display metadata, session names, ordered saved launch options and
  current session-list behavior when loading these checkpoints. Runtime storage
  remains JSONL while the native writer,
  migration and application integration are completed. Preserve provider-hosted
  search observations through native replay and paired checkpoints. Add stopped
  checkpoint-plus-suffix reconstruction with atomic core/context adoption.
  Relocate adopted voice-history starts and process-output ranges through canonical
  native references, preserving historical tool-result presentation metadata.
  Add fixed-width history-index codecs and canonical-batch hint verification.
  Add the journal I/O worker with grouped durable acknowledgements and retained
  batch reconciliation after write or sync failures. Support incremental
  checkpoint framing with bounded per-call hashing and unchanged snapshot bytes.
  Publish alternating checkpoint generations on that same worker, yielding to
  journal commits between chunks and retaining failed publication work for retry.
  Add append-only index hash proofs and bounded frontier restoration, with
  independently supplied roots and preserved earlier-prefix lookups.
  Resolve authenticated index entries with bounded canonical batch reads.
  Add optional checkpoint receipt encoding and exact snapshot-image binding,
  and return the completed image digest and byte length with durable publication.
  Pin the image length in receipt version 2 for independently bounded cache loading.
  Probe cache digests without reading bodies and load receipt-bounded images with
  cancellation, exact framing checks and atomic output ownership.
  Find paired receipts through a bounded, cancellable canonical-chain walk and
  verify their exact earlier capture anchors before exposing checkpoint pins.
  Add a bounded reversible batch-envelope codec that separates physical commit
  delimiters from payload bytes. Adopt it in draft journal format 0.2 for the
  importer, I/O owner and forward/backward/indexed readers; retain decoded
  record positions separately from physical commit anchors.
  Return prepared commit anchors from the batch encoder, avoiding a second full
  batch hash in the journal writer and importer.
  Discover the committed physical end from captured EOF with bounded delimiter
  scans and canonical batch checks, rejecting corrupt closed frames and tails.
  Advance the logical history-index frontier independently of optional cache output
  and its file-offset range.
  Add field-shaped checkpoint access metadata for the frontier and working-set
  canonical locations, with sorted lookup and whole-image trust requirements.
  Carry access metadata through draft checkpoint framing 0.2 and durable publication,
  with bounded streaming and ownership transfer alongside core/provider sections.
  Resolve checkpoint text declarations and original fields through pinned locations;
  missing old entries fail instead of triggering an unbounded fallback.

- Fix a memory leak when combining compaction summaries.

## 0.99.8c — October 2, 2026

- Coalesce buffered native composer edits while continuing to service resize
  controls between input bytes, preserving displayed response rows during resizing.

- Repair SpeexDSP cross-builds: regenerate patched Windows Autotools inputs and
  install OpenBSD static archives with LLVM's supported ranlib command.

- Keep active-turn verbosity queries responsive while the engine is blocked.
  Idle queries retain the configured pager; active queries use immediate terminal
  feedback without queuing a later pager.

- Reset inherited ignored SIGINT when launching POSIX command children, keeping
  managed interruption usable from background launchers as well as foreground
  terminals. Preserve the parent's signal settings.

- Preserve successful paged command reports in voice observations and display
  voice-submitted reference commands directly. Keep `/cat` contents operator-only.

- Keep provider context prefixes and retry notices stable across repeated request
  preparation and checkpoint reopening. Rebuild older cached views from their
  retained events, preserving the original session history.

- Clarify voice task delegation and distinguish UI controls from executable work.
  Keep spoken requests and derived interpretations separate under existing session
  permissions. Voice guidance covers progress questions and ordinary requests to
  pause or resume narration while work continues.

- Publish a live native attachment only after the frontend confirms that it has
  drained the source and bound to the destination. Keep audio activation and new
  input behind that acknowledgement. Incompatible private-protocol versions are
  refused before acceptance; use a compatible binary for an older running owner.

- Filter structured history before quoting it for voice or shortening history-tool
  details. Protect configured secrets and request credentials, including values
  containing quotes or backslashes in older records. Saved records stay unchanged.

- Carry active voice conversation and requested mode through the shared session
  attachment command. Copy protected original observations into the destination's
  journal before acceptance, preserving source identities and queued-work ownership.
  Use destination configuration and credentials, retire source media before binding,
  and apply final mute/off state before starting destination audio. Failed preparation
  keeps the source attached; explicit off cancels an unsent switch immediately.
  Ordinary reattachment requires explicit voice activation.

- Preserve native microphone sample time across mute gaps and partial reads,
  using capture positions for RTP timestamps while retaining input privacy.

- Keep active native microphone forwarding independent of queued context and
  result messages, preserving the initial history, mute and stop gates.

- Keep keyboard input usable in the source session while a destination attachment
  is pending, including input readable alongside the destination acknowledgement.
  Let the source relay consume queued input and display acknowledgements before
  closing its connection and directing subsequent input to the destination.

- Keep native voice startup alive when a turn finishes before audio devices open.

- Reset native Opus encoder lookahead when microphone input is cleared at mute,
  so its buffered microphone tail is not encoded after unmute.

- Reduce speaker echo in duplex voice capture with SpeexDSP, using the actual
  rendered output as its reference. The microphone stays available during replies.
  Unmute clears partial capture and resets the filter before forwarding resumes.

- Native voice conceals a burst of lost packets after one reorder deadline,
  avoiding a further playback stall for each packet in the burst.

- Native voice now displays incoming ASR and generated transcript segments as
  they arrive, preserving interleaved speaker previews and newer speech when a
  delayed final transcript arrives. Mirrored turn updates do not reset or double
  the accumulated transcript stream.

- Retain acknowledged command output and prompt changes in active voice history,
  using the shared UI owner and existing history cursors. Preserve ordinary
  confirmation permissions and keep coding work independent of voice retention.

- Recover classified native voice context-capacity rejections through bounded,
  tool-free history summaries before reconnecting. Preserve verified coverage,
  pending work and original records; keep the microphone off during recovery.

- Sort session lists by status: attached, detached, then stored, with the latest
  saved activity first in each group. Rename PROCESS to STATUS. `-l` includes
  all running sessions and the 10 most recent stored sessions; `-l N` changes
  the stored count, including zero. Resume pickers and `/session list` include
  all stored sessions.

- Page informational command reports through the configured pager, including
  status, goals, queues, session lists, history, attachments, settings and IRC
  reports. Keep combined reports in one pager invocation and retain direct
  output when paging is disabled, unavailable or cannot start.

- Separate Mosh options from remote command arguments in the workstation wrapper,
  so `remote mosh HOST snajpagent --resume ID` works without a manual separator.
  Preserve leading Mosh option values and explicit separators.

- Use HTTP/1.1 for provider requests so HTTPS Responses streams avoid HTTP/2
  gateway resets. Preserve TLS verification and partial-output replay guards.

- Add optional `{model_nick}` and `{session_name}` prompt fields beside
  `{operator}`. Nick fields follow the selected IRC endpoint in chat; session
  names follow saved renames and resume. Default prompts retain their layout.

- Restore the workstation terminal promptly when its wrapped transport exits,
  including when background descendants retain an open child terminal.

- Recognize acknowledgements of requested IRC nick changes for both local roles
  and refresh saved identities on every endpoint. Session lists apply later
  recorded renames when an older owner retained a stale nickname snapshot.

- Show recorded agent nicks in the session list IRC column as `s/nick@endpoint`
  and `c/nick@endpoint`, including per-endpoint aliases and stored sessions.

- Retain session launch settings on resume unless explicitly overridden,
  including IRC roles/endpoints, identities, config path, documentation roots
  and display preferences. Exit hints omit retained settings and the default
  ~/.snajpagent path. Older sessions recover their recorded IRC topology.

- Show attached, detached and stored sessions, with read-only terminal status
  queries. Accept unique short IDs in CLI, picker and slash-command session
  selectors; retain usable IDs on narrow tables and expand colliding prefixes.

- Accept validated Responses keepalives after completion, preserving successful
  turns and their output without an unnecessary retry. Malformed trailers and
  later response events remain protocol errors.

- Add a final IRC column to session lists, with the hosted `s/endpoint` first and
  comma-separated `c/endpoint` clients. LAST PROMPT shows the latest saved input,
  rendering IRC references as `endpoint: message`. Terminal tables share remaining
  width equally between these columns and clip cells by Unicode display width.

- Remove session archiving, `/archive` and the archive-status column. All saved
  sessions appear in resume selection and participate in `--last`; previously
  archived histories resume normally.

- Keep session-list text in single-line previews, including IRC history and long
  Unicode prompts; terminal controls cannot create extra rows or columns.

- Accept native compaction outputs with more than 128 items within the existing
  byte bound, so retained user messages do not invalidate a completed summary.

- Make interactive `--resume` attach to a running native session, including
  selection by ID, name, `--last` or the picker; stored sessions resume normally.

- Document SSH server liveness settings and cover silent network loss with a
  real SSH regression so stale terminals expire while agent work continues.

- Add session-list column headings and label sessions without a running owner
  as `stored`; running sessions retain the `live` label.

- Add saved session names with `-N`/`--name`, exact name selection on attach and
  resume, and `/session name NAME` for existing sessions.

- Identify automatically recovering provider failures as warnings, including
  streams ending before `response.completed`; completed tool results remain retained.

- Preserve tool-call admission and replay when `cd` changes directory within a
  response batch; later calls use the updated directory.

- Keep compaction summaries and provider item IDs unique when reusing cached
  request history, including after repeated compaction and resume.

- Accept `AGENTS.md` and `AGENTS.override.md` symlinks to regular files and
  advertise their canonical targets once.

- Add `/context N s` and `/context N save` to save the selected provider/model's
  context window in configuration. `/context N` retains its session-only scope.
- Transfer files in both directions through stock Mosh with a nonce-negotiated,
  checked screen-state channel. Preserve the fast SSH/trzsz path, protect the
  visible conversation and restore terminal input after transfers and errors.

- Restore PowerPC Linux session-host and terminal-relay builds while preserving
  terminal-size request bits across musl, glibc and BSD interfaces.

- Keep development update descriptors and verified immutable release downloads
  within the website's size limit; preserve stable executable aliases.

- Restore Windows UI and queued-attachment builds with shared stale-state
  error handling and cancellable media preparation.

- Restore client-terminal builds on OpenBSD 3.5 while preserving GNU screen
  backend isolation.

- Build Linux voice with Mbed TLS and archive crypto with Nettle, retaining
  DTLS-SRTP and AES-GCM support under GPLv2-compatible license options.

- Keep session redraw buildable on older OpenBSD while retaining the
  controlling-terminal ownership check.

- Preserve the approved version base when building after a development tag,
  replacing the prior Git suffix instead of appending a second one.

- Enable device audio in Windows and BSD production packages through their
  existing miniaudio and native voice backends.

- Fix OpenAI API-key token preflight sending response-only parameters such as
  `include` and `prompt_cache_key`, including late compaction cache setup.
  Count requests retain input configuration; generation requests keep encrypted
  reasoning and prompt-cache affinity.

- Retain native voice call HTTP failures and renew validated temporary rejections
  using their accepted Retry-After hints. Policy, capacity and malformed responses
  keep their distinct outcomes and never replay accepted work.

- Renew voice after identifiable network failures, abrupt socket closure or a
  stalled write, while keeping HTTP rejections and malformed frames distinct.

- Renew voice connections after advertised expiry or validated temporary service
  errors, preserving mute state, interface requests and accepted coding work.
  Replacement drops old transport audio and keeps late helper outcomes tied to
  their original source. Voice-off cancels backoff and replacement authentication.

- Keep voice credential loading and refresh off the session owner, with cancellable
  startup and secret protection established before connection context is sent.

- Filter reflected interface credentials after credential rotation, including
  credentials refreshed inside the HTTP transport and responses retained when
  voice closes, while keeping earlier secrets protected.

- Preserve policy categories through provider-error normalization and keep mixed
  policy/capacity errors out of context-capacity recovery.

- Retain interface-request settlement, received public output and pending handoff
  identities when voice closes, without executing returned calls or cancelling
  accepted coding work.

- Retain validated voice-provider error categories and reported capacity facts in
  session history, with missing counts marked unknown and reflected credentials filtered.

- Restore public working history, prior speech and interface outcomes into the
  voice connection before capture starts, including after session reopen. Keep
  capture behind initial-history and fresh-state transport writes, with cancellation
  available throughout catch-up.

- Include command lifecycle, goal wording/lock/cancellation and actual model-change
  events in native voice observations and text-interface history.

- Restore prior public voice/interface dialogue and action outcomes before the
  next text-interface delegation when voice restarts, including after session reopen.
  Append new native transcripts and deferred spoken outcomes during the live connection.

- Seed voice-interface requests with working history and append newly recorded
  working output and outcomes through a bounded journal cursor before each request.
  Include the active dialogue when an older-prefix summary still exceeds capacity.

- Retain live voice-interface dialogue and tool outcomes across spoken handoffs,
  refresh state on continuation requests, and recover exhausted input with
  tool-free, paced compaction through the existing request worker. Filter
  reflected credentials from public interface history and returned replies.

- Isolate voice-interface transport cache affinity from the working conversation,
  and retain reported request usage, cache counts and observed timing in history.

- Refresh voice snapshot history incrementally through a verified journal cursor,
  with explicit coverage and continuing catch-up instead of repeated full scans.

- Include labeled voice transcripts and action results in session history and
  resume, including voice-only sessions, while preserving coding-turn counts.

- Restore terminal input modes without waiting for the private PTY output relay,
  fixing an interactive exit hang on macOS while preserving queued output.

- Add paged queue inspection to the voice interface, with exact IDs, current text
  previews and stable enqueue cursors, without arming or starting queued work.

- Filter configured secrets from initial and refreshed voice context snapshots
  while preserving the working session's original state.

- Forward committed model progress and control changes into the voice connection
  as ordered passive observations, using a journal cursor and bounded fragments.

- Let the voice interface inspect older session history through the existing
  verified, paged history tool, without starting model work.

- Give voice-interface requests a stable cache identity distinct from working
  model requests in the same session.

- Admit voice UI commands through the keyboard's existing input queue and
  dispatcher, preserving the draft and rejecting stale attachments or a full
  queue. Acknowledgements distinguish admission from command completion.

- Persist voice-only sessions and show voice interface actions with ordinary tool
  rows and result previews. Record each action before execution and its outcome
  afterwards, keeping speech capture separate from model work admission.

- Include the CLI's `/help` text in initial native/public voice instructions and
  interface requests, using the same command catalog and formatter as typed help.

- Label microphone transcripts and voice-model replies in rollout and composer
  captions. Orient the voice model to the shared session and distinguish it from
  the working model, with consistent instructions on native and public routes.

- Add field-checked canonical input references to the test-only binary-store
  codecs, with versioned literal/reference input fields and turn-start payloads
  that retain legacy field presence and instruction metadata. Runtime session
  storage remains JSONL.

- Add `voice_output` for coding-agent speech into an already-open conversation,
  with availability queries, microphone-independent playback, bounded output
  backpressure and acknowledgements that distinguish acceptance from playback.
- Route voice delegations through a restricted session interface with general
  file reads, work inspection, exact-turn steering, queue submission, cancellation,
  cached model selection and voice controls. Run its provider requests independently
  of audio and coding. Keep original ASR provenance, durable tool outcomes and
  separate acceptance/completion feedback; preserve host-only file writes.

- Keep voice conversation active across concurrent coding handoffs, with
  per-request transcript and result correlation. Preserve pending work during
  native capacity refusal and delay results safely for a slow voice consumer.

- Authenticate legacy NetBSD session attachments with kernel credentials before
  accepting protocol input or sending the destination a terminal profile. Reuse
  the legacy BSD terminal lookup when reopening an independent session frontend.

- Use native session attach/detach in remote SSH examples and client help.
  Keep native session socket addressing relative to its held directory, without
  a procfs pathname or a short absolute-path requirement.

- Add native Linux terminal attachment: `/session detach|d` keeps the owner
  running, `--attach`/`-A` reconnects, and `/session attach|a ID` switches live
  sessions. `/s` keeps the same aliases. Preserve drafts, writer locks and
  in-flight work, and show bounded history on a replacement terminal.
  Reconnect without provider onboarding when the owner uses an explicit config.
  Rebind TERM and GNU Screen passthrough on replacement, including transfers
  and newly launched editors/pagers. Plain terminals retain direct operation.
  Avoid ANSI resets at frontend exit when the owner emitted only plain output.
  Start narrow plain terminals directly; preserve native control keys after
  narrow editor/pager return.
  Preserve displayed response text when a typing burst overlaps terminal resize.
  Stop local voice, dictation and playback when their native terminal detaches,
  disconnects or suspends. Reattachment does not restart microphone capture.
  Forward same-size resize notifications and remove the attachment endpoint
  before deleting a native session. Keep the five-Ctrl-C hard escape responsive
  through stalled terminal output, including on a replacement attachment.
  Cancel unfinished file exchanges when their terminal disconnects and preserve
  queued downloads for a freshly verified workstation connection.

- Keep terminal transfers on the conversation screen and show a compact native
  upload/download progress line with byte counts and percentage.

- Keep native subscription voice playback flowing across barge-in and delayed
  caption events, with a stable identity for its continuous audio stream.

- Enable device audio and native realtime voice in Linux production builds,
  using the ALSA and PulseAudio backends.

- Use the configured provider URL's HTTP/HTTPS scheme for realtime voice,
  including hostname-based subscription gateways. HTTPS retains certificate
  verification; plain HTTP requires a trusted network or secure tunnel.

- Bind IRC admissions to the committed event sequence when a checkpoint is
  inserted before receipt. Recover older shifted references only when the
  adjacent saved IRC event exactly matches the admission's recorded identity.

- Document empty-Tab cycling through rollout and every connected room. Extend
  terminal regression coverage to verify room routing after cycling and reconnect.
  Introduce autonomous work and distributed teams in the README and homepage.

- Transfer dropped workstation files through the native remote wrapper. A drop
  preserves the receiver's draft and active work; ordinary child programs keep
  their original input. Both endpoints must support native drops.

- Keep the resolved credential through native voice setup and attachment,
  fixing false login requests when starting voice with a configured gateway key.

- Enable microphone, playback and realtime voice in macOS production builds.
  Apple Silicon builds use the native arm64 target; device behavior still needs
  runtime testing on macOS.

- Add a feature matrix below the website's platform downloads, distinguishing
  compiled-in media, provider audio routes, device audio and Office dependencies
  in the published binaries.

- Group interactive help by topic and show it through the configured pager.
  Direct output uses ordinary text with bold headings. Add `/s` and session
  `list|l` shortcuts.

- Keep context meters and requests on the session's in-memory model catalog.
  Load it on every startup, including resume without a model override. Keep
  recovery commands available when a saved context selection lacks catalog facts.
  Model listings load changed cache files; ordinary accounting updates only its
  own observations, preserving model selections across another session's refresh.

- Resume checkpoints written before the download outbox was introduced, and
  keep replayed outbox changes separate from the saved checkpoint state.

- Keep long sessions writable beyond 2 GiB and one million events. Remove the
  journal lifetime quota and closure reserve while retaining record bounds,
  checked offsets and atomic append recovery.

- Gate the model's `select_model` tool behind `[agent] allow_model_change`,
  defaulting to `false`. Operator `/model` and CLI `-m` remain available.

- Add `/session` for the current ID and running sessions, and `/session list`
  for all saved sessions. Listing from a running owner preserves its writer lock.

- Keep completed output visible when Ctrl-L redraws the composer; avoid the
  whole-screen erase that some terminals copy into scrollback.

- Restore IRC reply requirements within their original input/turn lifetime,
  keeping earlier turns and cancelled pending inputs out of unrelated work.

- Preserve unconsumed messages and notices from plain IRC servers across
  session resume, including servers without catch-up stream IDs. Recorded
  admission consumes each saved input once.

- Preserve cached command output and its handle when a replacement page cannot
  be read. Report corrupt or incomplete retained output as a read failure, and
  honor cancellation on cached reads. Uncollected output uses the live process's
  verified journal cursor rather than replaying its earlier history.

- Do not treat a conservative media upper bound as proof of token overflow.
  Image-bearing requests with substantial measured headroom no longer compact
  solely because their text-byte upper bound exceeds the token window. Preserve
  successful summaries across this case; exact counts, provider rejections and
  image/body byte limits retain their existing guards.

- Name terminal commands from the running agent: `/receive` accepts workstation
  files as unsent attachments; `/send PATH` sends an agent file to the workstation.
  The former command names are removed.
- Keep native upload DATA blocks within the existing 1 KiB screen-safe input
  burst, including upstream GNU screen boundaries hidden behind a relay.

- Add client-only `snajpagent remote COMMAND…` with a literal-argv PTY, native
  upload/download endpoints, configurable workstation destination defaulting to
  `~/Downloads`, actual-path receipts and upstream native-wrapper relay.
- Journal model-requested workstation exports in the existing remote session;
  detached sends queue without transfer frames, wrapped reattachment delivers
  at idle boundaries, and uncertain or changed-source exports remain pending.
  Add stable-ID `download_queue` list/remove/clear with read-only inspection.
- Cover native startup isolation, GNU screen detach/reattach and local/nested
  wrapper ownership; retain trzsz-go interoperability for explicit transfers.

- Reserve the platform-flag suffix in POSIX transfer IDs, preventing the client
  from intermittently mistaking uploads or downloads for a Windows server.

- Send a regular file or accepted retained asset to the workstation through the
  trzsz wrapper with `/send PATH` or the model's `send_file` tool. Stream
  bounded blocks, verify client digest/EXIT acknowledgements, restore terminal
  ownership and preserve post-transfer keyboard input.
- Keep terminal-transfer wire output out of GNU screen's saved display on
  completion and cancellation, including its default disabled alternate screen.
- Give terminal transfers and the complete model tool catalog dedicated manual
  sections; clarify macOS Go-wrapper setup and upload/download destinations.
- Reconstruct a failed source cache from the journal's validated checkpoint and
  recent suffix. Interrupted restore preserves its saved source for retry;
  damaged referenced checkpoints remain errors rather than triggering replay.

- Recover interrupted context-cache updates from retained source events. Retry
  and checkpoint/resume preserve each conversation item once; cancellation
  during replacement copying keeps the previous cache available.

- Accept sparse Responses stream indexes and reconcile terminal arrays by item
  identity. Preserve canonical tool order while rejecting index/ID collisions,
  missing or duplicate terminal items and changed recognized kinds. Failed
  snapshots retain consistent public text without admitting executable calls.

- Preserve buffered citation text across streaming deliveries in both terminal
  views. Presentation failures retain their own diagnostic instead of being
  reported as an oversized or invalid input draft.

- Preserve successful hard-budget summaries in the next request; select a
  summary-less recovery fallback only after the rebuilt request is still too
  large. Repeated compaction in a long active turn recognizes its covered
  boundary even after checkpoint trimming and resume.
- Keep active goals retrying actual compaction after repeated failures,
  including past the ordinary-turn eight-failure bound. Successful compaction
  clears the failure count for both pre-response and post-turn paths.

## 0.99.8b — September 27, 2026

- Keep checkpoint text encoding, upload transfer formatting, and upload digest
  failures buildable with the older BSD libc headers in the production matrix.

- Accept an operator-approved letter-suffixed stable version (0.99.8b) in
  release staging, channel descriptors and the updater. A stable 0.99.8
  installation can upgrade to 0.99.8b without joining the development channel;
  older numeric versions and development commit identities retain their order.

- Restrict the model's `select_model` choices to the current cached
  provider/model/effort entries. Selector `cache` refreshes and returns rows;
  a failed refresh preserves the previous cache and selection. Operator-typed
  `/model` still accepts uncached identifiers.

- Receive regular files over a wrapped terminal connection with stock `trz`
  drag actions or `/upload`. Verify and privately retain a complete batch as
  unsent attachments; restore terminal input and preserve the pending draft on
  failure. `/attach` also accepts opaque files as retained references.
  Session resume and deletion safely clear abandoned upload staging after a crash.

- Refresh the measured context percentage during active work and at idle after
  input counts or completed responses. Keep an accepted active rollout steer
  visible while the engine is blocked, without echoing it again after admission.

- Allow another bounded hard-budget compaction after completed response/tool
  progress in a long turn, and clear stale usage after a recovery rebase.

- Explain how GNU Screen redraws after resize can appear as repeated lines in
  an outer terminal's saved scrollback without replaying snajpagent output.

- Describe blocked goals with an armed timer as scheduled rather than awaiting
  the operator. Mark timer-fired turns as timer-originated in the live transcript,
  history and provider context instead of presenting them as operator prompts.

- Batch plain SSE line spans and JSON string runs instead of performing a
  buffer-capacity check for every streamed byte. Keep the same wire limits,
  UTF-8 checks and escaped JSON output.

- Continue automatic compaction after a long active turn's recovery rebase
  even when its start has left the retained event overlap.
- Tell the model how to collect unsettled command handles after a rejected
  final answer while retaining the existing process-ownership safety guard.
- Preserve pending IRC source events across context compaction and recovery;
  older checkpoints can resolve a later admission from the verified journal.
- Restore explicit whole-word hard wrapping and two-space prose continuation on
  cursor-capable terminals as well as the existing dumb-terminal path; stored
  model text remains byte-exact. Keep the active composer visible from turn
  start, including before provider acceptance and across response handoffs;
  only a foreground slash command temporarily hides it. Clarify that active
  goals have no default per-goal-turn working or step budget.

- Keep an admitted IRC steer out of the active-turn compaction source while
  retaining its room event. A long-running turn can now compact again without
  rejecting the missing steering snapshot and exhausting its retry bound.

- Keep IRC reconnect history available when a context rebase trims a room
  event just before its already-summarized admission. The retained admission
  no longer causes response context projection to fail.

- Embed versioned session checkpoints in `events.jsonl`, containing both
  recoverable session state and the materialized provider conversation. Indexed
  records let resume verify and apply a short suffix rather than reconstructing
  the whole journal; compaction reads the same uncovered context seam. Existing
  long format-2/3 journals migrate on first open without rewriting their history.

- Keep queued-turn text intact when opening `/q 1e`: pausing the queue replaces
  staged session storage, so the editor captures the draft before that commit.

- Keep /yield responsive when a tool takes the foreground during a prompt
  transition. The active composer remains available during provider-policy
  stops; Ctrl-C still interrupts retained work.

- Retry a transient HTTP 5xx `upstream_error` with `server_error` using the
  existing bounded transport backoff and unchanged request, including gateway
  access-verification 503s. An actual access denial or provider policy rejection
  still does not receive these retries or a misleading model clarification.

- Default the hard input budget to a provider's normal working window. An
  advertised larger maximum context is a selectable client ceiling, not a
  default; requests above the normal window can move to a higher provider price
  tier. An explicit model-limit context still selects another value, and a
  source that publishes only a maximum keeps using it.

- Add `/context default|max|N`: select the context window for the session (the
  provider's normal working window, its advertised maximum, or an explicit token
  count) while the output reservation, client percentage and auto-compaction
  budget stay derived from it. The selection is durable in the session log and
  is restored on resume.

- Start new sessions in the home directory and expose get_cwd and cd to models.
  Accept absolute and ./ paths in file, patch and command tools. Remove the
  workspace selector and workspace-filtered session operations.

- Keep workspace-era sessions loadable. A format-2 journal replays with its
  stored `workspace` mapped onto the session's working directory, and its older
  record shapes are translated where the recorded meaning is clear (per-turn
  execution defaults, instruction metadata, steering admission, pre-accounting
  response facts, IRC events, inline process results). A historical record whose
  shape is no longer reconstructible stays in the durable history but
  contributes no state, so an old session still resumes; new journals and live
  appends keep strict validation.

- Let models select the next response's model within an active turn; /model
  also interrupts an in-progress response and restarts on the chosen model
  with retained history, completed tool results and live process handles.

- Show the active prompt from the turn's durable start, without waiting for
  response.created. Keep it visible for the rest of that turn, including empty
  drafts and unready response boundaries; hide it only while a foreground
  slash command runs. Enter submits a steer durably at a safe boundary.

- Name recognized SSE event types when an incoming line exceeds the existing
  1 MiB safety bound, without logging provider content or guessing the type
  of earlier failures whose raw wire bytes were not retained.

- Add `/cat PATH` to view a local file in the configured pager without placing
  its contents in the conversation; accept cwd-relative, absolute and
  home-relative paths.

- Keep interactive input live after a transient empty read from an open raw
  terminal, including while output is backpressured. Actual hangup, canonical
  EOF and pipe EOF still end input.

## 0.99.8 — September 23, 2026

- Remove Linux PowerPC32 from the supported production matrix by operator
  decision. Keep its pinned build recipe available for opt-in experiments, but
  do not ship a PPC32 binary or update channel; 0.99.7 shipped none.

- Build the complete production matrix with host-load and available-memory
  bounded parallel target jobs. Limit new starts if load rises, retain each
  pinned Nix target's single-job build, and fall back to serial on hosts
  without resource readings.

- Honor explicit zero-yield requests after admitted tool calls start, without
  changing default-zero wait-through-completion behavior. Premature final
  replies cannot silently finish turns with running commands; cancellation and
  owner-lost recovery preserve truthful outcomes and captured output.

- Stop repeated provider context-limit failures in mega-turns by rebasing the
  active request onto current input and bounded history access, without
  re-executing completed calls or repeatedly compacting old checkpoints.
  The same recovery works after restart and without an active goal.

- Recover long open turns whose accumulated image inputs exceed the local
  12 MiB request bound instead of replaying the same deterministic failure.
  Retain completed results, omit already-presented historical pixels before
  compaction budget accounting, and keep durable session media intact.

- Let cursor-capable terminals own model-text soft wrapping, so narrowing the
  terminal reflows existing prose cleanly and clipboard text no longer contains
  renderer-inserted newlines or two-space continuation prefixes. Preserve real
  model newlines and keep bounded whole-word wrapping for dumb terminals.

- Show every nonblank interactive submission in scrollback immediately while
  keeping stdin live for type-ahead. Hold the ready composer until the engine
  acknowledges the submitted boundary, and keep whitespace-only Enter entirely
  in the presentation layer without creating a turn, command, queue item or
  provider request.

- Add `read_tool_output` for bounded paging over complete redacted stdout or
  stderr retained in the session journal. Results carry durable output
  references; a configurable bounded RAM cache accelerates reads, while cache
  misses reload the original bytes after resume or eviction without rerunning
  the command.

- Add `set_command_shell` for durable per-session selection of an executable
  command shell. Preserve exact command bytes and the selected symlink
  personality; existing workdir, environment, authorization and secret rules
  continue to apply.

- Advertise and enforce configured execution limits in every normal tool
  catalog, including while commands remain live. Add coherent per-model
  overrides for default yield, maximum wait, foreground timeout, parallel
  handles, result bytes and retained-output cache; allow configured wait limits
  through the full 32-bit millisecond range while keeping input and process
  service responsive.

- Keep input and all presentation writes on the UI owner in interactive and
  one-shot modes. Repaint view changes immediately, backfill missing durable
  records asynchronously without dropping the backlog, and maintain an ordered
  rollout/room-tab cycle with separate per-room positions as IRC membership
  changes.

- Preserve valid tool calls from an accepted provider response when steering
  arrives. Admit the response's valid call wave, hand running commands back
  alive immediately, and then deliver the steer; do not relabel unrelated calls
  `not_run/superseded_by_steering` merely to shorten the handoff.

- Use a source-bound advertised maximum context as the hard-capacity basis when
  the same model also publishes a smaller normal working window. Explicit
  model-limit context, input/output limits and learned lower ceilings still win.
  This prevents codex-lb's 272,000-token normal policy from forcing compaction at
  232,560 when it advertises an 872,000-token maximum and has accepted larger
  requests.

- Keep ordinary IRC traffic pending after Ctrl-C interrupts a turn and pauses
  its goal, including across exit and resume. A direct mention can still start
  urgent work, but background updates no longer create an immediate replacement
  turn or model-switch compaction behind the idle prompt.

- Keep slash-command IRC state synchronized with model-created connections, so
  `/disconnect` can remove one endpoint or every live client regardless of who
  connected it. Expose `irc_nick` to models alongside live state, send, topic,
  host, connect and disconnect; topic changes continue to follow the room's
  actual `+t` policy.

- Send the summary-condensing pass the same request shape as every other
  compaction. The reduce that follows a capacity rejection with nothing left to
  compact was posted as a plain request (no empty tools array, a tool_choice
  set), so providers that classify tool-less requests - and the compaction
  instruction itself - did not see it as a compaction request.

- Record a summary-condensing pass under its own reason. The reduce that follows
  a capacity rejection with nothing left to compact was committed with the
  caller's reason, so the store rejected its unchanged boundary and the turn
  retried the condense until it failed. It is now durable as `reduce`.

- Keep model-switch recovery on the selected binding. A same-window switch no
  longer compacts merely because the previous usage observation names another
  model. When the selected model needs a smaller context, every chunk and
  summary reduction runs through that target model while the covered boundary
  and retained summary carry forward. Model selection, failed and cancelled
  turns, and completed tool results remain durable across exit and resume.
  This removes the previous-binding detour that alternated continuation scopes
  and repeatedly re-summarized the same archive.

- Reduce a completed summary when a provider rejects a request for capacity and
  no uncovered events remain. The merged summary is condensed with the provider
  under the same binding and the turn is retried, instead of failing the turn
  with "context capacity rejection could not be reduced". The covered boundary
  and the predecessor chain are unchanged by that pass.

- Condense a merged compaction summary once it has grown past about a quarter of
  the window. Chunked compaction appends each chunk's summary to what came
  before, and the merged text is now folded together with the provider once it
  crosses that share of the limit ("merge these summaries of overlapping chunks,
  deduplicating anything that appears twice") under the same binding, before it
  is recorded. The covered boundary and the predecessor chain are unchanged by
  that pass, and a reduce that fails leaves the un-reduced merge in place.

- Keep the seam between compaction chunks without paying for it on a retry. A
  compaction source now re-reads the last few already-covered events on its
  first attempt, so a group split across the boundary (a call and its output)
  stays whole in the summary; an attempt that a provider rejection has forced
  smaller drops that re-read, which is exactly when the request has to shrink.

- Compact an over-window session before the request is built even when the
  budget is only known as a bound. Routes without a provider
  `auto_compact_input_tokens` figure, and sessions whose usage is already past
  the window when they start, now reach the proactive compaction path instead
  of discovering the overflow only after a rejected request.

- Size the compaction source from the provider's reported usage when it is
  available. The chunk budget prefers the reported input anchor over the local
  meter, so a session that reports a larger count than the metered estimate
  compacts against the number the provider will actually charge.

- Keep terminal input alive after an input-shaped public-output failure. The
  presenter closed its composer for any `read_input`/`apply_display` error,
  including the recoverable `EOVERFLOW`/`EILSEQ` conditions the engine reports
  once and then keeps running; the closed composer echoed nothing and consumed
  no keystroke, including Ctrl-C, while the engine kept polling, so the session
  could only be stopped by signal. Only a real terminal failure closes input
  now, and the engine and presenter share one predicate for the condition.

- Budget image input with one provider-generic resized-image figure instead of
  a per-model ceiling table restricted to direct OpenAI and ChatGPT-auth
  routes. The first-party client already budgets provider-resized images this
  way. Image requests on any provider, endpoint or model therefore get a local
  media bound without an `image_tokens` rule; exact counting and the
  provider's reported input count keep their existing precedence, and a
  configured `image_tokens` rule still supersedes the generic figure.

- Send `instructions` on native compaction requests for every provider. Codex
  style compact endpoints (such as codex-lb) require the field and reject a
  body without it as an invalid request; an API-key provider with
  `native_compaction = true` previously failed compaction instead of using its
  native endpoint. The instruction text stays empty because the compact
  projection carries no caller instruction.

- Remove the provider/tool wait notices entirely ("waiting for provider
  response (model ...)", "tool ... running (wait cap ...)") at every verbosity,
  including networked terminal modes. Runtime facts and tool rows already carry
  what is running.

- Accept Responses streams whose items and deltas omit `output_index` or
  `content_index` (llama.cpp). The client resolves the index from the item id
  it already knows and keeps validating an explicit index, instead of rejecting
  the stream as `invalid output_index`.

- New `[provider NAME] leading_instructions` capability for endpoints whose chat
  templates only accept instruction roles at the start (llama.cpp): the trailing
  host continuation moves into the labelled user transport slot. The default
  developer-level boundary for OpenAI-family providers is unchanged.

- Bound consecutive failed compactions at eight. A provider that keeps aborting
  the summary request used to hold the session: every turn retry re-ran the
  same compaction (one report recorded 13 attempts over 1.5 hours). After eight
  consecutive failures the attempt stops and reports once; a completed
  compaction, fresh operator input or a manual `/compact` clears the count.

- Treat a gateway-unavailable native compaction endpoint (HTTP 502/503) like an
  absent one, so the one-shot Responses summary fallback runs instead of
  failing and retrying the same broken route; the last response status survives
  retry attempts for that decision. A local media upper bound now also counts
  as a known figure for the pre-response hard-budget guard, so an image request
  over the model window compacts before it is sent instead of failing at the
  provider.

- Keep a blank row between terminal wait/warning notices and following model
  output, including literal rendering with Markdown disabled.

- Keep prompt-cache policy stable through steering, recovery, interruption,
  display and goal state changes, IRC connection/nick changes, and work-note
  updates. Each sent host-state snapshot is retained before its response, so a
  later request appends to the exact preceding prefix; unchanged snapshots are
  not duplicated. Runtime facts remain labelled conversation data and the
  latest snapshot supersedes older facts. Completed assistant text, encrypted
  reasoning and tool results retain their projected bytes until compaction.

- Accept `media_upper_bound` as a valid count method in the pre-response and
  post-turn compaction guards. A request that includes an image on a route
  without exact counting reports the conservative media bound; the stale guard
  list rejected that legitimate state and failed the turn with `invalid
  pre-response compaction state`. Image input on `deepseek-flash` (with a
  configured `image_tokens` ceiling) now reaches the provider.

- Remove the eight-image request cap. Prepared image data remains bounded by the
  12 MiB request budget, so a session that accumulated more than eight images
  (for example several rendered document pages) is no longer rejected before
  the provider sees it.

- Add `image_tokens` to `[model-limit]` rules: a provider-documented per-image
  token ceiling that local media bounding uses on any provider route when exact
  counting is unavailable, in place of the generic resized-image budget.
  Image input on routes such as `deepseek-flash` (1,024 tokens per image per
  DeepSeek's documentation) now gets a conservative bound instead of failing
  with no qualified image token bound.

- Remove the 32-call per-response ceiling. A response may carry any number of
  tool calls within the existing response-shape bounds; each result's
  context-safety share is divided by the response's actual call count.

- Remove the per-response item and content-part ceilings. The response decoder
  grows its item storage on demand and allocates content parts individually;
  the response-graph and wire byte limits still bound every response.

- Remove the fixed pending-steering (32) and queued-turn (128) count ceilings.
  Both lists grow on demand; per-item text and total byte bounds still apply.

- Remove the compact-output item, hosted-source, and media part/image count
  ceilings. Compact output stays bounded by its 12 MiB document limit, hosted
  source lists and rows size themselves from their entries, and media content
  stays bounded by its byte budgets.

- Remove the sixteen-source instruction discovery ceiling. Any number of
  canonical instruction files is retained; each path keeps its existing
  bound and the projected entry-point list sizes itself from the set.

- Remove the sixty-four secret-source and one-hundred-twenty-eight
  secret-value ceilings. Additional protected values are retained on demand;
  source syntax, length, and resolution rules are unchanged.

- Remove the model-alias (128), reasoning-effort (32), and spinner-frame (16)
  ceilings. Configuration parsing and prompt rendering accept any count
  bounded by the existing file, text, and per-entry limits.

- Remove the provider-section (16) and model-limit rule (128) collection
  ceilings. Both lists grow on demand; the configuration file bound and the
  per-entry field limits still apply.

- Remove the 32-slot managed-command ceiling. The process table grows on
  demand, so `[tool] max_parallel_commands` is the only concurrency bound
  (default 4); its configuration range is now 1 through 4294967295.

- Show provider-hosted web searches as private rollout tool rows. A `web_search`
  item records a start row carrying the search action and query, then a finish
  row carrying the provider's terminal status and retained source URLs, at the
  existing tool-row detail levels, live and on resume. Hosted search remains
  provider-executed: it is never a local call, cannot be vetoed, and the rows
  never enter the local dispatch graph or the model's context.

- `/model cache` refreshes the catalogue and reports the new timestamp without
  printing the listing; `/model` and `/model list` display the catalogue.

- Add a `[ui] pager` option for the model catalogue. The default `on` pages the
  listing through `$PAGER` in an interactive terminal; `off` prints it directly,
  and any other value is a command template where `%s` receives a private
  temporary file with the listing (for example `less -R %s`). The pager is never
  used when the catalogue output is not a terminal.

- Accept quoted components in model selectors. A component wrapped in matching
  single or double quotes keeps embedded slashes, so OpenRouter-style
  vendor/model IDs work typed directly (`-m 'openrouter/"openai/gpt-4.1-mini"'`,
  `/model "openrouter/openai/gpt-4.1-mini"`). A quoted vendor/model designator
  still honours a configured provider prefix, and mismatched quotes are
  rejected with a dedicated error.
- Keep `irc_send` destination numbers working across reconnects: a send with a
  stale revision follows the number to the endpoint's current revision, while a
  claimed future revision still fails. Terminal chat input already followed the
  number; frozen model requests now do the same.
- Tolerate Responses stream records whose JSON omits `type` when the SSE event
  name is a bare token: the event name stands in for the missing type. Records
  with no event name, non-token names, or non-object payloads still fail with
  the recorded diagnostic.

- Lead/IRC session set: `/nick` renames the agent nick over regular IRC,
  `/steering` admits mentions or every message per session, `/banner` keeps a
  short work cursor restated in later requests across compaction.


- Add `/state`: session state including the goal and its actions. `/goal` is
  an alias for `/state goal`; all previous `/goal` forms work unchanged
  through the alias.


- Stop turn recovery after a repeated identical definitive provider rejection
  instead of replaying it through the whole retry budget (e.g. five identical
  HTTP 400s). Single failures, transient errors, policy/capacity paths, goals
  and output corrections keep existing retry behavior.


- Add a `defer_steering` model tool: the model switches steering off for the
  remainder of the turn; steering messages queue and run after the turn ends.
  New turns start with steers on.
- Build the PDF modality against system Poppler 26: `HAVE_POPPLER_NEW_API=1`
  selects the reshaped stream/renderer C++ APIs, default 0 keeps the Poppler
  to 25.x shape. Verified by a Poppler 26 host link plus a syntax check of the
  default branch against Poppler 25.10 headers.
- Simplify model tool-call rules to first-match-wins allow/deny. Each
  `[rule NAME]` section now takes only `match` (JSON-pointer regex pairs),
  `action` (`allow` or `deny`) and `message` (deny text); the first matching
  rule decides and every match is journaled as a fixed `rule=<name>
  decision=<allow|deny> tool=<tool>` audit line. Chains, jumps, thresholds,
  log templates and the insert/command/confirm/value verbs are refused at
  load: 0.99.7 rule files need renames (`reject`→`deny`, `accept`→`allow`,
  `text`→`message`, delete `chain` lines, paste jump targets inline).
  Ready-made policies live in `examples/io-rules/`; `design/io-rules.md`
  carries the migration table. Verified by the rewritten `tests/test_rules.c`
  and `tests/rules_e2e.py` (`make rulescheck`).
- Omit `tool_choice` from the compaction summary request. The request declares no
  tools, so the choice was inert, but a provider that accepts only `"auto"` (Meta
  Model API) rejected `"none"` with HTTP 400 and failed the whole turn, including
  its derived input-token count request. Tool-less requests never send a tool
  choice now, and the terminal suite fails if one does.
- Ship experimental `windows-x86_64` builds: the Windows legacy path (0x0502)
  gains a `select()`-based `poll()` shim, an `AI_NUMERICSERV` fallback,
  `SystemFunction036` randomness and pty/libc++ header alignment
  (build-validated; Windows execution is unqualified and the runtime
  behavior is not yet exercised).

- Announce an accepted empty-draft chat/rollout switch (`/chat`, `/rollout` or
  Tab) with a durable `switching to chat`/`switching to rollout` line before the
  repaint, so the keystroke is visibly accepted; a repeat switch is ignored while
  one is in flight (until the target view becomes current, or the 500 ms bound
  expires), and switching to the view already shown stays silent.
- Add Codex subscription and codex-lb voice support. Dictation and voice use the
  selected provider's credentials and defaults; `[audio]` supplies optional overrides.

- Finish all requests and reap the local server in the session-header transport
  test, allowing test runners to close their output pipes after completion.

- Complete context recovery across fresh chat, queued input and session resume,
  including repeated reductions of a large retained history. Avoid quadratic
  compact-prefix encoding, make preparation cancellable and show pending Ctrl-C
  feedback. Announce automatic compaction and accept completed message
  announcements with harmless empty placeholders while preserving real errors.

- Preserve prompt-cache prefixes through command yields, result collection and
  new input. Keep changing process snapshots, input timing and tool-limit
  feedback in labelled conversation data, with command-settlement rules in
  fixed policy, so instruction-hoisting gateways do not move those facts ahead
  of the retained conversation.

- Recover oversized context after changing provider/model/account binding by
  compacting a smaller complete history prefix. Keep later history and the
  previous compact output until recovery succeeds, and validate the binding
  throughout compaction instead of rejecting the smaller prefix as an invalid
  journal transition.

- Advertise the complete native tool catalog in every provider request. Runtime
  policy and availability return factual tool results for read-only calls,
  unavailable routes and other current constraints.
- Add durable one-shot timer calls with replacement and cancellation, and admit a
  fresh ordinary turn when a timer is due without resuming a blocked or paused
  goal. Add model-controlled IRC endpoint connect, host and disconnect calls;
  the runtime retains ownership of connection, room and reconnect activity.
- Record a content-free shape diagnostic for malformed Responses SSE records:
  event name, byte count, hash prefix, JSON class and capped top-level keys,
  while retaining strict parser rejection and never storing payload values.

- Keep automatic goal requests in the provider conversation when gateways lift
  instruction messages into policy, preventing metadata acknowledgments from
  replacing the current task. Preserve goal history, explicit pauses, pending
  tool results and the existing reasoning continuation boundary.

- Configure model-picker effort choices with `reasoning_efforts` in existing
  model-limit rules. Ordered provider-neutral lists override discovery metadata,
  survive cache refresh, and leave explicit effort selection available.

- Hold the composer after a submission until the submitted turn reports processing, so a
  ready-looking prompt no longer appears under the line just sent before anything could act on
  it; keys typed in that window are buffered and appear with the composer. An empty or
  slash-command or display-only submission, and a turn that never reports activity (after a bounded delay),
  still restore it immediately.
- Send the session identity to the provider in the header the proxy keys prompt-cache affinity on,
  so consecutive requests of one session can reuse the provider's cached prefix instead of being
  pinned per request; the identity is derived from the session and covers the compaction request too.

- Report the session and program usage counters in a compact form (`1.0k`, `807.4M`) and hold the
  throughput figure back until a turn has run for a second, so a long resumed session can no longer
  fill `/status` with nine-digit numbers that read as noise.

- Keep ordinary chat on its selected destination after a topology change: the
  terminal cached the destination's revision, so an endpoint that returned with
  a changed advertised room left every later typed message refused as
  "destination 1: not performed: unavailable or changed" and the prompt chip
  reading `[1 unavailable]` until the number was reselected. A number now names
  the endpoint, and the selection adopts the fresh target whenever the endpoint
  republishes its topology; frozen model requests still fail individually
  against their own revision.
- Add a Meta subscription provider next to the paid Meta API-key regime. `login --meta-device-auth`
  (mirrored by `--openai-device-auth` for the direct Codex provider) runs the native OAuth2 device
  flow against either Meta API base (`https://api.meta.ai`, with or without `/v1`) and stores
  endpoint-bound credentials with automatic refresh
  while the issuer honors it, and serves the Muse subscription over the same Responses path as
  an API key. Authentication error bodies with a machine-readable code are now parsed, so a
  device-grant denial or expiry surfaces instead of a bare HTTP status.
- Send a stable prompt cache key on every request, derived once from the session, provider, model
  and profile, so a provider can reuse a session's cached prefix; the compaction request, the
  largest request a session sends, carried no key at all before this.
- Record prompt-cache reuse: the live provider path reads
  `input_tokens_details.cached_tokens`, the durable form keeps it when the provider reports it,
  and each session totals cached and uncached input, output, reasoning and total where a
  completion is applied, so a resumed session derives them from its own journal; each program
  totals the completions this process saw, so the two differ after a resume.
- Report throughput in `/status`: tokens per second for the running turn and for the most recent
  response, with a rate fine enough that a slow stream does not read as zero.
- Guard the caching contract: a request-prefix test requires the previous request's conversation
  head to stay byte-identical, and the suite's tree check fails closed if any request path builds
  a provider envelope without the cache key.

- Name a provider-issued tool call by the provider's own call id on both sides
  of the   request. A call carried that id only when the section being built
  matched its   continuation scope, so a scope change between requests could
  send the call under one   id and its result under another, and the provider
  then rejected the next request with   HTTP 400 "No tool output found for tool
  call"; both sides now use the recorded   provider id whenever the item carries
  one.
- Make a refused store transition explain itself: the error now names the failing
  clause, the call it concerned and the result status, instead of only the event
  type and sequence, so a crash report is diagnostic without a debug build.
- Freeze a locked goal's objective against model changes: the model may no
  longer reword, block or cancel one, refused in the tool before dispatch and
  again in the store wherever the event names the model as actor, while
  finishing or resuming a locked goal stays allowed so it can still reach a
  successful end.
- Let `-m` take the catalogue index the numbered model listing prints (`-m 3` or
`-m '#3'`), not only a name, so a selector copied from the listing resolves to
  the entry it named; an out-of-range index now fails instead of being sent
  upstream as a
  literal model name.
- Ship the multimodal modalities the manual and website describe: linked image,
  document and video reading, audio transcription and dictation, and realtime
  voice. Office is linked from a separately installed runtime and is never
  bundled.
- Take the commanded Office state in every release artifact (`WITH_OFFICE=0`
  with `WITH_OFFICE_COMMANDS=1`) rather than the linked import, so no artifact
  bundles a runtime and the engine installed on the target is resolved when it
  runs; host builds keep the linked import by default and load a separately
  installed runtime via `OFFICE_ROOT`.
- Add the commanded Office engine (`WITH_OFFICE_COMMANDS=1`): it links no Office
  library, prepares a private profile, resolves an installed `soffice` at run
  time from PATH and the usual and versioned installation roots, exports
  page-range PDF, and refuses sheet-area selection and out-of-range pages with a
  clear message because the command line has no equivalent for them.
- Add a `./configure` entry point that probes the compiler and the four optional
  modalities, tunes the tracked `config.mk`, and prints what it enabled and what
  it disabled with the reason. A component that is not found disables its
  modality unless its `--require-*` option is given, and the `make WITH_*=0/1`
  flags remain explicit overrides.
- Keep a tool call that refuses its own arguments after dispatch. `edit_file`
  reports `not_run`/`invalid_arguments` once it reads the target and the old text
  does not occur exactly once, but the journal rejected that result for a call
  that had already recorded `tool_started`, so the run ended in an invalid
  `tool_finished` transition and a failed repair instead of reporting "nothing
  changed". A started call may now report a refusal when it owns no spawned
  process; process-owning calls keep the strict rule.
- Detect the installed LibreOffice runtime before loading it: verify the runtime
  root by component presence (the LibreOfficeKit library or the engine
  executable under a program directory, or a root naming that directory) and
  report a missing or incomplete installation with the root and the expected
  component instead of failing at load. No PATH search, and compatibility is
  never judged from the conversion command's exit status.
- Keep the minimal Linux PDF build free of unused gettext/Bash utility dependencies.
- Honor terminal exit before admitting queued voice or typed work. Pending
  inputs remain available on resume instead of keeping an exiting session busy.
- Add the FreeBSD 8.4 static PDF/font dependency chain and select its modern
  static C++ runtime at application link time. Build the C++ runtime against
  the 5.1 SDK as well. Legacy PDF dependencies use the SDK entropy API and
  native compiler math operations. The 5.1 AV/PDF/audio application cross-links
  with the SDK's exception and process-exit interfaces.
- Add OpenBSD 5.9/3.5 and NetBSD 2.0 static PDF/C++ application dependencies
  with native math operations and distinct
  portable C++ error conditions. Supply OpenBSD 3.5's missing OpenJPEG integer
  formats from the compiler's target ABI and use its native unsupported-operation
  error in Fontconfig's atomic-file fallback. Share the early-BSD Poppler math
  adaptations across the NetBSD 2.0 and OpenBSD 3.5 builds. Preserve OpenBSD 3.5
  signal linkage and PDF page-dimension validation with legacy math headers.
  Keep its C printf compatibility aliases out of C++ standard-library headers.

- Let the goal tool act on a paused or blocked goal, and add a `resume` action.
  `update_goal` refused every action unless the goal was active, so a blocked
  goal could not be reworded, completed, blocked again or resumed, and there was
  no model-driven resume at all even though `/goal resume` exists. Any
  unfinished goal is now manipulable; the wording lock, not the status, is what
  stops the objective from being rewritten by the model.
- Tolerate a repeated argument key in provider tool arguments. A provider that
  emitted the same field twice (for example two `stdin` members) made the call
  fail as "function arguments are not one strict object" and stalled the turn.
  Arguments now resolve a duplicate key last-wins, as the provider's own parser
  does; wire records, events and configuration still reject duplicates so the
  durable trail stays unambiguous.
- Keep admitted room events out of tool exchanges in model requests. A room
  event admitted while a call was outstanding was appended where the admission
  was recorded, so it landed between the call and its output and the provider
  read the call as unanswered (HTTP 400 "No tool output found"). Admitted
  payloads now wait for the same safe boundary as steering and snapshots.
- Stop echoing an IRC admission batch as operator input. Room traffic admitted
  as a turn prompt is runtime plumbing, so conversation level no longer prints
  the internal `[IRC update id=...]` marker with the prompt label; the chat view
  and the durable trail already report the admission.
- Name each IRC update in the turn prompt instead of referring to a room event
  the reader may not have, and resolve those references to the retained room
  event when replaying history. The prompt is the turn's user message, so the
  internal pointer text used to reach the operator verbatim during replay.
- Keep IRC topology updates after complete tool exchanges in model requests,
  replay and compaction. Existing affected sessions resume with their saved
  tool results, avoiding missing-tool-output HTTP 400 errors. Cover interactive
  resume with listener, client, nick and room startup overrides.
- Record current IRC state before interactive resumed work, including offline
  and client-only starts, so startup overrides replace stale hosted snapshots.
- Keep a session alive when another worker joins its IRC room. Background room
  traffic now waits for the active turn instead of admitting a second
  `input_received`, which the store rejects; the rejected transition previously
  ended the process, so parallel workers saw nobody join.
- Align every prose continuation line, including provider source line breaks,
  two spaces under the paragraph text instead of at column zero.
- Rules can replace a model tool call's payload: `pass` with a `value` rewrites
  the arguments (fields the replacement omits are removed) and records a
  `rule_transform` projection linking the original and effective action digests,
  so the original stays in the journal and replay reconstructs the same state.
- Rules can insert policy text: `action = insert` with `to = model` attaches the
  rendered text to that call's model-visible result as a labelled `[policy]`
  block, journaled with the outcome.
- Rules can run a trusted helper: `action = command` writes the canonical
  envelope to the helper's stdin and accepts either an empty successful stdout
  (pass) or one strict JSON effect (`pass` with optional `value`, `reject`, or
  `insert`). Invalid JSON, a nonzero exit, a signal, a timeout or more than
  64 KiB of output denies the pending call. A helper is trusted host-user code,
  not a sandbox.
- Rules can require fresh local consent: `action = confirm` shows the rendered
  reason with a generated challenge that must be typed back at the local
  terminal. A cancelled, mismatched or unanswerable confirmation (for example a
  one-shot run) denies the call; model, IRC and helper output can never answer
  it.
- Native exploration tools (list_files, read_file, grep) are declared and
  runnable in every turn, not only /ro; /ro remains inspection-only. Reading and
  searching no longer requires shelling out through exec_command.
- Add write_file (atomic whole-file create or replace) and edit_file (targeted
  exact replacement; an ambiguous or missing match changes nothing). Both are
  workspace-relative, reject symlink traversal and keep the previous file on
  failure; apply_patch remains for several files or hunks.
- The -C switch sets the workspace (default: the launch directory); every file
  tool is workspace-relative.
- Rule effects that are designed but not yet wired (payload transform via
  pass+value, insert, confirm, helper command) are refused at configuration
  load with a clear message instead of being accepted and ignored.
- Rules gain an `accept` action: it stops evaluation and allows the operation,
  so an allowlist can sit in front of a catch-all `reject`. `pass` only
  continues and never exempts a call from a later denial.
- A rule-rejected tool call now records the sanctioned `rule_rejected` not-run
  reason, so the turn continues and the model sees the rule's message instead of
  failing on an invalid completion event.
- Rule `text`/`log` values written as JSON strings render without their quoting,
  and `rule_log` events are accepted by session replay so a session that used a
  log rule resumes.
- Add `tests/rules_e2e.py` (run by `make rulescheck` and `make check`): real
  product binary against the fixture provider, covering deny, allow, argument
  matching, allowlist default-deny, jump chains, logging, thresholds, return,
  multi-call batches, resume durability and invalid-config startup refusals.
- Filter model tool calls with ordered `[rule NAME]` configuration chains.
  Rules match immutable envelope facts and tool arguments (JSON-pointer regex
  and integer thresholds) and pass, reject, jump to a reusable chain, or log a
  templated match. Rejected calls answer a factual not-run result instead of
  disappearing. The engine is stateless and bounded; configuration load rejects
  unknown keys, invalid regexes, duplicate names and unreachable jump targets.
  Filtering is not containment, and only the tool-call boundary is wired yet.
  See `design/io-rules.md` for syntax and examples.
- Supply NetBSD 10.1 static PDF/font dependencies with native C++ runtime and
  system font configuration; legacy PDF closure remains in progress.

- Add OpenBSD 7.9 static PDF/font dependencies with native SDK C++ linkage.
  Preserve private font-library dependencies; legacy PDF closure remains pending.

- Supply NetBSD static ZIP/XML Office package-reader dependencies; PDF runtime
  closure remains in progress; Office loads a LibreOffice runtime installed on
  the target.

- Keep NetBSD audio thread creation working when native priority scheduling is
  unavailable; preserve normal-priority fallback and error handling.

- Add NetBSD static media dependencies and native audio-loader linkage. Preserve
  nanosecond file snapshots and the existing legacy threading/TLS ABI.

- Preserve actual sndio capture frame counts and split-frame bytes. Report short
  blocking playback writes as failures instead of fabricated completion.

- Accept omitted media selectors with their documented defaults. Keep crop/sheet
  exclusivity, ranges and strict local argument validation through shared parsing.

- Document early OpenBSD media/audio and package-reader cross-link scope and
  normal-priority audio threads; target execution and PDF/Office remain pending.

- Keep early OpenBSD audio thread creation without unavailable scheduler ranges.

- Preserve immediate Office worker termination with legacy libc exit interfaces.

- Preserve nonfinite media-value rejection with early OpenBSD math headers.

- Preserve ZIP filename encoding detection on early OpenBSD without CODESET.

- Reuse native integer parsing and zero comparisons in old BSD media dependencies.

- Reconcile multimedia schemas and retained-input context with the common tool
  contract and system-role host instructions.

- Preserve native unsupported-operation errors in early OpenBSD archive code.

- Keep native math declarations visible in the early OpenBSD FFmpeg allocator.

- Preserve early OpenBSD archive timestamps without the unavailable lldiv ABI.

- Supply OpenBSD static Office package-reader dependencies. Share libarchive's
  old-system wide-string fallbacks and preserve native overflow errors.
- Make old FFmpeg integer formats available through its compatibility include
  path, and reuse the exported Gnulib error definitions on early OpenBSD.

- Reuse legacy FFmpeg min/max compatibility on early OpenBSD, preserving signed
  zero with available copysign and avoiding unavailable optimized math imports.

- Parse early OpenBSD HLS start offsets with native double-precision strtod.

- Supply missing early OpenBSD FFmpeg integer-format macros from the target ABI.

- Compile the OpenBSD 3.5 audio adapter without unavailable wide-file APIs and
  preserve empty pthread feature-macro support.

- Preserve nanosecond retained-file checks with early OpenBSD stat layouts.

- Support OpenBSD 5.9 direct audio block sizes and pause/start/stop controls.
  Preserve both audio backends; physical audio remains unqualified.

- Cover multimedia context projection with current operator-visibility hints.

- Add OpenBSD static media dependency wiring and native audio-loader linkage.
  Legacy audio API compatibility and PDF/Office dependencies remain unfinished.

- Supply FreeBSD static ZIP/XML Office package readers with SDK-native digest
  linkage. Office runs from a separately installed runtime, verified before
  loading.

- Add FreeBSD static media dependencies and OSS3 default-device compatibility.
  Preserve native threading, libc loader linkage, compile-time assertions and
  nanosecond retained-file checks; PDF/Office and audio qualification remain open.

- Supply macOS static ZIP/XML dependencies for Office package checks. Office runs
  from a separately installed runtime, verified before loading.

- Add macOS static PDF/font dependencies with SDK-targeted header generation
  and C++ linkage. Target rendering qualification for Office remains in
  progress.

- Give macOS FFmpeg archive members distinct source-derived names so dependency
  debug information remains attributable during dSYM generation.

- Paint provider citation blocks as one compact terminal reference: distinct
  turns ascending, consecutive turns coalesced into ranges, repeated turns once.
  Unknown, malformed, oversized and unterminated blocks pass through unchanged;
  redirected output, durable events and provider traffic keep exact bytes.
- Make verbosity rendering one consistent contract: a logical tool block or
  streamed-output burst parks and repaints the composer once instead of once per
  internal slice; start and outcome rows share the same short call reference in
  the same column, including ids longer than the stored id limit; and one dim
  `[…]` marker replaces the several long truncation/omission wordings while
  complete output stays in the durable journal.
- Fix thinking-mode HTTP 400 on resumed/non-thinking history by restoring an
  explicit host continuation boundary after fixed policy and current state.
  Preserve exact saved reasoning and use the same layout for every provider.
- Continue saved work with `-e --resume` and no new prompt; preserve nonempty
  piped input, completed results, original commands with unknown outcomes,
  queued work, read-only mode and explicit stops. Cover real process/provider
  interruption and no-result recovery without injecting a new user prompt.

- Add the macOS static FFmpeg file-codec dependency profile and audio-device
  headers. Preserve intermediate assembly relocations through linking; PDF/Office
  and target-runtime qualification remain in progress.

- Wrap long Markdown table cells within aligned columns instead of immediately
  switching to vertical rows. Preserve styles and record boundaries, and retain
  the left border on every continuation line in the narrow fallback.

- Inform the model of current local verbosity, view and effective tool visibility
  on each request. Guide useful progress when traces are hidden and reduce
  duplicate narration when details are visible, without changing task authority.

- Describe every multimedia tool parameter, including nested crop/sheet fields,
  index origins, interval defaults and configured audio behavior in model context.

- Describe every native tool parameter and project actual command settings into
  model context. Explain argument corrections, handoff deadlines and patch syntax.
- Report missing/extra fields, types, ranges and cross-field errors; disclose
  requested/applied output ceilings and host wait limits. Keep latest-batch host
  feedback visible independently of command-output budgets, including on resume.
- Add Windows static Office ZIP/XML dependencies. Preserve legacy threading and
  fail-closed XML hash seeding without newer Windows initialization/RNG imports;
  LibreOffice itself is never bundled and is loaded from a separately installed
  runtime.

- Retain accepted attachments with pending direct input through preparation
  failure and resume; preserve durable queue state for voice handoffs and local
  blank-Enter behavior alongside interactive attachment submission.
- Continue local multimodal portability: link Windows media/PDF dependencies,
  correct static dependency metadata, adapt legacy file metadata reads, and
  avoid newer CRT locale imports in PDF parsing/formatting. Portable Office
  packaging and target-runtime qualification remain unfinished.

- Accept assistant phases finalized at message completion, including DeepSeek
  Flash's pre-tool commentary. Preserve completed phases through tool follow-ups
  and resume, reconcile final text once and reject conflicting completed phases.
- Document Flash's explicit context-limit setup when the direct provider catalog
  supplies only IDs, and clarify that model-cache refresh visits every provider.

- Drive provider activity from actual response/count/compaction/model-list
  operations. Parked policy-stopped turns keep saved work and empty-draft
  Ctrl-C cancellation without displaying a busy provider.
- Allow the five scope-preserving cyber-policy clarification attempts after
  unexecuted local function proposals. Discard failed-response calls; retain
  prior completed effects, public text and explicit refusal/hosted-tool stops.
  Record the output-item type when stream activity prevents clarification.

- Show only the latest stable downloads per architecture/ABI, with older
  releases on GitHub. Clarify kernel baselines and required OS/library ABIs;
  collapse checksums and remove historical tables, tiers and repeated setup.

- Share one provider-independent native tool and trusted-instruction contract:
  optional controls, command-only execution, handle-only polling and system-role
  fixed policy with distinct host continuation. Preserve user/tool provenance and original journal arguments.
- Accept the explicit command/wait legacy spellings and advertise byte-based
  output limits; reject ambiguous double spellings and invalid supplied values.
- Show rejected/unexecuted attempts at verbosity 1 in live and history rollout,
  with compact status reasons and higher-detail arguments/output kept private.

- Detect the native compaction endpoint at login: a probe request records
  `native_compaction = true/false` into the provider's configuration, so a
  route that never serves `/v1/responses/compact` (a local gateway answering
  502, for example) is not attempted on every compaction afterwards.

- Shrink a compaction source whose measured bound exceeds the model's hard
  input even when the bound is not exact. A media upper bound now takes the
  same reduce-first path as an exact count; previously the client sent the
  request as built, so a large media-bearing session sent an 11M-token
  compaction request to a 258k-token route, timed out, and re-compacted on
  every resume and first message.

- Bound compaction requests (native and the Responses summary fallback) by the
  provider request timeout instead of the idle timeout: a summary may stay
  silent for minutes while the provider ingests a large source, and aborting
  at the idle bound made every attempt fail and re-run.

- Size the first compaction source against the model's own hard input window,
  using this session's observed bytes-per-input-token ratio, instead of the
  protocol maximum. A large media-bearing session (16.3 MB projected against a
  258k-token model) sent a 3.1 MB compaction request that the provider stalled
  on and never rejected; the bound follows the window (about 670 KB there) and
  the shrink loop still halves it after a rejection. No usable observation
  keeps the protocol maximum.

- Report an IRC outage once instead of once per retry. A server that stays down
  emitted a disconnected event on every reconnect attempt, filling the model
  context and stdout with repeats; the link now reports one disconnect when it
  goes down and one connect when it comes back, and the model context sees the
  same single pair.

- Floor the compaction source budget and send a fitting repeated request. The
  shrink loop halved the budget below any group's size (244 bytes on the
  782e7a68 resume) and, once floored, rebuilt the same request and refused to
  send a source that had finally become sendable; the budget now floors at
  64 KiB and a repeated request is only irreducible while it still exceeds the
  budget.

- Shrink and retry a failed compaction attempt inside its bounded loop. A
  gateway that drops a large compact body ("Failure when receiving data from
  the peer") aborted the attempt and the turn cycled; the attempt now halves
  the source and retries (floor 64 KiB, eight iterations) with a progress
  notice, instead of failing the turn.

- Fire the pre-response compaction guard from the session's measured input as
  well as a counted bound, so a window that shrank under the session (model or
  provider switch) or a route without exact counting still compacts in stages
  instead of sending an input the session already measured as over the window
  (the resume failure handed 8.3 MB to a 258k-token model).

- Also gate the media exception on that first-attempt flag. A media-bearing
  session (the IRC host) allowed an oversized first group on every retry, so the
  halved budget rebuilt the identical request and the loop still reported
  "irreducible complete history group exceeds provider context" after the
  attempt fix; the group is now cut and marked instead.

- Apply the oversized-first exception to the first compaction attempt only.
  After a rejection shrank the budget the builder must cut the oversized group
  (marking the omission) instead of rebuilding the identical request, which the
  shrink loop reported as "irreducible complete history group exceeds provider
  context" and retried four times on a resumed session.

- Truncate an oversized compaction source as a last resort instead of failing
  the turn. A single complete history group (one huge tool output, or media)
  can exceed the model window on its own, and the shrink walker cannot split a
  group, so compaction reported "irreducible complete history group exceeds
  provider context" and the turn failed every time. The source now keeps the
  items that fit the model window, marks the omitted count in-band, and leaves
  the live history untouched.

- Keep the legacy i686 static OpenSSL allocator check active through its
  large-allocation OOM path on uClibc, including the normal and custom
  allocator cases.

- Build Coreutils on legacy i686 uClibc when its defined-zero `ut_host`
  capability disables pinky's optional host column.

## 0.99.5 — September 10, 2026

- Traverse prompt history locally first, then globally, using bounded-memory
  disk-backed navigation and Ctrl-R. Keep submissions private to the running
  process until exit, then append only new entries under the global writer lock.
  Repeated resume/exit does not republish saved entries; global and local archives
  are not pruned or copied wholesale, and long searches remain cancellable.

- Preserve provider reasoning continuation in the private session journal and
  replay it in order with matching tool calls/results, including after resume.
  Bind replay to provider, endpoint, model and credential identity; retain
  plaintext and opaque encrypted state without displaying or executing it.
  Compaction includes compatible reasoning before replacing the selected history.

- Accept DeepSeek thinking streams whose reasoning items emit content-part
  events. Keep these parts out of public output while retaining reasoning
  continuity, message identity, tool-call, index, size and terminal validation.

- Complete first-run manual and README instructions for Linux, macOS, Windows,
  FreeBSD, OpenBSD and NetBSD: verification, installation paths, native shells,
  provider setup, ABI selection and troubleshooting. Correct legacy NetBSD
  checksum guidance and link each download family to its manual instructions.

- Keep model/provider/effort selections from the next full turn onward until
  changed, across later turns and resume. Remove one-turn CLI override state;
  `/model` and `-m` share durable session preferences, while `save` writes config.
  Preserve startup cache refresh before selection without painting an unopened prompt.

- Clear stale goal indicators on interruption: settle goal pause before the idle
  prompt and refresh committed goal state before notices redraw it. Keep blank
  Enter local after Ctrl-C and preserve explicit goal resume and draft cancellation.

- Make `/help` a consistent concise syntax reference for every command, including
  goal verbs, queue actions, model selectors, aliases and defaults. Share goal
  usage with `/goal help`, separate syntax from descriptions, and wrap fitting
  words without disturbing the live composer or model output.

- Make empty and whitespace-only Enter shell-like in idle and active rollout and
  chat: retain the prompt line and open a fresh prompt locally. Remove automatic
  `Continue.` requests; preserve model work, chat, goals, queues and history.

- Wrap startup, resume, history and installed-update banners at word boundaries
  on narrow terminals, preserving counts, paths, notices and the live draft.
  Redirected banner output retains its original bytes.

- Reconcile the manual, tutorials, design and status documentation with current
  command admission, recovery, history, queued dispatch and tool byte limits.
  Require complete affected documentation in every feature or behavior change;
  distinguish the current-source manual from immutable release downloads.

- Show total session turns and completed turns before history replay, retaining
  the shown/completed/total footer for every replay, including empty history.

- Admit commands throughout active work, provider waits, queue editing and delete
  confirmation. Drain nested controls at safe boundaries and during parked
  recovery; preserve queued text captured before a turn starts. Keep cache
  discovery interruptible and preserve deferred control intent across resume.

- Preserve submitted slash-command prompt lines above output in both views, at
  idle and during active work. Render queued prompts as ordinary submissions
  at dispatch, with fresh timestamps and effective model settings, retaining
  live drafts and original input provenance.

- Run manual compaction independently of previous turn cancellation. Show its
  progress and outcome, queue idle input, and keep the session open after
  provider errors. Preserve deferred requests until a safe context boundary
  and across session resume.

## 0.99.4 — September 9, 2026

- Make `/goal clear` cancel the current goal and stop automatic continuation,
  retaining its durable history. Accept whitespace around goal controls,
  including pause and resume, while preserving explicit/quoted wording.
- Preserve active-turn controls and admitted input across interruption and
  session resume. Provider-policy clarification retains running commands.

- Remove all source/test line-count limits and per-file review thresholds.
  `make sizecheck` remains an informational report without budget warnings
  or line-count failures.

## 0.99.3 — 2026-09-08

- Publish the sixteen-target matrix, adding OpenBSD 7.9, 5.9 and 3.5 and
  NetBSD 10.1 and 5.2.3; extend the legacy FreeBSD build to 5.1.
- Derive normal builds and release staging from the approved Git tag, retaining
  manual overrides for custom builds.
- Consolidate terminal, process, provider and turn ownership paths and cover
  old-BSD filesystem, threading and terminal edge cases.
- Add experimental NetBSD 5.2.3 and 10.1 amd64 source-build targets with static
  application libraries and native filesystem, process and terminal support.
  The 10.1 target uses PIE and full RELRO with its separate native pthread ABI.

## 0.99.2 — 2026-09-08

- Official standalone binaries install matching updates in the background and
  keep the current process running. One local banner links to the release log.
  Stable builds default on; debug development builds use a separate channel
  and default off. Ordinary source builds remain updater-free.
- Hide plain-text fence labels and keep indentation and pipe-prefixed content
  literal inside code blocks, including bytewise streamed output.
- Add the Linux i686 legacy and FreeBSD amd64/legacy binary variants.

- Accept completed tool arguments after an empty streaming placeholder, including
  snapshot-only responses from Codex Spark. Conflicting arguments still fail
  before tool execution.

## 0.99.1 — 2026-09-07

- First full binary release: Linux x86-64, AArch64 and i686; experimental macOS
  Intel, Apple Silicon and universal; experimental Windows x64 and ARM64.
  Publish matching symbols, checksums, manual and source/license companions.
- Replace the queued-input acknowledgement with `queued (/next or /q c) ›`.
- Use measured request input for the context meter, with 0% for a fresh session
  and ?% for unavailable measurements. Keep fresh sessions in memory until their
  first prompt or goal, and preserve validated shell aliases such as BusyBox.
- Navigate wrapped drafts with Up/Down; use Ctrl-P/Ctrl-N for direct history.
  Improve paragraph/prompt spacing and briefly retain the tool activity marker.
- Rewrite introductory copy around actual workflows, and make the complete
  single-source manual navigable with semantic HTML and a grouped outline.

### Earlier changes since 0.98 (including the 0.99.0 source tag)

- Share the default prompt's activity/goal indicators and timestamp across chat
  and rollout, putting the busy indicator before the goal flag in both views.
  Move rollout context usage after the model, expose plain context/queue numbers,
  and let templates own `%`, queue parentheses and optional `{queued:TEXT}` badges.
- Negotiate incremental IRC catch-up with durable stream/event IDs and client
  cursors. Reconnect admits only missing events; interrupted delivery is recovered
  from the session, retention gaps are explicit, and current room state refreshes
  without reinserting old conversation into model context.
- Use blue agent/cyan operator chat nicks and extend magenta mention headers
  through the `›`/notice separator, preserving uncolored message bodies.
- Derive build versions from the latest reachable Git tag instead of META's
  fixed VERSION, retaining revision/dirty suffixes between tagged releases.

- Limit mention highlighting to the timestamp, sender nick and header separator.
  Leave message bodies, Markdown and wrapped continuations unchanged. Match the
  local operator's or model's accepted room nickname, excluding the sender's own
  nick with IRC case folding; honor disabled colors.

- Preserve active goals across orderly process exit, including Ctrl-D/EOF
  and shutdown signals. Closing the process no longer saves
  an unintended paused goal before the printed resume command is used.

- Preserve the session's saved goal state on resume instead of forcing an
  active goal to pause. Continue active goals with existing queue priority;
  leave inactive goals unchanged. Replace per-message chat history labels
  with one mode-style history-replayed banner per completed replay.

- Restore saved goal visibility on session resume: show its wording and state
  automatically, and retain paused/blocked goal context in ordinary model
  requests after replay and compaction without restarting automatic work.

- Add `/retry` to continue a failed turn from retained context and tool results,
  preserving read-only mode and supporting resumed sessions. Turn failures hint
  the command.

- Publish hosted IRC wire traffic and local events from the same fields.
  JOIN precedes operator promotion everywhere; automatic MODE events name the
  server actor and target consistently, so lifecycle colors match clients.

- Share Bash-like completion for slash commands, numeric IRC destinations and
  nicknames: expand common prefixes, list ambiguous choices on double Tab, and
  add a separating space for unique matches. Preserve the draft/cursor, room
  membership scope, and input responsiveness while output is stalled.

- Use the same cyan agent and magenta operator chat colors on servers and
  clients. Remove presentation-only local-agent tracking and nickname updates;
  preserve runtime identity, routing and private rollout boundaries.

- Retry transient structured provider failures and safely truncated streams in
  the existing bounded request loop. Access/quota failures, unknown codes,
  partial output and tool activity are not replayed. A pre-output cyber-policy
  rejection gets up to three explicit, scope-preserving clarification chances
  instead of blind retries. New chat, steering and queued input veto further
  retries; rollout shows concise progress at every verbosity. Incomplete SSE
  cannot report success.

- Remove the unused environment-only credential reader and room-name getter;
  credential boundary tests now exercise the production secret-source resolver.

- Share bounded path joining and patch-result construction without merging
  operation-specific filesystem checks. Consolidate resize/suspend tests onto
  the existing PTY runner; replace stale implementation-status history and
  percentage checking with a short capability/known-boundary summary.

- Share CLI/config presentation precedence, durable model/effort selection,
  fixed-shape JSON construction and provider endpoint joining. Keep one-turn
  overrides and owned secret snapshots; retain replay of earlier effort events.
  Update remaining positive/negative provider fixtures to named sections.

- Use one cyan local composer/echo style in every view and connection state.
  Remove the obsolete prompt painter and terminal/render network-style state;
  retain public role colors. Make PTY setup independent and check goal completion
  durably instead of requiring uninterrupted terminal chunks.

- Select IRC destinations with `/N`, send once with `/N TEXT`, or explicitly
  broadcast with `/all TEXT`. Scope ordinary chat, topic changes, completion
  and model tools to their destinations; keep stable numbers and reject stale
  targets after removal or room changes. Show extra labels only when needed.

- Keep only supported messages, refusals and tool calls in the response graph.
  Remove fixture-only opaque output and reasoning-summary storage/presentation;
  inert provider events stay ignored. Reasoning effort, usage and compaction are
  unchanged. Fixtures now use the production stream callback directly.

- Remove unused render/terminal/context APIs and the provider header's terminal
  dependency. Share prompt hostname preparation and validated trash-name parsing.

- Allow `/server start/stop`, `/connect` and `/disconnect` during idle or active
  work in any interactive session. Keep chat/rollout available offline and
  preserve drafts, history, verbosity, provider work and live command handles.
  Target only changed endpoints, reject stale model sends without rerouting,
  and deliver accepted mention/background input after final disconnection.
  Preserve runtime roles across unrelated config reloads; resume exact role
  presence and absence using independent `--no-listen`/`--no-client` flags.
  Retain complete chat input in bounded batches instead of evicting earlier
  pending messages when a single steering batch fills.

- Recover oversized historical context by compacting complete response/tool
  groups within older turns. Preserve replay, steering and managed-process
  pairing across each cut, and share normal statistical token estimation with
  compaction instead of treating its entire source as one token per byte.

- Use one semantic configuration validator for loading and saving, rejecting
  invalid auth/model-limit combinations before replacement. Route cursor-only
  input through the retained prompt painter and remove obsolete spinner paint
  metadata/copies while retaining owned settings and animation timing.

- Fail visibly when an IRC listen address is already in use, even without
  `-v`. Do not silently host a separate room on another localhost address.

- Support native independent call batches and multiple command handles using
  one engine poller. Add local concurrency and per-provider batching settings;
  preserve steering cutovers, cancellation, recovery and active compaction.
  Retain complete redacted command output as bounded journal chunks and return
  incremental result excerpts instead of repeating cumulative output.

- Make `[tool] max_output_tokens` a hard command-result context ceiling,
  defaulting to 6000. Clamp larger `exec_command` and `write_stdin` requests;
  honor smaller bounds and use the ceiling for null. Replace the former
  `default_max_output_tokens` key; full capture and display limits are unchanged.

- Replace additive/config verbosity with exact `-v` counts and UI-local
  `/verbose 0..6`, preserved by reload and printed resume commands. Remove the
  obsolete `[ui] verbosity` key. Level 1 has compact tool rows without output;
  2 has 1,024/512-character argument/output previews and reasoning summaries;
  3 has full retained tools. Debug/protocol/wire detail starts at 4/5/6 and is
  live-only in visible rollout. Keep room history invariant and filter unseen
  semantic work at presentation time. Continue keyboard/control processing
  during output backpressure using privately owned nonblocking terminal output.

- Exit promptly on empty Ctrl-D or interactive EOF, interrupting active model
  and command work through the existing cleanup path. Preserve the resumable
  session and nonempty-draft forward delete. Stop interrupted tool turns before
  starting another model request.

- Retain the bottom composer and repaint only changed rows/spans, including
  status, search and spinner updates. Batch terminal controls and erasures,
  preserve Unicode/cursor layout, and avoid automatic prompt reveal during
  short inter-token gaps. Identical prompt updates retain animation timing.

- In chat, steer active work only for model-nick mentions, not ordinary local
  or channel-operator messages. Tab completes `@nick` at the cursor from live
  room membership without submitting or queueing the draft.

- Correct HTTP/2 response-status handling and automatically fall back when
  OpenRouter's optional token-count endpoint is absent, without weakening
  strict counting or treating authentication errors as unsupported endpoints.
  Preserve the conservative input bound when an exact-count probe is skipped.
  Accept OpenRouter's trailing SSE `[DONE]` only after a valid Responses
  terminal event.
- Add provider-scoped login/status/logout and first-run setup for native Codex
  device authentication, stored API keys, and existing environment credentials.
  Keep OpenRouter and other Responses providers independent; coordinate OAuth
  refresh across instances and adapt direct Codex requests without a proxy.
  If the native compact endpoint is unavailable, use one Responses summary
  attempt with the same account and durable, replayable attempt boundaries.

- Automatically use OpenRouter's hosted web-search tool for its provider URL,
  in normal and `/ro` turns, without extra search configuration.

- Rename internal `snj_`/`SNJ_` symbols to `snag_`/`SNAG_`. Share one context
  transcript/replay, retain request projections through each response cycle,
  adopt staged durable state after append, and remove redundant JSON/patch/UI
  ownership. Keep the engine/UI and independent IRC owner boundaries intact.
  Consolidate bounded formatting and UTF-8 decoding; move config/catalog
  acceptance cases from C into the existing CLI and terminal tests.
  Represent positive-only capacity facts without duplicate known flags, share
  rejection-ceiling logic with durable replay, and walk the catalog once for
  display. Update the private loaded cache directly instead of copying it again;
  unsuccessful writes retain the previous live cache.
  Remove the obsolete pre-1.0 session-format-1 and `model_changed` readers.
  Old semantic-input accounting samples are invalidated by the current cache
  shape; use `/model cache` to refresh them. Existing on-disk files are untouched.

- Default `auto_compact_input_tokens` to `auto`, using 90% of each selected
  model's effective hard input budget after output/headroom and learned lower
  ceilings. Unknown capacity falls back to 120,000 tokens. Preserve fixed
  numeric thresholds and explicit `0`; show the resolved policy in `/model`
  and `/status` and share it across all proactive compaction checks.

- Allow the existing provider-hosted web search in `/ro` queries alongside
  native file inspection, while keeping all other local tool dispatch blocked.
- Isolate the editor and renderer on one presentation thread in every runtime
  mode. Keep engine work, history locks, provider/tool waits, and durable sync
  off that thread; use bounded queues and input-aware rendering checkpoints.
- Give the hosted IRC server and each outgoing endpoint independent protocol
  threads with ordered engine admission and joined shutdown. Preserve streamed
  words when temporary spinner prompts appear, including at the right margin.
- Restore exit on five consecutive Ctrl-C presses within two seconds,
  including while busy or input admission is full. Other input resets the
  sequence; ordinary draft cancellation and durable interruption are preserved.

- Add minimum numeric prompt widths (`{context:4}`, `{hour:2}`) and clock-only
  zero padding (`{hour:02}:{minute:02}:{second:02}`). Default context uses four
  columns, including queue editing. Keep one component-valued clock capture
  per composer across redraws, with a new capture after submission or Ctrl-C.
  Reserved spinner spaces and explicit `\0` absence remain independent of
  numeric padding. The pre-1.0 `{time}` field is removed; update explicit
  templates to the component fields (no compatibility alias).

- Show all public IRC messages and room history, including each agent's own
  sends, at every verbosity level. Preserve private rollout and suppress only
  live wire echoes, not retained messages from the accepted local nickname.
- Raise IRC message payloads to 4,096 UTF-8 bytes and the advertised wire-line
  limit to 8,192 bytes including CRLF. Preserve full history and durable text,
  prefer word boundaries when splitting, and tidy actorless notifications.

- Add per-prompt `/ro` queries with native directory listing, whole/ranged
  file reading, and POSIX-regex/literal search. Enforce a read-only toolset
  without subprocesses, preserve mode through queue editing/replay, and reject
  active `/ro` steering while allowing Tab or `/queue` submission.
- Suppress fresh goal reminders during queued turns and while any queue item
  remains; never bypass a paused queue with automatic goal continuation.

- Refresh the README, complete command/configuration manual, and minimal static
  website against the current UI and runtime. Replace the terminal screenshots
  with current real-provider sessions.

- Route networked composer input by view: chat submissions go to IRC and the
  local model, while rollout submissions stay local and remain visibly labeled.
  Make view boundary, catch-up, and destination-prompt rendering atomic so an
  idle prompt cannot leak into caught-up model output. Keep Markdown formatting
  for IRC agent messages without adding synthetic prose bullets.

- Prefix the default IRC chat composer with the local `HH:MM:SS` prompt-open
  time, assembled from individually configurable clock components.

- Use accepted IRC nicks in the prompt and local chat. Track live nick changes,
  preserve op status, and keep mentions, echo suppression, and model context
  current. Notify channel renames once without losing the input draft.

- Added a narrow `make stylecheck` to `make check` for source license headers
  and objective C/header whitespace invariants. It is read-only and leaves
  semantic readability to review.

- Add one plaintext prompt-history stream per dotdir, shared by chat and
  rollout with Up/Down and incremental Ctrl-R search. Make Ctrl-C preserve the
  cancelled line, print `^C`, open a clean prompt, and never exit. Replace the
  textual activity row with one configurable mode-aware prompt and independent
  goal, provider, and tool spinner fields; literal leading `\0` selects a
  zero-width inactive field while a space reserves a stable column.

- Split `make sizecheck` into independent production-C, production-header, and
  test-C budgets. Their soft/hard levels are 32,768/49,152,
  16,384/65,536, and 16,384/32,768 lines respectively. Production translation
  units are no longer counted or constrained; the 2,000-line per-file review
  trigger remains unchanged.

- Default IRC identities to `agent0` and `LOGIN0`; subsequent implicit clients
  replace the terminal zero with `1`, `2`, and so on. Make outgoing clients
  resolve explicit nickname collisions by appending numeric suffixes, and use
  the accepted per-server identities for echo suppression and mention
  recognition instead of reconnecting forever.

- Make `irc_send` the exclusive model-authored IRC transmission path. Final
  assistant and refusal text remains in the local rollout, and only a
  successful explicit room message satisfies the local-operator reply rule.

- Keep no-output IRC responses quiet, while giving explicit empty or oversized
  assistant messages and refusals one precise, durable model-facing correction
  without exposing it in ordinary operator output.

- Upgraded `models.json` to an explicit versioned provider/model registry that
  retains advertised token capacities, exact-count capability, one coherent
  learned canonical-byte/token pair, and lower typed-failure input ceilings.
  Exact Responses input counting now defaults to `auto`, with strict `true`
  and disabled `false`; definitive 405/501 endpoint absence is cached while
  HTTP 404 and other ambiguous or transient failures remain uncached and fail
  the count operation. Compatible response usage remains the exact rolling
  anchor, learned estimates remain visibly statistical, and an estimate alone
  cannot reject a sendable first request. Refresh resets count capability for
  a fresh probe and preserves observations only for identical provider
  source/protocol/model bindings, while uncached manually typed model names
  remain trusted and unchanged.

- Render conventional leading-pipe Markdown tables as aligned terminal grids,
  including inline styling, escaped/code-span pipes, and delimiter-selected
  alignment. Tables that do not fit become labeled vertical rows; malformed
  candidates remain readable literal Markdown and durable bytes stay exact.

- Made interactive conversation spacing block-based instead of paragraph-
  dependent. Submitted input and model output, and every completed model block
  and the next activity or input prompt, now have exactly one empty row between
  them. Existing trailing newlines are counted so headings, lists, quotes,
  fenced code, pipe tables, prose, and literal output cannot omit or multiply
  the boundary.

- Added source-bound provider/model context capacity throughout discovery,
  cache display, configuration, request accounting, compaction, status, and
  rollout prompts. The strict pre-release cache is now unversioned and retains
  nullable advertised limits; `[model-limit PROVIDER/MODEL]` supplies exact
  operator overrides. Hard-budget compaction remains active when proactive
  compaction is disabled, unknown output limits omit `max_output_tokens`, and
  a typed pre-output context rejection gets one replay-safe compact-and-retry
  recovery. Trustworthy rejection details durably lower a source-bound
  in-session safety ceiling that survives resume and is visible in `/status`.
  Rolling provider-usage anchors now recognize transcript growth before an
  unchanged trailing goal/process controller suffix, so multi-cycle tool turns
  stay in token-domain accounting instead of falling back to whole-request
  serialized size.
  Bytes and token bounds remain distinct, and rollout composers put bare `N%`
  immediately before the configurable status fields and `›|»`, with `0%`
  before compatible accounting and `?%` when only the hard budget is unknown.

- Replaced the terse exit `resume:` label with the capitalized bullet header
  `• You can resume this session with the following command:`. It uses the
  same bold-green lifecycle role as `• Compacted`, while the command remains
  uncolored on its own next line with no leading bytes.

## 0.98

- Added a two-field `META` as the sole compiled product-name/base-version
  source. Exact version-tag builds show `0.98`; other builds append Git's
  abbreviated source commit, and dirty builds are labeled. Startup orientation
  now omits the redundant model and labels its abbreviated session ID.

- Added bullet-prefixed rollout lifecycle milestones at baseline verbosity:
  `Compacted`, `Goal set`, and `Goal cleared`, with exact-once view catch-up,
  durable detail only at higher verbosity, and a dedicated semantic color.

- Put the exit resume command on the line immediately below a standalone
  `resume:` label. Both lines now begin at column zero for direct line
  selection and copying.

- Make Ctrl-C clear a nonempty active-turn draft without interrupting the turn;
  Ctrl-C on an already-empty active composer retains explicit interruption.

- Track the compiler and linker inputs behind every generated binary so a
  normal parallel build automatically replaces artifacts left by an ASan/UBSan
  build instead of linking instrumented objects without sanitizer runtimes.

## 0.9.0-wip

- Replaced per-event Responses compatibility fixes with one bounded protocol
  rule: strictly decode text, refusals, function calls, success, and failure;
  discard other `response.*` events and inert provider output without exposing
  it as assistant text or local tool calls.

- Repaired immediate Enter steering across provider output and managed
  commands. Interrupted visible prefixes now precede an explicit steer
  boundary and exact ordered user steer in the next request, the empty active
  composer is available again immediately, and public provider indexes may
  contain gaps for hidden items while malformed ordering retains a specific
  diagnostic. Managed commands are handed off alive with
  `reason=steering_handoff`; strict `write_stdin.terminate` lets the model use
  the existing bounded closure path. Tab remains non-steering future-turn FIFO
  queueing with explicit PTY and tmux regression coverage.

- Replaced the ordinary input label with stateful typographic prompts:
  `MODEL/EFFORT › ` starts a non-networked turn and `MODEL/EFFORT » ` adds to
  the active turn, while networked prompts use
  `OPERATOR_NICK@MACHINE_HOSTNAME` with the same single/double glyph contract.
  Terminal-unsafe selector characters are escaped only in presentation.

- Added append-only networked `chat` and `rollout` presentation views.
  `/chat`, `/rollout`, and empty Tab switch views without changing input
   routing, then print each unseen semantic item for the entered view once and
   in order before live output continues. Nonempty Tab retains completion,
   indentation, and active-turn queueing behavior.

- Stopped ordinary input editing from erasing and repainting the complete
  composer on every keystroke. Character edits and cursor motion now update in
  place, while output, status, and resize transitions retain structural redraws.

- Made terminal wrapping keep trailing punctuation on the preceding line and
  use hyphens, dashes, periods, commas, and similar closing punctuation as the
  following wrap opportunity through one shared Markdown/literal code path.

- Added exactly one copy/paste-safe resume command after every eligible
  session exit, including `/exit`, Ctrl-D/EOF, idle Ctrl-C, `/archive`,
  one-shot completion, post-session errors, and graceful SIGHUP/SIGTERM
  shutdown. It preserves config/dotdir provenance, pending one-turn and
  presentation overrides, and effective standalone or combined IRC roles
  without including prompts or secrets; `/delete` and pre-session exits do not
  print one. Network options can now precede an exact `--resume SESSION_ID`
  without misclassifying the ID as initial chat text.

- Added Codex-style bullets and visible separation to terminal model prose.
  Each paragraph starts with `• `, while wrapped continuation lines stay
  flush-left and stored, provider, redirected, and IRC bytes remain unchanged.

- Renamed IRC identity terminology consistently to nick: `-n` now has long
  form `--model-nick`, `-o` has `--operator-nick`, and their `[irc]` keys are
  `model_nick` and `operator_nick`. The superseded forms are not aliases.

- Added a post-compaction developer notice containing the current session's
  absolute `events.jsonl` rollout-log path. It is rebuilt for future provider
  requests and resume without altering the provider-produced compact output or
  its durable hash and token-count metadata.

- Made bare `-e` read its one-shot prompt from non-terminal stdin while
  preserving the established `-e -- PROMPT...` argument form.

- Changed command timeouts into non-destructive foreground handoff deadlines.
  A still-running command keeps working under its managed handle while the
  model is notified through the same continuation path used by urgent local
  steering and IRC mentions; only explicit interruption or lifecycle closure
  cancels it.

- Made single `-v` show every tool invocation, complete arguments, completion
  state, and result text in ordinary and networked modes. Tool stdout/stderr
  is retained durably without a tool-specific capture cutoff;
  `[tool] max_output_bytes` optionally limits terminal presentation only and
  defaults to unlimited (`0`).

- Required `exec_command` and `write_stdin` to select a positive
  `max_output_tokens` or explicitly use the configured default, which is 4000
  when absent. Complete redacted output remains durable; replay-stable model
  context uses a UTF-8-safe conservative token bound, independently of the
  terminal-only `max_output_bytes` setting.

- Made `[tool] max_timeout_ms` drive both the advertised `exec_command` schema
  and runtime validation. The default foreground handoff timeout remains
  disabled, and the model opts into a deadline per command.

- Made `exec_command` default to no foreground handoff deadline unless the
  model asks for a positive `timeout_ms` (or an operator configures a fallback). Ordinary
  `-v` compact tool output now shows `timeout=none` or the effective
  millisecond timeout before the command; networked mode now shows the same
  line at `-v`.

- Added default-on, presentation-only Markdown rendering for live streamed
  model text across arbitrary delta and UTF-8 boundaries, resumed assistant
  history, and non-operator model messages in the IRC transcript. The
  `markdown` setting in `[ui]`, `--markdown`, and `--no-markdown` control it
  without changing
  provider, durable, redirected, or IRC bytes; no-color mode retains readable
  structural rendering.

- Added first-class IRC agent/operator chat: `-s`/`--listen` hosts one bounded
  room, repeatable `-c`/`--client` connections join advertised rooms and
  reconnect autonomously, and combined roles share one durable session and
  timestamped non-windowed chat UI.
  Networked mode requires `-n`/`--model-nick`; `-o`/`--operator-nick` and
  `-r`/`--room-name` select the local operator and hosted room identities.

- Added durable room events and bounded first-join/post-compaction snapshots,
  `+o`- and mention-aware coalesced steering, managed-command IRC handoff, a
  one-shot local-operator reply reminder, and native `irc_send`, `irc_state`,
  and privilege-checked `irc_topic` tools. Socket, join, history, and reconnect
  work remains runtime-owned rather than model-polled.

- Added program-wide `--color[=auto|always|never]` and `--no-color` behavior
  with a terminal-safe 16-color semantic palette. Network verbosity 0 now
  presents room/operator traffic without local model or tool traces; `-v`
  reveals terminal model replies and complete tool activity, `-vv` adds
  commentary, and higher levels add lower-priority runtime/IRC diagnostics.

- Reassigned the `-c`, `-r`, and `-o` short options to client, room name, and
  operator nick. Their former config, resume, and effort functions remain
  available as `--config`, `--resume`, and `--effort`.

- Added permanent narrow-tmux rendered-screen regression coverage, including
  one production IRC server and two production clients using loopback fake
  Responses endpoints, plus an explicit serialized live terminal target that
  compares the configured provider run with durable response and `AGENTS.md`
  metadata.
- Fixed exact-right-margin composer redraws so VT pending-wrap state cannot make
  a later edit or resize erase the model-output row above it.
- Prevented the transient activity status from redrawing in the middle of an
  open streamed public item, and made post-steering output resume directly
  below the preserved draft without an extra wrap line.

- Made Codex-style project instruction discovery explicitly configurable with
  `[agent] read_agents_md`; it remains enabled by default so an applicable
  workspace `AGENTS.md` is supplied to the model automatically.

- Added a configurable `$HOME/.snajpagent` application directory containing
  default configuration, sessions, trash, and an atomically replaced model
  cache; `--dotdir` and `--config` override those defaults.

- Added ordered named provider configurations and authenticated all-provider
  model/reasoning discovery. `/model`, `/model list`, and `/model cache` expose
  the persistent user-refreshed catalog and its update time; numbered and
  typed selectors durably retain provider, model, and effort across resume,
  while manually entered model and effort names pass through without catalog
  validation. Codex API providers use their versioned `/models` catalog with
  visibility and priority semantics, while other providers retain `/v1/models`;
  snajpagent no longer imports Codex CLI cache state.

- Added durable persistent goals: `/goal TEXT` and quoted or explicit `set`
  forms start or reword an objective; status/help, pause/resume, lock/unlock,
  complete/cancel commands control it; `[agent] max_goal_prompt_bytes` bounds
  new wording; a strict no-unfinished-goal `create_goal` tool lets the model
  honor explicit goal-start requests without treating ordinary work or
  Markdown documentation as activation; and the mutually exclusive
  active-only `update_goal` tool lets the model rewrite unlocked wording,
  complete, or record a blocker. Successful model creation persists and arms
  the same continuation path as `/goal`. Normal finals continue the goal
  automatically after queued FIFO turns, while refusal, failure, input
  closure, and session reopening pause it safely. Goal wording is projected
  after replay/compaction, and managed-process gates hide both lifecycle tools.

- Added terminal-width word wrapping for streamed public model text while
  preserving exact stored and redirected bytes, plus a configurable
  `[ui] typing_pause_ms` interval that keeps live steering drafts readable as
  output resumes below composer snapshots.

- Added numbered `/queue` and `/q` views with indexed edit/delete actions,
  queue clearing, newest-item `pop`, and durable in-place edit replay.

- Added `/?` as an exact interactive alias for `/help`; both render the same
  centralized command catalog and key reference.

- Added Tab completion for interactive slash-command names from the same
  catalog rendered by `/help`, while retaining indentation and active-turn
  queueing for input outside a command-name token.

- Recovered safely from invalid managed-process continuations: the active
  handle is bound into the strict `write_stdin` schema, wrong handles become
  durable retryable not-run results without touching the real process,
  repeated invalid responses remain recoverable, malformed matching
  interactions retain process ownership, and genuine tool adapter failures
  clean runtime ownership before durable state advances.
  Terminal, wrong-tool, and multi-call ordering violations remain fail-closed.

- Hardened release-evidence integrity checks: bundle record paths are now
  canonical relative paths confined to the evidence directory, `make
  evidencetoolcheck` exercises both the single-bundle and matrix validators,
  and negative self-tests cover path escape, absolute references, missing
  required live/terminal records, duplicate platforms, version mismatches,
  unexpected platforms, and missing required platform coverage.

- Added release-evidence matrix validation: `make evidencetoolcheck` self-tests
  the matrix verifier, and `make evidencematrixcheck` validates copied
  per-platform evidence bundles for unique platform ids, consistent versioning,
  required Linux/macOS architecture coverage, terminal evidence, and live-provider
  evidence before a release matrix can be claimed complete.

- Added release-evidence bundle tooling: `make evidencebundle` collects source-audit, dependency-closure, and PTY terminal evidence for one concrete host; `make evidencecheck` validates the JSON bundle; and `make releaseevidence` adds the live-provider requirement for final platform evidence.

- Added `make depclosurecheck` and `tools/check_dependency_closure.py` to
  capture and validate the current-host dynamic executable dependency closure,
  rejecting unresolved dependencies or missing system libcurl/Jansson linkage and
  supporting JSON output for per-release evidence records.


- Repaired advertised-platform PTY support so immediate and yielded PTY
  `exec_command` now build through one `SNAJPAGENT_HAVE_PTY` capability surface
  on Linux and macOS instead of being Linux-only; added `make portabilitycheck`
  plus `QUALIFICATION.md` to keep external live-provider, macOS/architecture,
  and archived per-platform dependency-closure evidence explicit.

- Repaired the dependency/vendoring state: the tarball now ships `DEPENDENCIES.md`,
  `make depscheck`, a non-shadowing `src/snag_jansson.h` wrapper, and an
  inventoried first-party `src/snag_jansson_abi.h` declaration shim, making clear
  that no third-party implementation or upstream header source is vendored while
  system libcurl/Jansson remain the linked dependencies.


- Added local provider-transport qualification: `tests/test_provider_transport`
  exercises the real libcurl Responses create, input-token count, and native
  compact transports against a loopback HTTP server, validating request paths,
  bearer authorization, body delivery, SSE reconciliation, and compact-response
  parsing without contacting the external provider.
- Added `make livecheck`, an explicit real-provider evidence harness that
  requires `OPENAI_API_KEY`, network access, and provider quota; it runs an
  isolated one-turn session with automatic compaction and verifies
  count/profile/compact evidence in the durable event log.
- Added machine-checkable release-state gates: `make statuscheck` verifies
  that `IMPLEMENTATION_STATUS.md` percentages are internally consistent,
  `make sizecheck` reports and enforces live source-size limits, and
  `make sanitizercheck`/`make releasecheck` provide repeatable ASan/UBSan plus
  clang release-rerun wiring.
- Added Linux terminal TERM/width matrix coverage for xterm, xterm-256color,
  vt100, TERM=dumb, and narrow fallback behavior.
- Added human-facing project documentation and current architecture notes under
  `design/`.
- Split `src/app.c` into event/state, streaming helper, managed-process, lifecycle,
  and provider/tool dispatch translation units, closing the 2,000-line
  simplicity-review breach while keeping all source budgets below their hard
  maxima.
- Added a separate canonical Responses input-token count request and real-provider
  call to the Responses input-token endpoint before `response_started`; production
  turns now persist `count_method=exact`, while fixture/local counts persist
  `count_method=qualified_upper_bound`.
- Added bounded real-provider retry/rate-limit handling shared by Responses
  create, input-token count, and native compact requests: at most two retries for
  retryable transport failures and HTTP 408/429/5xx, bounded delay-seconds
  `Retry-After` handling, cancellable backoff through the active input pump, and
  persisted `response_failed.retry_count` for failed create cycles.
- Added durable provider-profile captures to `response_started`: the event now
  records and replay-validates the compiled profile id, capability version,
  model, create-request SHA-256, and count-request SHA-256 before provider
  streaming begins.
- Added live terminal resize and suspend/continue hardening: `SIGWINCH` now
  triggers a bounded width refresh and redraw of the active composer, Ctrl-Z
  suspension flushes raw input before restoring saved termios to avoid stale
  suspend re-delivery on resume, bracketed-paste cleanup is tracked separately
  from current redraw capability after narrow resizes, and Linux PTY regressions
  verify draft preservation across resize and suspend/continue.
- Added durable standalone native manual compaction for idle `/compact`: bounded
  compact-source projection, `compaction_started`/`compaction_completed` replay,
  OpenAI Responses compact transport, compact-output validation, compact output
  installation in later context projection, and response-start lineage via the
  installed `compact_id`.
- Added threshold-gated automatic compaction after completed turns and
  before active-turn provider requests, with `[provider] auto_compact_input_tokens`,
  exact compact-source and compact-output count requests on the real provider
  path, persisted count methods and count-request SHA-256 metadata, active-prefix
  replay coverage, fixture coverage for durable automatic compaction, and
  managed-process regression stabilization for yielded follow-up completion.
- Added the first production `exec_command` runner for non-PTY commands, with
  bounded stdin, timeout, stdout/stderr capture, process-group killing, and
  active-input cancellation.
- Added immediate and yielded PTY `exec_command` execution on Linux/macOS PTY-capable hosts,
  with one merged bounded redacted stream, startup/current terminal sizing,
  polling-based size refresh while the process is driven, and focused regression
  coverage.
- Added yielded managed process handles and bounded `write_stdin` for one live
  process, with regression coverage for delayed stdin delivery, PTY interaction,
  terminal polling, repeated stdin writes, and unknown-handle rejection.
- Added durable managed-process closure semantics: replay now records the one
  active process handle, context projection restricts unresolved-process cycles
  to the matching `write_stdin`, provider attempts to finish or call the wrong
  tool are failed after a durable `process_closed` event, and recovery closes
  owner-lost processes before ending the turn.
- Hardened process shutdown with direct-child fallback when a process group is
  not yet observable, and added process-family leak regressions for immediate
  timeout and managed-process closure paths.
- Added bounded Codex-like instruction discovery for global and project
  `AGENTS.override.md`/`AGENTS.md` files, with strict path/UTF-8/size/symlink
  rejection, `turn_started` path/byte/SHA-256 metadata, frozen active-turn
  instruction projection, and focused regression coverage.
- Added durable resume-time workspace relocation for explicit `--resume -C NEW`
  follow-up execution, including `workspace_changed` replay validation and CLI
  coverage that the next `turn_started` uses the relocated workspace.
- Added local lifecycle closure for `/archive`, `/delete`, archived-session
  listing rules, active-session picker/`--last` omission, typed 8-hex delete
  confirmation, same-filesystem trash rename/removal, exact active delete-intent
  completion, and exact post-rename trash delete completion with focused store
  regression coverage.
- Fixed the fixture link recipe so fresh `make check` uses deterministic object
  ordering without relying on shell command substitution behavior.
- Added a first-party `apply_patch` implementation for version-1 framed patches,
  with add/update/delete operations, exact hunk matching, path escape rejection,
  symlink-target rejection, validate-before-install behavior, staged writes, a
  bounded model-visible diff preview, and focused regression coverage.
- Persisted tool results now cover succeeded, failed, signaled, timed-out,
  cancelled, denied, not-run, outcome-unknown, patch-rejected, and I/O-failed
  outcomes under one strict shape.
- Tool output capture now keeps non-overlapping first/last excerpts, tracks
  original byte counts, and redacts admitted credentials/configured secrets
  before persistence or rendering.
- Kept external live provider evidence, macOS/architecture terminal reruns, and
  final archived dependency-closure records explicitly unfinished instead of
  claiming release-complete behavior.

## 0.8.0-wip

- Added the first production OpenAI Responses HTTP/SSE transport using libcurl,
  with bounded request bodies, bounded response/error bodies, cancellation via
  the active terminal pump, and no fixture fallback in production.
- Routed level-six diagnostics through irreversible request/response header
  redaction and level-five diagnostics through redacted canonical request bodies
  after the durable `response_started` fence.
- Accepted provider-native message snapshots that omit snajpagent phases; streamed
  text remains visible immediately, the final assistant message becomes terminal
  when no tool call follows, and pre-tool text remains commentary.
- Made streamed partial-output durability independent of the final response graph
  by carrying provider item identity through the streaming callback.
- Kept production tools fail-closed while provider transport, parser, and UI
  wiring move into the real binary.

## 0.7.0-wip

- Added verified event-log traversal for disk-derived context projection without
  mutating live session state.
- Added canonical model-input and Responses create-request projection from
  durable events, including user turns, steering, assistant speech/refusals,
  reasoning summaries, tool calls, tool results, and failed/interrupted-turn
  host outcomes.
- Replaced placeholder request digests with SHA-256 over the actual bounded
  canonical model input and create-request JSON.
- Added the 32 MiB request/projection boundary and level-five request-body
  rendering after the durable `response_started` fence.
- Added exact steering-snapshot verification for projection and focused context
  coverage for multi-turn `ping`/`pong` history.
- Added a GPL-2.0-only local Jansson ABI header plus a runtime-library linker
  fallback for hosts without Jansson development headers.

## 0.6.0-wip

- Added one bounded incremental SSE parser and strict provider-wire JSON loader.
- Added coordinate-based Responses reconciliation for assistant text, refusals,
  multipart messages, and function calls; repeated identical deltas remain data,
  and empty terminal output cannot erase earlier verified speech.
- Added bounded provider usage parsing, consistency validation, durable usage
  records, and level-three usage presentation.
- Added the ephemeral `OPENAI_API_KEY` admission/scrubbing boundary.
- Added irreversible JSON/header/URL/body redaction primitives and renderer gates
  for levels five and six, including the mandatory exposure warning.
- Added focused framing, reconciliation, usage, credential, redaction, and
  presentation tests while leaving the production provider fail-closed.

## 0.5.0-wip

- Added one strict, bounded configuration file with exact sections/keys,
  symlink and malformed-input rejection, timeout validation, shell checks, and
  validated secret-environment names.
- Added durable `/model` and `/effort` preferences plus process-local
  `/verbose`; resume CLI overrides now apply to exactly one turn.
- Implemented additive verbosity routing through level four: compact/complete
  tools, runtime facts, and post-sync event records without leaking raw state.
- Moved tool rendering behind its durable start/result fences and made recovery
  output composer-aware.
- Hardened root-event replay and added focused config, replay, CLI, and PTY
  conformance coverage.

## 0.4.0-wip

- Replaced the line reader with a bounded normal-screen UTF-8 composer shared
  with the output renderer.
- Added code-point editing, multiline input, bracketed paste, bounded history,
  Enter steering, Tab queueing, Ctrl-C interruption, suspend/resume, and redraw.
- Made terminal and actual SIGINT cancellation converge on the same durable
  `response_interrupted`/`turn_interrupted` transaction.
- Added buffered terminal reads so input following one completed action is never
  discarded, plus exact-limit admission and history-draft restoration.
- Added terminal-safe rendering and a no-ANSI line fallback for `TERM=dumb` and
  narrow terminals.
- Added PTY coverage for native Tab queueing, active interruption, multiline
  input, bracketed paste, and the existing recovery/steering paths.

## 0.3.0-wip

- Added durable in-flight steering with exact ordered consumption, response
  cancellation, completion-race precedence, and exact delivered-prefix records.
- Added the bounded durable future-turn FIFO, atomic queue cancellation and
  consumption, same-process automatic continuation, and restart-paused `/next`.
- Added the implemented `/queue`, `/next`, `/status`, and `/history`
  paths, including literal-slash queue admission.
- Made persisted response-graph parsing deterministic and removed invented
  runtime identities from replayed tool and opaque items.
- Tightened partial-public event validation and terminal-safe UTF-8 rendering.
- Added focused PTY coverage for steering, split-code-point cancellation,
  automatic FIFO continuation, and reboot-style passive queue resume.

## 0.2.0-wip

- Added the bounded canonical response graph and one complete-graph classifier.
- Added multi-cycle turns, ordered tool batches, replay-verified action
  digests, durable action boundaries, and restart-safe unfinished-tool
  terminalization.
- Added correct minimal routing for commentary, reasoning summaries, terminal
  answers, and refusals in interactive and `-e` modes.
- Added protocol-conflict neutralization: calls beside terminal speech are
  durably marked not-run and cannot execute.
- Made event commits transactional by validating a staged semantic state before
  append and sync.
- Added focused graph, tool-cycle, conflict, and tool-owner-loss coverage.

## 0.1.0-wip

- Began a clean implementation.
- Added bounded primitives, canonical JSON, and a durable hash-chained event log.
- Added private session storage, locking, multi-turn level-zero I/O, passive
  resume/listing, and the one-turn durable stdout fence.
- Added split-UTF-8 streaming, orderly provider-failure terminalization, and
  passive restart-safe recovery for the implemented response-cycle states.
- Added a separately linked deterministic provider fixture; production bytes
  contain no fixture reply or provider fallback.
