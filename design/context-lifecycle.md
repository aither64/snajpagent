<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Context lifecycle

This is the common contract for active context, compaction, checkpoint recovery,
request accounting and original-history navigation. `architecture.md` describes
component ownership; `goals.md` owns goal lifecycle; `interactive-io.md` owns
terminal interaction. Those surfaces must use the transitions defined here.
Implementation and test reconciliation is in progress; this design is not a
claim that every existing path already satisfies it. [Binary session storage](session-storage.md)
defines the native layout, paired replacement checkpoints, indexes and grouped I/O.
Current source creates native sessions. Embedded checkpoints and JSONL record
navigation described here apply to retained legacy sessions.

## Requirements

Durable journal length and lifetime event count have no application quota.
Per-record bounds, checked signed 64-bit positions/sequences and atomic append
recovery remain enforced. A checkpoint beyond 2 GiB is a valid recovery boundary;
routine reopen reads that boundary and its suffix, not the lifetime prefix.

1. Continue from retained state. Normal requests and indexed resume use the
   materialized view plus new events, not repeated reconstruction of the entire
   journal. A successful compaction replaces its covered prefix exactly once.
2. Keep one durable source of truth. Original input, admitted corrections,
   completed outputs, tool effects and goal lineage remain in the append-only
   journal. Summaries and host reminders neither create input nor grant authority.
3. Use one checkpoint concept: a committed state at a known journal boundary,
   with sufficient information to interpret the uncovered suffix. Compaction
   changes the model view in that state; it does not create another state store.
4. Preserve current work through compaction, retries and model changes: exact
   active input, admitted steering and its timing, read-only restrictions, goal
   state, queued work, current room identity, pending tool calls, completed
   results and unsettled command ownership. Never execute a completed call again
   because its transcript left the automatic context.
5. Compact only complete admissible groups. A cut cannot strand a call/result,
   move past unadmitted steering, swallow an unconsumed room event, or confuse
   another turn with the current one. Repeated cuts in one long turn must work
   live and after reopening when the original turn-start event is already covered.
   Pending steering, IRC reply reminders and output corrections share that
   boundary: admission alone does not let a summary consume them. Preserve a
   correction's preceding public output; validate the captured input snapshot
   when building the next response rather than the compaction source.
6. Keep successful summaries unless there is an explicit reason they cannot be
   used. An initial over-budget measurement is not permission to discard a
   later successful, fitting compacted request.
7. Enforce the selected model's actual capacity. Exact counts, provider usage,
   conservative media bounds, statistical estimates and byte sizes have distinct
   meanings. A byte size is never displayed or persisted as measured tokens.
   An upper bound above the capacity does not prove actual overflow. It cannot
   trigger token-budget compaction or discard a successful summary. Without an
   exact count, use compatible provider measurements for proactive decisions and
   the existing provider-rejection recovery path for actual overflow. Native
   image/body byte limits remain independent, enforced transport constraints.
   Explicit policy categories take precedence over capacity codes and aliases.
   Preserve them during error normalization and keep the failure on the existing
   policy path; context reduction must not reclassify a policy rejection.
8. Present consistent context information while working and at idle. The prompt
   and `/status` use the same observation validity and selected-capacity rules;
   issuing a command must not be necessary to refresh them. `/context` reports
   when a compatible prior input measurement reaches an active limit. Its advice
   leaves the next request's accounting authoritative, including an exact count
   that fits and requires no compaction.
9. Preserve active goals across every error. Recovery must perform a real paced,
   interruptible attempt, rather than repeatedly reporting a permanently latched
   failure. Error budgets govern attempts, not goal lifecycle decisions.
10. Make original history navigable by the model in bounded pages, including raw
    substantive input, goal revisions and retained command output. A summary is
    an aid to navigation, not the only remaining copy. Expose truthful cursors,
    truncation and missing-data diagnostics; never claim exhaustion because a
    page could not fit. Provider-private continuation is not model-readable
    history and must not crowd out the useful record.
11. Keep durable state, execution state and presentation failure distinct. A
    failed display does not undo a committed event, authorize tool replay, or
    prove that a submitted line exceeded its input limit.
