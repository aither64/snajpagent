<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Semantic owner transport, SV/1

The optional workspace module publishes `view.sock` beside a native POSIX
owner's `terminal.sock`. Both endpoints use private-directory, same-user peer
and inode-checked cleanup rules. The writer lock is borrowed; opening, probing
or closing either listener never closes a descriptor on its lock inode.
`WITH_VM=0` omits the semantic server and endpoint. Windows has no native-owner
endpoint. The terminal protocol remains SA/5.

The current backend provides observation, exclusive control, plain rollout
submission, receipts, cancellation, detach and normal owner shutdown. The
workspace frontend uses these capabilities for live attachment and prompt editing.
Local drafts and pending request identities are saved in private workspace snapshots
before submission; reconnect queries receipts without resending text. Pending
receipt queries repeat until resolved, and unknown outcomes require explicit recovery.
The owner retains revisioned rollout and operator-query drafts through controller changes.
The workspace reconciles owner and saved drafts using their last shared text
digest and owner identity; conflicts retain both copies for an explicit choice.
The backend also accepts typed commands and retains immutable command reports.
The frontend retains report buffers and hands terminal-required commands to a
bound classic attachment. Finite editor and transfer commands return after
completion; native /cat retains a report snapshot. Deferred-control reports
replay across reconnect, and their catalogue survives owner restart. The owner
accepts frozen private-query routes. Vim windows select separate rollout/query
buffers while sharing one transport and controller per session. Draft replies
are dispatched by exact route and receipts by request ID. Each buffer retains
its own editor, pending submission, conflict and originating-window identity.
Query history filters on stable connection/conversation IDs and local identity;
its send route remains pinned to the captured generation and nick.
Clients use only advertised capabilities. An owner without this endpoint
continues to offer its existing terminal attachment and best-effort history.

The optional `editor_feedback` control capability retains completion choices and
cancelled drafts without submitting input or changing model context. The shared
editor formats the choices or the visible prompt and draft followed by `^C`;
the controller queues the result behind an in-flight frame. The owner checks the
bound controller generation and writable conversation route, then records it
through the same presentation writer used by standalone input. Cancellation resets
the prompt clock. A disconnected transport does not retry feedback whose outcome
is unknown. Older owners keep their advertised controls.

## Framing and service

Classic attachment uses its existing nonblocking terminal writer after each
bounded poll wait, even when PTY write readiness is not reported. On macOS,
readiness can lag after the physical consumer drains queued history. A pending
frame retains its offset and existing stall deadline on EAGAIN; acknowledgement
covers only bytes actually written. Owner completion is distinct from physical
frontend delivery, including during active streamed controller handoff.

Classic terminal transport uses awake time for stalled writes, acknowledgements,
handshakes and attachment reservations. On macOS, CLOCK_MONOTONIC includes system sleep, while
mach_absolute_time excludes it. Session deadlines therefore use the existing Mach uptime
source on Apple targets; provider request deadlines and durable reminders keep their own
clock semantics.

Each frame has the existing eight-byte header shape: `SV`, version byte `1`,
frame type byte `1`, and a four-byte little-endian payload length. Payloads are
at most 16 KiB. Their first two little-endian u64 fields are the byte offset
and total serialized message length; remaining bytes carry JSON. Offsets start
at zero and are contiguous. The total stays identical across all fragments.
Messages are strict UTF-8 JSON objects with duplicate or unsupported fields
rejected. An unsupported route cannot silently become a rollout submission.

The message working-buffer bound is six times the existing 1 MiB input limit
plus one transport frame for metadata. It accommodates a fully escaped prompt;
the decoded prompt retains its existing limit. Each peer retains one outgoing
message. The server services one incoming or outgoing slice per peer per loop,
on the presentation thread. Input actions enter its existing heap-owned engine
queue, independently of the synchronous engine-to-presentation request slot.

Unfinished reads and stalled writes have independent five-second progress
deadlines. Handshakes and uncommitted reservations expire after fifteen seconds.
An idle, complete connection has no deadline. A malformed, stalled or lost
connection is removed without failing the owner. Its controller lease is released.
Interactive classic `--resume` offers a local confirmation after a busy response.
Confirmation retries SA/5 RESERVE with the one-byte payload 1; an empty RESERVE
still refuses occupied terminals. The relay retires the old classic peer and
publishes DETACH before the new generation enters the existing repaint/bind
barrier. It preserves the private PTY, owner and draft, and refuses replacement
while admitted input is draining or a workspace holds the controller lease.
Older owners reject the extended request without changing their attachment.
The workspace waits up to five seconds for a draft acknowledgement after the
request finishes sending, retaining its local copy on connection loss.

## Messages

All message names below are the JSON `type` value. A new client sends
`{"type":"hello","version":1}`. `capabilities` supplies `version`, the full
`session` ID, a random live-owner `instance` ID and `features`.
The implemented features are `observe`, `control`, `submit`, `cancel`, `quit`,
`detach`, `receipts`, `drafts`, `commands`, `queue`, `send`, `terminal_commands`, `reports`,
`irc_queries`, `irc_channels`, `irc_connections`, `editor_feedback` and
`fallback_daybreak`, `steer`, `cancel_turn`, `pause_active_goals` and `select_primary`.
Owners that support protected live text advertise `direct_tail`.

After hello, `state` messages contain a `state` object with committed `seq`,
byte `end`, `sha256`, journal `schema`, `active`, and the next-turn `provider`,
`model`, `effort` and `service_tier` (empty for the provider default). `queries`
contains compact rows with `route`, `endpoint` and per-identity connection status
in `connected`. Message bodies remain in the journal. Publication follows owner admission. Registration and
snapshot selection run on the same presentation thread as state publication.
Pending state is coalesced; a slow observer reads the complete intervening
range from the journal. Observation never reserves a controller or changes
the classic session list's attachment status.
The frontend accepts session schemas 2, 3 and 4 and validates offset/sequence correspondence
and the digest before using a state boundary. Within one live owner connection,
offsets and sequences advance together; an unchanged boundary retains its digest.
Malformed or regressing state closes that connection and preserves local drafts.
Read-only history opens an observer and shares it between split views. Committed
bounds and previously displayed bounds are separate, so a coalesced state update
still causes the history reader to return its new page.

Managed applications use these committed coordinates with the
[private history helper](history-helper.md) to read canonical transcript pages.

An owner advertising `fallback_daybreak` may include an object of that name in
its state. It contains `turn_id`, a nullable `response_id`, `status`, and a nullable
`program` (`daybreak_blue` or `daybreak_red`). Status is `checking`, `unavailable`,
`requested`, `accepted`, `failed` or `interrupted`. An ID assigned before request
admission may have no corresponding response record. A program appears once
the account catalog confirms the choice. Accepted means the provider completed
an actionable response to the request carrying that option. Serving treatment
requires evidence from the provider. The latest observation survives a client
reconnect to the same owner. The next turn clears it and a restarted owner
publishes ordinary journal state. The journal retains the existing fallback,
response lifecycle and wire digest without storing this observation.

| Request | Response and effect |
| --- | --- |
| `reserve` | `reserved` with a `generation`, or `error`. Uses the same exclusive reservation as the classic terminal. |
| `commit` with `generation` | `bound` with that generation. The client may then submit input. Classic STATUS now reports attached. |
| `submit` with `generation`, 32-character lowercase hexadecimal `id`, and `text` | `result` with that ID and `pending`, followed by `committed` or `rejected`. Input without `route` addresses the rollout, including when the previous terminal showed IRC. A query route addresses that exact operator conversation. Active work uses existing steering/queue admission. Slash commands use the separate `command` exchange; `/ro` retains the ordinary read-only prompt syntax. |
| `direct_tail` with `session`, `instance`, and `watermark` | With the optional `direct_tail` capability, read the current protected direct prompt and eligible committed reply preview. The peer can remain passive. |
| `irc_read` with `session`, `instance`, `watermark`, `route`, and `before` | With the optional `irc_read` capability, read one protected page for the current channel or query. The peer can remain passive. |
| `submit_direct` with `generation`, `id`, `session`, `instance`, `watermark`, `text`, and optional `protected_direct_revision` | With the optional `submit_direct` capability, accept one plain rollout input only if the named owner is idle at the specified journal boundary. A guarded request also requires the exact protected-history and settings observation. |
| `prepare_shutdown` with `generation`, `id`, `session`, `instance`, and `watermark` | With the optional `prepare_shutdown` capability, seal a fully idle managed owner at the exact durable journal boundary. The owner retains passive state and receipt lookup until its supervisor stops it. |
| `snapshot_ready` with `session`, `instance` and `watermark` | With the optional `snapshot_ready` capability, passively confirm that the managed owner is fully idle at the exact source boundary. |
| `drain_update` with `generation`, `session`, `instance` and `operation_id` | With `update_drain_v1`, hold new turn admission on an unbound reservation while admitted work finishes. |
| `interrupt_update` with the drain scope, `turn_id` and `goal_set_revision` | With `update_interrupt_v1`, pause the exact active goal set and, if specified, interrupt the current protected turn on the same live drain reservation. |
| `send` with `id` and `text` | Uses the same rollout input admission and receipts as `submit`, independently of the controlling attachment. Requires hello and the advertised capability; accepts no generation, route, command or draft revision. The existing controller and draft remain unchanged. |
| `queue` with the same fields as `submit` | Retains the draft as a future rollout turn through ordinary queue admission. Only the rollout route is accepted. The capability is required; older owners retain `/queue TEXT`. Receipt identity includes queued versus immediate intent. |
| `command` with `generation`, `id`, `text`, `route`, and optional `draft_revision` | `pending`, then `completed` with an immutable report or `terminal` before executing any effect. Uses the same mailbox, receipt and draft-revision rules as submission. |
| `receipt` with `id` | Current `result`, or `unknown`. Requires hello but no controller lease. |
| `draft_get` with `generation` and `route` | Current `draft` snapshot and subscription to later changes to that route. Requires a bound controller. |
| `draft` with `generation`, `route`, expected `revision`, positive `edit`, `text` and byte `cursor` | A `draft` response echoes `edit`, with `status: accepted` or `conflict` and the current snapshot. The cursor must lie on a grapheme boundary. Unsupported routes and invalid text/cursors leave the draft unchanged. |
| `editor_feedback` with `generation`, `kind`, `route`, `label` and `text` | `control` with `intent: editor_feedback`. `kind` is `choices` or `cancelled`; an empty label is allowed. Retains presentation in the rollout or exact operator conversation. |
| `cancel` with `generation` | `control` with `intent: cancel`; the existing owner interrupt path performs cancellation. |
| `steer` with `generation`, `id`, `turn_id`, and `text` | With the `steer` capability, admit rollout steering on the exact current turn. A committed result identifies `steering_added`. A stale turn is rejected before mutation. |
| `cancel_turn` with `generation`, `id`, and `turn_id` | With the `cancel_turn` capability, admit cancellation intent on the exact current turn. A committed result identifies `turn_cancel_requested`. Observe `turn_interrupted` separately. Active goals that native interruption would pause cause rejection before mutation. |
| `pause_active_goals` with `generation`, `id`, `session`, `instance`, `turn_id` and `goal_set_revision` | With the `pause_active_goals` capability, pause the active goals of the named owner at the observed turn and goal-set revision. Use JSON `null` for `turn_id` at idle. A stale expectation or controller lease prevents admission. |
| `select_primary` with `generation`, `id`, `session`, `instance`, `expected_settings_revision`, `provider`, `model` and `effort` | With the `select_primary` capability, compare the live owner's settings revision at idle and select the literal next-turn tuple. |
| `detach` with `generation` | `detached`, then connection close. The owner continues. |
| `quit` with `generation` | `control` with `intent: quit`; normal owner shutdown follows, then `exit` with its `status` and connection close. |

