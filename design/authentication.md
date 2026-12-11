<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Provider authentication and setup

Provider requests, authentication and the updater use libcurl through the shared
`http.h`/`http.c` initialization and trust boundary. `provider.c` owns Responses,
count, compaction and catalog transfers; `auth_http.c` owns bounded device/token
exchanges; the updater owns its independent background transfer. These owners
share the dependency and certificate policy rather than a second network library.

Authentication belongs to a named provider, independently of model selection.
`auth=api_key` reads the explicit `api_key` source, or a private stored key when
that setting is absent; `auth=chatgpt` reads and refreshes OAuth credentials for the
canonical HTTPS ChatGPT Codex endpoint. `auth=codex_token` uses a validated
Enterprise personal access token and workspace identity at that same endpoint. There is no implicit fallback between
sources, endpoints, accounts, or billing methods. OpenRouter uses its ordinary
Responses endpoint and hosted-search dialect, not Codex protocol behavior.

The program's `login`, `login status`, and `logout` commands run before the
agent/UI engine. First-run interactive startup invokes the same setup only
when default configuration and existing environment credentials are absent.
An explicit missing/invalid config is an error. Execution, piped task input,
resume, help, version, and listing never start setup. `--` preserves literal
prompts, and explicit key-stdin login cannot be confused with execution stdin.

Setup stages all user input and any tokens in memory before saving. Catalog
discovery is optional and explicit; failure permits a manually entered model.
It does not require other configured providers to authenticate. New providers
preserve the current default selection. Only declared providers exist in a
present config; config-free OpenAI key use has an ordinary `openai` preset.
First setup chooses the initial provider/model. Config replacement preserves
unrelated settings, is bounded and atomic, and checks for concurrent edits.

Stored credentials default to `DOTDIR/auth/PROVIDER.json`, with private user-owned
regular files and directories, bounded strict JSON, and exact endpoint/method
binding. `--auth-dir` selects an existing private directory for stored provider
credentials. The owner holds that directory open across configuration reloads.
A managed cold resume supplies the same option and directory again. Both paths
use the same provider lock and record replacement. Access tokens and API keys are limited to 16 KiB;
redaction uses the same bound. Stored-login credentials are not embedded in
config, prompt history, session events, or command arguments. Login input never reaches the
model. No Codex auth/cache file or keyring is borrowed.

Session owners snapshot every configured provider's credentials at startup and
explicit `/configure` reload. Missing inactive credentials remain unavailable
until reload; model changes use the existing snapshot. Config and selected-login
validation precede swapping the snapshot. Failed reloads keep the working state.
Voice, including offline handoff validation, borrows the same provider snapshot;
reload remains excluded while local
audio is open. Snapshot memory is cleared at replacement and owner shutdown.

Each provider has an advisory lock for store writes and a process-local mutex
for renewal. Expired OAuth tokens renew before use, and one pre-output HTTP 401
can force renewal/retry. Renewal can reuse shared tokens for the same nonempty
account (or a matching access/refresh token when account IDs are absent), and
otherwise renews its own retained login without
overwriting a replacement or recreating a logout. API keys and Enterprise tokens
never reload during requests. Device polling and lock/network waits remain
cancellable. Status is offline. Logout removes the saved credential; live owners
retain their snapshot until a successful explicit reload or exit. Issuer revocation ends
remote access independently of local snapshots.

An existing `PROVIDER.AUTH.json` takes precedence over the legacy credential
file for that method. This lets a provider change method while preserving the
file used by an older running binary. Writes and logout select the same file,
under the existing provider lock and private-file checks.

## Private local enrollment observation

The Linux host helper runs the selected native binary with the single argument
`--internal-codex-enrollment-v1` and passes the admitted workspace auth directory
at FD 3. The native process owns the descriptor. It uses the fixed `codex` ChatGPT
method and official endpoint without reading CLI configuration, acquiring the
provider lock or contacting the issuer. An existing `codex.chatgpt.json` takes
precedence over `codex.json`, including when the preferred record is invalid.

The helper writes one ASCII line, `enrollment-v1 STATE\n`, and exits zero for
these observations. A malformed invocation exits nonzero with empty output.

| State | Local evidence |
| --- | --- |
| `valid` | The selected private record passes native decoding and expires more than 60 seconds after the sampled clock. |
| `refresh_due` | The expiry is in the future, with at most 60 seconds remaining. |
| `expired` | The expiry is at or before the sampled clock. |
| `absent` | Both names were absent in the admitted directory. |
| `unknown` | The descriptor, record, selection or clock could not supply stable evidence. |

The probe compares the selected name and open file after decoding, including
the preference for a method-specific file. It rechecks both names for absence.
An observed change in file or directory metadata yields `unknown`. The process
clears its credential buffers and closes both descriptors before writing its
classification. Standard error stays empty.

The caller verifies that the admitted workspace path still names the same
directory and treats the result as a sample. Login replacement or logout can
change it immediately. `valid` applies to the stored credential's local shape
and renewal window. Device enrollment provenance, remote revocation, model
entitlement and live-owner snapshots require separate evidence.

Configuration and credentials are individually atomic files, not a multi-file
crash-atomic transaction. Failed configuration installation rolls back the
new credential only if it still matches the owned write; newer concurrent
credentials are preserved. A crash between writes can leave an orphaned private
credential that can be reused or replaced on the next explicit login.

Native Codex login implements the public client's device HTTP flow independently:
request a code, poll, exchange authorization code and PKCE verifier, retain the
access/refresh token with account identity and expiry. Token claims are decoded
only from the trusted issuer exchange/private store, not accepted as untrusted
proof of identity. Refresh rejects an account mismatch. Auth response bodies
and tokens are never included in diagnostics.