12. Test interactions and failure paths with the existing unit/CLI/PTY/tmux
    fixtures. A current executable and an older running process are different
    artifacts; installation must not alter the latter's open executable or state.

## Temporary project work

`work_context` enter/leave and `cd` prepare instructions, skills and cwd together
before committing one context-change event. A visit adds a role/task brief and an
original return point to session state. It remains subordinate to the ongoing
assignment, including document-based work without a native goal. Navigation keeps
the role; a direct switch replaces it; leave retires visit bindings and restores
the parent return point. Running commands retain their spawn cwd.

Journal replay, checkpoints and current provider projection carry this state
independently of conversational summaries. Parent task bindings and current visit
bindings have distinct lifetimes. See [project roles and skills](skills.md) for
lookup, atomic failure and reuse contracts.

## One state and its derived views

The session journal is authoritative. A checkpoint captures reducer state and
provider-view state at the same verified journal boundary, including deferred
input, call pairing and the bounded event seam needed to extend that view. Native
storage pairs core and provider checkpoint images; legacy JSONL embeds an indexed
`session_checkpoint` record. The journal suffix advances that state through the
same interpreter used live. Checkpoint creation preserves conversation meaning
and goal state.
The cache, checkpoint encoding and request projection are representations of
that state, not competing owners of it.

The provider cache holds the event suffix after the separately installed rebase
or compaction prefix. Translate recovery-notice indexes between that suffix and
the complete request, and retain the retry count and index in its checkpoint.
Older views without these cursor fields rebuild from their retained event seam.
Repeated preparation and reopening must agree with a fresh projection of the
same events, including after another recovery event.

A binding change that reconstructs encrypted history can select an earlier
compaction boundary. Retain the newly uncovered original events before accepting
that cut. Archive restoration ignores historical trim operations and applies the
current coverage boundary only after replay. Resumed older caches verify missing
sequence ranges once; only omitted checkpoint records can explain a gap. A
missing semantic event triggers source restoration before live projection. The
live cache remembers verified coverage and advances with commits, preserving the
journal-free normal request path.


There are two explicit ways to change coverage in that state:

- **Compaction completion:** a validated summary with source boundary, predecessor
  and continuation scope replaces the covered prefix. The uncovered suffix is
  retained. Native opaque items remain byte-for-byte provider data.
- **Recovery rebase:** an explicitly recorded summary-less boundary retains exact
  current input and controller state and supplies navigation to the older record.
  This is lossy automatic-context recovery, not successful summarization. It must
  be distinguishable in both diagnostics and tests.

A goal turn's final answer is a continuation boundary, not a storage checkpoint
or compaction. Describe it as a *goal continuation boundary* when distinguishing
these operations. Native storage publishes paired replacement checkpoint images
and journal indexes under the binary storage contract. Legacy JSONL retains its
embedded checkpoint layout.

### Durable transaction

Validate and stage the reducer transition, append its canonical event, then adopt
it. An append failure leaves the old live state intact. Cache update follows the
durable commit; its failure cannot retroactively uncommit an event. Stop new
admissions until a failed derived view is reconciled from the same trusted
boundary. Treat a damaged indexed checkpoint as an error, not permission for an
unbounded fallback scan. Legacy journals may need their documented one-time
initial scan before an indexed checkpoint exists.

Distinguish a lost source-cache append from an interrupted derived-view update.
The latter keeps its complete retained event seam and marks the view for rebuilding;
it must not latch a permanent invalid-checkpoint error. Checkpoints preserve that
rebuild disposition so reopening cannot apply pending events twice. Keep the old
source-bearing cache until a complete, cancellation-aware replacement is ready.
A source-cache append failure instead requires recovery from a trusted durable
checkpoint and suffix; clearing its invalid flag would conceal a missing event.
Use the restart path's checkpoint reader without replacing current controller or
process-owner state. Reconstruct from original history only when no provider-view
checkpoint has been established yet. A restored view stages suffix records in an
independently owned list: interruption or allocation failure must leave its saved
checkpoint document unchanged for the next attempt.
Normal requests and compaction acquire this source through the same recovery
path. Initial capture without a saved provider view produces a rebuildable cache
that either caller can reuse, including across checkpoint/reopen before a normal
request has materialized its derived view.