Generation checks apply to controller mutations; independent `send` input uses
the same owner admission queue without acquiring or changing a controller lease.
A reservation alone counts
as detached; a bound controller counts as attached even if its window is not
focused. Input waits behind the `bound` response. Another semantic controller
or classic terminal receives a busy response while the lease is held.

Only one submission awaits engine admission at a time. `pending` acknowledges
transport/queue receipt, never durable acceptance. `committed` includes `seq`
and `event` referencing the existing journal admission (`input_received`,
`steering_added`, a future-turn admission, or durable private-send admission). Receipt publication follows the
successful store commit and precedes presentation or provider execution.
A plain idle `queue` adds a future turn without arming a paused queue. Plain `submit`
and `queue` leave an unfinished native queue edit open and use their ordinary
admission paths. The captured terminal frontend retains its keyboard editor
behavior. The journal format stays unchanged.

The owner retains request IDs, exact routes, text digests and results across
connection loss. Repeating the same ID/route/text returns the receipt; changing
its route, text or immediate/queued intent is rejected.
Independent versus controller submission is also part of that identity.
The workspace must query an uncertain ID before taking further action and must
never automatically resubmit it as a new request. An owner restart changes
`instance`; an unknown receipt remains uncertain until explicitly reconciled
against retained history. Queue entries from a detached generation are rejected
before admission and receive a rejected receipt. Independent sends remain valid
across attachment changes. Model `none` returns `discarded` before model-bound
admission; no input or queue event is added and no draft is cleared.
The additive `state.active_turn_id` is the current native 32-hex ID or `null`.
Exact turn requests require a bound controller and the expected 32-hex turn ID.
The owner checks that turn at the mutation boundary and serializes the append
with controller release. Exact results echo `turn_id`. The operation, expected
turn, and text bind the request ID to its original receipt, including after a
controller reconnect. This receipt is local to the owner instance. The journal
keeps the existing event payloads as durable evidence. An uncertain journal
write yields a retained `unknown` result. An exact cancel receipt
confirms intent only; completion of interruption and goal controls have separate
contracts. These operations preserve compositor drafts and support rollout only.

Owners with `pause_active_goals` publish `state.active_goal_count` and
`state.goal_set_revision`. The count excludes paused and blocked goals. The
revision starts at the restored journal sequence and advances on goal lifecycle
changes. Scope it to the native session and live owner instance. Ordinary
response traffic leaves the revision in place.

The pause receipt has `operation: "pause_active_goals"` and an `expected` object
with the original `session`, `instance`, `turn_id` and `goal_set_revision`.
The receipt retains that expectation independently of the resulting state.
An exact repeat returns the saved result before examining current owner state.
Changing the expectation or operation for the same ID is refused. A fresh request
requires a current bound generation. Each append holds that generation against
release. Blocked goals, queued work and drafts retain their ordinary behavior.
An open terminal confirmation can refuse the pause while keeping its prompt.

`noop` confirms an empty active set. `committed` confirms every observed active
goal was paused. Both carry `paused_count`, the resulting `active_goal_count`
and `goal_set_revision`, and a `watermark` with `seq`, `end` and `sha256`.
`partial` confirms the verified prefix after a refusal before the next append.
It carries the prefix's `paused_count` and `watermark`. `unknown` can carry the
same prefix fields when append acknowledgement was uncertain. A lookup miss
on a replacement owner returns the ordinary `unknown` receipt without pause
fields. `rejected` reports a refusal. A lost reply can be inspected on the same
owner through `receipt`. Reconcile a partial or uncertain result before any new
mutating request. Continuation of the remainder requires a new authorized action.

To interrupt a turn after pausing, issue `cancel_turn` with a separate request ID
and the original turn ID. Observe the terminal outcome and recheck continuation
state independently. A pause receipt by itself only describes the goal operation.

### Read native goals

Ordinary native owners and the fresh managed New relay with `managed_new_off_v1: 1`
advertise `goal_read` for authenticated passive observers. The relay fixes
directory access at listen and retains the committed directory and its set
revision with state updates. Send `goal_read` with `session`, `instance`,
`goal_set_revision` and `after`. Start with `after: null`, then use each
`goal_page.next` as `after` until it is null. A page contains up to 64 rows in
the directory's order for that owner and revision. Each row has `id`, `status`,
`revision` (wording revision), `locked`, `turns`, `parent` and `replaced_by`.
The lineage IDs are null when absent. An empty directory has an empty
`goals` array. The list includes cancelled, completed and replaced goals.

On an ordinary native owner, retrieve text with `goal_field`. Send the same
`session`, `instance` and `goal_set_revision` with an exact `goal_id` and `field`
set to `objective`, `blocker` or `wait_for`. The `goal_field` reply contains the
requested ID, field and complete `value` when `status` is `ok`. An absent blocker or
unspecified wait has a null value. A missing goal returns `missing`.
Saved wording remains readable at its full length after the write limit changes.
The managed New relay replies to `goal_field` with exactly `type`, `status`
(`unavailable`), `session`, `instance` and the current `goal_set_revision`.
It refuses before looking up the goal. The relay omits `goal_replace` from its
capabilities and refuses replacement before admitting a request, including from
a bound controller.

Both reply types carry the owner's `session`, `instance` and current
`goal_set_revision`. A `conflict` requires a new observation and a restart
from the first page. Invalid argument values give `invalid`. Owners without
the feature give `unavailable`. These reads work during another terminal's
attachment and leave the controller and journal untouched.
Goal text is returned only in the field reply.

### Replace goal wording

On an ordinary native owner with `goal_replace`, a bound controller may send
`goal_replace` with `id`, `generation`, `session`, `instance`,
`goal_set_revision`, `goal_id` and `objective`. Use a fresh request ID and the
exact goal ID and revision from the current observation. The wording is literal,
nonblank UTF-8 within `max_goal_prompt_bytes`. Admission requires an idle owner
and an unlocked, unfinished target. The save preserves the goal's state and
dependency, and leaves continuation and queued work under their existing controls.

The `result` has `operation: "goal_replace"` and an `expected` object with
`session`, `instance`, `goal_set_revision`, `goal_id` and the SHA-256 of the
literal UTF-8 wording in `objective_sha256`. A `committed` result supplies
`goal_id`, `new_goal_id`, the event `goal_replaced`, its `seq`, the resulting
`goal_set_revision` and the verified `watermark`. The watermark has `seq`,
`end` and `sha256`. An accepted identical wording returns `noop` with the same
goal ID in both fields, `seq: 0`, an empty event and the verified current
watermark. It keeps the original goal revision and writes no event.

A matching repeat returns the saved result before checking current revision
or control. Reusing the request ID for different wording, identity, revision
or operation is refused. Use `receipt` to resolve a lost reply on the same live
owner. `unknown` holds the decision for reconciliation. A restarted or forked
owner can show the retained goal history, but a journal event alone cannot
attribute the edit to an SV/1 request ID. Obtain a fresh observation and explicit
decision before making another edit.

### Protected live direct text

An authenticated peer can send `{"type":"direct_tail","session":…,"instance":…,
"watermark":{"seq":…,"end":…,"sha256":…}}` after hello. Use the exact session,
instance and complete watermark from the current state. The same owner can serve
the snapshot after a passive reconnect. Reads use the owner's in-memory snapshot
and leave the journal, controller and receipt channel alone.

A successful `direct_tail` reply has `status: "ok"`, echoes the three scope
fields and supplies a `tail` object:

| Field | Value |
| --- | --- |
| `preceding` | Closed watermark before the admitted input, or null for the exact initial Submit. |
| `input_seq` | Exact committed input sequence. |
| `origin`, `request` | `submit` with its exact request ID, or `terminal` with the request field absent. |
| `turn_id`, `response_id` | Exact native IDs, null before the respective admission. |
| `policy`, `user` | Literal policy version 1 and a nullable protected `{id,role,text}` user row. |
| `phase`, `end_seq` | `pending`, `active`, `interrupted` or `failed`. Only the acknowledged matching turn interruption or failure supplies the end sequence. |
| `preview` | Null, or `{id,text,clipped}` for the one eligible active assistant or refusal, using the native response ID plus `/0`. |

`pending` attests admission without prompt text. A protected prompt requires
the first committed response start and the complete direct request and fixed
API-key source proof. The owner applies literal masking, control conversion,
UTF-8-safe clipping and a final literal rescan. Each text field has a 16 KiB
limit after conversion. The preview adds only settled text from the verified
first transport attempt after matching committed deltas. The owner publishes a
changed watermark and its tail together once the current provider frame has
settled. Until then, eligible readers can still use the previous watermark.
Later disqualification prevents further disclosure at the next
committed boundary. A response end clears the preview. Successful turn close
returns to ordinary paging. A proved interrupted or failed turn can retain the
prompt until displaced by new work. This snapshot supplies no durable close.

A managed Startup peer with fixed gateway primary and Team fallback can serve
one masked user row for a committed plain `submit_direct` after RUN. Its tail
uses the actual predecessor watermark, the original request and input sequence,
and the first protected primary response ID for that turn. The `active` row
uses the same masking as its eventual v4 History row. It advances across
verified response cycles, tool work and compaction, with `preview: null`.
The row clears when the turn closes, is displaced or loses its proof.

The snapshot is immutable at equal journal watermarks while authority remains
valid. The owner revokes it on proof loss, including a reload attempt or an
uncertain write, even at the same watermark. The owner closes access before
writing another reply fragment. A reply written in full before revocation stands.
For a queued or partially written reply, the owner closes the connection. Lost
owners lose all live text. A current scope with no tail yields `empty`. A stale
watermark or different owner yields `conflict`. Lost support or unavailable state yields
`unavailable`. Malformed values yield `invalid`. These replies carry no tail.
Hello, pushed state and notifications carry no prompt or preview fields.

### Conditional direct submission

Use `submit_direct` when a change since the last idle observation should
prevent the send. The relay must advertise `submit_direct` and the controller
must be bound. Engines enable this capability explicitly. Ordinary launches
leave it off. Send exactly the fields in the request table, with a 32-character
lowercase hexadecimal ID and the session and instance from hello. The
`watermark` object has exactly `seq`, `end`, and `sha256` from the same
observed idle state. Text is plain rollout input. The operation has no route,
command, read-only, file, capture, or draft-revision fields.

A selectable managed owner can include `protected_direct_revision` in an idle
state. Its value equals that state's `settings_revision`. The offer requires
complete protected history through the state watermark, retained sources for
the selected primary and, for the mixed subscription form, the original
account. Equal watermarks are not enough because selection and catalog adoption
can change settings without appending to the journal. Copy the field without
changing it. If the owner omits it, do not send guarded input.

The owner must still be idle at the observed journal boundary, with no
competing work, pending controls or recovery holds. If the owner has reserved
the first input, only the original request can supply it. The controller lease
covers the authoritative frontier check and the ordinary `input_received`
append, including the admission used for protected direct provenance.
A settled managed writer runs due checkpoint upkeep after rendering a
completed turn and appending any required protected projections, before it
publishes the next idle watermark. When upkeep is still due at input staging,
it can advance the watermark. The owner rejects that stale request and
retains the checkpoint alone.
The operation preserves drafts and never falls through to steering or queueing.

