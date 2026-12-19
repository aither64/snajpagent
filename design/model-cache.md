<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Provider Model Cache And Selection

This document is the implementation contract for provider discovery and model
selection. The cache is only a convenience catalog. A model identifier supplied
by the user is trusted, is not checked against that catalog, and is passed to
the selected provider even when it is absent from the cache.

## Dotdir And Files

snajpagent has one private application directory, called the **dotdir**:

- the default is `$HOME/.snajpagent`;
- `--dotdir DIR` selects another absolute directory;
- the default configuration path is `DOTDIR/config.ini`;
- `--config FILE` selects a different configuration file without changing the
  dotdir;
- sessions and trash live below the dotdir, alongside the model cache; and
- the model cache is `DOTDIR/models.json`.

The dotdir and its state are private to the user. Cache replacement is atomic:
a failed refresh leaves the previous complete cache usable.

## Multiple Providers

Configuration may contain multiple named provider sections in source order:

```ini
[provider openai]
base_url = https://api.openai.com
api_key = ${OPENAI_API_KEY}

[provider codex-lb]
base_url = http://127.0.0.1:2455/backend-api/codex
api_key = ${CODEX_LB_API_KEY}
exact_token_count = auto
native_compaction = false
```

Provider names are unique and have no privileged spelling. Anonymous `[provider]`
sections are rejected. The first declaration is the startup default unless an
explicit provider preference/CLI option selects another. Unqualified interactive
model changes stay on the selected provider. A present config has only declared
providers; missing-config OpenAI key use uses the ordinary `openai` preset.

Provider selection is part of durable session preferences so a numbered model
choice continues to use the same provider after resume. Requests, token
counting, compaction, credentials, provider headers, and model discovery all
use that selected provider. Every configured provider credential environment
variable is removed from tool subprocess environments and treated as a
secret.

## Admission and refresh boundaries

`/model`, `/model list` and selection run during active work. Listing reads local
state; selection changes the next response in the active turn and all later
turns, remaining until changed and across resume. A streaming response is
interrupted at a safe boundary and rebuilt from durable conversation and tool
results on the new model; running command handles are not lost. `/model cache`
is accepted immediately, then refreshes at a
safe request boundary. Once a session exists its control intent is durable and
survives resume. Pre-work discovery alone preserves lazy session creation.

Discovery owns an active composer: Ctrl-C interrupts an empty-draft operation,
ordinary idle text becomes future input and other commands remain usable.
Nested control requests retain their order and run after discovery unwinds.
Failure/cancellation retains the previous cache. Exit leaves unapplied controls
pending instead of opening an editor after shutdown. No TTL or background model
catalog refresh is introduced.

## Persistent Discovery

`/model cache` discovers models from every configured provider, records all of
them in `DOTDIR/models.json`, and reports the refresh timestamp. `/model list`
displays the catalog. The normalized API path selects the base catalog:

- a path ending in the exact case-sensitive `/backend-api/codex` component
  sequence uses authenticated
  `GET <base>/models?client_version=0.159.2`; and
- every other path uses authenticated `GET <base>/v1/models`.

`0.159.2` is the dedicated Codex catalog compatibility version supported by
this decoder, verified against the native catalog and the installed official
client. The server uses this version to filter model availability; an older
value can hide models that already accept inference requests. The regression
fixture covers version-filtered model discovery, reasoning efforts and limits.
The Codex endpoint reads `models[].slug`, keeps only entries whose `visibility`
is exactly `list`,
stably orders them by ascending numeric `priority`, and preserves advertised
`supported_reasoning_levels[].effort` order and `default_reasoning_level`.
Hidden, `none`, missing, and unknown visibility values do not become selectable.
Other providers read `data[].id`, including optional model metadata, in
response order. Structural bounds, valid JSON/UTF-8, and required cache fields
are checked for safe storage, but model identifiers are not judged by name.
The OpenAI-compatible provider named `lmstudio` also reads `/api/v1/models`
on the same origin and path prefix. The compatible catalog controls which IDs
are visible; the native catalog supplies the loaded context and model maximum
for matching IDs and any supported reasoning metadata. A model key with
several loaded instances uses the smallest context; a distinct instance ID
uses its own. If the native route is unavailable (404, 405 or 501), the
compatible catalog still works. Refresh after load changes.
Both decoders retain provider-advertised context, input, output, automatic-
compaction, and effective-window limits when present. The OpenAI-compatible
decoder accepts bounded integral snake-case and camel-case aliases at the
model top level and in `metadata` or `capabilities`; aliases for the same fact
must agree. A standard Models response that supplies only IDs is valid and
stores unknown limits. The direct DeepSeek catalog is one such response:
`deepseek-flash` has a documented 1,048,576-token context, but its Models endpoint
omits capacity fields. Supply that value in an explicit model-limit rule; the
cache continues to represent the endpoint's actual metadata. Configuration and
catalog sources remain distinct, including after an all-provider refresh.

