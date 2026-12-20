<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Architecture

The common context requirements and transition rules are maintained in
[Context lifecycle](context-lifecycle.md). Component details below must agree
with that contract across live operation, checkpoint restore and history tools.
The [binary storage design](session-storage.md) defines replacement checkpoints
and indexed history. Current source creates native sessions and opens them
through bounded checkpoint admission. Existing JSONL sessions retain their legacy
recovery path until explicitly converted. Release 0.99.8c uses that legacy format.

The [Vim workspace and pager-retention design](vim-mode.md) provides an explicit
full-screen window manager. Each attached POSIX pane runs an independent ordinary
UI frontend and displays its terminal cells. The workspace holds one exclusive
controller connection per session; frontends share the owner draft while retaining
independent dimensions and conversation selection. Retained-history and report
panes use semantic session documents. The streaming interface described below
remains the default. Whole-platform and whole-interface qualification continues.

Supported POSIX interactive ANSI sessions have an owner process with a private PTY and a
replaceable terminal frontend. The owner retains provider requests, commands and
IRC connections across terminal loss. A new frontend attaches through the private
session socket; explicit exit stops the owner. One-shot execution and plain
terminal operation run directly. Durable state is written to local event logs,
and resume reconstructs stopped sessions from those logs. Interactive resume
resolves its target and probes writer ownership before creating a new owner or
loading provider configuration. A live target uses the normal attachment client;
a stopped target follows ordinary recovery. The writer lock still prevents a
second owner if ownership changes during selection. SSH network loss requires
server-side liveness detection to close a half-open transport and its frontend.
The append-only rollout for a session is
`$DOTDIR/sessions/<session-id>/events.jsonl` for legacy sessions. An existing
`journal.bin` selects native storage, including read-only name/list lookup.
Checkpoint admission restores core, provider capture, working provenance and
the logical frontier before the exclusive opener starts an I/O owner. Source
stamps reject concurrent changes. A read-only snapshot owns no writer worker;
an unavailable image or required old source stops native recovery. Only absence
of the native journal permits legacy fallback. Format-4 JSONL records carry the byte
offset of the last embedded checkpoint, which combines session state and the
materialized provider view. Resume reads the final complete record, seeks to
that checkpoint and verifies its hash and bounded suffix. Format-2/3 journals
with a long history need one initial scan and are not rewritten; the next
checkpoint indexes their existing history. Short journals remain bounded by
the checkpoint interval. The journal remains the authoritative record. Its lock and
metadata files, and retained media, have separate operational roles rather than
forming a second session-state checkpoint. Explicit old-history inspection
still reads the requested old records. A broken referenced checkpoint stops
recovery rather than silently rescanning the whole journal. Once a manual or automatic
compaction succeeds, context projection places a synthetic system notice
with that absolute path immediately after the compact output. The notice is
rebuilt during replay and does not modify the provider-produced compact output
or its recorded hash and token count.

`session_named` records a session's display name in the journal. The checkpoint's
existing string table retains it; older checkpoints have no name. `-N` names new
sessions and selects an exact name for attach/resume. Name lookup reads snapshots
without acquiring the session writer lock. Duplicate names list candidate IDs.
`/session name` updates the owned session, including during active work. Lists
show column headings and attached/detached/running/stored status. Rows sort in that order,
then by latest journal timestamp descending and session ID descending for ties.
`-l` includes every running session and the latest 10 stored sessions; `-l N`
changes the stored count, including zero. Resume pickers and `/session list`
include all stored sessions. The writer lock
distinguishes stored sessions; a read-only STATUS request to the native relay
distinguishes an activated (or suspended) terminal from a detached owner. New
connections send RESERVE or STATUS before they can acquire a terminal reservation.
Status queries leave attachment generations, input, output and journals intact.
Status-only queries support wire versions 4, 3 and 2, including their different
STATUS message numbers. Older occupied owners can return their existing busy
response. All attempts share a one-second local deadline; an unavailable endpoint
leaves a live session shown as running. Attachment and input keep strict current
framing. Only a confirmed status reply classifies an owner as detached.
Every session selector resolves unique 1..32-character prefixes to canonical IDs.
Displayed IDs use at least eight characters, expand collisions and remain intact
on narrow terminals. Terminal tables align cells
by display width and divide the space after metadata equally between LAST PROMPT
and IRC. Redirected output uses TSV with 80-column previews. Whitespace and terminal
controls become spaces without changing stored text. LAST PROMPT uses last_user;
IRC references resolve through verified historical events. The latest irc_snapshot
text is cached in the checkpoint string table. Lookup reuses verified recent events
inside older checkpoints before scanning history. A damaged older prefix leaves
checkpoint-backed sessions listable with
available metadata. IRC lists the hosted s/nick@endpoint first, then c/ clients.
Endpoint aliases supply the accepted agent nick; older snapshots use the global
model nick when aliases are absent. Verified later nonhistorical NICK events
update matching endpoint identities in order, using IRC case folding. Read the
journal suffix before checkpoint recent events and stop at their snapshot;
older checkpoints fall back to verified journal traversal. Metadata parsing
stops before history.
Stored sessions retain their last recorded topology and identities.

Owner observability is file-backed under `$DOTDIR/metrics`. Each owner writes
`<session-id>.prom` by syncing a temporary file and atomically replacing the
published sample. The exposition carries identity labels, attached/detached
state, process-lifetime and durable-session token counters, process identity,
and estimated decode rate. `snajpagent top` combines these samples with
the session catalog; it does not start a provider or an HTTP listener. Its
termination action checks the session writer lock before signaling the metrics
owner, while stored sessions remain read-only.
Probing the caller's own session uses its retained lock descriptor.

All saved sessions participate in resume selection and --last. Archiving has been
removed: old archive/unarchive events are inert history, and old checkpoint
archive flags are ignored. A pending legacy archive control is completed without
an effect on resume. New writers refuse archive events and archive requests.

## Model-facing tool contract

Tool declarations include parameter meanings, required operands, optional
controls and defaults, numeric ranges and state/path restrictions. Current command settings
are projected from the actual configuration. Shared JSON argument primitives
produce actionable key/type/range diagnostics for commands, native inspection,
patches, goals and IRC; string argument values are excluded from diagnostics.
Nonexecution results explain slot limits, pending/closed input, stale/busy handles
and control handoffs. Execution and lifecycle validation remain at their existing owners.
Every projection contains the same native function-name set; provider-native web
search retains its provider-specific type. Catalog visibility describes call
shapes while runtime state determines the factual execution result. Independent durable timers carry IDs and optional recurring intervals. Each due
receipt admits a fresh ordinary turn and consumes or rearms that timer atomically,
without changing paused or blocked goal state. Recurring deadlines coalesce missed
intervals into one wakeup. IRC lifecycle
calls add or remove endpoints through the engine; the normal IRC event loop then
owns connection, joining, history and reconnect work. Ctrl-C interruption makes
a paused goal an idle admission boundary: ordinary queued IRC input survives but
cannot start another turn or preparation cycle until explicit work resumes;
direct mentions retain urgent admission.