A committed terminal failure can be the latest event at the idle boundary.
The next explicit Direct uses a fresh ID and compares that boundary through
the ordinary append. The existing admission checks still govern work holds
and unresolved work. The reducer clears the failure flag when the new turn
starts.

A policy-enabled managed Solo or fixed gateway Full lead can keep its live
protection after a checked provider failure with no partial output. The durable
close drops the failed turn's input and response state and retains accumulated
masks. A new scoped Direct must prove its own input before automatic goal
maintenance can use it.

A fixed gateway Full owner with typed Team fallback and current Room RUN can
also retain a proved provider failure in the protected prefix. This covers a
later plain lead Submit or ordered, model-visible shared Room input on the
lead or a Startup peer. The failed response must match the checked turn and
cycle. All dispatches must be covered, tools and processes settled, and Room
delivery tracked and resolved. A raw Room send or untracked topic command
precludes a failed projection for that turn. Existing owner, input and mask
checks still apply.

The existing v4 turn receipt follows `turn_failed` at the next sequence.
It uses `kind: "direct"` and `outcome: "turn_failed"`. The ordinary masked
Submit row and request provenance remain. Room input uses `source: "irc"`
and the admission sequence, and can have no visible rows. The receipt carries
no diagnostics or final answer. Strict paging and Restore check the entire
prefix and the adjacent close proof. The separate passive failed-Direct
lookup may accept that same adjacent receipt and still returns the event's
original failure sequence. Role snapshot transfer excludes failed groups.

The private `failed_direct` query supplies both `request_id` and `instance`
from the saved, committed Direct. Both are 32 lowercase hexadecimal
characters and must match the adjacent receipt's input request and producing
instance. The bound query requires that receipt. The original three-key
query proves only a legacy failure without a receipt.

Only the durable receipt can advance contiguous coverage. Earlier gaps stay
uncovered. The last-turn-failed Prepare veto still applies until a later
independently authorized turn succeeds.

With the same capability, once the owner commits the cancellation and records
the matching turn interruption, a controller can submit new input to that same
live owner. Use a new request ID and the current idle watermark. Cancellation
defers retries, timers and goal continuation. An armed user queue or incoming
IRC work can still advance the journal. Check the idle watermark again before
submitting.

A protocol `error` before admission creates no scoped receipt for the
incoming request. This includes an invalid request, an unsupported
operation, a different owner, a stale controller or an occupied admission
slot. A conflicting ID leaves any original receipt intact.

A scoped `result` carries `operation: "submit_direct"` and `expected` with
the original `session`, `instance`, `generation`, `watermark`, and
`text_sha256`, the lowercase SHA-256 of the exact input text. A guarded result
also carries the exact `protected_direct_revision`. Adding, dropping or changing
the guard conflicts with a saved request. Older owners reject the extra field;
ordinary unguarded submission and passive receipt lookup remain unchanged. When the UI
accepts the admission callback, the original connection receives `pending`
before engine settlement. A callback refusal returns a scoped `rejected`
result immediately, without `pending`, and retains it for lookup. A settled
result adds `seq`, `event`, and `draft_cleared: 0`. A committed result has
`event: "input_received"` and `seq` exactly one greater than the requested
`watermark.seq`. A checkpoint after the input can advance the journal further.
The receipt always identifies the input. A `rejected` or `unknown` result has
zero sequence and diagnostic event text.
An uncertain journal operation holds further conditional admission.

After a lost reply, query `receipt` on the same live owner. Exact duplicates
return the retained result and conflicting ID reuse returns `error`. A
lookup miss returns the ordinary unscoped `unknown`; it is not evidence that
the owner accepted or refused the attempt. A stale refusal requires fresh
authorization and a distinct ID to try a fresh frontier. Keep an uncertain
attempt for reconciliation. Clients without the capability leave conditional
submission unavailable. Ordinary input and existing journal formats are
unchanged.

### Managed member resume

An exact private Resume can carry a fresh host-tool definition on FD 4 and
an independent inert IRC control on FD 5. The final options are
`--host-tool-v1 SHA256` followed by `--irc-control-v1` when supplied.
FD 3 continues to report READY and close. A host-tool member uses its
frozen selection. Managed Fork descriptor modes are specified below.

A fixed gateway owner with either descriptor uses the typed coding-turn
proof at preparation and restart. It requires the complete protected journal
prefix, the original Submit, a scoped gateway completion, and the unchanged
gateway key as the entire mask set. An unused subscription stanza with no
key or fallback may coexist with that gateway. Resume restores the rich
producer frontier with a fresh instance. A fresh explicit Direct can
continue the verified owner while idle work stays held.

A selectable lead still uses the protected direct-pair proof when its IRC
descriptor is inert. Mixed providers also require the original login
revision, the unchanged gateway key, and a proved gateway completion.
Both paths check their exact prefix through the sealed watermark. A fixed
lead on the typed path can restore a later immediate file submission by
verifying the original annotation and masked turn. Other private annotations
require their existing coverage and remain held when it is unavailable.

### Managed queue admission

A semantic `queue` on a managed owner checks the controller generation at
append. It preserves any paused backlog, including while a separate turn is
active. The append keeps the terminal composer and existing work holds intact.

A managed native owner can advertise `queue_read` and `queue_mutate`. Read
with `{type:"queue_read",session,instance,after}`, using zero for the first
page and the last enqueue sequence for the next. A successful `queue_page`
carries `status:"ok"`, the owner, `watermark`, `armed`, `entries` and `more`.
Each FIFO page samples one acknowledged cut. It carries at most 64 entries
and 256 KiB of UTF-8 text within the existing SV/1 frame limit. Restart
pagination if the watermark or armed state changes. Each entry has
`queue_id`, `queue_seq`, `text_seq`, `text` and `editable`. Text uses the
owner's protection or returns null when protection is unavailable. Edit
requires complete unchanged plain text.

A bound controller sends `{type:"queue_mutate",generation,id,session,instance,
action,queue_id,queue_seq,text_seq,text?}`. The action is `edit` with
nonempty UTF-8 text of at most 256 KiB, or `withdraw`. The owner checks the
pending tuple and active terminal editor under the controller lease through
append. The scoped receipt and passive lookup use operation `queue_mutate`
and expectation `{session,instance,generation,action,queue_id,queue_seq,text_seq,
text_sha256?}`. Only edit has a text digest. The committed receipt names one
`future_turn_edited` or `future_turn_cancelled` and its acknowledged sequence.
The operation keeps FIFO order, drafts and existing work holds and does
not dispatch a turn.

### Managed goal policy

A qualified owner starts a new session with generation zero, disabled, and
active. A resumed or forked owner starts held. The qualified state carries
`managed_goal_policy_v1` with `selectable`, `policy_generation`, `enabled`
and `phase`. Passive directory access is independent of the policy phase.

A fixed managed IRC v2 lead requests this capability with
`--goal-policy-v1 --host-context-v1 DIGEST --irc-control-v2` after the initial
input commitment or resume cut. Its state has `selectable: false`. A peer
cannot request the policy. Fixed v2 Resume requires the original journal's
goal accounting mode to match the launch. The supervisor can set the initial
policy before the committed Submit. The lead's first input stays pending
until RUN. A resumed lead stays policy-held through RUN.

A bound controller can submit `goal_policy` with the session and instance,
controller generation, request ID, goal set revision, policy generation,
action and desired `enabled` boolean. `hold` advances the policy generation
and revokes automatic arming. `install` acknowledges the held choice while
the active set is empty. `activate` publishes that same installation. Each
acknowledgement includes the current watermark and goal revision. It uses
zero event sequence because the policy is local to the live owner. The
private receipt binds the request before checks against mutable state.
Reconnecting cannot activate a held policy without an explicit request.

The `goal_mutate` capability uses the same scoped receipt path. The request
carries `id`, `generation`, `session`, `instance`, `goal_set_revision`,
`policy_generation` and `action`. `create` takes `objective` and an optional
`token_budget`. `edit` takes `goal_id` and at least one of `objective` or
`token_budget`. It keeps the existing ID. A budget is a positive integer or
null for unlimited. Omitting it on edit keeps the budget. A budget-only edit
keeps the wording revision. `pause`, `resume` and `clear` take `goal_id`.
The receipt's `expected` echoes the owner and policy scope, action and target,
with `objective_sha256` for supplied wording.
Committed replies include `goal_id`, `goal_set_revision` and `watermark`.
A no-op keeps its revision and uses sequence zero and an empty event. An
explicit scoped create or resume can arm work after the controller detaches.
Policy hold revokes that arm. Passive directory reads and safety pause remain
available during the hold. A qualified `goal_field` read checks that the
full field is unchanged by the owner's protection at the current revision.
It returns unavailable if the mask set is incomplete, work is in flight,
or the field would need masking or clipping.

On a fixed managed IRC v2 lead, goal mutations other than safety pause
require current RUN custody. Room loss and RELEASE revoke goal arming.
With an active enabled policy, the model can create a goal or replace
the wording of an exact active unlocked goal in a protected direct Submit
or terminal turn. The same rules apply to a managed Solo with goal policy
support, including a Solo with IRC v1 control. Creation uses the whole
original operator request as written.
An amendment appends the whole new request after a blank line, preserving the
previous wording. The full wording must pass the owner's protection unchanged.
The advertised create and rewrite forms use `source: "current_request"`.
The owner resolves the selector from its protected input and also accepts
the earlier literal form when it exactly matches that input. A completed
response may contain other tools alongside one goal call. Before automatic
creation the owner checks the current goal directory for exact matches to
unfinished wording.
Later response cycles remain eligible until the first successful creation or
amendment.
At commit the owner checks the current input and response, policy, custody,
and any existing goal revision. Steering and newer model-visible IRC
input revoke eligibility. Resumption of a paused or blocked goal requires
an explicit operator action.

An opted-in `goal_read` with `accounting: true` adds `token_budget`,
`tokens_used` and `active_ms` for goals with managed accounting. Unavailable
usage or elapsed coverage is null. A paused goal can report `budget_limited`
for exhaustion or `usage_limited` for incomplete token evidence. Earlier
owners omit the accounting fields, and the default page retains seven fields
per row. Measurements and accounting transitions advance the set revision.

### Completed response route

A managed relay can include `last_completed_response` in its inner state
after an acknowledged rollout `response_completed`. The object carries
`turn_id`, `response_id`, `seq`, `provider`, `model`, `effort`, and boolean
`fallback` from the matched native dispatch. The sequence identifies the
completed cycle and lies within the state's journal watermark. A tool cycle
can supply the observation. The primary tuple continues to describe the next
turn. Daybreak progress retains its separate status.

This observation belongs to the live owner. It remains available on
reconnect, including after a later unsuccessful attempt. Replacement
owners begin with the field absent.

### Fixed subscription primary

A supervised fixed owner can start with the second provider, the canonical
`codex` subscription. The first provider is the original API-key gateway.
The frozen config selects the literal model and effort and leaves fallback
disabled. `primary_daybreak=true` opts in on the subscription stanza.
A fixed IRC v2 launch also requires the exact role pair on the gateway for
isolated private replies. Private jobs use that gateway key, the existing
shared mask set and the same private context and reply limits.

