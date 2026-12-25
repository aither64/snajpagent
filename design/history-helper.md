<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Managed history helper

The managed launcher uses one private helper per authorized retained source.
In a VM-enabled build, run
`snajpagent --internal-history-v1 ABS_DOTDIR FULL_NATIVE_ID live|stopped`
with private pipes for standard input and output. The launcher owns access
checks, workspace and incarnation binding, child lifetime and the distinction
between a live owner and a proved stopped source. The helper opens the exact
private session directory and verified journal prefix read-only. It opens no
writer lock and creates no store, index, socket or owner. Regular VM and CLI
entry points retain their existing behavior.

## Stream protocol

Send one UTF-8 JSON object per line and wait for its response. The startup
object is `{"redactions":[]}`. It carries an immutable snapshot of the
literal values the caller needs scrubbed. Pass it on the private input pipe.
Use an empty array when the source has no such values. The helper reads no
configuration, credential files or provider environment. The caller must
replace the helper when the redaction snapshot changes. Native filtering
removes structured provider continuation and credential fields. The supplied
values also pass through the native literal redactors, including the complete
assistant item before preview truncation. Text containing an unknown literal
is outside that guarantee.

Startup accepts up to 32 KiB including the newline and up to 32 nonempty
values of at most 16 KiB each. Successful setup returns
`{"type":"ready","session":"FULL_NATIVE_ID"}`. Ready identifies the fixed
target. The first page verifies the journal.

For subsequent requests, send an object with exactly two fields

- `watermark` is an object containing `seq`, `end` and `sha256`. These
  are the last committed sequence, byte end and lowercase SHA-256 boundary
  from the exact owner's SV/1 observation or a proved stopped source.
  A stopped helper can also accept `null` on its first newest read to
  discover the final complete bound. An incomplete stopped snapshot resets.
- `before` is an exclusive canonical sequence, with zero selecting the
  newest page at the requested bound. Page request lines are at most 512 bytes
  including the newline. Duplicate fields and unknown fields are invalid.

A successful page contains `type: "page"`, `session`, the certified
`watermark`, `next_before`, `more` and chronological `rows`. Use
`next_before` with that watermark for the next older request when `more`
is true. The cut strictly decreases and can advance across an empty page.
A terminal page has `next_before: 0` and `more: false`.

An error contains `type: "error"` and a single `code`.

| Code | Meaning |
| --- | --- |
| `invalid` | Arguments, framing or request fields are invalid. An oversized or truncated line closes the stream. |
| `expired` | A newer verified live prefix displaced this bound. Request a fresh newest page. |
| `reset` | Source, identity or bound proof was lost or contradicted. Re-admit the retained source. |
| `limit` | Verification or projection exceeded its budget, or one sequence group could not fit. |
| `unavailable` | The helper could not complete the read. |

A failed source read closes the stream after its error. EOF between requests
ends the helper. The caller owns a process deadline for filesystem stalls and
other delays that cooperative cancellation cannot interrupt.

## Projection and bounds

Each row contains `id`, `role` and `text`. Operator input and steering
map to `user`. Assistant messages and refusals map to `assistant` from
completed, failed or interrupted response snapshots. Each terminal item uses
the native response ID and public item ordinal. The complete item supports
redaction and stable overlap in the shared pager. The forward mode presents provisional fragments separately. Tool starts and finishes map to
`tool` with a fixed label and native sequence-based ID. Arguments, results
and process handles stay private.
The history projection excludes raw journal records, reasoning, provider
continuation, process streams, IRC events and system-generated prompts.
Native blocks carry no verified
turn ID or timestamp in this stream. Text previews preserve UTF-8, replace
terminal controls and add a truncation marker when bounded.

One page has at most 100 rows, 16 KiB of text per row and 512 KiB total
including the newline. The helper budgets for shared JSON escaping and
metadata. It retains whole sequence groups and cuts at the earlier edge of
the retained suffix. A group that alone exceeds the page limits returns
`limit`.

The VM uses one 4 MiB reverse scan step and visits at most 100 journal
events. Terminal snapshots and fixed tool labels avoid dependency scans
across the page boundary. A scan can decode one complete record larger
than its remaining allowance. Native
batch verification and index reads can transfer additional bytes. The
five-second cooperative deadline applies to authentication and projection.
Initial binary verification walks the committed prefix. Warm live appends
verify appended batches. The helper keeps one verified prefix and one
serialized page. Repeating that page checks source identity without
reprojecting. A stopped admission keeps its initial verified prefix for the
life of the helper. Advancement evicts the prior live prefix.

## Live forward previews

Invoke `--internal-history-v1 ABS_DOTDIR FULL_NATIVE_ID forward` with the
same private setup frame. Ready is
`{"type":"forward_ready","session":"FULL_NATIVE_ID"}`. Every request
contains only a non-null `watermark` from the exact live owner's committed
view. The helper uses native binary journals and verifies the requested
prefix. The caller holds admission and the complete literal snapshot
through publication.

Each successful read returns a single object with these fields

- `type: "preview"`, the fixed `session` and the certified `watermark`
- `status: "ok"`, `"gap"` or `"limit"`
- `durable_seq`, an invalidation boundary for the reverse page
- `rows`, the complete current set of assistant or refusal previews in
  public ordinal order

A row contains `id`, `role: "assistant"`, `text` and `clipped`. Its ID is
the native response ID, a slash and the decimal public item ordinal.
The consumer replaces its whole provisional set on every valid reply,
including an empty set. Terminal records clear provisional rows. The
reverse page supplies committed terminal rows, including authoritative
text and the same IDs for items it retains. Correction prompts, provider
metadata, tool data and raw records stay inside the reader. Previews require
an explicit zero IRC watermark on the response start and the caller's
authorization for the whole response audience.

The reader starts with a bounded lookback to a proved response start or
a closed response or turn boundary. Subsequent reads verify the exact
native suffix and continue from the last admitted bound. Identical bounds
revalidate file identity and reuse the serialized reply. On a certified
gap or limit the reply has an empty set and rebaselines `durable_seq` at
the certified bound. The next proved start or terminal can reestablish
the projection. Bootstrap also initializes `durable_seq` at the bound.
Thereafter visible input, steering, tool labels and terminal observation
advance it to the relevant event sequence. Pure fragments leave it intact.

The reader requires contiguous offsets and matching response, turn, cycle,
public ordinal, kind, phase and fragment IDs. A contradictory bound,
changed source identity or malformed projection returns `error/reset`
and closes the stream. Exhausting verification time before a certified
bound returns `error/limit`. The caller replaces the helper after owner
replacement, authorization loss or a change to the protection snapshot.