Command-output ceilings retain their existing clamping semantics. Requested and
applied limits are reported in durable results; the context projection also
reports its per-result safety ceiling. Latest-batch host argument/limit feedback
is projected separately from bounded command-output excerpts so a tiny output
budget cannot hide the correction. A completed response clears current feedback;
failed/interrupted attempts preserve it for retry and resume. Historical
call/result data remains unchanged. All three context projections
include the same input. No parameter aliases or automatic retry policy are added.

## Operator presentation context

Request construction reads the UI's atomic verbosity and view and derives visible
tool rows and detail limits through the renderer's existing presentation policy.
An optional bounded display hint enters the common context input before hashing
and count/create/model-input projection. UI state is not a new persisted session
setting; replay/resume and post-compaction requests use current process settings.
No hint means unspecified visibility, not a guessed level zero.

The hint makes conversation-only progress self-contained and reduces duplicate
narration when traces are visible. Important decisions and outcomes remain
explicit. Chat suppression, truncated/off-screen output and one-shot stream
routing are stated; visibility grants no task or IRC authority. Display changes
apply on subsequent request snapshots without changing an in-flight request.

## Runtime Loop

Input timing, steering boundaries, recovery/correction notices and process
closure records travel as labelled host conversation data. Current process,
goal, display, banner and work-note facts form a labelled snapshot at the
request tail. When a request is sent, that exact snapshot is frozen before its
response in durable history; an unchanged snapshot is reused instead of copied.
The latest snapshot supersedes older facts. Fixed system policy defines their interpretation, goal authority,
settlement and presentation rules. Read-only restrictions remain system policy.
IRC policy is invariant across connections and nick changes; room snapshots
supply current identities. Instruction-hoisting gateways therefore retain the
same policy prefix as runtime facts change. Host metadata neither introduces a
new operator request nor authorizes a goal transition.

Completed assistant text and tool results retain their projected bytes across
turn boundaries. Existing result byte budgets apply at first projection and on
replay; history is replaced at explicit compaction, not simply because its turn
has ended. Model/provider binding, actual instruction or tool-schema changes,
and compaction can legitimately change the reusable prefix. A changed snapshot
may require one new cache write; subsequent requests extend that snapshot's
prefix. Provider cache availability remains external to this representation.

Each accepted user turn is projected into an OpenAI-compatible Responses API
request. Streaming events update the terminal as they arrive. Tool results feed
the next response. A final answer or refusal closes the turn once its command
handles are settled; the session remains available for subsequent turns.

Context has one immutable transcript: the actual Responses input items. The
model-input accounting envelope adds instruction metadata, cycle and capability
identity around those same items; it does not translate them into a second
semantic transcript. Create and count requests share the input and tool
declarations, differing only in their request envelopes. Normal replay and
compaction use the same event interpreter; compaction selects complete prefixes.
The first completed message snapshot finalizes its provisional streaming phase.
Reconciliation emits any remaining text with the original live phase, then stores
the completed phase; subsequent completed snapshots must agree. Identity and
content consistency checks remain strict. This accommodates DeepSeek Flash's
`final_answer` announcement followed by completed pre-tool `commentary` without
replaying text or retrying a successful response.
That first completed snapshot also closes the live message, flushing its final
word while later response items continue streaming. Duplicate snapshots leave
the closed message alone; word wrapping remains independent of chunk boundaries.
Assistant messages retain their recorded `commentary` or `final_answer` phase
through tool follow-ups, goal continuation, interrupted-prefix replay and
compaction input. User, system, legacy developer and tool items carry no assistant phase.
The engine retains that projection through its response cycle, including hashes,
byte counts and request views, rather than copying it into unrelated locals.
Mutable session state is staged once per event and adopted only after durable
append; a failed append leaves the live session unchanged.

New sessions use native storage. Legacy JSONL format-4 checkpoints and format-2/3
records remain readable; checkpoint creation preserves their original prefix.
Model selection changes use `model_selection_changed`. A compaction summary is
the coverage boundary for provider input, not a second checkpoint file or a
request to replay covered images and completed tool exchanges. The next indexed
checkpoint saves the post-compaction view and only its uncovered event seam.
Request assembly installs the summary or recovery prefix once, then appends
the cached journal-derived suffix. The cache excludes that prefix; input timing
and recovery-message references follow their items when the suffix is copied.
Restoring a compacted checkpoint rebuilds the view from its retained event seam,
including checkpoints written with a summary prefix in the cached view.
Native compaction output may retain user messages alongside its opaque summary.
Journal validation accepts those arrays under the existing 12 MiB encoded byte
bound, with shape, digest and continuation-scope validation.

Before `response_started`, the runtime builds the exact outgoing model-input
and request projections and accounts for them in token units. The default
`exact_token_count = auto` prefers the provider's Responses count endpoint,
remembers definitive endpoint absence, and falls back only for that known
unsupported capability. Ambiguous or transient count failures fail the turn;
`true` is strict and `false` disables preflight. A
compatible provider-reported usage record from the same source, model, effort,
and compaction lineage anchors later growth. Without either, the versioned
provider/model cache can supply a conservative estimate derived from the
largest exact canonical-byte/token pair observed, followed by one token per
canonical byte as the no-sample bound. Exact, anchored, statistical, and byte
methods remain distinct durable facts. An estimate alone does not reject an
otherwise sendable first request before a provider attempt. Source-bound
catalog limits or an exact `[model-limit PROVIDER/MODEL]` tuple determine the
hard input budget; `auto_compact_input_tokens = 0` disables only proactive
policy, never an authoritative hard guard.
Model-limit rules also carry optional ordered `reasoning_efforts` arrays. These
resolve at selection/display time, separately from numeric capacity provenance
and raw provider cache metadata; effort names stay provider-defined.

Response and tool-result items grow immediately before the trailing active
goal/process controller messages. Anchor comparison reconstructs the previous
request from its transcript prefix plus that unchanged controller suffix, so
provider-reported token usage rolls forward across tool cycles. Any controller
change invalidates the anchor.

IRC snapshots and immediate steering share one ordered deferred-input queue.
Projection emits them after the complete response/tool-result group, before the
next request or turn. Snapshots remain user-role network data; only steering
receives the immediate-steer boundary and input timing metadata. Live requests,
durable replay and compaction use this same ordering, including journals whose
snapshots were recorded between a tool start and finish. Journal order remains
unchanged; replay preserves the recorded result and its matching call identity.

Capacity resolution keeps an advertised normal working window distinct from a
larger maximum context on the same source. The normal window is the usable hard
context unless explicit model-limit context selects another value, including the
advertised maximum; explicit input/output limits and learned lower ceilings
still constrain it. A maximum published without a normal window remains the
fallback budget. Proactive compaction derives from that effective hard budget;
the maximum stays selectable because exceeding the normal window is a
price-tier change, not a backend rejection boundary.