The authenticated catalog verifies each writer's exact subscription selection
at startup. For IRC v2 the owner holds RUN to that verified enrollment.
Each inference checks the selection again and uses the same credential as
the catalog lookup. If the lookup cannot qualify the credential before a
turn's first response or after settled tool results, the owner can close
the turn as a recovery interruption while the next request is still unsent.
The protected receipt preserves the masked input and any earlier tool rows.
For an image tool result, the owner verifies the journal asset's length
and digest before dispatch. The protected request digest covers the
rendered image. The chat projection retains the tool label without image
data, so subsequent turns can extend the same verified history.
An explicit new Submit requalifies the same account and selection.
The standard path omits access programs. The Daybreak path uses an offered
program and prefers Blue when both are offered.

Protected turns bind the fixed subscription tuple and completed response
scope. Fallback events are invalid on this path. Stop shares the original
auth revision suffix and safe chat cut proof with mixed Team. A covered
Resume checks the exact cut and its original enrollment before requalification.
Passive History uses the masked receipt and makes no catalog request.
Covered shutdown requires the original credential revision and the complete
protected prefix. Same-account rotation can allow a fresh Submit while the
stopped history remains readable without a covered Resume cut. A supplied
Resume cut stays bound to its recorded revision. Fixed subscription owners
refuse terminal `/ro` and omit the IRC compaction tool from their catalog.

### Private Submit annotation

A private client can send `private_input: {visible_bytes, literals}` with the
managed initial Submit or managed `submit_direct`. The byte offset is a UTF-8
boundary strictly before the end of the exact request text. Zero selects an
empty visible caption. The list preserves order and contains 1 to 100 unique
nonempty UTF-8 literals without NUL. Each literal is at most 16 KiB, and the
sum is at most 1 MiB. The ordinary SV/1 message bound applies.

The private-input commitment is the lowercase SHA-256 of the decimal byte
offset and the original literals, each followed by one NUL byte. With an
annotation, the initial startup commitment appends this hex digest to the
existing request ID and text digest. Submit duplicate equality binds it, and
the Direct receipt adds `private_input_sha256` to `expected`. The unannotated
commitment and receipt retain their existing form.

The owner checks the controller lease before retaining literals or committing
the input. The original text reaches the native reducer and model unchanged.
Protected history uses v4 from this input forward. It suppresses live direct
previews and holds a caption if a match crosses its boundary or projection
would clip it. No literal list is published. Admission requires the existing
managed scope. This annotation confers no file access.

### Managed shutdown and resume

Before reporting Ready, a qualified Linux managed owner records its current
instance and the startup boundary in `.managed-cold.json` in the native
session directory. The private file binds the session, directory, writer lock
and binary journal. An owner that uses subscription enrollment also records
the exact qualified revision in the existing Resume suffix format. On a
successor, the new witness replaces the predecessor under the writer lock.
The host must independently verify a changed boot and the absence of the old
owner. Resuming requires the settled, protected journal and matching original
provider and input evidence.

A managed owner can advertise `prepare_shutdown` after it has consumed its
initial input. The request names the bound controller generation, the live
session and instance, and an exact idle `watermark` with `seq`, `end`, and
`sha256`. The owner refuses preparation while any turn, input, queue, timer,
goal, draft, compaction, transfer, recovery, effect, or option change remains
unsettled. It also checks the binary checkpoint at the same durable boundary.
An untouched restored owner can prepare at its incoming watermark while
automatic work remains held. An error hold still prevents preparation. A
scoped user cancellation counts as settled only after the turn closes durably
and no shutdown signal is pending. Restart eligibility still depends on
the protected history check.

Admission first returns a scoped `pending` result. A successful terminal result
has `status: "prepared"`, `operation: "prepare_shutdown"`, the original
`expected` object, `draft_cleared: 0`, the prepared `watermark`,
`direct_covered`, `initial_seq`, and `initial_request_id`. A fixed IRC peer
supplies `startup` in place of the two initial-input fields. Mixed and fixed
subscription owners include `auth_revision` when `direct_covered` is true.
The presenter installs this
preallocated result and seals the relay in one step. The seal rejects new
controllers, terminal attachments, direct input, independent input, commands,
and draft mutation. Passive state and receipt requests remain available. A
lost reply is recovered by looking up the original ID before the supervisor
drains the owner. EOF does not unseal the owner, and normal teardown does not
append session options after preparation.

A selectable gateway Solo with a renewed subscription can prepare for stop
when its original masks still prove every completed turn. The owner checks
the same changed login revision, original account, auth directory and gateway
key before and after the protected prefix scan. The resulting stop proof has
`direct_covered: false` and omits `auth_revision`. A managed restart still
requires the original launch revision.

The private managed restart replaces the fresh-name arguments with:

```text
--internal-managed-new-v1 --dotdir D --config F --auth-dir A --resume ID --config-sha256 H --resume-cut CUT [--allow-primary-selection]
```

`ID` is the full native session ID. `CUT` is
`Ddev:Dino:Ldev:Lino:Jdev:Jino:seq:end:sha256:initial_seq:initial_request_id`,
with an additional final `auth_revision` field for mixed and fixed
subscription owners.
The numeric fields use canonical unsigned decimal strings. The hash and IDs use
lowercase hexadecimal. The owner opens only the existing directory, lock, and
binary journal, matches all three file identities, takes the writer lock, and
requires exact EOF and the supplied boundary with strict tail rejection. It
does not repair storage, restore saved hooks, append options, repeat the initial
input, or start automatic work.

Before READY, the owner scans protected history from the original Submit
through the supplied boundary. Every completed direct turn needs its adjacent
masked projection and close, matching serving credentials and continuation
scope. The v4 reducer gives user and assistant rows priority over fixed tool
markers at the existing row limit. It retains the earliest markers that fit and
validates each tool's start and result before allocating a marker. The writer
and strict readers derive the same row order and retain the same event
identities. Earlier readers hold long turns that exceed their reducer limit.

For a later immediate file input on a fixed typed lead, the scan extracts the
ordered path spellings and trimmed caption boundary from the committed
structured suffix. The original annotation digest and masked turn rows must
match. The scan rebuilds transient protection state. It accumulates the literals
separately from credential identity and uses them to protect later turns and
subsequent Resume. Existing private annotations without that evidence still
hold. The client owns the original file claims and file contents.

A resumed owner starts idle with automatic work held. It publishes
the current input guard only after the scan succeeds and accepts one guarded
explicit input before releasing the hold.

After the direct scan and credential checks succeed, the owner retains the
checked mask set used for the proof, including the verified subscription union
where applicable. It starts the protected-turn reducer with the verified local
turn count and last close. A seed-only Fork uses sequence 2 and zero local
turns. Protected goal-field reads, queue text and new private inputs keep their
existing checks. New work can acquire coding-turn protection through the
ordinary capture path.

For a fixed-provider Fork, `initial_seq` and `initial_request_id` in the
prepared receipt and the 11-field restart cut carry sequence 2 and the
`session_forked.operation` ID. The event also carries a separate display
`request_id`. Preparation and restart verify the exact child and sealed
prefix, including the immutable fork event and its pair digest. They build a
complete mask set to check the inherited texts and seed goal objectives and
check the current fixed API key against its captured value. The inherited pair
contributes once to coverage and has zero local turns. Each local direct turn,
starting with local turn 1, needs its adjacent version-3 projection, close
and matching serving credentials. The replacement accepts a fresh explicit
direct submission at the verified frontier through the ordinary controller
and goal-policy checks. An error hold does not authorize that submission.

On Linux, mixed and fixed subscription restart require the exact stored-login
revision sampled with the credential. Native ChatGPT writes set
`user.snajpagent.auth-revision` on the temporary credential inode before its
atomic rename. The private revision combines that random tag with the file
device, inode, and ctime. Tag loss, a replacement login, and storage without
attribute support prevent covered restart.

On Linux, a fresh fixed subscription owner or mixed IRC lead with a
committed initial input can initialize a missing tag on a valid login.
This requires the existing private provider lock and a stable selection in
the named private auth directory. Startup reads the new tag and resulting
ctime back from the same inode under the lock. The credential bytes and
directory pin are preserved.
Enrollment observation and retained-owner checks remain read-only. Covered
restart still requires the exact revision in its original cut.

Repeated protected pages can add one `sealed` watermark. The helper verifies
that it names an exact closed prefix. Each group in that prefix retains its
actual producer, which must differ from the current writer. A later group must
belong to the current writer. A group runs from its input or start through
both its close and its receipt, entirely on one side of the cut. The helper
echoes the sealed request and returns the checked producer in each proof,
including on indexed rereads. Requests without `sealed` retain their original
single-instance behavior.

### Outgoing Update drain

A qualified native managed source advertises `update_drain_v1`. Reserve the
ordinary exclusive attachment slot and send `drain_update` in place of
`commit`. Include the reserved generation, the exact live session and
instance, and the 32-character lowercase hexadecimal Update operation ID.
`update_draining` echoes those four fields. The same request on the same
connection confirms the live fence. The connection remains unbound after
acknowledgment and carries only Update control replies. Use separate passive
connections for readiness and receipt reads.

The fence prevents new turn admission. The current turn can complete its
normal work and Room delivery. Incoming Room obligations remain recorded
and can keep the owner busy. The fence changes no journal, policy, goal or
queue state on its own. Closing the connection releases that generation
and wakes the original scheduler to recheck ordinary work eligibility.
The supervisor still needs a fresh exact `snapshot_ready` and independent
protected history, Queue, owner and Room checks before Stop.

With `update_interrupt_v1`, the supervisor can send one `interrupt_update`
on the same unbound reservation. Use the same four scope fields, the exact
current `turn_id` (an empty string while idle), and `goal_set_revision`
from the current state. The original owner checks the live reservation and
exact target at its input pump, pauses only the active goals with reason
`turn_stopped`, and commits `turn_cancel_requested` for the specified turn.
An idle request requires active goals and ends after the pause. The owner
returns `update_interrupt_accepted` with the six request fields after
admission, or the ordinary typed error on refusal. The supervisor must
observe the durable outcome separately. A disconnect after admission can
lose the acknowledgement while leaving the pauses and cancellation in effect.

The original owner finishes interruption and collects tool results through
its regular cancellation path. A drain can let the current admitted managed
gateway call reconnect at its existing retry boundary with settled tool
results. An interruption admitted by the same input pump ends the pending
call through cancellation and prevents another dispatch. SnapshotReady
for a closed interruption requires the same live drain generation, a settled
exact cut, and a read-only protected prefix restore with current source and
Room checks.
Missing protection or an unknown tool or process outcome keeps the owner
ineligible. The owner refuses Update interruption during a Full Room send
tool's receipt wait. A later SnapshotReady still requires a terminal receipt
for every tracked send, even after the tool returns. A correlated
acknowledgement or definite failure settles that send. An uncertain result
or an unconfirmed write without correlation keeps Update held for that
owner. Update leaves the existing delivery path in place and never reissues
the send.

A Full Room tool send to the default Room, a numbered destination, or
`all` can queue frames without a correlated receipt. The owner refuses
`interrupt_update` for the rest of that active turn, including after a
socket flush or Room echo. A natural close follows the regular settled
readiness checks. Later turns use their own send evidence.

A drain close releases the reservation and leaves any committed
goal pauses in place. Subsequent goal resumption uses ordinary operator Resume.