Enterprise personal access tokens use `login codex --with-access-token` and stdin.
The fixed issuer validates the token with GET
`/api/accounts/v1/user-auth-credential/whoami`; the response supplies the account
ID for `ChatGPT-Account-Id`. Requests retain the original bearer token. Login
stores no refresh token or inferred expiry; expiration and revocation are checked
by the server. A failed validation leaves the previous login/config intact.
FedRAMP metadata fails explicitly because its backend is not implemented.
The `codex_token` store has an account ID, empty refresh token and zero expiry;
request-time loading is local and never attempts OAuth refresh for this kind.
Explicit `api_key` sources remain exclusive to API-key routes. A shell pipe from
`CODEX_ACCESS_TOKEN` supplies the token without adding an automatic environment
fallback. Existing provider method changes require logout first.
`tests/test_access_token.py` drives a real transport-enabled CLI against loopback
for login, rotation, rejection, route/headers/body, secret redaction and logout.

Direct Codex requests use native endpoint paths and the account header. Create
requests keep `store=false`, streaming, existing developer instructions and
tools; an explicit root instructions field and encrypted reasoning inclusion
provide native request compatibility. Unsupported create parameters are omitted.
Output capacity still reserves input-budget headroom. Exact input-token
preflight is unavailable on this route; the existing auto/strict/off policy
handles that distinction. Generic/API-key transports are unchanged.

For an eligible availability failure, `fallback_daybreak=true` on a direct
ChatGPT fallback provider reads that account's catalog with the same credential
snapshot used by the fallback. The shared on-disk catalog has no account binding
and cannot authorize this option. Resolve the advertised program and effort for
the upstream model, then include `access_programs.cyber` in the Responses body
before measuring its final wire digest. The option applies to the single fallback
generation. The next tool continuation uses the primary selection.
[Responses access program values](https://github.com/openai/codex/blob/8703d32bd0ea5cf26768859a3dd476df906ba053/codex-rs/codex-api/src/common.rs#L30-L46)

Direct Codex native compaction appends `compaction_trigger` to its input and uses
the existing `/responses` SSE transport. Request preparation happens before its
durable hash is calculated. The shared response decoder retains the canonical
encrypted compaction item; completion must supply exactly one. The next context
retains a chronological suffix of complete user messages followed by that capsule.
The suffix has a 256,000 encoded-byte budget, corresponding to upstream's 64,000
estimated-token retention budget at four bytes per token. This bounds redundant
verbatim context, including host and IRC messages in the user role; it is not an
exact token count. Stop at the first older message that cannot fit, without
backfilling or splitting it. The capsule represents the entire selected source,
and original messages remain in the durable journal. The separate API compact
endpoint's returned window stays intact. Plaintext reduction
cannot replace a window containing encrypted state. A model, endpoint or account
change rebuilds covered history from the journal when its capsule cannot cross
the binding; the rebuilt projection is cached for subsequent requests. Interrupted,
missing, duplicate or malformed results preserve the prior context. Compaction never dispatches returned tools. Login probes this
same protocol. API-key providers retain `/v1/responses/compact`.

The Codex protocol follows upstream
[`compact_remote_v2_attempt.rs`](https://github.com/openai/codex/blob/b7a76bce20feac9e54d5a9b0c01ed463aa2fbf36/codex-rs/core/src/compact_remote_v2_attempt.rs)
and the retention policy in
[`compact_remote_v2.rs`](https://github.com/openai/codex/blob/b7a76bce20feac9e54d5a9b0c01ed463aa2fbf36/codex-rs/core/src/compact_remote_v2.rs).

If a native route is unavailable, close that attempt with
`compaction_interrupted` reason `endpoint_unavailable`, then perform one
Responses summary attempt using the same provider/account. Each attempt has
its own exact request hash. Do not guess alternate paths, fall back on auth
errors, or rewrite configuration. The standard hard-budget recount still runs.

Ordinary fake-agent tests explicitly bypass onboarding; focused login PTYs opt
into the real first-run decision. The existing transport fixture exercises
the real auth HTTP/file/refresh paths on loopback. Production builds cannot
override the fixed OAuth issuer using fixture environment variables.

## Explicit secret sources

`api_key = ${NAME}` reads an environment variable; `api_key = "literal"` decodes
a JSON-escaped literal without interpolation; other values name files. Relative
files bind to the active config directory, not the session cwd. Only leading `~/`
expands. Source kind and expression survive config saving; saving never resolves
a file into a literal. A literal-bearing config must be user-owned and private.
Old `api_key_env`, `auth=env` and `secret_env` spellings are errors, not fallbacks.

Files are opened once, bounded, verified regular and read without FIFO blocking.
Explicit symlinks permit rotated/mounted secrets; this is a read-only trust path
and does not weaken the no-symlink managed credential store. One final LF/CRLF
is removed; no other credential bytes are trimmed. Generic protection values
support UTF-8; API keys retain printable-ASCII/no-whitespace header validation.

Repeatable `[tool] secret` entries share this parser/resolver. Owners retain
explicit provider and protection sources at startup and explicit config reload,
including unavailable-source results. A reload validates required protection
sources before adopting any changes. Protection snapshots
own their resolved values, retain earlier values while a request/command is still
using them, and scrub owned bytes on release. Missing required protection sources
fail before the operation; missing inactive-provider credentials do not force
unrelated providers to log in. Collection never refreshes OAuth or contacts a
provider. Environment references are filtered from command children; file/literal
sources are not exported as new variables.

Explicit `login NAME --with-api-key` switches that provider to managed storage
and removes its unused explicit source transactionally with config saving.
Ordinary login checks an existing explicit source instead of storing an ignored
replacement. External secret files are never rewritten, chmodded or deleted.