An over-budget request is not sent. Native Codex compaction or the existing
Responses summary path runs first, and the rebuilt request must be recounted
below the hard budget. Oversized historical tool/process and assistant text is
represented by a bounded provenance notice containing its byte size, digest,
and durable rollout path. The current user input, active controller state, and
tool schemas are never silently dropped. Compaction can summarize newly
completed response/tool groups again after a previous checkpoint in the
same long turn; the repeated-hard-budget bound applies to one pre-response
rebuild, not every later cycle. The rebuilt request carries the successful
summary and is counted before selecting a summary-less recovery fallback.
That fallback applies only if the rebuilt request still exceeds the hard
window; an initial over-budget count alone does not supersede a new summary.
The compaction walker uses validated covered-event turn state when the retained
seam begins after `turn_started`, both live and after checkpoint restore. It
still stops at complete response/tool groups and excludes pending steering.
A summary-less recovery rebase invalidates the
prior request's token meter and usage anchor until new usage is measured.
Responses-based recovery can compact
the oldest complete response/tool-group prefix hierarchically, including a
prefix inside an older turn, while preserving its remaining suffix, all newer
turns and the current request. Historical cuts never separate calls from results
or cross an unresolved managed process. If history has already been reduced,
completed groups in the active turn may be compacted even while command handles
remain: its exact user request, unconsumed steering and live process controller
are reprojected outside the summary. Deferred historical steering is included before its source
boundary; replay retains turn bookkeeping across summarized events without
repeating their content. The original append-only log remains untouched.
Compaction uses exact counting when available and the same source/model-bound
statistical estimator as normal requests otherwise; without a learned ratio
it retains the labeled byte upper bound. Prefix selection is scaled in bytes
after accounting for the complete provider envelope in tokens. A genuinely
indivisible group that cannot fit reports its event boundary and byte budget.

Manual compaction uses the existing durable control queue at idle and during
active work. Its input pump runs with an active composer: empty-draft Ctrl-C
cancels compaction, while ordinary idle input becomes queued work. A new idle
operation clears prior turn cancellation. A missing safe prefix leaves the
control pending; turn completion and resume revisit it. Provider errors retain
old context and keep the interactive session available for retry. Journal-write
failures keep the control pending and stop further admission.

The stream decoder validates response creation, output structure, public
text/refusals, function arguments, reasoning completion and terminal success
or failure. Completed reasoning items remain bounded provider continuation
beside the semantic graph, ordered by the number of preceding semantic items.
The terminal snapshot is canonical; an item-completion snapshot is sufficient
when the terminal output array is empty. Reasoning never becomes public text,
a tool call, or a productive response by itself. Other unsupported output
occupies an inert decoder-local index; bounded unused `response.*` events and
non-public content-part events on inert items are discarded after validation.
Public text, refusals and function arguments retain exact semantic-item checks.
A known successful terminal snapshot remains required, while malformed envelopes and unknown
non-Responses event types fail closed. A response with no actionable item is
nonproductive. Completed message announcements use the same snapshot validation
as completed output. Empty text placeholders may accompany usable messages,
calls or refusals; omit those placeholders without promoting commentary when an
explicit final is empty. An empty refusal still requires correction. A wholly
empty or oversized assistant message instead
creates one terse, size-specific system correction for the next model
cycle; the normal operator UI does not present that correction as an error.

`response_completed` journals optional continuation records and a digest of
provider name, endpoint, upstream model, auth kind and credential identity.
The binding is frozen with the request. Same-scope replay inserts exact
reasoning objects and retains provider message/tool-call IDs and paired results.
API-key changes isolate continuation; OAuth token refresh remains compatible
when the account ID is unchanged. Scope mismatches omit private provider state
while ordinary conversation and local tool/result pairing remain usable.
Legacy events have no continuation to recover. Compatible compaction requests
include reasoning in the selected complete history groups; normal compaction
then replaces that prefix. Bound compact output stays with its scope. Across a
scope change, its plain summary text and covered boundary remain portable while
opaque provider state is omitted. The selected target binding performs any
required tail compaction or summary reduction against its own capacity; request
preparation never switches back to the previous binding.
`compaction_started` records that target continuation scope, and completion must
match it. Every completed chunk advances the saved source boundary; interruption
clears only the active attempt and retains earlier progress. The predecessor
compact ID identifies the previous output until successful completion.
Historical starts without a scope retain their monotonic-boundary validation,
and legacy unbound compact records retain their existing behavior. The private
0600 journal retains plaintext reasoning when supplied by the provider. Display/history and redacted protocol traces
omit reasoning payloads, while token usage remains available.

Read `provider_errors[]` in `src/provider_retry.c` across a row to see what
happens on the primary, on fallback, and during counting or compaction.
`error_aliases[]` maps provider spellings to those rows. `classify` resolves
conflicting codes, types and HTTP status. `choose_action` checks whether the
selected action is safe, and `reserve_retry` enforces the applicable limit.

Structured non-2xx and SSE failures retain their bounded provider code/type,
message, and integral capacity details. The shared provider request loop retries
known transient failures at most twice, never policy/denied-access/quota or unknown
structured errors. An HTTP 5xx `upstream_error` with `server_error`, including
temporary gateway access-verification failure, uses that same unchanged-request
retry path; it does not use model-facing cyber-policy clarification. Before replay
the transport checks output/activity observations and
fresh input, resets the decoder, and keeps the request bytes unchanged. New
live chat or queued input suppresses retries without steering healthy responses;
direct steering retains its normal interruption path. A failed response yielding
to new input remains durably failed, but does not pause the armed future-turn
queue; the next queued input is sent automatically. No whole-turn replay or
provider switching is involved.

After a turn fails, `/retry` starts one explicit continuation from retained
conversation and tool results, without resubmitting the original prompt or
replaying completed tools. It preserves read-only mode, uses current next-turn
settings, and works after session resume. Starting another turn clears retry
eligibility; active turns cannot be retried. Failures hint `/retry` in both
views. Queued turns and paused goals stay paused. This uses ordinary durable
turn events; retry eligibility is derived while replaying the session.
Responses with no public items keep their original journal and usage records,
but their provider-private continuation is excluded from reconstructed input.

Refusal names are explicit: `cyber_policy`, `content_filter`,
`content_policy_violation`, `misalignment_policy_violation`, `policy_violation`,
`safety_violation`, `moderation_blocked`, `prohibited_content`, `unsafe_content`,
`responsible_ai_policy`, `safety_filter` and `blocked_by_policy`. Unknown names
containing policy, safety, moderation, refusal, content_filter,
prohibited_content or unsafe_content also take the terminal policy-stop path.
Gateway error-type metadata retains the same classification, including when
capacity aliases are present. Retain the diagnostic and public text, discard
unexecuted tool calls from the failed response, and do not retry, rephrase,
or switch models. Hold the assigned goal and continue independent work.

For an eligible non-policy provider failure, configured `/fallback` selects
one alternative for the failed API call.
`response_failed` retains the public prefix
and error provenance, then `turn_fallback_started` changes active selection and
context without changing primary preferences. A crash between those commits
recovers the failed primary response before choosing fallback again. Once the
fallback-start event commits, the loop retains that selection through preparation
and consumes the override at `response_started`. Before the next call,
`turn_model_changed` restores primary preferences, including when model identities
match but context windows differ. Resume also restores primary before sending.
Overload and account limits keep an inactive request on its serving model.
`max_turn_retries_overloaded` and `max_turn_retries_overlimit` count paced
retries independently. Zero means unlimited. These in-memory counts reset on
actionable progress or restart. Other safe transient fallback failures keep
the call pending when the transport exhausts its short retries and automatic
retry is enabled. The primary error need not match. Switching routes and
retrying the pending call journal the existing turn retry count. Only a
failed turn attempt consumes that budget. Policy stops remain terminal.
Each separate primary call
can select fallback again. The shared prompt refreshes at the same
request boundary as credentials, capacity and provider selection. No alternate
transport or credential path exists.