Redaction scans only the suffix and retains unresolved literal prefixes
privately. A snapshot masks any unresolved prefix, including the first
half of a literal committed across two fragments. Matching occurs before
control replacement and UTF-8-safe clipping. Preview text is capped at
16 KiB per item, with at most 100 rows and 512 KiB per frame. Lookback
and suffix projection each use one 100-event, 4 MiB scan step. Native
verification can read additional bytes, including walking the prefix on
cold open. The read uses the five-second cooperative deadline and the
caller's enclosing process deadline.

The owner can keep one preview in memory for a verified direct response on the
first transport attempt. It borrows the transport's complete set of literals.
The preview advances only where accepted live deltas match acknowledged journal
appends. The owner withholds unresolved literal prefixes and checks the rendered
text for literals that formatting could recreate. The preview stays out of the
journal and is available only through the owner's
[protected live direct text read](session-view.md#protected-live-direct-text).

## Protected completed ranges

Invoke `--internal-history-v1 ABS_DOTDIR FULL_NATIVE_ID protected` on a private
pipe. The helper sends `{"type":"protected_ready","session":"FULL_NATIVE_ID"}`
before reading requests. This mode takes a committed native watermark, the
expected historical producer instance and inclusive positive sequences. It
opens neither credentials nor a writer. Each request is an independent bounded
verification against the caller's admitted prefix.

```json
{"watermark":{"seq":27,"end":4096,"sha256":"<64 lowercase hex characters>"},"instance":"<32 lowercase hex characters>","first":23,"last":23}
```

A successful `protected_page` echoes `session`, `watermark`, `first` and `last`.
The `proof` contains the policy version, producing instance and the verified
`terminal` and `receipt` watermarks. The receipt is the physically adjacent
optional record. Rows contain only `id`, `role` and `text`, with the same
assistant row IDs as the reverse reader. No literal set is accepted. The
existing live, stopped and forward modes retain their fixture contracts.

`{"type":"coverage_hold","reason":"unsupported","rows":[]}` means that the
requested range has no complete coverage. A conflicting source or binding uses
`contradiction`. A bounded verification or projection uses `limit` when it runs
out of work or space. The helper rejects malformed requests separately. The
first slice requires one whole protected terminal group and holds a range
containing uncovered input, tool, streaming, failed or interrupted rows. The
reader bounds the native prefix at 32 MiB, page traversal at the native history
page budget and the cooperative verification deadline at five seconds.
A reopened helper can recheck the original producer and bound with no token.

The producer requires `exact_token_count = false` for the serving provider.
Requests that included workspace or global work-note text, skill catalog
entries or catalog diagnostics remain uncovered. Removing those sources after
projection leaves the response ineligible. Observed hosted or other auxiliary
provider activity also leaves the response uncovered, including activity absent
from the final graph. The producer checks streamed and terminal-only message
parts before normalization. Text and refusal parts can qualify with absent
annotations or an empty annotations array. Nonempty annotations, unknown
fields and inert parts leave the response uncovered even if subsequent
snapshots omit them. A nonempty or malformed response output aggregate outside
the completion frame also leaves the response uncovered. This includes
progress and keepalive frames whose aggregate the message reducer skips.
The observation persists across transport retries of the same request.

### Protected first page

On the same private pipe, send the closed request below with the original
managed SV/1 input sequence and request ID and the identities of the open
session directory and binary journal. File identities use canonical unsigned
decimal strings. Sequence and end coordinates are positive signed 64-bit
integers. The native binary header occupies 96 bytes.

```json
{"watermark":{"seq":8,"end":4096,"sha256":"<64 lowercase hex characters>"},"instance":"<32 lowercase hex characters>","first":1,"last":8,"initial":{"seq":2,"id":"<32 lowercase hex characters>"},"directory":{"dev":"1","ino":"2"},"journal":{"dev":"1","ino":"3"}}
```

A `protected_initial_page` includes the `session` and echoes `watermark`,
`first`, `last`, `initial`, `directory` and `journal`. Its `proof` contains
policy 1, the original `instance`, `turn` and `response` IDs, and the
verified `terminal` and adjacent `receipt` watermarks. The
receipt sequence is the terminal sequence plus one. The requested watermark
also covers a distinct, later `turn_completed` for the same final item.
The helper checks the directory and journal descriptors against the current
names through refresh and before returning the frame.

A successful page contains two whole previews in order, the user
`event/<seq>/input_received` and the assistant `<response_id>/0`. The user
preview comes from the committed pending input consumed by the first direct
turn. Version 2 binds it to the producing request before the writer discards
the literal union. The scan covers the full range from sequence 1,
including contiguous matching output fragments that contributed to the
terminal item. Startup name and options, checkpoints and admission without
steering contribute no rows. Additional visible input or output, uncovered
events or a missing close hold both rows. An assistant-only version 1 receipt holds the
composite request. The 4 MiB scan, five-second cooperative deadline, 16 KiB
preview and 512 KiB frame limits also apply. The protected modes share
hold and malformed-request replies.

The caller supplies the authorized journal, verified watermark and original
producer instance. Native verification authenticates membership in that
prefix. The caller controls access and can withdraw permission to publish.

### Managed fork snapshot and child pages

Add `snapshot: 1` to the protected first-page request to obtain one complete
plain prompt and final answer for a managed fork. The helper accepts only a
closed source with exactly that exchange. It returns `protected_snapshot` with
exactly `type`, `session`, `watermark`, `first`, `last`, `initial`, `directory`,
`journal`, `proof` and `rows`. Each text is nonempty and at most 16 KiB. The
caller computes `snapshot_sha256` from the exact UTF-8 byte strings `user`, the
user text, `assistant` and the assistant text, in that order. Each string is
prefixed by its unsigned 64-bit big-endian byte length. There is no text
normalization.

A qualified goal directory uses `snapshot: 2`. The same exchange may be
followed by verified goal metadata through the exact watermark. This reply
adds `snapshot: 2` and contains only the two protected conversation rows.
Read the directory and its fields separately at a matching revision.

#### Whole-conversation transfer

The private `snapshot: 3` request contains `snapshot`, `instance`,
`watermark`, `directory`, `journal` and either `initial` or `startup`.
Use the protected helper and the existing file identity, watermark and
origin encodings. For the qualified original fixed-gateway lead with an
in-turn compaction and missing turn receipts, use the display helper with
its frozen configuration and credential sources. Include `initial` and
the ordered `input_sha256` for that request. A refusal on the protected
helper cannot authorize this alternate request.

The helper verifies the full source prefix and independently reconstructs
settled native state at the pinned physical EOF. Protected transfer requires
closed receipt coverage or a proved empty Startup peer. The fixed-gateway
transfer checks typed input admission, response and turn closure, compaction
scope and exact text under both source masks. A changed cut, unresolved work,
an unsupported source or a row that needs redaction or clipping holds the
whole transfer. The verified source and its journal format stay read-only.

An independently qualified original Startup peer uses the same private
transfer with `startup` and `input_sha256` for empty input. The display
setup uses the matching Startup anchor and original credential `witness`.
Use a separate transfer helper slot at the exact idle pin, after a typed
strict coverage refusal. The full scan verifies both anchors, channel
admission, fixed provider and closed turns before the settled EOF check.
The scan consumes typed instruction references without opening their files.
Only unchanged assistant text goes into the peer snapshot. Public pages
can apply masking or clipping and carry their own paging proof.

The reply contains exactly `type` (`protected_role_snapshot`), `session`,
the complete echoed `request` and a private `rows` array in conversation
order. Assistant rows contain `role` and `text`. User rows add an `input`
object with the original `seq`, `event` (`input_received` or
`steering_added`), consuming `turn_id` and exact request `id` when
available. Later direct inputs on the fixed-gateway path omit `id` and
require an independent receipt join at the exact original event. Steers
retain their source sequence even when several are consumed at one
response start. A proved empty peer returns an empty array. IRC input,
tool internals and goal records have no transfer rows.

The request limit is 768 bytes, and the reply limit is 512 KiB, both
including the final newline. Each text is nonempty and at most 16 KiB.
The caller holds the role, owner and delivery proofs and checks every
contributing operator input before stripping provenance from the
destination seed. The caller also checks destination masks and transport
limits and handles goals through the separate goal proof.

A forked child uses the ordinary protected pairs reader with a request of at
most 768 bytes including its newline.
The request replaces `initial` with
`fork: {source, watermark, operation, snapshot_sha256}` and retains the child
`watermark`, `instance`, `directory`, `journal`, `through` and `before` fields.
The helper binds that complete fork object into its retained key and echoes it
unchanged. It requires the fork feature in the binary header, the unique
sequence-2 `session_forked` event and a recomputed matching role-text digest.

The fork request may also carry an exact predecessor `sealed` watermark.
Only this combination allows up to 896 bytes including the newline. The helper
echoes both objects and verifies the cut at the seed, permitted inert setup or
a closed protected prefix. The inherited pair has no producing writer. Each
subsequent group stays entirely on one side of the seal and retains its actual
writer identity.

A goal-bearing child's request uses `seed_sha256` in place of
`snapshot_sha256`. The helper checks the sequence-2 event against the seed
commitment and recomputes the role-text digest. Both child forms return the
same inherited rows and proof.

The inherited exchange is one indivisible oldest pair. It has rows
`fork/<request_id>/user` and `fork/<item_id>/assistant` and one proof with
exactly `fork: 1`, `seq: 2`, `request_id`, `turn_id`, `response_id` and
`item_id`. Those IDs describe inherited rows only; they are not an input
receipt or an executed local turn. A seed-only newest page returns that pair
with `more: false` and `next_before: 0`. After the first child turn, the page
contains the inherited pair followed by the ordinary version-3 protected pair
when they fit. Older pages never split or duplicate the seed. Ordinary parent
requests and non-fork paging retain their existing formats and checks.

An ordered per-role child uses the protected turns request with
`fork: {version: 3, source, watermark, operation, seed_sha256}`.
The helper verifies the required sequence-2 event and returns each
inherited row with ID `fork/<child>/<ordinal>` (one-based ordinal).
The exact proof is `{fork: 3, seq: 2, first, total}`. The inherited
slice is contiguous and chronological. An empty peer returns a seed
proof with `first: 0` and `total: 0` and no inherited rows.
Later local turns use their ordinary proofs.

When older seed rows remain, the response sets `next_before: 2` and
`next_seed_before` to the first returned ordinal. Request the older
slice using `before: 2` and the exclusive `seed_before` ordinal within
the same bound. That request returns only inherited rows. The caller
binds both cursor coordinates and the original seed to the authorized
child, verifies each inherited slice against the exact admitted seed
and verifies the peer Startup witness independently. The 768/896-byte
requests and 512 KiB reply limit still apply.

On mixed pages the inherited slice and its proof use the page budget
before optional tool details are considered. Only local sealed turn rows
can carry those details. They do not change the seed slice or either cursor.

### Protected direct page

Before extending the first pair to a second, the writer checks that the
serving provider is the record selected by the fixed configuration. The first
pair alone does not establish eligibility for a second. Static credential
coverage depends on the retained source snapshots and the complete transport
capture for each producing request. Provider profile names are configuration
labels. The writer uses the projection's host framing to check the direct
input and any prior pair in the actual request.

Add the integer `"direct":2` to the closed first-page request to verify up to
two direct pairs through that exact idle watermark. `protected_direct_page`
echoes the original first-page fields and `direct`. An ordered `proofs`
array replaces the singular `proof`. Each proof keeps the existing fields
and includes a closed `input` object.

| Input origin | Fields |
| --- | --- |
| SV/1 Submit | `seq`, `source: "submit"`, `request` (32 lowercase hex characters) |
| Attached editor Submit | `seq`, `source: "terminal"` |

The first proof always carries the original SV/1 sequence and request ID.
For a second pair the verifier requires the adjacent version 3 receipt and
the subsequent matching final item close. It checks each pair in order in
one forward walk, with at most two bounded receipt lookups. The frame
contains exactly two or four chronological rows with unchanged IDs and
preview limits. An open, unprotected, extra or inconsistent event holds the
whole range with zero rows. The original watermark remains independently
readable after later activity. The pipe accepts no caller-supplied literals
and applies the first-page prefix, preview, deadline and frame limits.

### Protected pairs paging

On the same private pipe, send a JSON line with exactly `watermark`,
`instance`, `initial`, `directory`, `journal`, `through` and `before`.
The original input, instance and file identities use the first-page encoding.
The line, including its newline, is at most 512 bytes. For the newest page,
set `through` to the current idle watermark's sequence and `before` to zero.
For an older page, keep `through` from the first page and use the exclusive
`next_before` returned by the previous page. The caller still supplies the
current idle watermark. The helper verifies the current prefix through that
watermark before returning any page.

A `protected_pairs_page` echoes `session` and the complete `request`. Its
`page_watermark` is the exact verified batch-end anchor at `through`. The
prefix through that anchor must end at a matching close or trailing
checkpoints. A nonzero `before` must identify a proved input in that prefix,
after the original input. The ordered `proofs` use the seven fields from
the direct page, with exactly two matching rows per proof. Each page contains
at most 50 whole pairs, ordered oldest to newest, with the same 16 KiB
previews. Both the pipe frame, including its newline, and the escaped shared
page fit within 512 KiB. When older pairs remain, `more` is true and
`next_before` is the earliest input on this page. The page containing the
original input returns `more: false` and `next_before: 0`.

Each call stages whole verified batches against 32 MiB, charging the larger
of physical extent and decoded batch size. A later watermark must extend
both coordinates. The helper finishes any pending bound before extending it.
Under the staged index root, each call accepts up to 4 MiB of records. Each
record counts as the larger of its size including the header and the size of
its projected event. To find the cut, the helper may also read the containing
batch and project the next record. Indexed dependency reads and page assembly
are separate work.

The helper retains only its private checked cut, in-flight exchange, and
closed-pair positions and identities. It checks the adjacent optional receipt
at its real record position, then waits for the matching close. The first
pair requires version 2 and later pairs require version 3. Repeated turn,
response or Submit IDs hold the entire result.

A verified idle selection preserves coverage of the preceding direct turns.
The reader follows each `model_selection_changed` event from the previous
provider, model and effort to the new values. The next turn must match those
values. An uncertain append, a reload attempt or a broken transition
permanently ends coverage for later pairs on that owner. Earlier verified pages
remain readable at their original bounds.

When a managed owner can switch between an API-key profile and a pinned Codex
subscription profile, the writer masks each protected pair with the full set
of private credentials captured across renewals and selections. The pair proof
can include private reasoning records if the final answer and ordered
continuation match the committed response and its provider, endpoint, model
and account. The helper verifies the acknowledged redacted projection and
the pair proof without opening a credential source.

If the writer cannot verify a continuation, it withholds later pairs. The
same rule applies to auxiliary output outside the pair, a changed account,
incomplete capture, automatic compaction or lost lineage. Earlier verified
pages remain readable at their original bounds. The writer erases the
private credential set and stops retaining sources for later pairs. The
original account restriction and suppression of provider diagnostics remain
in force. Protected coding turns use the separate proof described below.

### Protected coding turns

The pairs request can negotiate integer `turns: 1` from its first call. This
mode returns `protected_turns_page` and keeps the separate request identity in
every page and progress echo. It accepts the existing clean-pair and inert
Fork evidence and complete coding-turn receipts. An untagged request retains
its original pair contract.

A managed peer starts without a Submit. For that writer, send the attested
SV/1 `startup` object in place of `initial` and request `turns: 1`. The
helper checks the sequence 1 creation boundary against the journal. The
supervisor supplies the context digest from the attested owner. Passive IRC
records before the first turn produce no rollout rows. A fully checked peer
with only a passive prefix returns an empty page at the requested bound.

A version 4 proof contains `instance`, `policy`, `turn`, `start`, `kind`,
`outcome`, `close`, `receipt` and ordered `items`, plus `v: 4`. Its close
is the actual completed, silently completed or explicitly user-interrupted
turn. The receipt is immediately after that close and can equal the requested
cut. Each item matches one flattened row by role and ID. A direct proof adds
`input` for the consumed Submit, terminal or IRC admission. The first Submit
must match the original sequence and request identity. A private Submit adds
`private_input_sha256` and can yield an empty caption. Queued work identifies
the latest effective edit at consumption. Steering keeps its original event ID
at the response that admitted it. Tool rows carry fixed lifecycle labels.
Assistant rows use the actual terminal public ordinals, including proved
partials on interruption.
IRC admissions consume exact prior model-visible room records. A room turn
can appear with an IRC input witness and only its rollout output rows.
Passive chat and reminders remain in their own history. Supervised private
queries record chat without shared admission. Their reply-only model requests
create no coding turns or public rows. An older input-bearing query still
holds the protected rollout. A retained host tool selects coding-turn
coverage, which verifies tool disposition and returns only its fixed labels.

Pages contain whole groups, including a proved group with zero rows. The
existing byte bounds apply with up to 100 groups and 100 rows per page. The
exclusive `before` selector and `next_before` refer to group starts. The
helper checks the typed events and anchors before it returns the stored masked
text. An unproved response, source or cut leaves an empty hold.

For scoped read-only history, include integer `live: 1` with `turns: 1`
and omit `final`. The current watermark can include a verified open prefix.
The page echoes the request and its frozen `through` ancestor, keeping only
whole groups whose close and public receipt are at or before that ancestor.
An earlier cursor keeps the same boundary as the writer appends and closes
later groups. A verified first page can be empty before any eligible group.
A missing required receipt at the current close still holds the read.

Provider-hosted search activity may occur within a matched open response.
It contributes no protected rows. The paired reader accepts the surrounding
public text with the original writer's proof.

#### Managed recovery interval

A supervisor with separate authorization for a recovered owner can request
strict Turns over the new interval. Use `turns: 1`, the original `initial` or
`startup` anchor, the successor `instance`, `directory`, `journal`, and the
settled physical head as `watermark`. Set `through` to that head's sequence.
Include `interval: {version: 1, operation, predecessor, config_sha256,
boundary}`, where `boundary` is the exact batch end of the required
`context_recovery_boundary` event. Start with `before: 0`. The requested fields
identify the recovery and provide no authorization on their own.

The helper verifies the original anchor, boundary record and both batch ends,
the journal and index through the current head, and the successor's protected
turns. The last completed compaction ID before the boundary supplies only
provenance for the first new response. Earlier summary and transcript content
stay outside the interval. The lead's original Submit receipt belongs to the
predecessor. It occupies one standalone batch immediately after its exact native turn close
or response terminal, with the corresponding anchor. Coverage starts at zero
after the boundary. An unproved turn or a
pending adjacent receipt holds the interval. A verified empty interval is valid.
The terminal `protected_interval_page` echoes the exact request and has
`gap: true` alongside the ordinary Turns page fields. The gap records the
separate historical interval. Each returned Older position is exclusive,
belongs to a proved new group, and stays above the boundary at the same head.
The caller binds its cursor and each continuation to the authenticated
operation, seat, owner and cut, and rechecks authorization through publication.

For a verified later owner, use interval version 2 with the same fields and
`prior`, an oldest-first array of objects with exactly `instance` and
`through`. The latter is the outgoing writer's full watermark. The first
instance issued B and the outer instance is current. The helper verifies each
prior cut on the physical journal at a settled batch boundary. Each input and
its adjacent receipt must belong to one writer interval. Equal cuts mark
idle transfers and must match exactly. A new cut or chain requires a new
request and cursor scope. The caller retains independent live custody or
stopped writer exclusion and admits each earlier transfer separately.

When the full version 2 request cannot fit its frame at the largest valid
Older position, use version 3 on a dedicated pinned helper. In the same
interval header replace `prior` with `prior_count` and `prior_sha256`.
The digest covers the complete oldest-first sequence of compact
`{"instance":"…","through":{"seq":…,"end":…,"sha256":"…"}}` lines including
each LF. Start with the Newest header and wait for an exact echo in
`protected_interval_prior_ready`. Send one issuer line at a time and
require `protected_interval_prior_ack` with the corresponding one-based
`index` and session before sending the next. Each line including LF fits
256 bytes. The last acknowledgement requires the full count and digest.
Send the same Newest header again to start the physical scan. Progress
and Older use the established header on the same helper, with only
`before` changing for Older. A partial or refused sequence supplies no
page or continuation. The helper still verifies every physical cut and
each publisher still checks the exact active scope and pin.

Read original material only on a separately authorized surface at its original
proved cut. Interval pages carry no snapshot, Goal field, or whole-prefix
coverage. Keep the recovered journal away from unaware writable open and repair
paths. Older writers may treat an unknown required record as a damaged tail.

### Earlier protected bound

The supervisor can invoke `--internal-history-v1 ABS_DOTDIR FULL_NATIVE_ID
earlier` to discover a closed prefix in an original managed lead's journal.
This one-request child sends `{"type":"protected_earlier_ready","session":ID}`.
Send the exact current `watermark`, original owner `instance`, authenticated
`initial` object with `seq` and `id`, and the ordinary `directory` and
`journal` identities. The supervisor owns authority, current source custody,
and pending-delivery checks.

The helper verifies the native batch chain and the existing index through
the requested watermark. It follows contiguous v4 groups until a checked
record occupies a required receipt position or a matched, settled provider
failure closes an unsupported turn. A nonempty proved prefix ending at a
batch boundary returns `protected_earlier_bound` with `session`, the exact
`request` and the earlier `page_watermark`. Invalid or changed evidence,
a tail without a proved gap, or exhausted verification yields a fixed refusal.
The existing five-second native verification budget applies. A recovery
boundary anywhere through the requested watermark holds this original-only
operation.

For one unresolved Direct with an older saved frontier, the supervisor may
include `frontier` with the exact native `seq`, `end` and `sha256` tuple.
The helper still discovers the page bound independently. It accepts a full
match to the page bound or a frontier strictly between that bound and the
current watermark in both sequence and byte end. An interior frontier must
match a batch end on the index already verified through the watermark. The
same terminal echoes the whole request. The supervisor binds the claim before
the call and rechecks it through publication and each Older request.

Use a distinct ordinary `protected` child with the earlier bound as its
`watermark` and `through` coordinate. Keep its Older cursor scoped to that
bound. The supervisor retains the actual current pin and verifies the
earlier bound, original owner and delivery authority before each publication.
Use the bound only as a display coordinate.

### Authenticated fixed gateway display

On Linux, `--internal-history-v1 ABS_DOTDIR FULL_NATIVE_ID display` is a
separate read-only reader for a retained fixed gateway lead with an original
subscription fallback. The supervisor must authenticate the original
writer and the complete ordered input issuances and masking sources
through publication.

The private setup has `config`, `config_sha256`, `auth_dir`, `auth_directory`,
`auth_revision_sha256` and `initial_seq`. The supervisor supplies the lowercase
SHA-256 of the exact native revision bytes recorded under original launch
custody, with no trailing newline. The reader requires the original named
auth directory and a matching stable revision of the selected login.
A missing original witness holds the read. Runtime timestamps cannot
establish that witness. The reader also verifies the gateway value against
every checked gateway completion scope, including at least one completion.
It rechecks the named sources and journal before returning rows. Secrets
stay inside the reader. The response is `display_ready` with the native
`session`. Lead display, including Room, also advertises `timer_wakes: 1`
when supported.

Request `watermark`, `directory`, `journal`, `through`, `before` and
`input_sha256`. The last field hashes the ordered issuance lines through
the current watermark. The original New line concatenates the decimal input
sequence and the lowercase SHA-256 of its exact UTF-8 text with a colon.
Each later line uses sequence, previous byte end, previous journal SHA-256
and text SHA-256 in that order. An accepted plain operator Steer adds
`steer:<seq>:<turn_id>:<steering_id>:<text_sha256>` in the same journal
order. Use the actual committed text after native slash handling. The
supervisor proves the exact issued and accepted Steer against its owner,
request, turn and journal record. Each line ends with a newline.

For lead Messages with an accepted attached Direct, the private setup can
include `private_inputs`, a sequence-ordered array of exact
`{seq,private_input:{visible_bytes,literals}}` objects. The supervisor binds
each annotation to the original accepted file claim and current catalog for
the exact owner and input. For that Direct the issuance line is
`file:<seq>:<predecessor_end>:<predecessor_sha256>:<wire_sha256>:<private_input_sha256>`.
The helper validates the native annotation against the committed wire and
requires every entry to be consumed in the pinned scan. The private setup
retains its 32 KiB framing bound. Room, Startup peer and selected-objective
reads use their own setup and request scopes. Both retained lead and Startup
peer `snapshot:3` reject attachment display setup.

At each annotated input the reader adds the validated literals to both
credential masks before projecting its visible caption. Subsequent
display text retains the union. Earlier rows retain the masking verified
at their own sequence. A proved file-only input carries an empty caption.
Older scans validate the complete current input inventory while emitting
the requested frozen page. The response carries the masked caption at
the existing input event ID. The supervisor joins attachment metadata
and rechecks access separately before publishing.

The `protected_public_page` response echoes the request and identifies the
exact `page_watermark` at the frozen `through` ancestor. Rows have stable
native IDs and masked user, assistant or refusal text. User rows carry
the input event ID and the committed text projection after native masking.
A proved operator Steer uses `event/<seq>/steering_added` and the same
masking. Room uses the same witness digest and includes channel rows only.
The supervisor verifies accepted input custody and renders the native row.
Older pages keep the frozen cut and use `next_before` as an exclusive event
boundary. Messages can walk the current cut sequentially after staging
matches its canonical index prefix on the private descriptor. An incomplete
comparison uses the verified cursor. Both paths verify the full cut and
access referenced records through the verified index. Staging derives the
index entries from each batch before releasing its verified read buffer.
During each verified sequential scan step, the reader can reuse exact
host-context source tuples from the last projected response and project an
already validated response graph directly. Referenced items still resolve
against the verified cut before projection. The scan step discards its host
context when it returns.

A qualified caller can send `"read_steps":1` in display setup. The helper
echoes it in `display_ready`. For an eligible read, the helper can return
`protected_progress` with `session`, the exact `request`, `staged`,
`checked` and an empty `rows` array. The same child accepts the same request
to continue the frozen cut. Both counters are nondecreasing. At least one
advances and `checked <= staged <= watermark.seq`. Each exchange admits a
bounded quantum of complete batches or accepted records. The reducer,
masks and unfinished groups remain private to the helper. The caller
rechecks authority at every exchange. The reader rechecks its named
sources and frozen proof, including anchors when the files grow. Only
terminal validation returns rows or a paging cursor.

A stepped display setup can replace a nonempty inline `managed_plain` or
`private_inputs` inventory with `managed_plain_window` or
`private_inputs_window`. Each replacement commits to `count` and
`sha256`. Keep an empty managed list inline and leave an absent list
absent. Hash ascending decimal sequence lines ending in LF. Each private
line includes a colon and the existing input annotation digest, which
the reader verifies against the matching journal text.

During input reduction, `display_inputs_needed` echoes `session` and the
exact `request` and gives the inventory `kind` and next entry `offset`.
The caller sends `display_inputs` with that `kind` and `offset` and a
nonempty array of consecutive inline `entries`. Fit complete entries in
32 KiB including LF. Each new read starts at offset zero for each kind,
including an Older request on a reused child. Continuation of the same
read keeps the accumulated offsets. Each exchange charges input frames
to the read slice. Only accepted journal work earns progress. Before returning a page, the
reader verifies full consumption, both applicable commitments and all
ordinary input and mask checks.

A display child can reuse one masked, closed lead Newest projection after
restaging and matching the complete journal cut and index for the identical
request. It checks the current sources and rebuilds the reply and timer
expiry on every read. A changed request or failed proof clears the projection.
A non-null `final_id`
identifies an included masked row whose response and item match the latest
proved turn close at the frozen cut. This display selection supplies no
turn receipt, shutdown coverage or mutation grant.

An optional tool operation carries the recorded command or ordered literal
paths. A patch contributes only targets accepted by the patch parser. The
reader matches the recorded proposal to the start's action digest and working
directory, then checks each literal against the complete display masks. The
operation's encoded size is bounded before it joins the existing optional
tool budget. Strict pages without display masks carry tool metadata only.

The fixed gateway display accepts admitted, typed public channel input
as context. A response carrying an IRC frontier must name an admitted
source event. The display includes masked public items from completed
responses. Goal-origin and channel-origin turns add no operator input row.
Reminders and IRC-bearing partial previews remain internal.
In-turn compaction keeps the same turn identity and adds no display rows.
Its model, gateway scope, source, predecessor and completion must match
the recorded compaction. Display pages can remain available while the
original writer lacks adjacent protected turn receipts.

For a selected Startup peer, the same page can include masked `team` rows
from verified incoming channel admissions and original local channel
echoes. An admission supplies `event/<admission>/irc_admitted/<source>`;
an authored echo supplies `event/<source>/irc_authored`. Each row includes
the channel endpoint, stream, sequence and masked nick. The caller verifies
the endpoint against the selected team and uses stream and sequence to
identify the same event in the shared channel history. An Older boundary
applies to the admission or authored event. Shared chatter and private
queries remain outside this projection.

A matching response interruption, failure, capacity rejection or output
correction discards that attempt's provisional text. A later unsuccessful
turn leaves previously verified rows and their final selection available.
Diagnostic text, correction instructions and incomplete terminal payloads
stay inside the reader.

#### Selected goal objective

On the retained fixed gateway lead, add `goal_objective` to an ordinary
display request at the exact Newest cut. The selection supplies `id`,
`goal_set_revision`, `revision`, `status`, `parent` and `replaced_by` from
the authorized goal. Use `before: 0` and omit timing and Activity. The
reader checks the same named sources, input digest and journal cut as a
display page. It verifies the current goal metadata from the full journal
before, during and after a compaction. Any recorded compaction still needs
valid proof. The reader rejects objective text that would change under either
mask.

A match returns `protected_goal_objective` with `session`, the exact
`request`, `page_watermark` and the selected `objective` text. The caller
rechecks the selected goal and access through publication. This reply
contains one authorized objective field and carries no conversation rows
or paging cursor.

A caller paired with a reader that supports selected goal fields can add
`goal_field: "blocker"` or `goal_field: "wait_for"` to the same exact
selection for a blocked goal. The reader verifies the goal's blocker
source and returns `protected_goal_field` with `session`, the exact
`request`, `page_watermark` and the selected `value`. A verified older
blocker without waiting information returns `value: null` for `wait_for`.
Present values must fit the preview bound unchanged under the masks.
Older readers continue to accept the original objective request.

On a child with `read_steps`, a request can replace the individual
selection with `goal_fields`. Send one to six unique pairs of the full
`goal_objective` selector and `goal_field` (`objective`, `blocker` or
`wait_for`) in the required order. One reduction validates all selections
against the same cut. A match returns `protected_goal_fields` with
`session`, the exact `request`, `page_watermark` and the matching ordered
`values`. Each value uses the individual field's validation and mask.
Only `wait_for` may be null. If any selection fails, the whole request
has no result.

These requests check response and input continuity without constructing
chat rows. The reader can walk that full journal cut sequentially once
staging has matched the canonical index bytes through the cut on the
same private index descriptor. It keeps the verified index lookups for
referenced records. An incomplete index comparison uses the ordinary
verified cursor. The caller retains the field permission and final access
and selection checks for the exact cut.

#### Retained lead provider failure proof

The fixed-gateway lead display helper accepts a private, one-shot Newest
proof for a plain Direct. Set `through` to the current watermark's
sequence and `before` to zero and include the complete input issuance
digest, including earlier verified file annotations. The supervisor
supplies the prior accepted Direct and verifies its original owner and
[Session View receipt](session-view.md).

For an unreceipted failure on an eligible retained writer,
`failed_direct` has exactly `seq`, `predecessor` (`seq`, `end`,
`sha256`) and `wire_sha256`. For a receipted failure it also requires
`request_id` and `instance`, matching the saved request and original owner
in the adjacent v4 failed-turn receipt. The supervisor selects the query
shape for the exact writer and reader pair.

The reader matches the plain input, its predecessor and its admitted
turn to a native provider failure. Independent read-only recovery
checks the same physical EOF for settled work and pending checkpoint
upkeep. The `protected_failed_direct` response contains the native
`session`, exact `request` echo and `page_watermark`, plus `turn_id` and
`failed_seq`. The latter refers to the failure itself and may precede a
checkpoint receipt. This path supplies no conversation rows or failure
diagnostic. Admission remains a separate supervisor operation.

#### Retained lead scheduled work

For a qualified original managed gateway lead, the supervisor may request
`timer_wakes: 1` on Newest or Older. The reader matches a native timer wake
to the earliest armed schedule, verifies its consumption or rearm, and
matches the corresponding timer turn. It omits the wake from both the
operator input digest and the conversation rows. Timer identities and
prompts remain masked in the visible response. Format, ownership and
the other display checks still apply.

For lead and Startup Messages, a caller with a qualified reader can include
`timer_due: 1` in the private setup. The reader echoes it in `display_ready`.
A verified `protected_public_page` for the existing timed Newest request can
then include `timer_due_ms`, the earliest pending future deadline as a
positive JSON-safe integer in Unix milliseconds. It applies to the exact
returned watermark. An absent field leaves the deadline unknown to the
caller. A due minimum cannot establish a later wait. The deadline uses the
same scan as timing and includes no timer identity or prompt.

Lead display with `timer_wakes: 1` uses its verified wake reducer. Startup
display folds typed schedules and cancellations after its original witness.
Startup wake and input coverage still follows the existing member rules.
The supervisor rechecks the owner and watermark before using this metadata
and expires it at the deadline. Use the existing setup with previous readers,
which omit both the capability echo and the deadline.

For an original, uninterrupted fixed gateway lead with a qualified native
writer and reader pair, the caller may add `managed_plain` to the private
setup. This is a strictly ascending array of receipt-backed plain input
sequences after `initial_seq`, bounded by the existing setup frame. An empty
array enables the opt-in with zero later managed plain inputs. The inventory
covers the request watermark, including when Older returns a frozen page.
The initial, private and Steer witnesses use their existing fields. The
reader checks every declared position and keeps their existing input digest.

An unlisted plain input requires a prior validated native timer schedule.
On the qualified original writer, that schedule disables private input
protection for the rest of the owner lifetime, and the writer refuses any
later input that needs a private annotation. The reader accepts only the
typed plain event without origin, voice, attached content or read-only
admission. It marks that user row with `source: "native_plain"` and checks
its text against the masks for the complete scanned cut. The row supplies no
issuance or terminal provenance. Use this setup only for masked lead
History, selected objective, Room or the passive future timer proof and
keep the corresponding timer option and publication checks.

The selected objective request accepts the same explicit `timer_wakes: 1`
when the caller qualifies the lead for this projection. The reader also
reduces the goal at that cut and returns only the exact, unchanged
selected objective. Scheduled prompts and timer identities join the
existing masks before the objective is checked.

The private Newest proof instead uses `future_timer: 1` without timing,
Activity or another proof selection. The reader verifies the complete
input inventory and settled state at the physical journal EOF, including
checkpoint headroom. It returns `protected_future_timer` with `session`,
the exact `request`, `page_watermark` and `due_ms`. A positive value is
the earliest verified future deadline in Unix milliseconds. Zero proves
settled absence of any armed timer. A due timer, unsettled work, or an
unproved cut holds the proof. The deadline stays private and the caller
rechecks the current scoped owner before acting.

#### Retained public Team room

The private display setup can bind a `room` with exactly `instance` and
the ordinary SV/1 operator channel `route` for `#team` on a managed
`team/` endpoint. The caller verifies the exact joined owner and route
through publication. The helper keeps this selection until exit. Room
requests use the same source stamps and input issuance digest, with
`through` at the request watermark sequence and `before` zero or an
exclusive lead journal sequence. Omit timing.

On a qualified retained lead, the caller may request `timer_wakes: 1`
after the Room setup advertises that capability. The reader verifies
scheduled work with the same typed reduction as lead Messages. The
reply remains `irc_read` and contains only public channel rows.

The authenticated prefix must show the selected channel. A verified
compaction completion may precede the current turn and suffices for
Room coverage. With `timer_wakes: 1`, a typed schedule or recurring
schedule verified in the prefix also supplies coverage once both mask
literals are retained. The proof survives replacement, cancellation
and a verified wake. An interrupted compaction or the option alone
supplies no coverage. A pending wake still holds the read. During work
the page shows public stream echoes preceding the last verified gateway
completion.
After a turn closes, the same source proof also covers later public rows.
The reader remasks nick and body against the entire verified cut when
timer coverage is requested, including literals scheduled after a row
was collected. It carries native stream and gap evidence and omits
queries and outgoing local receipts. Its ordinary `irc_read`
reply echoes the exact request watermark even when working rows stop
earlier. Rows remain ordered by journal sequence with exclusive Older
cursors. Display supplies read access only.

The first eligible journal occurrence of a stream and sequence owns the
row. A one-shot Room request deduplicates in a single pass and releases its
keys with the request. A stepped Room child remembers the current stream's
verified high sequence and uses a separate verified prefix cursor when an
older or switched-stream key could already have occurred. Older's exclusive
event boundary excludes later rows from that lookup. A stepped child can
report `room_checked` in its empty `protected_progress`. It counts proved
earlier records while the main cursor stays at the candidate. The counter
can advance below `checked` after staging reaches the request watermark.
Rows stay private until the final proof.

### Public display for a compacted Startup peer

A qualified original managed peer supplies `startup` and `witness`
in place of `initial_seq` in the private display setup. The Startup
bound has `seq`, `end`, `sha256` and `context_sha256` as in protected
Startup paging. The original credential witness bound has `seq`, `end`
and `sha256`. Room and goal objective requests require their own setup.
The caller retains the same verified peer and original config and auth
proofs and supplies the SHA-256 of empty input for this peer scope.

The helper verifies the creation record at sequence 1 and the credential
witness bound in its pinned scan. The frozen `through` must include the
witness. Only checkpoint receipts, session
naming and session options may intervene before the witness. The helper
proves each turn through its typed channel input, dispatch, compaction
and response events. Model input must refer to the same canonical Team
channel. The native decoder checks turn instruction references. The
display helper does not open them or include them in its reply. Pages
contain committed masked assistant rows and fixed tool labels.
Newest can return its timing and Activity sample. Earlier retains the
same frozen `through` and exclusive `before` without timing or Activity.
Use this display scope only for reading the admitted peer conversation.
Startup-anchored strict coverage still governs protected receipt reads.

### Protected row timestamps

Protected pairs, coding-turn and public display pages may include a row
`timestamp`. It is the UTC RFC3339 representation of the authenticated
journal event's time, with millisecond precision. Pair rows use the accepted
input and terminal response events. Coding-turn rows use the source event
verified by the receipt, including the original event for queued or steered
input. Public display rows use the accepted input or completed response
event. Provisional text, inherited Fork rows and events without a usable
time omit the field. Newest, Older and refresh use the same event time for
each verified row. If an indivisible group would exceed the page budget with
timestamps, the reader omits times from the end of that group until the
optional fields fit. This group decision is independent of the page cursor
and timing request. The existing text and row limits still apply.

Select the timestamp-capable reader together with its matching adapter.
The adapter also accepts pages from an older reader that omits the field.
Requests, proofs, the journal format, and the ordinary and legacy page
shapes remain as defined above.

### Protected tool display

A matched private History reader may attach a closed `tool` object to a
proved local marker. The start contains `name` and `start_seq`. A matched
finish adds `status`, `duration_ms`, and the applicable `exit_code` or
`signal`. The built-in name, original sequence and status come from the
exact admitted proposal, start and result. A running result records the
call's disposition while the process continues. Commands, arguments and
outputs stay private. Optional `operation` fields hold requested numeric
limits, approved operation enums and declared patch counts. Command prefixes
and conventional file names or types require an exact native mask check in
the private display path. Strict pages without that mask setup keep only
typed facts that do not depend on free-form arguments.

Open strict and public display derive the optional fields during their
existing event scan. Sealed and Older pages can reread their selected
proved groups within a bounded indexed traversal. Page packing uses the
original rows and proof. Optional metadata fits within the remaining page
budget and does not participate in transfer, authority or receipt proof.

### Latest turn timing

The matched live reader and adapter can request integer `timing: 1` on
Newest in protected coding-turn and public display mode. The helper
echoes it in the request, including in protected progress replies.
Successful pages add `timing`, either null or an object containing
`turn_id`, `started_at_ms` and `completed_at_ms`. The start and terminal
times come from the accepted binary journal records at the page bound.
An open turn has a null completion time. An absent, inherited or invalid
timestamp pair yields null. Recovery of an open turn keeps its start.

The helper folds this timing during the existing scan. Protected
progress, row and receipt verification still govern eligibility for a
page. Newest can request both strict final proof and timing. Older and
stopped reads keep their existing wire contract. Timing supplies no
action authority.

### Selected conversation session timing

An adapter paired with the exact supporting reader can request integer
`timing: 2` on full-source Newest. The echo changes to `2` and `timing`
retains its version 1 shape. Startup, strict final proof, Activity and
supported public timer options can share the request. Older and role
snapshot transfers retain their existing contract.

A successful page may also include `totals`. Its exact keys are
`coverage_start_ms`, `complete`, `working_ms`, `idle_ms`,
`unclassified_ms`, `tail` and `tail_at_ms`. The first five fields describe
the measured local coverage and its closed spans. A verified child starts
at its fork, excluding seed turns. A recovery-affected turn contributes
unclassified time once its start and close are paired. Missing anchors
leave gaps and set `complete` to false. The open tail is `working`, `idle`,
`unclassified` or `none`. Its anchor is a journal timestamp in UTC Unix
milliseconds. For `none`, it bounds the last measured span without
authorizing an extension. Observation and any tail extension belong to
the adapter after it verifies the matching STATE cut.

The reducer keeps fixed counters in the existing History walk. The reader
omits totals with insufficient evidence or when the added fields would
exceed the page budget. Progress carries the exact request and empty rows.
The same retained walk keeps its timing counters until the terminal page.
A warm strict walk begun with version 1 can continue with totals omitted.
An otherwise identical version 2 request can reuse a proved version 1
public Newest page with the version 2 request echo and totals omitted.
Readers paired for version 1 keep the earlier timing shape.

### Fixed mixed coding turns

A fixed mixed managed writer uses coding-turn receipts throughout. A fallback
dispatch follows the same turn's clean failed gateway response and the
writer's adjacent fallback admission. The subscription dispatch matches the
admitted provider, model and effort. A later call in that turn returns to
the gateway and retains completed tool results. The writer and typed prefix
verification check the ordered transitions. Restore also checks the frozen
selection and provider continuation scopes against the original credential
proof. A compaction between responses can use a verified prefix of the active
turn, including the first turn. The same turn continues with its original rows
and close. The reducer checks the compaction predecessor, source and scope.
Compaction adds no public row. A resumable shutdown also verifies that the
local chat up to its cut requires no further masking. A complete masked turn prefix, including an
unused peer's verified startup cut, can be sealed for cold History after
credential revision changes. Cold reads serve the original masked receipts.
A cold-only cut cannot be resumed.

On the current first `turns: 1` page (`before: 0`, `through` equal to the
watermark sequence), integer `final: 1` requests a `final` field. It identifies
`turn`, `response`, `item` and the protected row `id` of the latest real turn's
unique completed assistant final answer. The row must be on the page and its
text must equal the full original bytes. Otherwise the field is null. A seed,
refusal, partial answer or masked row cannot supply the identity. Later groups
supersede earlier candidates. Pages that omit the option keep their shape.

At a safe cut, `protected_progress` echoes `session` and `request` and carries
`staged`, `checked` and empty `rows`. These sequence counters are monotonic,
with `checked` at or below `staged`. Closure may require one final deferral
before page assembly. Each exchange has a five-second cooperative deadline.
The helper verifies the current file names and private descriptors again before
replying. Older pages use indexed membership for the exact ancestor, receipts
and closes. Missing evidence, an uncovered suffix, incompatible cuts, or an
indivisible record or pair that exceeds a budget return an empty
`coverage_hold`. Verification uses the existing append-only journal and index
without writing or restoring a cursor from a request.