An outgoing managed lead with goal pause support advertises
`update_goal_pause_v1`. Its drain may add `goal_pause_proof: true` to the
same one-issue interruption request with an empty `turn_id`. An accepted
reply adds `goal_pause_proof` to the usual fields. The value is null when
the pause completes without continuation proof. A positive value has
exactly `goal_id`, the prior wording `revision`, the prior
`policy_generation`, the committed pause `seq`, and `watermark` with
`seq`, `end`, and `sha256`. The pause sequence names the event and the
watermark binds the final journal head. The echoed goal-set revision is
the one observed before the pause.

A positive receipt requires a protected natural close with settled
effects, one runnable scoped goal with eligible accounting, and current
detached drain and goal policy. A queue-only Room send or unknown process
outcome in the closed turn leaves the receipt null. The supervisor still
needs the ordinary SnapshotReady and sealed cut proofs. Only the original
confirmed job can use the outgoing pause receipt to consider Update Goal
Resume after verifying full release and successor authority. Without that
receipt, the Update leaves the goal paused.

A capable Update successor lead advertises `update_goal_resume_v1`.
The original release controller can add `update_watermark` to its
`goal_mutate` Resume request. The closed watermark contains `seq`,
`end`, and `sha256` from the exact successful successor SnapshotReady,
including verified membership records. The scoped result and receipt
lookup echo this request field inside `expected`. The resulting watermark
still names the committed head.

The owner checks the frozen cursor under controller admission at the
resume commit. A passive Room append or checkpoint advancement returns a
conflict before the goal event and leaves the goal paused. On success
the event is at the verified sequence plus one. Ordinary Resume keeps
its original request shape.

### Held Update resume

A qualified Linux managed successor takes `--update-resume OP` immediately
after `--resume-cut CUT`. OP is a 32-character lowercase hexadecimal operation
identity. The private stop helper's `update_eof` operation uses the same witness,
file identities, lock, startup chain, and exact physical EOF checks as
`settled_eof`. It also permits a decoded disarmed plain future Queue. Protected
restore must independently prove completed receipts, saved masks, and each
retained entry's creation, latest text revision, and position. Open turns,
active goals, timers, and armed nonempty queues are ineligible.

Only an Update successor advertises `update_resume_v1`. Its state contains
`update_resume_v1` with `operation_id`, the original `cut` with `seq`, `end`,
and `sha256`. Initial `held` means the journal remains at the original cut.
The owner serves passive reads and inert goal-policy installation. It refuses
work and keeps the existing Queue disarmed.

After supervised Full Room attachment, the owner can advance to `joining`
as it commits verified membership on the exact live Room connection and
generation. The original cut still identifies the stopped predecessor.
The owner checks the committed suffix before acknowledging membership and
retains the work hold through Room RUN. Release rechecks the protected prefix,
membership suffix, and current Room custody. Solo keeps the original EOF until
release.

A bound controller sends `release_update` with `id`, `generation`, `session`,
`instance`, `operation_id`, and `cut`. After checking the matched owner and
cut, the owner consumes the latch once. The existing scoped result echoes
`session`, `instance`, `operation_id`, and `cut` in `expected`. A committed
result has `seq: 0`, an empty `event`, and `draft_cleared: 0`. Reconciliation
uses state from the same issued instance even after subsequent journal growth.
The latch belongs to that instance and does not create a durable extra receipt.

For a later forward step, positively verified protected managed v2 Startup
peers and managed Resume owners on covered non-Fork paths advertise the same
passive `snapshot_ready` capability at listener creation. A positive reply
requires current coverage, an exact settled native journal, settled goal
policy and an idle owner free of startup dispatch and automatic or Update
holds. Full also requires live Room custody and a current RUN, even without
goal policy. Held and joining owners return a typed refusal. The supervisor
still verifies every outgoing seat, its protected history, and custody before
Stop. The capability grants no control rights.

A protected fixed Full recovery lead also advertises `snapshot_ready` at
listener creation, both on first ownership and after a supported reopen.
Readiness requires released ownership on the current live Room RUN, a
settled binary journal, protected coverage of every turn since the recovery
boundary, and the pinned configuration. The owner checks the named journal
against its open file and verifies that `lock` and `lock.recovery` name the
same private file with exactly two links. The existing idle, timer, Goal
and exact cut checks apply. Update access is evaluated separately.

### Managed fork snapshot

A fresh managed owner with a supervised initial input advertises the optional
passive `snapshot_ready` request, including with primary selection. It has
exactly `type`, `session`, `instance` and `watermark`, acquires no controller and
changes no state. The owner returns exactly `type: "snapshot_ready"`,
`status: "ok"` and the three source echoes only after a fresh top-level engine
comparison proves the exact idle watermark, no goals and no unsettled direct
input, queue, draft, compaction, transfer or option work. A refusal contains
only `type` and a status of
`invalid`, `conflict`, `busy` or `unavailable`. The supervisor repeats this
check after any wait before issuing the child.

A qualified Fork source can include `goal_set_revision` in `snapshot_ready`.
The passive check compares that revision and the full watermark at the same
idle cut. Success echoes the revision. The original form holds a nonempty
goal directory.

On Linux, the private managed child uses this ordered startup form:

```text
--internal-managed-new-v1 --dotdir D --config F --auth-dir A --name NAME --config-sha256 H --fork-sha256 C
```

FD 3 keeps the existing READY/EOF contract. FD 4 is an anonymous sealed memfd,
positioned at zero, containing one strict UTF-8 JSON object and no trailing
newline. Its exact keys are `version`, `child`, `source`, `watermark`,
`operation`, `user` and `assistant`. The version is 1. IDs are distinct
32-character lowercase hexadecimal strings. The source watermark is the closed
parent boundary. The two texts are nonempty and at most 16 KiB each; the whole
object is at most 512 KiB. `C` is the lowercase SHA-256 of those exact bytes.
The owner verifies the descriptor, seals, size, keys, IDs and digest and closes
FD 4 before it creates storage or listeners.

The child journal starts with `session_created` followed by one
`session_forked` event at sequence 2. That event preserves the frozen source,
watermark, operation and texts, their role-text digest, and fresh child-local
request, turn, response and item IDs. It represents inherited context, not a
Submit receipt, executed turn or usage. The child starts idle with no timers,
goals, queues, drafts, local turns or provider usage. Its first real prompt is a
normal child-local direct turn. The inherited exchange appears once in that
request context and the source owner remains unchanged.

For an ordered per-role seed, append `--fork-address ADDRESS` after the
digest. The address begins with a lowercase ASCII letter and contains up to
64 lowercase ASCII letters or digits. Solo uses address `lead`. For Solo
without IRC control, pass the sealed seed on FD 4. For fixed Solo Direct with
`--irc-control-v1`, leave FD 4 vacant, pass IRC control on FD 5 and pass the
seed on FD 6. Verify v1 control registration against the reported child and
its owner instance before using custody. Full uses host context on FD 4, IRC
v2 control on FD 5 and each role's seed on FD 6. The owner closes its seed
descriptor before reporting Ready. The legacy command uses seed versions 1 and 2.

Version 3 has exact fields `version`, `child`, `source`, `watermark`,
`operation`, `address` and `rows`. Each row has exact `role` and `text`
fields. Roles are `user` and `assistant`. A represented Steer message is a
user row in its original position. Text is nonempty NUL-free UTF-8 of at
most 16 KiB per row. A peer can carry an empty array. A lead can additionally
carry the paired `goal_set_revision` and `goals` keys from the goal-bearing
seed. The 512 KiB sealed file bound and SHA-256 over its exact JSON bytes
apply to each owner. The supervisor must authorize and verify the source
and preserve the exact admitted seed across startup and reads.

The required inherited-rows feature binds `session_forked` at sequence 2.
It preserves the ordered rows, the supplied seed digest and the
length-prefixed role-text digest. A peer's ordinary `startup` still binds
the independent sequence-1 creation batch. The Ready child has no local
turns, provider usage or pending input. RUN allows collaboration and releases
no inherited work. An explicit new input uses only that child's seed and
local conversation. On managed restart, the lead uses sequence 2 and the
fork operation ID, and the peer uses its sequence-1 Startup proof.

### Primary settings selection

Supporting owners add an opaque 64-character lowercase hex `settings_revision`
to passive state. Read it with the primary `provider`, `model` and `effort`
from the same state. The revision is scoped to the native session and live
instance. It changes with the committed sequence or adoption of configuration
or a model catalog, including adoption at an unchanged journal position.

The exact request takes a bound controller generation, a 32-character
lowercase hex request ID, the session and instance from hello, the observed
revision and three literal strings. The owner checks the lease, revision,
idle work and the target's current context choice before applying the selection.
An exact configured tuple, or a model in the loaded catalog matching provider,
base URL and protocol, supplies model and effort evidence. Applicable configured
effort rules also constrain catalog selections. The operation preserves drafts
and paused work and changes only the next-turn journal defaults.

A fixed-profile direct subscription lead verifies a changed pair with a single
catalog GET using its current unexpired login revision. The request uses the
admitted credential for reading and leaves its stored tokens and revision
untouched. The controller can detach during this read. Before an append, the
owner verifies the original controller generation, the settings revision, idle
state, and the same unexpired login revision. If those checks fail, the
selection stays unchanged.

Catalog lookup resolves an alias using the selected provider's exact mapping.
Settings and receipts keep the requested model name. Selecting primary
settings grants no access program.

The receipt carries `operation: "select_primary"` and `expected` with the
original `session`, `instance`, `settings_revision`, `provider`, `model` and
`effort`. Pending and rejected receipts describe admission and refusal.
A committed receipt adds `applied: {provider, model, effort}`, the resulting
`settings_revision`, and the verified `boundary: {seq, end, sha256}`.
With `changed: true`, `event` is `model_selection_changed` and the top-level
`seq` identifies that append. The boundary can also include a later checkpoint.
With `changed: false`, `seq` is zero and `event` is empty. The boundary reports
where the verified no-op took place.

An exact repeat returns its original receipt, including after later settings
changes. A reused ID with a different operation, expectation or target is
refused. An uncertain append reports `unknown` and holds fresh selections on
that owner. After a lost reply, query `receipt` on the same live owner. A replacement owner keeps the journal
selection and reports an unattributed `unknown` on lookup. Hold that attempt
for reconciliation and leave the old request addressed to its original owner.

Submission refusals include the request ID when it is valid. A control error
does not resolve a pending submission; clients query that submission's receipt
before offering recovery.

Command `completed` means dispatch finished. Its `seq` is the resulting committed
journal watermark, and `outcome` is `ok` or `error`; it does not invent an input
admission event. A deferred operation such as `/configure` reports that it was
scheduled. Later completion is separate from this receipt. Native adapters cover
help/status/history, model/effort/context/fast settings, verbosity, goal/state,
steering/banner, configure/compact/yield/retry, file snapshots, session list/name and
private `/query`, `/msg`, `/notice`, `/me`. Commands needing terminal input return
`terminal` before dispatch from the rollout; query-scoped requests are rejected
with instructions to open the rollout for that transaction. The client can
refer to that original request through a bound whole-terminal transaction;
this result never contains a shell command supplied by the owner.

The optional `command_chains` capability admits a complete semicolon command line
as one command request. The shared parser validates syntax and native/terminal
support before effects. A chain needing a terminal returns `terminal` for the
whole line. Native dispatch uses existing command owners in order, stops on error
or lifecycle handoff and retains earlier effects. One original echo and receipt
cover the chain; immutable file snapshots are published independently of its
combined report. Repeating its request ID returns the original result.
Conversation selection applies before later commands capture their route.
Older owners receive single commands only; a refused chain keeps the workspace draft.