A checkpoint restore must retain input timestamps, deferred IRC/steering,
call/result identities, coverage boundaries, scope, accounting provenance and
process ownership facts. A dead process owner is reported as lost/unknown; a
restored record cannot recreate an operating-system process or a successful exit.

## Request preparation

All ordinary, manual, proactive, hard-budget, rejected-request, resumed and
model-switched paths share this order:

1. Resolve the selected provider/model/effort, credential continuation scope,
   capacity and current instructions. Admit eligible input once, with its
   original receipt time and first-admission time.
2. Build one canonical item sequence: fixed instructions, compatible retained
   summary, uncovered complete transcript groups, then current host facts.
   Create/count/accounting envelopes refer to those same items and tool shapes.
   An unavailable saved cwd automatically falls back to the home directory before
   startup discovery or response preparation. POSIX availability checks run in a
   child with a one-second deadline; the child is killed and reaped before return.
   The existing working-context event durably records the change, clears the
   temporary visit and its skill bindings, and refreshes instructions from home.
   Global and explicit instruction pointers, goals and running command directories
   remain intact. The same event retains the failure reason for a current host
   notice naming the old/new cwd and preserved state. Existing working-context
   checkpoint custody restores that notice across resume and compaction; explicit
   navigation clears it. Subsequent requests and resumes use home without probing
   the abandoned path. Explicit documentation roots and instruction files still
   require successful discovery.
3. Measure or classify the outgoing request under that exact binding. Freeze its
   hashes, capacity provenance and current host snapshot for the response attempt.
4. If reduction is required, compact a bounded complete prefix and rebuild and
   remeasure. Every successful chunk must advance source coverage. Keep its
   summary even if a later chunk fails. Repeated source/request hashes or absent
   complete prefixes demonstrate no progress; arbitrary event counts do not.
   Within one compaction, exact-count overflow or a capacity rejection reduces
   the source budget strictly. Continue while it decreases; a zero or unchanged
   budget terminates fitting. This is independent of the owning turn's retry
   policy and preserves smaller prefixes beyond a fixed number of reductions.
5. Allow one bounded hard-budget compact before a provider response. Remeasure
   the rebuilt request; if it remains over the window, try one explicit minimal
   recovery projection. A fitting summary takes precedence over that fallback.
   An unchanged minimal request that still cannot fit fails this attempt; it
   must not oscillate between old full context and empty rebases. Fresh durable
   model/tool progress starts a new preparation episode.
6. Commit a selected rebase only for the actual projected recovery attempt, then
   commit `response_started` before network I/O. This records an attempt, not
   provider acceptance or success. A rejected or interrupted compact operation
   never records `compaction_completed`.
   A deferred control interrupting pre-response compaction returns to preparation:
   apply the control at the safe boundary, retain prior context and remeasure under
   the resulting settings. User cancellation still ends the turn.
7. A successful complete response advances history and resets consecutive
   preparation failure/progress guards. Failed responses retain already committed
   public output and completed effects without admitting proposed calls.

A transient transport error, policy rejection or generic decoder error is not
by itself evidence of context overflow. Only its classified cause may choose a
capacity transition. Active-goal retry pacing is separate from this finite
per-attempt preparation algorithm. Existing policy-stop and process-finalization
rules remain intact.

### Binding changes and opaque state

Ordinary conversation and local call/result pairing are portable. Private
reasoning, upstream IDs and native encrypted compact items are replayable only
under their recorded compatible binding. Portable summary text retains its
coverage on a binding change. When a summary requires incompatible encrypted
state, restore the original archived conversation and explicitly identify that
restoration in the request. Retained user messages beside ciphertext are not a
complete portable summary. Original history preserves the covered facts; ordinary
exact-count and request-body checks govern its potentially larger projection.
Foreign encrypted items stay out of the request. The target binding owns any new
summarization/counting; switching never returns to an old provider to reconstruct
context. A new summary with an earlier coverage boundary retains all newly
uncovered groups, including across checkpoint restore.

### Automatic input and repetition