A request projection exceeding the 32 MiB wire bound returns `E2BIG` before
provider counting. The projector also reports reconstruction of history from an
incompatible encrypted summary. Before upload, the turn owner compares that
projection with the selected hard window using the shared context estimate.
Either size trigger runs one bounded prefix compaction under the selected
binding, then rebuilds. If the rebuilt projection still exceeds the wire bound
or estimated window, existing current-turn history recovery supplies the journal
orientation and retained active work. An oversized minimal recovery envelope is terminal for automatic
retry only at the wire bound; an estimate prepares history and never certifies
overflow of current input. Small restored histories and portable summaries retain
their ordinary path. Completed tools stay durable throughout.

A pre-output
`context_length_exceeded` closes the open response with the durable
`response_capacity_rejected` transition. Trustworthy context-limit or
requested-input detail lowers a durable in-session safety ceiling and updates
the same source/model-bound cache observation; replay restores the session
fact and later budget resolution applies either only while its source binding
still matches.
The reducer retains the rejected input observation independently of active-turn
state, including context failures that hand off to fresh input. Request preparation
checks its provider/model/effort/source binding and compact lineage before sending.
Compaction, followed by another rejection, can reduce another complete prefix;
the existing eight-reduction bound and identical-request check limit each attempt.
Successful response completion clears the matching rejection. Failed compaction
retains the recovery obligation across retries and reopen.

Compact-prefix selection measures newly appended items at complete boundaries,
invalidating its byte total when a previously measured item changes. It avoids
re-encoding every growing prefix. Both context walkers check an owner-provided
cancellation callback between events without pumping mutations into the journal
being read. The owner consumes pending input after unwinding the projection.
The display thread shows pending cancellation immediately, until the engine
publishes idle or acknowledges an editor-only cancellation with an active prompt.
Automatic compaction announces its work before source
preparation, including when the provider supplies no visible summary deltas.

An active persistent goal schedules another ordinary turn after a normal final
answer. Durable queued user turns take precedence over that continuation.
All goal states remain projected during queued and read-only turns with an
explicit suspended-controller notice, including after the last queue item is
dequeued. This state snapshot authorizes no extra goal work in those turns.
Once cancellation settles, armed queued user turns run before automatic work;
paused goals remain paused. A retained active turn prevents idle queue dispatch
and leaves the input pump available for inspection, cancellation or recovery.
An unarmed queue blocks goal continuation until `/next`, explicit goal
start/resume, or queue removal. An open queue editor always prevents draining.
Goal turns carry a distinct `input_kind` and labelled host continuation input.
Refusal, policy stops and explicit turn interruption pause active goals.
Ordinary errors retain them for retry. Foreground process exit preserves the goal state.
Session reopening preserves the recorded state: active goals
continue, and inactive goals remain inactive without extra goal transitions.

Native tool schemas distinguish required operands from defaulted controls and
explicitly disable generation-time strictness; local validation remains strict.
One native contract applies to all providers. Fixed policy is system-level;
a final developer-level host continuation explicitly requests the next response
after conversation normalization and all current state. This boundary is distinct
from a new operator message and from fixed policy; it must survive tool follow-up,
resume, queued/read-only/goal work and summary requests. Automatic goal turns
also carry a labelled host request in the user-role conversation slot so that
instruction-hoisting gateways retain the current task beside its history. This
transport marker adds no operator input, approval or goal-state transition.
Preserve compatible
reasoning unchanged, including when older replies have no reasoning to replay. User/tool items keep their provenance, and historical compacted
items keep their saved roles. Newly generated compaction summaries are user-role
data rather than new trusted instructions. Required fields, unknown names,
ambiguous explicit aliases and supplied values are validated before command
admission. `cmd`, `yield_time_ms` and `max_output_tokens` are the narrow legacy
input spellings of `command`, `yield_ms` and `max_output_bytes`; original journal
arguments and legacy result byte-limit fields remain readable and unchanged.

Interactive and empty-input one-shot resume share `run_ready_chains`; CLI prompt
validation permits absent resume input rather than manufacturing a new prompt.
Nonempty piped input is still admitted. Startup retains the existing recovery
facts: completed results, proven unstarted calls and uncertain started effects.
Original calls/arguments accompany missing results in model input. A missing
completion never licenses automatic re-execution. Explicit cancellation, policy
stops and paused automatic work keep their existing control semantics.

Tool effects use the existing admitted-call lifecycle. Before a tool runs, snajpagent records a
durable start event. After the tool finishes, snajpagent records the bounded
result and sends that result into the next provider cycle.

`/ro QUERY` selects a per-turn read-only toolset: `list_files`, `read_file`,
and `grep`, implemented in `tools_read.c` using native file/directory APIs and
POSIX regex, with no subprocesses, plus the same provider-hosted `web_search`
available in ordinary turns. Hosted search is executed by the provider, not
the local dispatcher; it sends queries to the provider and depends on its
model/tool support. Both file and web contents are untrusted data.
The existing `turn_started`,
`future_turn_queued`, and `future_turn_edited` data each carry a required
`read_only` boolean alongside normalized text. The session derives active mode
and queued origin from the durable turn-start event and clears both on closure.
The application dispatcher rejects every non-read-only tool before lifecycle,
IRC, fixture, and ordinary handlers. A forged local function named
`web_search` is rejected by the response graph before dispatch.
Request/count/accounting tool schemas expose the three native
functions and the hosted search tool only. A fresh read-only controller
survives compaction; no active
goal or IRC-reply controller is projected in this mode. See the manual for
literal path handling, no-follow semantics, regular-text requirements, and
fixed pagination/scan/output bounds. This is a capability restriction, not a
filesystem confidentiality sandbox or a freeze of independent processes.

The active input pump admits queued UI and IRC events during provider streams
and tool execution. Independent UI and IRC owners service the terminal and
sockets even when the engine is busy. Rollout Enter submits immediate steering: it
interrupts a provider response or returns a running command with a live handle,
then re-arms the empty active composer before the next model cycle. A stale idle
composer snapshot does not change Enter into a future-turn submission. Outside
command/mention completion, Tab appends a future FIFO turn and changes neither the active response nor
the managed command. Only direct-mention IRC messages
remain durably coalesced for their documented urgent boundary. Other room
traffic is coalesced for a convenient boundary and does not compel a model
reply.

A steered provider response durably records its byte-exact public prefix. The
next request projects that prefix as prior assistant output followed by an
explicit system boundary and each exact user-role steer in arrival order.
Public response indexes are strictly increasing but need not be consecutive,
because non-public provider items occupy indexes too.