The cache has one strict versioned pre-release schema. Each provider record
binds its models to the normalized `base_url` and the `codex` or `openai`
catalog protocol that supplied them. `schema_version` is currently `1` and
`updated_at_ms` records the last successful discovery refresh. Each model has
this fixed-shape data, whose absent provider facts remain JSON null and whose
absent learned facts remain zero:

```json
"limits": {
  "context_window_tokens": 272000,
  "max_context_window_tokens": 872000,
  "input_context_window_tokens": null,
  "max_input_tokens": null,
  "max_output_tokens": null,
  "auto_compact_input_tokens": null,
  "effective_context_window_percent": null
},
"count_capability": "unknown",
"observed_input_bytes": 0,
"observed_input_tokens": 0,
"observed_hard_input_tokens": 0
```

There is no old-shape reader, migration, or implicit rewrite. An unversioned or
non-current cache is unusable and directs the operator to run `/model cache`.
If a configured provider's URL or catalog protocol no longer matches its
cached source binding, its catalog remains displayable but its limits and
learned facts are ignored for runtime safety until an explicit refresh.
Refreshing is transactional across all configured providers: any discovery or
write failure preserves the previous cache rather than publishing a partial
replacement. Both protocols share the provider's configured credentials,
headers, redaction, retries, timeouts, response bounds, and no-redirect policy.
A failed Codex endpoint never falls back to `/v1/models`. Successful refresh
resets exact-count capability to unknown so the next `auto` turn probes the
current endpoint. It preserves observations only when provider name, normalized
base URL, protocol, and model ID all still match. Cache observation updates use
the same private advisory lock and atomic replacement, with no provider I/O
while locked; a failed observation write warns but does not fail the model turn.
Stage observations privately and adopt only after a successful write. Merge the
same source-bound observation into the latest disk catalog under the lock, while
updating only that observation in the session's in-memory catalog. A disk refresh
may remove or rebind a model; accounting neither imports that catalog change nor
resurrects the removed model. A no-op observation performs no disk I/O. Failed
writes leave the previous live tree intact, and retained references are never
mutated. Positive-only capacity facts use zero for absence
internally, while cache JSON still requires positive integers or explicit null.
Hard input budgets retain separate validity because a known zero is exhausted.

The catalog is loaded at startup, including resume and launches without a
model override, and on explicit configuration reload. Reload stages the saved
catalog alongside configuration and credentials before changing runtime state;
an invalid catalog rejects the transaction, while a missing file preserves the
last valid in-memory catalog. No provider discovery runs during this reload.
A missing or invalid startup catalog leaves the idle context meter
unknown when a saved selection needs unavailable facts; `/model cache` remains
usable to recover those facts, and request preparation still validates the
selection. Ordinary request preparation, context
preview, status and prompt rendering use that in-memory snapshot. `/model` checks
the persistent cache identity and timestamps, decoding only changed files;
missing or invalid replacements retain the last valid in-memory snapshot. Model
tool selections use the snapshot underlying their listed row numbers; explicit
`cache` refresh replaces and lists it. Neither listing nor selection refreshes
from a provider merely because a catalog is old. If no
cache exists, the command asks the user to run `/model cache`. snajpagent owns
and consumes only `DOTDIR/models.json`; it does not inspect a Codex executable
or any external application's model cache. After a cache exists, the user alone
decides that it is stale and refreshes it with `/model cache`; there is no TTL
or background refresh. No unauthenticated public catalog is assumed:
authenticated provider discovery is the only online refresh path. Typed
selectors contact no provider and populate no cache.

The last line of every successful `/model`, `/model list`, and `/model cache`
catalog display reports when that cache was last updated. The timestamp is
stored in the cache rather than inferred from filesystem metadata.

## Display And Numbered Selection

The catalog begins with the selected provider, model, and reasoning effort,
then shows one flat numbered list of discovered provider/model/reasoning
variants. Models use configured effort lists when supplied. Otherwise, models whose
endpoint supplies no reasoning metadata get one selectable row using the
configured/default reasoning effort. Provider names
are shown so duplicate model IDs from different providers remain distinct.
Each model line also shows the advertised normal context, maximum context,
maximum input, and maximum output when known; unknown facts remain visibly
unknown rather than being inferred from the model name. It also reports the
cached exact-count capability and whether a byte/token estimate has been
learned, without turning the picker into a diagnostics dump.