The common request builder owns automatic input for ordinary responses, retries,
resume and compaction. Keep stable instructions and retained conversation as a
cacheable prefix. Each request contains one projection of each admitted event;
the same retained prefix can be submitted again to a stateless provider.
Never manufacture additional conversation copies from transport bookkeeping.

| Producer | Model projection and lifetime |
| --- | --- |
| Harness, project instructions, rules and tool catalog | Fixed policy prefix and current schemas; topology changes can change available tools. |
| Operator, voice and timer input | Exact admitted input with one typed timing record. Immediate steering uses `kind=steer`; its policy lives in the harness. |
| IRC input | Coalesced complete events with source identity. Background input batches for 100 ms while idle; mentions use the urgent path. Distinct identical messages remain distinct. |
| Model output and tools | Successful response items and paired results, with command excerpts under the configured output budget. Full bytes remain journal-backed and pageable. |
| IRC send receipts | One short-wait batch result; failures, uncertainty and actual server rewrites remain explicit. Ordinary outgoing transport transitions do not become fresh admissions. |
| Room snapshots | Current topic, members, aliases and routing state; message/receipt bodies stay with admissions and history. |
| Host facts | Changes to display, work note, banner, goal, reply targets and process state. Unchanged facts stay in the retained prefix. |
| Recovery | One coalesced notice with count, last failure class and elapsed time; completed effects remain paired. |
| Reply/output correction | A bounded current-turn correction, under the existing reminder/recovery rules. No repeated original message body. |
| Compaction | A summary or compatible native output plus uncovered groups. Current host facts are restored once after coverage replaces their previous copy. |
| Explicit history/state tools | Bounded pages or maintained state requested by the model; no opaque provider continuation in readable history. |

Durable `response_started` host snapshots remain complete. Replay and live request
projection compare individual host-owned facts with the preceding full snapshot,
then append only changed facts in one group. Goal wording is separate from goal
status. Absence is explicit for a cleared work note, banner, reply list or process
set, so an earlier value cannot remain current merely because it was omitted.
Unsettled commands supply handles, state, unread bytes and stdin counts; their
stable command/workdir identities are separate facts retained once, including
after compaction covers the originating call. Counter updates retain those
identities without recopying their command text. This comparison
never deduplicates arbitrary user or IRC text.

Checkpoint restore rebuilds the derived view from its retained seam through the
same interpreter. Older full snapshots get the same fact projection. Legacy
automatic IRC snapshots with a transport `history:` section retain only their
state section. Original durable records and operator views keep all events.
Newly changed facts and explicit model-requested history pages may legitimately
contain revised or previously seen content; their source and purpose stay clear.

## Compaction transaction and boundaries

Source selection uses the materialized view and retained validated seam. Select
complete response/tool-result groups, preserving the exact covered end independently
of any small source overlap. Overlap is source material, not a backward movement
of the committed coverage cursor. Boundary identity comes from validated turn
state even when the original `turn_started` is outside the seam. Pending steering
and unconsumed referenced room events remain outside coverage until admitted.

Native compact and Responses-summary adapters produce the same validated
completion transition. Native output is opaque continuation, not parseable prose.
A fallback summary is explicitly summary data, not a newly authoritative user
instruction. Source selection starts from the compact request's wire bound;
an exact count or provider capacity rejection can require smaller complete groups.
Byte/token ratios neither shorten that source nor schedule an additional summary
request. Adopt the validated output and apply measured capacity checks when
building the next response request.

Manual controls remain pending when no safe prefix exists and are revisited at
a safe boundary. Cancel/failure clears only the current attempt and leaves the
last committed context available. Completion clears consecutive failure state,
including callers that do not request an output flag. Active goals continue real
attempts after errors; ordinary turn bounds remain explicitly reported and reset
by new input or an explicit retry command.

## Accounting and presentation

An observation identifies its provider source, model, effort, covered context,
request hashes and measured token count. A measurement of a prior request is a
last-known input observation, not an exact count of unsubmitted later tool output.
The hard guard uses the current request's accounting, never just the displayed
percentage. A provider-reported lower ceiling remains scoped to its source/model.