There is no default count ceiling on response cycles, tool invocations, or
calls within one response. A turn continues until it completes, is explicitly
interrupted, or hits an actual provider, protocol, storage, or
machine-representation failure.
Per-response argument, output, and wire-size bounds remain in force.

`[tool] max_parallel_commands` bounds unsettled commands (default 4, range
1–4294967295). The launching call's existing opaque local ID is also its process
handle: no second ID allocator or lookup registry. Native batches contain
independent calls, not a dependency graph. One engine poller starts a bounded
wave and services all stdout/stderr/stdin while provider work continues.
Short in-process adapters stay serial. Results commit in actual completion
order, identified by call ID. One call uses this same path.

Yielded jobs keep the normal tool catalog available; `write_stdin` can address
any known handle once per response. Invalid/duplicate interactions are not run
and never touch the job. A ready, uncollected result retains its slot. Final
answers and goal completion require every handle settled. An interactive reply
with live commands waits in the input pump until input, explicit yield, urgent
IRC or command readiness. The same turn then requests a response with current
process facts. This wait retains output and runs no provider retries. A steer stops new
admissions, returns live handles without signaling them, and marks unstarted
calls `superseded_by_steering`; no skipped call launches after handoff. A batch
shares the smallest positive effective yield interval. Pending stdin is owned
once per handle and need not finish writing before steering can yield.

Native batching is requested by per-provider `parallel_tool_calls` (default
true), independently of the local concurrency limit. Both settings are frozen
with the turn. No JS runtime, worker pool, per-tool thread or detached service.
Cleanup fans out to all owned groups under one grace window. Exited leaders
remain unreaped until output collection so a reused PID cannot be signaled.

## Active commands and input ownership

POSIX terminal upload is an exclusive input lease: the UI stops and joins its
input worker before the engine reads from the controlling terminal. Exact stock
trz actions, native drop requests and /receive enter the same bounded protocol-1 receive path;
the remote host launches no shell command. The receiver writes a complete,
digest-checked batch into a private operation-owned directory, then restores
termios and the UI before preparing each attachment through the ordinary media
path. The candidate array replaces the unsent draft only after every file is
prepared. Failure discards only operation-created media. Bytes read past the
transfer EXIT are seeded into the restarted input ring ahead of new terminal
reads. The workstation's trzsz filter owns local selection and file streaming;
this path adds no listener or out-of-band connection.
The native receiver advertises private mode 9002 only while it owns terminal
input, with screen passthrough where needed. It also publishes that ownership
in retained `SNAJPAGENT-SCREEN/1:INPUT:h` and `INPUT:l` title frames so stock
Mosh, which discards the private CSI mode, can carry the state to the outer
wrapper. The outer wrapper recognizes one absolute local-file path in a drop
burst or bracketed paste, decodes quoting without shell evaluation, and retains
an opened regular-file descriptor until the transfer. CSI 9002~ requests upload
without modifying or submitting the draft. Generic programs and relay wrappers
pass input through. Oversized and non-file pastes retain their original bytes.
Unframed path bursts wait 80 ms for remaining bytes; an unanswered upload
request closes its descriptor after five seconds and reports that the file was
not sent.
On session resume or deletion, the session lock protects cleanup of crash-left
upload staging. Only private directories with exact operation names and ordinary
private file leaves are removed; unfamiliar content stops cleanup, and retained
media stays outside those staging directories.

Command admission is independent of turn activity. The shared engine dispatcher
handles both views and queue-edit/delete-confirmation states. Controls that cannot
safely mutate an in-flight request retain durable intent and acknowledge their
boundary. The same pending control coalesces; newly admitted different controls
are considered after the current operation. Deferred compaction waits for a safe
prefix without spinning. Policy recovery can run controls while model work stays
parked. Shutdown leaves remaining intent for resume rather than launching it.

Informational command output is collected explicitly for one dispatcher
invocation and passed to the configured pager as a single report. Live engine
notifications keep their ordinary UI path. The existing external-terminal lease
handles pager input, resize, suspension and return; its service callback keeps
managed processes and IRC serviced. History reports share replay and formatting
with automatic history, using a thread-local output target on the engine thread
while the presentation thread retains its terminal. Report collection is used
only with an interactive terminal and an enabled pager. Missing pager programs
fall back to direct display of the collected report.
Default selection uses available `less -FX` when `PAGER` is absent or exactly
`less`; explicit arguments, empty `PAGER` and configured commands retain their
meaning. Reports and `/cat` share this selection. Output that fits one screen
returns automatically and stays visible; longer output waits for pager input.
The presentation owner handles verbosity changes and active-turn queries
immediately, even while the engine is blocked; idle queries use report collection.

UI polling drains actions in receipt order and returns the submission-time view
and activity state. Text entered at idle just before work starts remains future
input, rather than steering the new turn. Commands behind it stay responsive.
In rollout, the presentation owner echoes an ordinary active steer when the
terminal accepts it, including while the engine is blocked. The action carries
that acknowledgement to the engine, so a successfully persisted steer is not
echoed twice. Visible acknowledgement precedes the durable `steering_added`
event; slash commands and queued controls keep their engine-owned feedback.
Measured context changes from exact input counts, completed responses and
context rebases refresh the active or idle composer after event application.
Slash-command transcript echo is shared. A queued turn renders its ordinary
submitted prompt at actual dispatch with a fresh local clock while preserving
original receipt provenance and an existing draft's text/clock.

History is an event-log projection, not model context or the prompt-entry list.
Command and automatic resume replay share selection, streaming and rendering,
including unfinished/failed/interrupted turns. Default one, counts-only zero,
and large counts use the same path. Total/completed counts precede nonempty
output; shown/completed/total counts end every successful replay.

## Storage

Session data is append-only at the event level. Records are synced so a later
`snajpagent --resume` can rebuild the conversation, active tool state, and local
lifecycle state without depending on process memory.

The default private application directory is `$HOME/.snajpagent`, with a
`--dotdir` override. It contains `config.ini`, the `sessions/` and `trash/`
directories, and the atomically replaced `models.json` provider catalog. Cache
age never causes an implicit refresh. A missing catalog directs the operator to
explicit `/model cache`; snajpagent neither imports nor depends on Codex CLI
cache state.
`[agent] allow_model_change` defaults to `false`. Disabled sessions omit
`select_model` from the provider tool catalog and reject unsolicited or retained
calls before cache refresh or selection changes. Explicit `true` enables the
model tool. Operator `/model` and CLI `-m` remain available regardless of this
setting. The setting comes from current configuration on each launch/resume;
model tools cannot enable it by changing session state.

The enabled `select_model` tool reloads the current cache for each choice and
accepts only a matching provider, model and effort row bound to the configured
provider URL. Selector `cache` runs the existing atomic provider refresh and
returns available cached rows; a failed refresh retains the previous cache.
A `:context` suffix selects default, max or a token window through the shared
capacity validation and context event path; the model/effort must still match
a cached row. An operator's typed `/model` remains able to choose a new uncached identifier.