`/model NUMBER` selects the exact displayed row. `/model #NUMBER` is accepted
as an equivalent explicit-number spelling. Numbering follows the current cache and configuration; list again after
refreshing or reloading before reusing a number. The selected provider/model/effort
triple is durably saved together. An index outside the displayed cache is rejected, but
that index check does not constrain manually entered model identifiers.

Appending the separate final word `save`, or its one-letter spelling `s`, to
any valid numbered or typed selection also writes the selected provider, model,
and effort to the active configuration file. The active file is the explicit
`--config FILE` when present and otherwise `DOTDIR/config.ini`. The update
preserves every unrelated byte and the existing file mode, atomically replaces
the file, and creates a missing default file privately. A write failure leaves
the current session selection unchanged. A bare `/model save` or `/model s`
continues to mean the typed model ID `save` or `s`; the suffix is special only
when a nonempty selector precedes it.

## Configured Effort Lists

An existing `[model-limit PROVIDER/MODEL]` rule can provide
`reasoning_efforts = ["max", "high", "low", "none"]`. The value is an ordered
JSON array with 1–32 distinct names, each 1–63 UTF-8 bytes; ASCII whitespace,
controls and slash are invalid. The catalog and configuration share structural
validation. Provider-defined names have no membership whitelist or wire mapping.

Resolution uses the existing per-field provider defaults, matching patterns in
file order, then exact local model rule. A configured list replaces advertised
efforts; without one the provider's list/default and global fallback retain their
existing behavior. An effort-only rule supplies no numeric capacity or capacity
provenance. Aliases match their local names, not the upstream identifier.

The list is applied when listing/selecting; it never mutates `models.json` and
survives refresh and `/model ... save`. Numbered selection follows list order;
startup `-m` with omitted effort uses the first listed name. Interactive bare
`/model MODEL` retains highest-recognized selection, or the first unfamiliar
name, including configured models without a downloaded cache. Explicit effort
selection remains accepted outside the list. Reload applies new metadata while
preserving the current preference and frozen active turn; malformed configuration
leaves the prior configuration active. Config rules alone do not discover models.

## Typed Selector Grammar

Whitespace around the selector and around `/` separators is ignored. The
selector has these forms:

```text
MODEL
MODEL / EFFORT
PROVIDER / MODEL / EFFORT
```

- `MODEL` uses the current session provider. A configured effort list takes
  precedence over cached variants. snajpagent chooses the highest recognized
  thinking level in the effective list, or its first name if none can be ranked.
  Without listed variants, its cached default or the current session effort is
  retained.
- `MODEL / EFFORT` uses the current session provider and the named thinking
  level.
- `PROVIDER / MODEL / EFFORT` uses the named configured provider and thinking
  level.

The three forms change the durable session provider/model/effort preference
for the next response within an active turn, and later turns. CLI `-m` applies
on start or resume; `--effort` and `/effort` select the subsequent effort at a
safe request boundary. Session selection persists across resume until changed.
Resume records explicit CLI selections through `model_selection_changed`, even
if no new turn starts. Accepted input and completed tool identities remain
durable; `turn_model_changed` records a switch within the active turn.
There is no consumed one-turn override; `save` separately changes configuration.
Provider names must resolve because snajpagent needs routing and credentials;
model names are deliberately not checked against the cache. The provider API,
not snajpagent, decides whether a user-supplied model or effort is usable.
After the `model for next response in this turn` confirmation (or `next turn`
when idle), a typed selection whose
provider/model pair is not present in the readable cache prints a warning that
the model is unknown to the cache and the configured provider will still be used. The warning
does not reject or revert the selection, contact a provider, or validate the
model name. Numbered selections necessarily resolve through the cache and do
not print this warning.

Slash is selector syntax. A provider-native model ID that itself contains a
slash is selected without ambiguity through its numbered cached row; the
complete native ID stored in that row is sent unchanged.

`/effort LEVEL` remains available as the direct way to change only the current
reasoning effort.

Configuration may name `provider` alongside `model` and `reasoning_effort` in
`[agent]`. If absent, the first configured provider remains the default. The
named provider must exist, and it becomes the provider for a newly created
session. This is the representation written by `/model SELECTOR save`.

## Configured Limits And Runtime Resolution

A provider whose catalog does not advertise capacity can receive an exact
model-specific operator tuple. The first slash separates the configured
provider name; the rest is the literal model ID, so IDs containing slashes are
representable:

```ini
[model-limit paid-openai/gpt-5.6-sol]
context_window_tokens = 1050000
max_input_tokens = 922000
max_output_tokens = 128000
```

The numeric keys `context_window_tokens`, `max_input_tokens`, `max_output_tokens`
and `image_tokens` are optional, but a section must provide at least one numeric
field or `reasoning_efforts`. Support provider-wide `[model-limit PROVIDER]`,
`*`-pattern targets and exact model names.
Merge each field in that order, with later patterns winning and exact rules last.
Match the whole provider-local model name once, not its upstream mapping. Reject
duplicate targets and duplicate keys. Unspecified fields use source-bound catalog
metadata; specified fields supersede it. Independent ceilings intersect, while an
output reservation that leaves no input is an error. Without usable configured
or catalog values the hard capacity is unknown.
Configuration facts are never written into `models.json`.

`image_tokens` is not a capacity field. It declares the provider-documented
per-image token ceiling for the matched local model; local media bounding uses
it on any provider route when exact counting is unavailable, superseding the
provider-generic resized-image budget it otherwise applies. The rule is
optional: an image-capable provider, endpoint or model needs no configuration.
A route whose documentation gives a per-image ceiling, such as DeepSeek's
`deepseek-flash` with 1,024 tokens per image, can declare it.

`[model-alias PROVIDER/NAME] model = UPSTREAM` defines an ordinary model exposed by
that provider. Targets are literal upstream IDs; no recursive aliases or alias
type is carried by sessions, turns, compaction or tools. Provider-owned lookup
uses upstream catalog/capability facts while local model budgets stay independent.
Picker rows combine configured models and downloaded metadata in one namespace.
Requests resolve their wire model before hashing; source bindings change when
routing changes. Learned backend ceilings remain source/upstream-bound and may
constrain several local models, but user-configured rules never leak between them.

For Codex catalogs, the ordinary `context_window` is the provider's default
working window and the hard context budget. When the same source also advertises
a larger `max_context_window`, that value is a client ceiling the operator may
select explicitly with a `model-limit` context; it is not selected
automatically, because a request above the normal window can move to a higher
provider price tier. A source that publishes only a maximum still uses it as the
fallback budget. Explicit input/output limits and typed learned lower ceilings
still intersect the budget. An absent effective percentage derives a 95-percent
Codex client policy at runtime. A generic provider that supplies only total
context derives 90-percent headroom. Derived policy is visible but is not cached
or described as a provider promise. Unknown output capacity omits
`max_output_tokens` from Responses requests.

A session may select its own basis with `/context default|max|N`. The choice is
durable (`context_selection_changed` in the session log, restored on resume) and
wins over a configured `model-limit` context for that session; explicit
input/output limits, typed learned ceilings and the output reservation still
intersect the selected window. `default` returns to the configured context
override or advertised normal window, `max` selects the advertised maximum,
and a number selects an explicit token count that must fit the advertised
maximum. Reserve, client percentage and
proactive compaction stay derived from the selection.

Independent `input_context_window` and `max_input_tokens` declarations are
validated against the advertised maximum when available. They can exceed the
default working window. Capacity resolution intersects each input ceiling with
the selected window after output reservation and client percentage. The catalog
can publish independent input and output maxima whose sum exceeds the selected
window; the resolver supplies the usable request budget. A catalog's default
working window belongs in `context_window`; an independent input ceiling requires
its own provider declaration.

When `input_context_window_tokens` is the limiting saved catalog declaration,
`/context` identifies its value and points to `/model cache`. Selection remains
local and uses the saved metadata; explicit refresh adopts changed provider
declarations without changing the semantic context choice. Both `/context max`
and the model selector's `:max` suffix retain that choice on resume.

`/context default|max|N s|save` also writes `context_window_tokens`
in the exact `[model-limit PROVIDER/MODEL]` section through the atomic config
writer. Every choice uses the capacity resolver's selected total window,
including `/model SELECTOR:default s|save` and `/model SELECTOR:max s|save`.
Saving `default` uses the target model's configured or source-bound advertised
working window; saving `max` uses its advertised maximum. The resolved count
precedes all input-budget deductions. The session keeps its semantic choice;
configuration stores the resolved count for future default selections.
An unknown window or unavailable maximum fails before
configuration or session changes. Other settings and permissions survive the
edit. Validation and saving precede the session selection event; a failed save
retains the previous selection. The runtime configuration adopts the saved override, so `/context default` and
new sessions use it immediately. A plain numeric selection remains local to
the session.