The prompt has a process-local display projection, separate from `/status`'s
durable measured input observations. Compute its rounded-up percentage against
the effective hard input budget. A fresh unused session shows zero. Known capacity
uses the current request count or a marked estimate; unavailable capacity or a
failed display projection shows unknown. Completed input usage replaces the
input estimate; an exact preflight remains usable when the completed response
omits input usage. Known aggregate output usage replaces the output estimate and
already includes reasoning tokens. Without an aggregate output measurement,
retain known reasoning usage and estimate visible output; keep the meter marked
as estimated even with no visible output. A reported zero is known output usage.
Before completion, retained SSE text and argument bytes estimate output at four
bytes per token; unreported hidden reasoning is
accounted when provider usage arrives.

Compaction completion invalidates the prior display binding and measures the
adopted context through the same builder as a response request, allowing an idle
preview without request admission or checkpoint writes. Resume and selection/source
changes also rebuild a preview. Resolve its continuation scope from the selected
provider, upstream model and offline credential snapshot, using the ordinary
request binding. Successful configuration reload invalidates the old preview;
previewing never refreshes credentials or contacts the provider.
Anchor display estimates in completed input usage, or that response's exact
preflight when input usage is absent, with matching provider,
model, effort, source, compaction lineage and recorded continuation binding.
The idle builder adds a completed response's measured-output floor to the
anchor when the completion appends items to the reconstructed request. The
floor uses reported aggregate output when available, known reasoning
otherwise, and zero when both are absent. An estimated display can use
that output floor even when input usage and exact preflight are absent.
For missing aggregate output, retain the known input boundary before that
response's output items and estimate their visible bytes, excluding encrypted
payloads, alongside any known reasoning usage. With output-only usage, estimate
the request prefix separately and apply the same encrypted-byte exclusion. If
later user or tool items follow that response, the aggregate replaces only the
completed response span; those later items remain byte-estimated.
The live meter uses the measured floor even for a completion with no
reconstructed items. The journal retains the recorded usage. Reload and
resume preserve the input-usage or exact-preflight anchor under the same
binding.
An interrupted or failed response does not supply a new completed display anchor.
A changed account or API key falls back to the rebuilt request's visible-byte
estimate. The builder retains compatible usage and
its item boundary; newly projected conversation items add four bytes per token.
Replay the retained seam once after checkpoint restore to recover these derived
facts without changing stored formats. With no compatible usage, estimate visible
request bytes at four bytes per token, excluding opaque encrypted payloads.
The projection includes request overhead and uncovered history beside the summary;
the compact output count alone cannot represent the next full request. Display
estimates never update durable observations, counting capabilities, ceilings or
automatic-compaction decisions. Streaming callbacks update a byte counter and
repaint only changed percentages; they never rebuild context or make count requests.
The same separation applies when a binding change restores an archived prefix:
its byte size cannot establish token overflow before exact counting or a provider
capacity rejection. Wire-size overflow keeps its independent recovery path.
Summary completion and recovery rebases retain their existing invalidation of
measured anchors. Failed compaction preserves the current binding and measurements.

An exact outgoing count becomes durable at `response_started`; provider usage
may replace it at `response_completed`. Post-turn compaction reads this committed
measurement directly after the completed response's usage has been applied.
Provider ingress validates a reported total against known input plus known output
(aggregate output, otherwise reasoning). Fully known input and output must sum
to that total. Contradictions fail the response before tool admission; valid
partial usage leaves missing counters unknown. This additional check belongs to
the wire parser, preserving native and legacy historical usage decoding.
There is no `input_token_count` journal transition. Refresh at those real
transitions and at completed compaction/rebase.
Use the same binding/compaction matcher for measured admission, status annotation
and context-selection budget advice. Match the measurement's completed response
continuation scope to the selected provider credential binding. Resolve its
request identity from the existing retained event seam; a later response with
unknown input usage keeps the earlier measurement's scope. Input-only usage and
exact preflight retained through a completed response remain eligible under
that binding. This check adds no stored fields or credential refresh.
Display anchors include known output usage or estimate the unmeasured visible output.
Status may retain a historical observation for diagnostics, but must label it
ineligible rather than implying current occupancy.

Refresh presentation after committed observation, coverage or selected-identity
changes and when entering idle. Preserve the user's draft, terminal ownership,
input timestamp and immutable submitted-label history. Repainting the prefix must
not depend on a later status command or provider public text. Foreground commands
may hide the composer; its next visible frame must use current state.