Interactive `/configure` reloads saved configuration, credentials, redaction
secrets and the local model cache without an editor, at a durable safe request
boundary. Each owner retains its provider
credential snapshots until reload or exit, with OAuth renewal within the current
login. The selected provider/model/effort remain session state. Failed validation
keeps the prior configuration and snapshots active. A missing model-cache file
retains the last valid in-memory copy; an invalid file rejects the reload.

Interactive `/config` opens the exact active configuration path in `$EDITOR`.
The terminal returns to ordinary cooked mode while the editor owns it. After
the editor exits, snajpagent compares the file contents, transactionally parses
and validates a changed file, preserves unrelated command-line settings, and replaces
the live configuration only on success. Invalid edits stay on disk for repair
while the previous in-memory configuration remains active. Unchanged files are
not reloaded. Runtime presentation, tools, providers, and IRC topology consume
the replacement without restarting the process. IRC file fields are compared
against the last successfully loaded file: only changed components override
current process roles/preferences. Thus unrelated edits do not resurrect removed
endpoints or erase runtime additions, and original CLI networking flags do not
override deliberate file edits. Changes target affected owners only. Failure
attempts to restore previous roles; failed restoration reports actual remaining
roles instead of claiming unchanged state. Durable session provider/model/effort preferences remain session state,
so configuration defaults do not overwrite an existing session. Active turn
provider/model/effort and retry policy remain frozen; consumer-specific settings
apply at the next safe request/tool boundary or full turn. Reconfiguration never
retroactively repeats an admitted tool call or silently restarts its process.

Loading and model/provider saves use the same semantic configuration validator,
including auth endpoints and cross-field model limits. Saves validate private
parse copies before atomically replacing the file; invalid text is not replaced.

Session launch settings are durable in `session_options` events. Their validated
argument arrays contain only config/document paths, display preferences and IRC
roles/identities; credentials stay in the config's existing secret sources.
The checkpoint string table retains `resume_options` as a JSON array. Resume
opens its selected session before loading config, parses these arguments through
the existing CLI validation, and merges explicit overrides by setting. Explicit
client lists replace saved clients; a listener override leaves clients intact.
Topology changes save the current desired roles. Orderly exit saves current
verbosity. One-shot execution retains desired roles without opening networking.
Old sessions recover known IRC metadata from their last snapshot, stopping at
history; chat text cannot become arguments. Typed IRC events cover connection,
membership, message, mode, topic, history and model-input transitions and remain
validated before append, transcript rendering and provider projection.

After any exit with a resumable open session, common cleanup restores the
terminal, closes IRC, and writes one exact
`• You can resume this session with the following command:\nCOMMAND\n` block
to stderr without changing the original status if that best-effort write
fails. The bullet header and command each begin at column zero with no
intervening blank line. With color enabled, the complete header has the same
bold-green lifecycle role as `• Compacted`, and the ANSI reset precedes the
header newline so the command line begins directly with uncolored command
bytes. The command selects the exact session ID and includes --dotdir only when
the directory differs from the default by path and filesystem identity. Saved
launch options and model/provider/effort preferences supply the remaining state.
Disabled IRC roles persist across changed configuration defaults. The command
contains neither prompts nor secret values.

SIGHUP and SIGTERM set signal-safe shutdown state, as does SIGINT outside the
interactive terminal handler. Idle and active provider/tool/network pumps
observe that state and unwind through common cleanup. Interactive Ctrl-C
preserves the visible composer line, appends `^C` and a newline, discards the
draft, and opens a clean prompt. Five consecutive presses within two seconds
request exit through durable cleanup, even while the engine is busy; other
input resets that sequence. Only an already-empty active
composer additionally interrupts the current turn through the normal durable
path. Empty Ctrl-D and terminal EOF request the same priority exit and interrupt
active work before cleanup; they do not wait for turn completion. One-shot
piped input still runs to completion. Uncatchable SIGKILL, power loss, and fatal
corruption cannot execute this path.

## IRC Runtime

The integrated nonblocking IRC runtime can own one bounded single-room server,
up to 16 outgoing endpoints, and distinct local agent/operator connections.
The server advertises its sole room, grants ordinary operator clients `+o`,
keeps bounded timestamped history, and supports the registration, room,
liveness, topic, mode, and chat subset needed by normal clients. Outgoing
connections join the advertised room and reconnect autonomously after socket
or protocol failure. Per-connection read/write bounds isolate malformed or
slow peers.

Every interactive process retains an IRC runtime even offline. `/server
start/stop`, `/connect` and `/disconnect` mutate its bounded effective role
specification during idle or active work; `-s`/`-c` initialize that same state.
Owners are stable allocations in an ordered pointer list. Hosting is primary
when present, otherwise the first configured outgoing endpoint is primary.
Removal joins only the affected owner, drains its published records before
freeing it, and reports discarded unsent bytes. Accepted model input belongs
to the session and is not discarded with sockets. Public history is retained;
new hosting receives only that endpoint/room's public history.

Requests freeze networking capabilities and a routing revision at construction.
Changing destinations never rewrites a request, interrupts a provider or changes
the interpretation of accompanying managed-command continuations. Stale
`irc_send`/`irc_topic` calls get individual not-performed results; `irc_state`
reads current state, including offline. Real changes (including remove/re-add
and a changed advertised room) advance the revision; no-ops and same-room
reconnects do not. Topology/nick snapshots contain state only, not pending room
history that would prematurely admit background input. Goal/queue priority and
read-only restrictions remain independent of connectivity and selected view.

First join produces a user-role snapshot of topic, members/operator flags, and
bounded history before the first networked model response. Every successful
manual or automatic compaction appends another fresh snapshot before the next
provider response. Direct messages are deliberately excluded from model
control; only traffic for the advertised room participates.

## Provider

The provider layer targets the Responses API over HTTP/SSE. Ordered named
provider sections independently configure base URLs, credential environment
variables, timeouts, counting, and compaction. Turns route through the durable
provider/model/effort session selection. Authenticated `GET /v1/models`
discovery preserves provider model, reasoning-variant order, and optional
capacity metadata in the local catalog; Codex routes use their dedicated
catalog shape. Capacity is source-bound to the configured URL and protocol,
while typed model identifiers are not checked against the catalog.

SSE framing and JSON records share the existing 64 MiB wire budget. A terminal
snapshot can include complete reasoning ciphertext or repeated public output
larger than 1 MiB. The Responses consumer retains its 8 MiB graph and per-item
bounds, validates completion, and reconciles repeated items before tool dispatch.

The common provider request setup explicitly selects HTTP/1.1, including HTTPS
Responses, count/compact, catalog and media requests. Every exchange creates its
own curl multi handle and connection; there is no shared HTTP/2 multiplexing to
retain. Avoiding HTTP/2 prevents gateway stream resets from discarding long
Responses requests. A provider's `DOTDIR/ca/NAME.pem` supplies persistent CA trust
when SSL_CERT_FILE is unset. Configuration snapshots retain its path, including
background compaction and realtime owners; each request reads the bundle.
Missing bundles use normal roots, while invalid bundles fail closed. Bundled curl
keeps mbedTLS TLS 1.3 ticket notifications internal during blocked uploads, avoiding
a retry that sends the same TLS record twice. The shared source overlay applies
this patch to every bundled target. TLS
verification, cancellation and the existing retry
admission rules remain unchanged. The HTTPS fixture offers HTTP/2 first and
resets those streams, verifying HTTP/1.1 completion, TLS trust rejection and no
replay after partial output.