Model selection validates an inherited context choice as well as an explicit
suffix before changing defaults or configuration, including model tools and
startup/resume overrides. Restored or refreshed invalid settings retain unfinished
work in the existing interactive recovery loop. This wait accepts corrective
commands without timed retries or provider calls; one-shot execution returns2.
Validation uses the next selected primary model, while an active fallback keeps
its own model/context for its API call. The next call returns to the primary
choice, including after resume. The request boundary records
the model transition before sending. No stored-state format changes are needed.

The provider setting `auto_compact_input_tokens` defaults to `auto`: proactive
compaction uses 90% of the resolved hard input budget (rounded down, minimum
one token). Resolution includes output reservation, effective client headroom,
and cached/session lower ceilings before deriving this threshold. Unknown
capacity uses a labelled 120,000-token fallback. Numeric values from 1 through
4,000,000 remain fixed; `0` disables proactive compaction only. The hard guard
and typed overflow recovery remain independent.

Pre-response, post-turn, and post-turn recount checks share the same threshold
calculation. It follows the selected model/provider and configuration without
rewriting either configuration or advertised cache data. `/model` shows it on
the selected-model line and `/status` reports it beside the effective hard
budget, labelled `auto`, `auto fallback`, `fixed`, or `off`. Catalog-advertised
automatic-compaction metadata remains a separate fact, not a fixed ceiling
on this client policy.

## Token Accounting And Learned Facts

`exact_token_count` has three modes. `auto`, the default, uses
`POST <base>/v1/responses/input_tokens` when the selected route supports the
documented exact response and remembers HTTP 405/501 as definitively
unsupported. HTTP 404 remains ambiguous because it can mean an invalid model;
it and authentication, rate-limit, transport, or malformed-body failures stay
uncached and fail the count operation. `true` makes every count failure
terminal; `false` disables preflight counting.

Count projections select the endpoint's input fields from the generation request:
model, messages, instructions, conversation references, reasoning and text
configuration, tools and tool choice, parallel-call settings, personality and
truncation. Generation-only controls, including `include`, output limits,
stream/store settings and prompt-cache routing, remain on the generation request.
Ordinary turns and Responses-based compaction use the same projection.
Compaction applies session cache affinity only to generation, including when
the native compact endpoint is selected; later request preparation preserves
the input-only count payload. Generation and count projections use separate
top-level objects, so preparing one cannot add routing fields to the other.

Exact preflight is avoided when a compatible completed-response usage anchor
already accounts for normal transcript growth. Otherwise the count remains
unknown unless the endpoint supplies it. Legacy `observed_input_bytes` and
`observed_input_tokens` are unused placeholders, not representative samples or
qualified admission bounds. Typed rejections may lower the observed hard input
ceiling, never advertised limits. Error prose does not train accounting.

### Text calibration

The optional `token_calibration` model member contains positive integer `bytes`,
`tokens` and `samples`. Its byte measure is the plaintext accounting envelope;
legacy `observed_input_bytes`/`observed_input_tokens` remain uninterpreted. Exact
completed input usage, or the request's exact preflight, trains a complete
plaintext request. Missing or zero measurements, images and requests containing
encrypted continuation do not train. An earlier input/output usage total cannot
isolate new visible input beside opaque state because hidden reasoning may not be
replayed. Persisted plaintext calibration remains available for those estimates;
output and hidden-reasoning usage never train visible density.

Each accepted sample halves the old byte/token totals before adding the new pair.
Byte weighting limits the influence of tiny deltas while retaining recent content;
fractional bytes/token stay usable, with saturating conversion. Calibration serves
the display and local estimated-token output budgets. Exact counts, usage anchors,
capacity admission and compaction triggers retain their independent contracts.
Display estimates keep the `~` label. Text budgets round down to bytes (at least
one for a positive request); counts round up to tokens. Neither conversion wraps.

Configuration retains token-unit tool budgets until the selected model is known.
Turn admission resolves that ceiling through the current density and persists the
existing stable byte snapshot. Later token-named call arguments use the current
selected-model density and remain capped by that snapshot. Explicit byte settings
never change units, and provider-native token limits never use this conversion.
The released result-metadata field `max_output_tokens` is historically byte-valued;
its storage meaning stays unchanged to preserve verified native import/replay.
This does not define the units of similarly named tool arguments.

Calibration shares existing endpoint/protocol/upstream-model cache binding and
locked writer merge; stale writers cannot overwrite other sessions' samples or
restore removed/rebound models. Catalog refresh preserves same-source calibration.
Uncached models learn locally without manufacturing discovered metadata. The
status report exposes density/sample count or the uncalibrated four-byte fallback.
No extra provider call, tokenizer or canonical session format is introduced. Native compaction invalidates the count anchor, not learned density.