## Model-driven history navigation

Use the existing history, goal and command-output tools, not raw journal dumps as
the normal recovery workflow. History pages identify session, sequence range,
ordering, truncation and exclusive next cursor. An event-type filter lets the
model retrieve original input/corrections without walking every output fragment.
Filtering preserves original event identity; it does not reinterpret old messages
as fresh instructions. Return meaningful event fields, omit private continuation
and summarize checkpoint metadata instead of embedding saved provider transcripts.

Use the journal's existing indexed boundaries and derived in-process cursors for
paging. Recent navigation must not reconstruct historical reducer state from the
beginning for each page. Deliberate old-history discovery may traverse older
segments, with cancellation and progress boundaries; it must report incompleteness
truthfully. Do not add a separate durable history index or silently truncate the
stored originals. Full retained command bytes remain pageable after settlement
and resume. Goal pages preserve creation identity, final/current status and
replacement links, even when paging older creations past newer revisions.

Retained-output cache replacement is transactional: a failed fill cannot attach
partial new bytes to the previous handle, offset or total. Corrupt/unreadable
history is not evidence that a handle has no output, and scans remain cancellable.
An unsettled process's journal cursor advances after collection; it covers only
the uncollected suffix, not the command's entire lifetime. Use that cursor only
when the requested byte offset is at or beyond the stream's collected boundary.
Older and settled ranges still require historical discovery; this cursor alone
does not make those lookups bounded.

Recent event pages walk the journal backwards from its verified live boundary.
Startup display history uses the same scan quantum. It collects recent public
turn events, then renders them chronologically; count zero reads no journal.
Completion counts describe shown turns, not a lifetime total obtained by replay.
A window beginning inside a turn labels the omitted prefix as display metadata,
never as invented user input. Older IRC references may remain unresolved when
outside the window. They remain recoverable from the original journal. Display
restoration is separate from authoritative IRC recovery: deduplication cursors,
pending admissions and reply obligations cannot be dropped to bound a preview.

Native history readers use verified commit batches and sequence indexes under
the binary storage contract. Legacy JSONL records use the existing envelope/digest
validator and link to the previous record. One derived in-memory position per
session avoids rediscovering the last page boundary; it is discarded on reopen
and is not another durable index.
An arbitrary older sequence is located by searching complete JSONL records by
their monotonic sequence, validating the inspected records. Unread older records
are not represented as checked. Malformed records or broken links remain errors;
sequence one must be at the physical beginning, not a self-consistent suffix
mistaken for complete history.

After locating a sequence boundary, bound each history page scan to 4 MiB of
visited records, allowing one complete record under the existing journal-record
limit. Boundary lookup additionally inspects logarithmically many records when
the in-memory cursor is unavailable. This bounds filtered search work even when
few events match; it is a paging quantum, not a storage or session quota.
Report scanned range, returned count, whether the beginning was
reached and the next exclusive sequence. A record that cannot fit the output
page stays eligible for the next request. Checkpoint details expose coverage
metadata, not embedded provider transcripts. Event filters preserve original
event identities and may return an empty but explicitly incomplete search page.

Zero-fitting-record pages are budget failures with a usable recovery instruction,
not successful empty/end-of-history responses. UTF-8 clipping and redaction apply
before presentation; large payload fields cannot consume all navigation metadata.

## Response and display boundaries

Provider stream indexes are identifiers in their own namespace, not counts of
items already received. Reconcile sparse/out-of-order stream identities and a
terminal output array by stable item identity while preserving order, kind,
content and call-ID checks. Unsupported/hosted/reasoning items cannot shift the
identity of a public message or executable function call. A successful terminal
response is required before calls become admissible. Failed-response snapshots
must obey the same identity rules without promoting proposed calls.

Public text is journaled before display. A renderer that buffers a split UTF-8
character, citation or markdown construct must budget both the pending fragment
and the new bytes. Overflow of that internal buffer is a presentation failure,
not an operator input-length error. The input poll path must preserve the origin
of a terminal failure rather than infer it only from `errno`. Regression tests
include every split point and prior buffered content, not only complete strings.