Hosted web search is exposed as a Responses request tool. There is no separate
helper binary for web search.
The active turn's provider URL selects `openrouter:web_search` for the exact
`openrouter.ai` hostname (case-insensitive, optional DNS dot/port); other hosts
use `web_search`. Arbitrary provider labels, model IDs, paths, userinfo, and
lookalike/subdomain hosts do not select OpenRouter. The same selection applies
to semantic, request, and count projections and to ordinary and `/ro` turns.
No search configuration or new local function is introduced. Hosted output
remains provider-owned; local function dispatch stays restricted as before.
Bounded search evidence (the action and query, terminal status, and retained
sources) is retained for display as tool rows in the rollout, live and on
resume; it never enters the local call graph, dispatcher, or model context.
The same hostname identity recognizes OpenRouter's absent optional token-count
route (404) in automatic counting; strict counting still fails, and generic
404/authentication failures remain errors. HTTP response status comes from
libcurl rather than depending on a reason phrase in the status line.
An unlabelled SSE `[DONE]` sentinel is accepted only after a valid Responses
terminal event; it cannot complete an otherwise unfinished response.
SSE comments and the subscription-usage trailer remain accepted. Structured
`keepalive` events are ignored before, during and after a response, following
JSON-object and SSE/JSON type validation. They do not mutate output or retry state.
Duplicate terminal events and other response events after completion remain errors.
On a partial-file, receive or timeout error after terminal completion, the provider
finishes SSE parsing and validates the response graph before accepting success.
This preserves completed work when an intermediary omits the HTTP terminator,
while retaining errors for partial trailers and inconsistent output. Before
completion, private reasoning alone permits the existing bounded transport retry;
the next attempt resets all reasoning state. Public output, local/hosted tools,
unknown activity and partial SSE records still prohibit exact request replay.
Disconnect diagnostics include attempt duration and the observed progress class.

When a goal is active, context projection appends the current durable wording
and controller rules after replay and compaction. It also exposes the strict
`update_goal` function for rewrite, completion, or blocking. A bounded process
summary follows the goal controller; live handles do not narrow the catalog.
Active-prefix compaction retains that summary outside the summarized history
and never splits an unresolved call/result group.

## Tools

The first-party tool surface is deliberately small:

- `exec_command` for shell commands, including yielded long-running processes.
- `write_stdin` for waiting on, interacting with, or explicitly terminating a
  yielded process.
- `read_tool_output` for bounded paging over a command's journaled stdout or
  stderr without rerunning it.
- `set_command_shell` for durable session selection of the executable used by
  later commands.
- `apply_patch` for strict file edits using the patch grammar.
- `update_goal` while a persistent goal is active.
- `irc_send`, `irc_state`, `irc_nick`, `irc_topic`, `irc_connect`, `irc_host`
  and `irc_disconnect` for room networking; `irc_sleep` controls model admission
  and `irc_compact` asynchronously summarizes IRC context.

Provider credentials and configured secret environment variables are removed
from child tool environments or redacted before output is persisted or shown.
`exec_command.timeout_ms` is nullable: the built-in default is no foreground
handoff deadline, and the model supplies a positive millisecond value only
when the particular command should be returned to it if still running.
`[tool] default_timeout_ms` may impose an operator-configured fallback,
including `0` for no automatic handoff.
`[tool] max_timeout_ms` is the operator-selected ceiling for positive
timeouts; the same value is advertised in the model-facing tool schema and
enforced by the runtime instead of a separate fixed policy ceiling.

Every command uses the managed-process path even when it normally completes
in the first tool call. If its timeout expires, or urgent interactive steering or an
IRC mention arrives, valid calls already emitted in the accepted provider
response still cross their durable admission boundary. The admission wave then
returns live command handles immediately and continues those commands in the
background; short adapters retain their actual result. The next model cycle
receives the elapsed-timeout notice or coalesced urgent input plus the exact
`write_stdin` continuation; it may react immediately, wait for completion,
interact, or explicitly terminate the process. Steering never changes an
otherwise admissible call to `not_run`, and timeout/steering handoff never
signals or kills a command. Explicit user interruption and required turn/session
closure retain their existing cancellation behavior.

Tool stdout and stderr are redacted and retained as bounded `process_output`
chunks in the existing session journal, without a capture cutoff. Results
reference contiguous per-stream ranges; successive polls return only newly
collected output. RAM staging is bounded and I/O service rotates among jobs.
The app owns journal writes, and the UI owns all display. `exec_command`,
`write_stdin` and `read_tool_output` share one output-limit selector.
`max_output_approx_tokens` and its `max_output_tokens` alias use learned text
density, with four bytes per estimated token until calibration is available.
`max_output_bytes` selects bytes directly. Supplying multiple limit fields is
rejected, including null values. Omission or null uses the configured ceiling;
positive requests are clamped to it with requested/applied feedback.

Configuration accepts `tool_output_approx_tokens` globally and per model, with
`[tool] max_output_tokens` as its alias. Token ceilings are converted at turn
admission using the selected model's calibration and retained as byte snapshots
through execution and resume. Explicit `tool_output_bytes` stays byte-valued
(6000 by default). Conversion rounds budgets down, permits at least one byte for
a positive token request, and saturates at the supported byte maximum. Later
calibration can refine per-call token requests within the admitted ceiling.
Provider-native token limits retain their native units.

The resolved byte value is recorded in each durable result so replay is
independent of later configuration. Model-context projection preserves a
valid-UTF-8 head and tail plus digest/provenance within the retained byte budget.
The durable JSON result field `max_output_tokens` retains its historical byte
meaning, and the native binary result layout is unchanged. The legacy `[tool]`
`max_output_bytes` key aliases presentation-only `display_output_bytes`;
duplicate configuration aliases are rejected. Existing configurations that used
`[tool] max_output_tokens` for bytes should use `tool_output_bytes`. The former
`default_max_output_tokens` configuration key is removed.
`[tool] display_output_bytes` is presentation-only: it limits the number of
output bytes shown for each tool call. At level 3 and above, `0`
(the default) shows the complete retained result; level 2 also applies its
512-character preview budget, and levels 0/1 show no output body.
The renderer streams the referenced journal chunks rather than retaining the
whole body in memory. Display limits never truncate the durable journal or change
the independently bounded model-context projection.
`read_tool_output` uses the result's durable handle, stream and byte offset to
read bounded pages from those same chunks. A per-session cache holds at most the
effective `output_cache_bytes`; eviction and resume reload from the journal.
Binary pages are base64-encoded, UTF-8 pages retain exact redacted bytes, and
unknown ranges fail without synthesizing or rerunning work.

The effective execution policy combines `[tool]` defaults with per-model-limit
overrides for yield, wait, timeout, parallelism, result size and output-cache
size. It is frozen into turn state and projected with the full tool catalog even
while commands are live. The schema and runtime share the same configured
32-bit wait/timeout maxima. Input service, steering and process collection stay
responsive during long waits.

