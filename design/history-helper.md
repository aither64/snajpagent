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