## Authoritative IRC checkpoint state

An IRC summary keeps its covered steering during active-turn conversation
compaction. Only a response projection supplies and validates a captured steering
snapshot; compaction uses the durable coverage and has no response snapshot.


The native IRC replay state has three distinct parts: per-endpoint/room stream
watermarks, current replay membership, and the bounded visible history ring.
The ring alone cannot restore the other two. In particular, a member's JOIN may
have left the ring while later messages and MODE/NICK transitions still depend
on its recorded operator status. A quiet endpoint's watermark can also outlive
every one of its visible messages.

Serialize those parts as typed data, separate from the human-readable room
snapshot. Validate a restored image into detached storage and replace the old
image only after every entry succeeds. Importing a shorter history ring keeps
the newest fitting records without reducing membership or deduplication state.
Sockets, connection attempts and uncommitted owner-thread events are outside
this serialized replay state.

The session checkpoint integration must capture committed IRC state at its
journal boundary, together with pending admissions and current reply obligations,
then apply only the uncovered suffix. The native replay codec is a prerequisite,
not by itself a replacement for the current application-level restore scan.
Legacy checkpoints without this state need explicit initialization; malformed
present state must fail rather than silently turn into an empty room.

Unconsumed IRC messages and notices remain journal-backed pending input even
when a plain IRC server supplies no catch-up stream identity. Stream watermarks
control duplicate suppression, not whether current conversation input survives
resume. Admission removes the exact saved event once; it cannot replay that
input merely because its original display buffer was lost.

Reply obligations belong to the input/turn that admitted them. Replay stages
pending-input obligations separately, promotes them at that input's
`turn_started`, and clears them when the canonical pending/active lifetime ends.
An older input, including one cancelled before a turn starts, cannot lend its
obligations to an unrelated current turn. Current-turn steering retains its
own obligations. The restored reply routes are published only after replay
succeeds.

## Reconciliation and acceptance

Use focused additions to the existing tests for these combinations, preserving
already obtained results for unchanged trees:

| Area | Required evidence |
| --- | --- |
| Checkpoint transaction | Failed append, truncated/corrupt tail, indexed restore, legacy initial scan; no ordinary full-journal read |
| Repeated compaction | Multiple groups in one long turn, trimmed start marker, live/cache/checkpoint reopen, suffix and steering preservation |
| Request preparation | Fitting summary retained; still-over-budget progress/fallback; exact-count rejection; native unavailable; interrupted/failing compaction |
| Scope change | Same-binding continuation retained, portable summary across model/provider change, opaque-only mismatch with explicit recovery |
| Accounting/UI | Pre/post-compact and rebase validity, prompt/status agreement, active tool cycles, idle/manual compact, hidden composer and later show |
| Retry lifecycle | More than eight failed compactions then recovery without new input or goal pause; ordinary bounded failure; cancellation remains actionable |
| Navigation | Useful filtered input history, no reasoning payloads, cursor continuity with new appends, old goal revisions, small page budget, UTF-8, corruption and cancellation |
| Tool/process safety | Completed effects retained, unsettled handles preserved during recoverable error, terminal ownership unchanged, output retrieval after resume |
| Streaming/display | Sparse indexes, reordered terminal reconciliation, conflicting IDs/kinds/content rejected, no calls from failure, fragmented citation and accurate failure origin |

A full fixture integration gate qualifies the combined changed tree. Source
history must distinguish design, tested correction and delivered artifact.
Rescue delivery uses the approved existing base with a development suffix,
atomic local installs of binary and matching manual, preserved rollback bytes,
and explicit version/digest checks after reconciling current integration and
installed tips. It does not restart live processes, alter journals, publish a
stable release or imply an upstream push.

## Protocol references

Checked September 27, 2026: OpenAI's official compaction guide describes opaque
compaction output; the official Python Responses stream accumulator maps provider
output indexes separately from its accumulated output list. These inform adapter
behavior, not guarantees about an unrecorded live failing payload.

- `https://developers.openai.com/api/docs/guides/compaction`
- `https://github.com/openai/openai-python/blob/main/src/openai/lib/streaming/responses/_responses.py`