## Rendering

Networked interactive output is a timestamped scrolling chat transcript. All
verbosity levels show every actual room message, including the local model's
own sends, and retained room history. Private model speech and tool internals
stay in rollout. One process-local level is the exact `-v` count or `/verbose N`;
configuration reloads never replace it. Level 1 adds compact generic tool start
and outcome rows without output; both rows carry the same short call reference
in the same column. Level 2 adds 1,024 argument / 512 output
character previews; level 3 has full retained tools. One dim `[…]` marks
display content cut or hidden by the current level, display-only with complete
output retained in the durable journal.
Levels 4/5/6 add live runtime/durable, redacted protocol and transport diagnostics
only in visible rollout. Unseen conversation, tool and IRC records use durable
event references and current presentation policy; raising the level does not
replay visited content. All modes share this ladder. Only explicit `irc_send`
publishes model speech to the room.

Committed compaction and goal set/clear milestones are terse bullet-prefixed
semantic rollout records even at verbosity 0. Networked chat queues them for
exact-once rollout catch-up; ordinary rollout displays them immediately.
Durable-event verbosity may add event identity without changing the baseline
wording.

One semantic 16-color foreground palette serves networked and ordinary modes.
`auto` emits attributes only on terminals and honors `NO_COLOR`; `always` and
`never` are explicit overrides. Escape sequences are presentation-only and
never enter durable events, model input, or IRC frames. Successfully installed
lifecycle milestones use a dedicated bold-green role.

The public-item renderer incrementally recognizes a bounded Markdown subset
across provider and UTF-8 delta boundaries. It shares the existing wrapping,
composer, and terminal-safety path; syntax-only prefixes may remain pending,
and an unfinished fitting word waits for whitespace or item completion. Long
words flush at bounded width/byte limits. Complete words and validated blocks
are painted without changing their durable source text.
Buffered assistant history and non-operator IRC model messages use the same
presentation, with fenced-code state isolated by endpoint and sender. Operator
messages and other IRC events remain literal. Markdown and color can be disabled
independently, and neither changes stored, provider, redirected, or IRC bytes.

## Media streaming boundary

The [persistent voice interface](voice-interface.md) defines concurrent spoken
control, agent-progress feedback and the required voice lifetime independently
of coding work. It also records the remaining singleton-delegation limitation.

Direct input admission records its typed attachment references in `input_received`
before preparation or provider activity. The pending input retains those references
through failure and resume; `turn_started` must carry the identical content.
The composer consumes admitted parts after journal commit, while later draft parts
remain unsent. Voice handoffs arm the existing queue through its durable
`future_queue_state` event; the voice owner does not execute coding work.

Voice resolves optional audio preferences against the selected provider. Native
Codex subscriptions and codex-lb use call creation, WebRTC media and a call-bound
sideband; public Realtime uses its API-key WebSocket session. `voice_rtc.c` wraps
libdatachannel and Opus. Its encoded queue handles packet reordering; the device
ring controls playback timing. Native PCM retains one playback identity across
sideband turn changes: RTC packets carry no transcript turn ID. Barge-in flushes
both media queues. The protocol drops subsequent media during user speech and
until fresh assistant turn metadata closes the interrupted reply's playback gate.
Native delegations enter the coding queue only
after their matching user turn has a finalized transcript. Captions use stable
turn identities, and barge-in clears queued playback before new output is admitted.
Provider credentials stay with the voice connection owner. Account, endpoint and
billing route are fixed for that connection.
Realtime maps the configured HTTP/HTTPS scheme to WS/WSS without a hostname
exception. The same explicit gateway route carries call creation and attachment;
TLS peer/hostname verification and redirect rejection remain enabled for HTTPS.
Plain HTTP is appropriate only on a trusted network or inside a secure tunnel.

`base64.c/h` encodes incrementally into a synchronous byte sink with no allocation,
files, JSON, process or device dependency. It retains at most two pending input
bytes and uses a 256-byte output block. Finalization supplies padding exactly
once; sink failure is sticky, so partial delivery cannot be silently replayed.
`base.c` uses this encoder for existing whole-buffer callers. The desktop retained
asset reader verifies the digest while feeding 3 KiB blocks into the encoder;
failed reads roll back the private result buffer before it becomes request data.

Image projection no longer holds the whole raw image alongside its encoding,
but the desktop JSON/request layer still materializes data URLs. This is not
bounded-memory live transport yet. Future ESP32 live audio **and video** must use
bounded capture/transport buffers independently of recording duration, without
a shell, document stack, filesystem journal, or desktop UI. Large flash does not
relax peak RAM limits. No firmware port or device qualification is claimed.
Desktop conversion is a separate boundary; capture requires explicit activation
and visible mute/stop. Default desktop releases remain fully linked/enabled;
custom exclusions must not change that default.

### Terminal downloads

`/send PATH` and `send_file {path}` use the same acknowledged UI/controlling-
TTY lease and wire codec as uploads. The native sender opens one regular file
without following symlinks; an accepted asset is resolved and verified through
session media lookup. The open descriptor is streamed, without copying the
source into an attachment or inheriting attachment-size limits. Protocol 1 uses
Base64/zlib DATA blocks, acknowledged sizes, MD5 and final EXIT. The durable tool
result contains completion status, never wire file bytes or an inferred client
save path. Client cancellation and malformed acknowledgements fail factually.

Ordinary terminals use temporary alternate-screen ownership and a paired cursor
restore/clear before releasing the lease. Failed/cancelled transfers honor the
client's 500 ms server-exit quiet interval before repainting, so its error drain
does not swallow the UI. A nonempty STY (not the TERM capability string)
identifies GNU screen; outgoing wire bytes use bounded 128-byte DCS passthrough
chunks, keeping frames out of its virtual display and scrollback. In screen,
1 KiB DATA blocks avoid long input bursts that exceed its pasted-input capacity.
These are in-band transfers; there is no helper executable, listener or network
connection outside the terminal chain. Screen settings are never modified.

Remote tmux transfer output uses the current attachment's server and pane to
select one writable client tty. Checked title envelopes separate transfer data
from concurrent pane output, with 8 KiB frames negotiated over byte streams and
120-byte frames retained for stock Mosh. Input modes and workstation probes use
the same route; display output and tmux options retain their normal behavior.
See remote-terminal.md for endpoint selection, compatibility and qualification.

### Bounded document helper memory

macOS reserves a virtual map larger than the document memory budget before helper
startup. Its DATA/AS rlimits reject that budget against the existing map. The
bounded child runner therefore checks physical footprint, including compressed
pages, at each polling checkpoint, with waits capped at 50ms. It validates child
wait ownership and successful exec before checking the helper's memory. Temporary
process disappearance during exec/exit is retried after rechecking wait ownership;
other query errors or excess memory fail the conversion. Normal commands keep
their existing limits. A disposable linked Office worker runs the same check
in a process-lifetime thread, which also covers direct invocation and parent loss.
The thread starts after environment replacement and reads no importer state.
Memory can overshoot between samples. CPU/elapsed, file/output, privacy and package
checks retain their own enforcement; other platforms retain native memory limits.