An idle `/retry` that starts a turn receives `committed` at the same durable input
admission as an ordinary prompt. An active retry receives its control receipt;
an idle retry with no failed work completes with an error. All three stay in the pane.

A completed receipt includes `report: {id, bytes, sha256, command}` and an empty
`report_error`, or `report: null` plus a retention error. Failure to retain output
does not undo side effects or permit automatic re-execution. Reports contain the
command echo and immediate report/host/error output. The private session file
`.view-report-ID` is exclusive-created, written and synced before publication.
The random 32-character lowercase hexadecimal ID is a basename component, never
an arbitrary path. Report readers must validate the private regular file, exact
byte length and SHA256, then apply presentation redaction and inert-control
rendering. The frontend loads reports on its cancellable background reader.

After syncing report bytes and their directory entry, the owner appends the
reference as one private `.view-reports.jsonl` line and syncs that catalogue before
publication. The catalogue preserves creation order and allows discovery after
owner restart. A failed append is rolled back when possible; complete report bytes
remain available if catalogue publication fails. Subsequent writers remove only
an incomplete final append. Readers validate complete entries in a fixed file-size
snapshot and expose an incomplete tail separately. The row bound derives from
the existing command field's maximum JSON expansion; the catalogue has no row quota.

`:reports` and `:report` request this catalogue on the background reader and merge
it with saved references and notifications that arrived during the read. Exact
duplicate IDs are deduplicated; changed metadata for an existing ID is an error.
Old workspace references remain usable when their owner has no catalogue. Explicit
deletion removes the catalogue even in a build with the workspace omitted.

Native `/cat` copies an open regular-file descriptor into a private report in
64KiB chunks, checks cancellation between chunks and detects changed size or
modification time. Its command echo precedes the retained bytes. It records ordinary
file reads while source writers remain unlocked. New captures have new report IDs;
refreshing a rendered report
only rereads its immutable bytes. File bytes never enter session events or
provider requests. Classic `/cat` retains its configured external pager.

The report content is outside the transport message buffer and has no report-size
quota. Existing commands retain their own output policies, including `/history`'s
scan window. Files are immutable, survive owner and workspace restarts, and remain
until explicit session deletion. Deletion recognizes only exact report basenames
and private regular files, including in builds with the workspace omitted.
Reports add no session event or provider context. A changed owner instance still
returns an unknown receipt; surviving report bytes do not authorize replay.

Clients opt into report notifications by sending `{"type":"reports"}` after
hello. This works for observers as well as controllers. The owner replays its
ordered retained `{"type":"report","report":{id,bytes,sha256,command},"error":""}`
messages, sends `{"type":"reports_ready"}` after catch-up, and publishes new
reports on that subscription. A retention failure uses `report:null` and a
nonempty `error`. Unsubscribed clients receive no notifications. Repeating the
subscription restarts replay; clients deduplicate report IDs and reject changed
metadata for an existing ID.

Deferred semantic controls retain their actual completion output separately from
the immediate admission receipt. Coalesced requests share one completion report.
Notifications add report references without changing frontend focus or drafts;
only the response to its own submitted command can auto-open a report. Notification
replay covers the live owner instance; disk-catalogue discovery covers owner restart.

Draft snapshots contain `route`, `revision`, `text` and byte `cursor`.
Draft refusals echo a valid `edit` token, independently of submission IDs.
Unsolicited snapshots use `edit: 0` and `status: snapshot`; they begin only
after a controller requests the draft capability. Observers and older clients
receive no unsolicited draft text. Updates and submissions run on the same
presentation owner. Drafts are ephemeral owner state; editing them adds no
journal event or model input.

A revision-aware submission adds `route` and `draft_revision`.
The revision and exact text must match the owner draft for that exact route. Legacy plain
submissions remain supported. Duplicate request IDs return their saved receipt
before consulting the current draft, so later edits cannot invalidate a receipt.
On successful admission, the owner clears the draft only if that exact revision
is still current. A newer edit, including one from a replacement controller,
survives the older admission. A `discarded` result accepts and clears the matching
draft without creating a model input event when the selection is `none`. Its text
is never replayed after a model is selected. The receipt's `draft_cleared` is the
resulting empty-draft revision, or zero when no draft was cleared. Clients use that identity
to distinguish admission's clear from an independently edited remote draft.

## Private query routes

With `irc_queries`, `route` is either the string `rollout` or an object with
exactly `connection`, `conversation`, `generation`, `identity` and `peer`.
The first two fields are lowercase32-hex IDs; generation is a positive integer,
identity is `operator` or `agent`, and peer is the retained nick. The selected
owner supplies the session namespace. Query sends and writable drafts require
operator identity. Agent rows support observation; writing them is rejected.
The owner resolves its current destination number and checks the frozen handle
on the IRC connection's owner thread. Unknown, foreign, stale and wrong-role
routes cannot become channel messages or model prompts.

Each exact route has its own draft, cursor and revision. Two windows using the
same route share that draft. A renamed peer or changed connection generation
has a different handle; the earlier draft stays available under its old handle
and sends fail until the user explicitly chooses a current recipient. Clearing
one submitted revision leaves every other route and newer revision unchanged.
Draft subscriptions follow the last requested/edited route; a client switches
with `draft_get` and reconciles other clears through their submission receipts.

`/query ADDRESS [TEXT]` uses the captured endpoint scope and returns an optional
`selection` route in its completed receipt. The frontend applies that selection
to the originating window. It leaves the classic selected tab intact. `/msg`
and `/notice` return ordinary command receipts, and `/me` uses the supplied query
route. Plain private input is admitted during active provider work without
adding model steering. Private `committed` confirms durable local send admission;
IRC delivery state remains in the typed journal events. A partially admitted
send cannot be replayed merely because its remaining chunks failed. Input
consisting only of empty or stripped lines is rejected without clearing its draft.

## Protected IRC history

A supervisor can read one page of protected IRC history for the current route at
a specific journal position. The read leaves input control and drafts unchanged.

On an owner advertising `irc_read`, send exactly `type: "irc_read"`, `session`,
`instance`, `watermark`, `route` and `before`. Copy the session and instance
from capabilities and the `seq`, `end` and `sha256` watermark and exact channel
or query route from the same state. Use integer zero for `before` to start at
the watermark, or an exclusive journal sequence to continue. A channel covers
both local roles in that room at the admitted endpoint. A query covers only its
connection, conversation and local identity. Supervised owners publish only
operator queries in the `queries` catalog. The catalog pairs each route with
its recorded endpoint.

A successful `irc_read` reply carries `status: "ok"`, echoes the session,
instance, watermark and route, and includes `rows`, `next_before` and `more`.
Rows are chronological and contain `seq`, `kind`, `stream`, `sequence`, `nick`,
`text`, `direction`, `send_id`, `state` and `gap`. Strings default to empty
and sequences to zero when absent. Only chat rows carry protected nick and
message or notice text. Public chat uses the native stream and sequence for
deduplication, and delivery transitions remain separate. A native catch-up gap
sets `gap` to true. Use `next_before` when `more` is true even if the page
has no rows. The reverse scan advances by examined records, up to 100 records
or the 4 MiB journal scan budget. The reply limit is 512 KiB and the scan and
masking share a five-second deadline.

An owner advertising `irc_private_v1` also accepts an explicit integer
`retained: 1` on an operator query. The owner checks the exact query and
journal watermark before and after the read and echoes `retained: 1` on
success. Use the original local operator route from the current catalog,
including on a disconnected owner. The default live request still requires
live access. A retained request cannot open a query, send, acquire control
or change the draft. A verified fixed-gateway Resume can serve the restored
catalog from its own journal with fresh owner scope and the original masks.

The managed writer uses the complete retained credential snapshots from a
key-only launch or verifies the current subscription sources and continuous
chat masks. Eligibility ends at the first configuration reload attempt. A live
read also requires an active stream pair.

During provider activity on a managed v2 subscription or fallback session,
the joined operator route for the shared Team channel can read committed
room history from before the active protected turn. The owner verifies the
active turn and open response, when present, and checks the same protection,
source revision and literals before and after the read. The read uses the
writer's existing mask set. An open direct subscription response also
requires the dispatch revision. The page echoes the
original current watermark. Its reverse scan uses the earlier of the
validated cursor and the turn start, with zero selecting the turn start.
The channel uses the ordinary current page when the provider and response are
settled. Active contact and private query reads remain unavailable.

The owner returns `{"type":"irc_read","status":"unavailable"}` for unsupported
authentication, incomplete masks, malformed or stale scope, an unsettled or
replaced journal, or a failed or oversized scan.
The owner closes an in-progress reply if its state changes during transmission.
Accept only a complete reply with all four matching scope fields. The protocol
defines no persisted IRC proof or raw history fallback.


## Protected turn activity

A supervisor paired with the qualified History helper can request `activity:1`
when reading the newest protected turns or qualified public display page. The
request and reply use the same verified journal cut as the page. Timing remains
an independent request. Earlier pages and IRC room requests keep their existing
wire format. The public display reader tracks fixed model-facing response
corrections as inputs to the following response in the same turn. The correction
text and discarded fragments stay outside the transcript.

The reply includes `activity: null` when a latest-turn sample is unavailable.
A sample identifies the `turn_id` and carries `assistant_messages`, `tool_calls`
and `tool_rows`. Counts cover the verified turn through the page cut. Each
committed public assistant item contributes once. Each local call contributes
once when its validated start commits, including a call still running. Provider
search, reasoning, and private messages contribute no activity. A supervisor
can display the sample with a matching observation of the same owner, turn and
cut.

Protected open turns can return up to 16 tool rows in `tool_rows`, subject to
the page limit. Closed protected groups and qualified public display use the
ordinary page rows. Tool rows carry the `event/<seq>/tool_started` or
`event/<seq>/tool_finished` ID and its corresponding fixed label. The open
rows convey display evidence only. Adjacent protected receipts remain the
proof for sealed groups and for recovery.

## Retained session presentation

New owners publish an optional `presentation` position alongside the independently
validated canonical journal position. Its `origin` is the first canonical ordinal
covered by the retained display stream. `tail` contains the native-framing end,
next sequence, turn count, previous batch offset and base64 digest. Display
ordinals after `origin` belong to this auxiliary stream; they must never be passed
to model-journal APIs. Missing positions retain the older canonical-history path.

The private `.view-presentation.snb` file uses the existing checked native batch
framing and session identity. It stores ordered typed UI operations, including
submitted labels and transient notices, plus references into canonical native or
legacy history. The presentation thread owns append and publication. A failed
append freezes the last successful position, publishes `presentation_error` and
leaves session input available. The frontend displays a changed error once.
Subsequent state updates retain that bound until the owner is restarted.

Local feedback records carry their captured route. Query selection matches stable
connection, conversation and local identity; public channel events share the two
local identities under the canonical event selection rules. Unrouted output belongs
to the rollout. The canonical prefix and retained operations use one IRC event
predicate, preserving private query separation through paging and search.

The history worker applies the shared session renderer into its styled sink.
Public-byte filtering joins fragments before rendering, including protected
prefixes at an incomplete boundary. The shared rollout path carries source
positions through UTF-8, citations, Markdown and wrapping. Prompt separation comes
from the same terminal output bookkeeping used by standalone sessions. Window code
places that result and responds to new owner positions without waiting for the
stored-snapshot polling interval; an in-flight read completes before a newer bound
is read. Anchored reads resolve the source position and fill forward from it.

## Terminal command references

`terminal_commands` advertises a capability-gated SA/5 frame, type20 (`COMMAND`).
Its64-byte request contains the32 ASCII lowercase-hex owner-instance bytes followed
by the32 request-ID bytes. Only a bound classic terminal can send it, after its
BOUND barrier. It refers to a saved command whose semantic receipt is `terminal`;
no command text is interpreted from terminal input bytes.

The owner retains the command text until dispatch and verifies its instance,
receipt, current attachment and queue availability. Its65-byte reply echoes the
reference and appends0 (refused, no new effect) or1 (admitted/already admitted).
Following keyboard input waits for this acknowledgement. Admission queues the
same engine command while preserving the classic editor's independent draft.
The receipt changes to `pending`, then `completed` or `rejected`; duplicate
references never enqueue another execution. Terminal /config and /send keep
their receipt pending through the editor, transfer or asynchronous pager. Their
final report includes deferred configuration output. The owner publishes the result
before detaching that command's original terminal generation. Every service step
rechecks the generation, so a lost/replaced attachment cannot be detached by an
older completion. Other terminal commands remain attached until /s d.

VM automatically hands off only a newly submitted terminal-required command.
Saved pending requests and failed/uncertain handoffs require explicit :classic
or :recover. An owner restart changes instance and cannot consume an old reference.
Classic SA/5 clients send their existing frames; older owners never receive the
extension because they do not advertise this capability.

## Presentation boundary

A bound semantic controller retains the canonical owner editor and prompt
state. Transcript fragments go to durable history and typed state publication;
the owner skips the second classic transcript render. Detach and disconnect keep
that render suspended while the owner continues retaining output. A classic
reattachment restores its ordinary prompt and history catch-up boundary, including
output that began under a semantic controller. Reattachment during an unfinished
item shows its committed prefix through history catch-up and restores the classic
renderer for later fragments. That renderer-only continuation adds no duplicate
operation to the canonical presentation. Output ownership survives closing the
terminal editor, so a headless owner's final resume hint remains retained without
writing to the host terminal. Command reports use
immutable presentation files; external I/O uses the capability-gated terminal
transaction above. The protocol grants no frontend-supplied shell operation.

## Private committed turn evidence

On POSIX, invoke `--internal-stop-evidence-v1 ABS_DOTDIR FULL_NATIVE_ID` on
private pipes. Write one JSON object and close stdin. The request names
`directory` and `journal` as `{device,inode}` objects with nonnegative
integer device numbers and positive integer inode numbers. It has `from`
and `through` bounds, each shaped as `{seq,end,sha256}`. Sequence and byte
end are positive signed 64-bit integers. Digests are lowercase SHA-256
hexadecimal strings. An optional `turn_id` is a full 32-character lowercase
hexadecimal native turn identity. Omit it to verify the chain alone.

The helper opens the private canonical source read-only and verifies both
bounds on the same descriptors. Equal bounds must match exactly. Distinct
bounds advance in both sequence and bytes along the same verified chain.
Binary bounds address complete batches. Legacy JSONL starts from the
caller-authenticated exact lower envelope. The supplied upper bound is
the ceiling even when later bytes exist. The helper checks the descriptor
and path identities before returning evidence.

The caller supplies the original journal custody and the observed active
turn at `from`. For a terminal read, the helper verifies all of
`(from, through]` before accepting the ending. A later turn can start after
the target ends. Reused target IDs, conflicting endings and invalid tails
within that interval hold the proof. A response ending or a cancel intent
supplies no turn ending.

A successful `verified` reply echoes `session_id`, `directory`, `journal`,
`from` and `through`. When requested, `terminal` contains `turn_id`,
`sequence`, `origin`, `reason` and one native `kind` from
`turn_completed`, `turn_completed_silent`, `turn_failed` or
`turn_interrupted`. Only interruption supplies an origin and reason.
Its origin is `user`, `recovery` or `output` and its reason is `cancelled`,
`process_lost`, `output_lost` or `session_recovered`. Other endings use empty
strings for both fields.

Refusal returns only `{"type":"error","code":CODE}` and exits with status 2.
Codes are `absent`, `custody`, `invalid_chain`, `unsupported` and `limit`.
Success exits with status 0. Frames are capped at 2048 bytes. The lower
prefix is capped at 32 MiB and the interval at 4 MiB and 100 records. The
five-second deadline is cooperative. The caller can impose an earlier
process deadline and rechecks custody and authority before using a reply.

For a stopped managed Room, `operation: "room_close"` takes both file
identities and bounds, `role` (`lead` or `member`), and the admitted
`endpoint` (`team/` plus its ID), `connection` and `generation`.
The caller holds stopped file custody, authenticates the lower cut and route,
and independently proves the exact stopped owner and settled physical EOF.
The helper verifies the binary session and complete batch anchors, requires
`through` to equal physical EOF, and checks only the bounded added interval.
The lead can have incoming agent channel QUITs at the admitted generation.
Both local identities must then disconnect from the channel and connection
at the next generation, followed by the unrouted endpoint removal. Each
local channel disconnect must carry typed membership metadata with
`joined=false` and `rejoin=true`. The admitted route identifies the endpoint,
connection, generation and fixed `#team` channel. The suffix decoder validates
the conversation and membership IDs, whose admitted values are outside this
request. Other events, work flags, delivery effects and discarded transport
bytes refuse.
The response replaces `operation` with `type: "room_close"`, adds
`session_id` and echoes the remaining request fields. The existing frame,
interval and time limits apply. The authenticated lower prefix is not replayed.

For an unprepared stop, set `operation` to `settled_eof` and send the
expected `instance_id` and the `directory`, `lock`, and `journal` identities.
The caller proves the exact stopped owner on a changed boot and keeps
writer exclusion through use of the result. The helper also holds a
shared read lock on the named private lock file during discovery.

For ordinary sessions with a single link to the lock file, the witness in
`.managed-cold.json` binds the expected session and instance, file identities
and startup frontier. The helper loads a read-only native snapshot, verifies
the chain from the startup frontier through physical EOF and requires
settled state. A `settled_eof` reply contains `session_id`, `instance_id`,
the three identities and `through`. It includes the saved private
`auth_revision` only when the witness includes it. The caller separately
verifies the protected prefix and original input or peer startup proof
before issuing a resume.

For a stopped managed recovery owner, send the same `settled_eof` request
with that owner's `instance_id`. While holding the shared lock, the reader
checks that `lock` and `lock.recovery` are the only two names for the same
empty, private file. It reads `managed-cold-recovery-v1.<instance>.json`
and checks the session, file identities and startup frontier. The first
recovery owner starts at the recovery boundary B. Each later owner starts
at the previous owner's settled cut W and retains B.

The reader verifies the original boundary and the settled journal through
physical EOF. Before resuming, the caller must independently verify the
terminal handback, the sequence of owner cuts, the required protected records
and its current authority.

## Verification

`tests/test_session_view.py` drives real native owners and the local fake provider.
It covers private sockets, committed-prefix snapshots, observer status,
classic/semantic controller exclusion, generations, classic return, fragmented
and multiframe Unicode submissions, duplicate/reconnect/lost-ack receipts,
active steering, provider-wait cancellation, rejection, stalled/malformed peers,
inode-preserving cleanup and distinct detach/quit lifetimes. Existing native
session and workspace PTY suites cover compatibility at the surrounding boundary.

`tests/test_session_queries.py` covers exact query routing, independent drafts,
request deduplication across routes, nickname reuse, active-provider privacy,
query catalogue/reconnect, incoming queries and preserved classic focus.
`tests/test_session_draft.c` withholds engine admission to verify deterministic
cross-conversation edit/clear ordering and connection-epoch draft isolation.
`tests/test_stop_evidence.py` exercises committed binary and legacy ranges,
turn-ending predicates, custody refusals and passive inventory preservation.

## Pane verbosity

The optional `command_verbosity` capability allows `/verbose` requests to carry
`verbosity`, the submitting pane's current level. The shared renderer helper
parses the command and formats the same feedback as the standalone UI. The owner
returns the resulting level in the completed receipt without changing its own
renderer. Chains containing `/verbose` carry the same pane context; subsequent
verbosity queries see earlier changes. If a later command fails, the receipt
still returns the earlier applied level. Invalid levels and context attached to
lines without a verbosity command are refused;
request-ID deduplication includes the supplied level.

The workspace retains this context with its pending command and applies a
result only to the original window while it still views that buffer.
The existing Ex verbosity path owns reprojection, selection invalidation and
reading-position preservation for both callers. A closed or repurposed window
receives no effect. Older saved submissions remain readable; older owners receive
the previous request shape, with explicit level changes also applied to the pane.
Argumentless queries to older owners report their standalone level. Retained
pending commands with pane context require a workspace build supporting this
capability for restoration.

Shared terminal output tracks every trailing tool-detail newline before repainting
the composer. An expired held-tool deadline remains due until animation rendering
consumes it, so an idle prompt receives its final redraw without input. Both the
standalone display and pane projection use these output and animation contracts.

Semantic submission refreshes its label through the shared animation state before
capturing input metadata. The owner terminal can remain unpainted while panes are
attached; its cached frame therefore cannot identify current activity. Submission
clock, route and durable command ordering retain their existing ownership.

Native input admission uses the pending-submission state as well as prompt
visibility. Label refreshes from IRC or layout can configure the composer while
an engine action is pending; they cannot release subsequent typeahead. The engine's
readiness prompt carries the consumed action-queue position: a prompt issued
before newer input cannot acknowledge that input. Standalone and semantic owners
apply readiness through the same path. An explicit conversation reopen therefore
takes effect before the next message captures its route. Accepted deferred controls
acknowledge readiness after their durable intent is saved. Further input can
therefore retain admission order or close the session before an editor starts;
foreground execution still owns the composer until it returns.

The presenter publishes its ordered conversation directory in semantic state as
`tabs`: `[key, enabled]` pairs, starting with `rollout`, then configured default
rooms and additional conversations in their original arrival order. A key is a
conversation ID or an unresolved numeric destination. Classic Tab consumes the
same directory; workspace Tab and buffer navigation resolve it against their
existing buffers. Shared rooms use the operator view. Connection logs become
eligible after an explicit open; each workspace also records its own opened views
in memory and restores visible panes. A retained draft keeps its frozen route.

The directory is optional for older owners and adds no persisted format. Clients
validate it at the existing state-frame boundary and preserve their previous
catalogue traversal when it is absent. Workspace lookup builds one temporary
index, keeping navigation linear in the number of conversations. Explicit buffer
selection still exposes retained routes and model-side shared-room views.

## Private managed New startup

On Linux with native terminal and Session View support, a trusted caller can
launch a fresh named owner with this private, ordered argument vector:

\`\`\`text
--internal-managed-new-v1 --dotdir D --config F --auth-dir A --name NAME --config-sha256 H --initial-sha256 C [--allow-primary-selection]
\`\`\`

D, F and A are existing canonical absolute paths. The caller supplies one
working directory as both cwd and HOME, a foreground terminal and a connected
same-user Unix stream on FD 3. H is the lowercase SHA-256 of the bounded private
INI bytes used by the parser. The configuration explicitly selects one named
API-key provider and a concrete model. Exact token counting, fallback,
Daybreak and IRC must be off, with an empty MCP server list. The launcher
chooses the profile it authorizes. This entry creates a new named session.

For one supervisor-provided tool, append `--host-tool-v1 SHA256` after the
initial-input commitment. Place it before a trailing `--irc-control-v1`
when using both options. Pass a same-user Unix seqpacket socket on FD 4 and
leave FD 3's READY report unchanged. Use FD 4 only for this fresh named
launch. The supervisor enables credential passing on both ends and queues
one JSON packet before launch. The digest covers its exact bytes.

```json
{"v":1,"type":"host_tool","instructions":"Use host_record_result to report the outcome.","tool":{"name":"record_result","description":"Report the outcome.","parameters":{"type":"object"}}}
```

The definition fits in 32 KiB. Instructions are at most 16 KiB, the
description at most 4096 bytes, and the name has 1–58 ASCII letters, digits,
underscores or hyphens. The native owner refuses built-in names and its
reserved host namespace. The model and journal use `host_` followed by the
declared name. Use that spelling in the bound instructions. The private
socket always uses the name in the definition. The owner checks creator
credentials and rejects extra fields, descriptors and truncated packets.
The frontend closes its copy after the fork. The owner keeps its copy
close-on-exec.

An eligible writable engine call sends one JSON packet with exactly
`v`, `type`, `session`, `instance`, `turn`, `call_id`, `name` and
`arguments`. Version is 1, type is `call`, arguments is an object and the
journal-local call ID is 32 lowercase hex characters. The packet limit
is 128 KiB. Authenticate the sending writer before applying the tool and
return one packet of at most 1 KiB with `v:1`, `type:"result"`, the
same `call_id` and `status` of `committed`, `rejected` or `unknown`.
The owner permits one outstanding call and allows five seconds for each
exchange. Loss, expiry or an invalid reply after send leaves the result
unknown and retires the channel. Reconcile the original operation with
the supervisor. The owner never resends it.

The definition belongs to the original owner. A retained function-call
record conveys no execution permission. Readers that predate the reserved
namespace can refuse a journal containing one of these calls.

A package with `share/snajpagent/host-tools` containing `2\n` also
accepts repeated `--host-tool-v2 SHA256` pairs at the end of the launch
arguments, after any IRC flags. Assign a separate socket to each pair,
starting at FD 7 in argument order. This leaves the report, control and
fork descriptors in place. Apply the same packet digest, size, name and
credential rules to each definition. The owner checks the entire set
before READY. Use a unique name across both versions.

```json
{"v":2,"type":"host_tool","tool":{"name":"build_status","description":"Look up a build.","parameters":{"type":"object","properties":{"build":{"type":"string"}}}}}
```

V2 definitions carry an object schema and no instructions. The owner
presents each live tool once with `strict: false`, so optional arguments
stay optional. The supervisor validates arguments and authorizes each
call. Read-only and wrap-up requests omit the tools.

Use the same call fields with `v:2`. Both calls and replies fit in 128 KiB.
Allow up to 125 seconds for the handler. The owner waits up to 130 seconds.
A reply has exactly these fields.

```json
{"v":2,"type":"result","call_id":"44444444444444444444444444444444","status":"committed","output":{"state":"passed"}}
```

For a confirmed operation, return an object or a nonempty string. The
model sees compact JSON or the original text. For a refusal without
effects, use `rejected`. If the operation may have taken effect, use
`unknown`. Both require a nonempty explanation and the model sees the
status with it. A valid reply keeps the channel open. A lost, late or
invalid reply retires only that tool and leaves its outcome unknown.
Check the original operation before deciding whether to retry.

For a fixed managed IRC cohort, append `--host-context-v1 SHA256
--irc-control-v2`. A lead retains `--initial-sha256 C`. A fresh peer
supplies the single `--peer` flag in its place. FD 4 accepts one packet
with the same credentials, digest and size checks as a host tool definition.
Its complete shape is `{"v":1,"type":"host_context","instructions":"…"}`.
The owner closes FD 4 after reading the packet and supplies the instructions
as developer context on shared provider requests, including compaction. The
provider must support individual developer items. The packet defines no tool.
FD 3 reports READY as usual. FD 5 holds work while the supervisor joins the
owners to the room. The original lead Submit commits and returns its receipt
while held. Once joined custody accepts RUN, the lead dispatches that input
once and peers can accept addressed work.

A peer publishes `startup:{seq:1,end,sha256,context_sha256}` in SV/1 state
and in its shutdown proof. The first three fields bind the durable
`session_created` boundary. The last field identifies the frozen FD 4 packet.
Use the peer's `startup` object in the protected turns request in place of
`initial`. A verified passive prefix has an empty turns page. The first
covered turn can follow passive IRC records and begin with a verified IRC
admission. To resume, retain the first nine cut fields and append
`:peer:<end>:<sha256>:<context_sha256>`. Pass the same context on FD 4 and
wait for authenticated RUN on the successor's newly joined FD 5 custody.

A fixed v2 IRC owner can use a gateway with one subscription fallback.
Supply the API-key gateway first and the canonical `codex` ChatGPT profile
second. Freeze the literal fallback model and effort in `fallback_model`
with `fallback_daybreak=true` on `codex`. Include the exact
`[model-limit PROVIDER/MODEL]` effort, disable exact token counting on both
profiles, and use developer items on both. The owner retains
`managed_new_off_v1` and the supervisor keeps the original startup suffix.
The attached terminal can inspect the frozen fallback with `/fallback`.

A shared call can switch only after a structured availability failure
with HTTP 502, 503 or 504 and a clean response boundary. The owner checks
the bound subscription account and the catalog's Daybreak option before
sending the fallback request. It preserves the turn and completed tool
results. The next shared call uses the gateway again. Private IRC jobs
stay on the gateway with their separate request and reply route.

The typed turn proof matches the failed gateway response, fallback
transition, subscription response and any later gateway continuation.
If the user cancels during catalog lookup, the protected turn closes
without a subscription response. If the authenticated catalog lacks the
requested entitlement, the owner reports Daybreak as unavailable and
withdraws the pending fallback. Both closes preserve masked History when
the gateway failure and pending fallback are proved.
The original live writer retains credentials used by the transports for
masking. It masks the local copy of IRC messages and notices before
recording them and checks current sources and routes around each IRC read.
The protected turn reducer accepts native hosted-search observations for the
matching turn during an open response. Native storage validates their payloads.
Protected turn receipts omit the search rows, actions and sources. The
observations leave the ordinary tool calls and response state intact.
Covered shutdown verifies the original reconstructible sources and the
displayed text through the sealed watermark. A settled owner with a
complete masked typed prefix can also prepare a shutdown without a resume
proof when the credential revision changes.
On covered shutdown a mixed or fixed subscription lead and peer include
`auth_revision`.
Append that revision to the lead's original-input cut and after the
context hash in a peer's cut. A peer can prove an unused journal through
its existing startup anchor. The successor checks the credential revision
and continuation scopes before READY. Covered IRC pages include sealed
chat for the current routes and saved participant queries. Private reply
jobs use only records after the cut.

With the optional final argument, the launcher supplies exactly two profiles.
They are either two API-key profiles, or an initial API-key profile followed by
the literal `codex` ChatGPT profile at its standard endpoint. The mixed form
requires an already loaded credential for one nonempty account. Exact token
counting stays off. The owner accepts the configured primary tuple.
Every other choice requires a literal
`[model-limit PROVIDER/MODEL]` entry listing the requested effort in
`reasoning_efforts`. The initial and selected model names must be literal. A
model alias is ineligible even with a matching limit entry. A wildcard or
cached catalog entry alone cannot authorize a choice. After the initial input,
an idle owner can accept
`select_primary` or one unsaved `/model PROVIDER/MODEL/EFFORT` command from the
attached terminal.

The mixed form can name one literal `codex` fallback tuple and enable
`fallback_daybreak` on that provider. Only a complete, unambiguous 502, 503 or
504 response before output, tools, retry or policy activity can use it. The
owner verifies the subscription catalog and Daybreak program, tries the
fallback once and returns to the selected primary for the next turn. Selecting
the subscription as primary does not use the fallback.

For the mixed form, the owner retains a bounded private union of the access
credentials it actually uses before and after renewal. It requires the same
account throughout and rejects a replacement account before adopting a reload
or sending a request. A protected response can include private reasoning items
when its final answer and continuation match the same provider, endpoint, model
and account. A fallback proof includes the clean failed first cycle, the exact
fallback transition and the completed second cycle, but supplies one assistant
row. A missing capture,
ambiguous account, overflow, reload or uncertain transition erases the private
union and permanently holds the later suffix. The mixed mode and original
account fence remain in force, so later provider diagnostics stay withheld.
Local capture, matching and rescanning share one five-second pair budget;
provider waits do not consume it. The owner erases the union at exit. The
mixed form reserves `direct_tail` for the masked Startup-peer caption described
under protected live direct text. Assistant text enters protected History after
verified closure.

After a protected pair closes, the owner can publish
`protected_direct_revision` for the currently selected primary. It does so after
an ordinary selection, a structured subscription response or one successful
fallback. Admission checks the same revision, retained sources and original
subscription account under the input append lease. A gap never rearms from
replay, and this guard does not expose a live prompt or reply preview.

The configuration editor is held in this mode. An attached terminal can ask
to reload with `/configure`. Reload requires the same INI byte digest and can
refresh retained sources from those settings. Any reload attempt, even one the
owner rejects, makes all subsequent pairs on that owner ineligible for
protection. Earlier proved history remains readable
at its original bound.

The real terminal frontend stays attached while the child reports through
FD 3. After establishing the owner, writer and view listeners, the child sends
one SA/5 READY with the lowercase 32-hex session ID and closes FD 3.
The frontend holds no copy of that descriptor. A caller verifies the exact
attached child and state before detaching the frontend. A missing READY
supplies no startup proof.

Every managed state carries exactly one integer marker. The default launch sets
\`managed_new_off_v1: 1\`. A launch with \`--allow-primary-selection\` sets
\`managed_new_select_v1: 1\`. Both keep automatic goal maintenance off. The
marker stays fixed for the life of the owner. State reads and controller
negotiation can proceed while initial input is held. During that hold, dispatch
accepts only the current controller's plain rollout Submit.
C is the lowercase SHA-256 of the concatenated ASCII request ID (32 lowercase
hex characters) and SHA-256 of the exact submitted text (64 lowercase hex
characters). The writer checks it again at admission and holds the originating
generation through the durable input append. The durable event consumes
the hold, including when presentation subsequently fails. The existing receipt
and protected first-page attribution use that event's sequence and request ID.

A managed Linux owner with the official stored `codex` ChatGPT profile bound
to its shared auth directory also publishes `managed_auth_directory_v1` in
its inner state. The object contains exactly `dev` and `ino` as canonical
unsigned 64-bit decimal strings with a nonzero inode. The owner captures the
tuple once from its open directory descriptor. Reload and passive reconnect
carry the same value, including after replacement of the directory's name.
Other modes and configurations without the proved selector omit the field.
The tuple describes directory custody. Enrollment, the active credential
snapshot and provider entitlement require their own evidence.

Model create, rewrite and resume goal actions remain held. An explicit
operator goal start or resume from the attached terminal may arm manual
continuation. Each new goal turn checks the active goal set and retains the
attachment generation of that explicit command. Provider requests, retries
and compaction require that same live generation. A replacement attachment
can observe the owner. An explicit start or resume grants new work from that
attachment. Goal status, guarded completion or blocking, and safety pause
retain their existing purpose. Attachment and reload retain the startup policy.
