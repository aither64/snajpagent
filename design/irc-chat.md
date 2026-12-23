<!-- SPDX-License-Identifier: GPL-2.0-only -->

# IRC Agent And Operator Chat

This document is the implementation contract for optional IRC networking and
terminal color. Every interactive launch keeps one coding agent/session. It
may host one local IRC room, connect to one or more snajpagent IRC servers, or
do both in the same foreground process. IRC is a first-class input, output,
tool, event-loop, durability, context, and rendering path inside snajpagent;
it is not a wrapper script, helper service, or terminal-only adapter.

## Command Line Contract

The network options are:

```text
-s, --listen[=ENDPOINT]      host the built-in IRC server
-c, --client[=ENDPOINT]      connect to a server; repeatable
    --no-listen             suppress configured hosting
    --no-client             suppress configured outgoing connections
-n, --model-nick NICK        preferred model IRC nick (default agent0)
-o, --operator-nick NICK     local operator IRC nick
-r, --room-name ROOM         hosted room name
    --color[=WHEN]           color: auto, always, or never
    --no-color               alias for --color=never
```

`-s` adds the IRC server to the normal foreground snajpagent process and
selects its endpoint. The server never forks, detaches, or hides the operator
UI. `-c` adds an outgoing server connection and may be given more than once.
Server and client roles are deliberately composable, including
`-s ENDPOINT -c ENDPOINT`. Incoming traffic is presented to the one local
agent and operator, but is not blindly bridged from one server to another.

Interactive resume inherits saved roles and identities, then applies explicit
startup overrides to the corresponding settings. It opens the selected listener and client roles before continuing
saved work, and supplies the resulting topology and identities to the UI and
model. Historical room snapshots remain conversation data; the live runtime
owns the current networking state.

Resume and client catch-up update conversation metadata and model context without
automatically displaying historical chat bodies. `/history [N]` in chat reads
only the selected conversation through the existing bounded reverse-journal
reader and IRC renderer. Public channels match endpoint and case-folded room
across local identities and membership lifetimes; private queries match exact
connection, conversation and local identity. The default is `history_lines` IRC
records, including delivery receipts and lifecycle records; zero skips the scan.
The command is display-only. Rollout `/history` keeps its coding-turn behavior,
and the hosted server still supplies retained history to connecting peers.

The default endpoint is `localhost:6667`. A bare `-s`, `--listen`, `-c`, or
`--client` uses it. An explicit endpoint accepts `HOST`, `HOST:PORT`,
`[IPv6]`, or `[IPv6]:PORT`; an omitted port is 6667. Short attached arguments,
separate arguments, and long `=ENDPOINT` arguments are accepted. In networked
mode any initial chat text must follow `--`, which removes the only ambiguity
between an optional endpoint and positional text.

`-n`/`--model-nick` selects the preferred nick used for model-authored chat and
defaults to `agent0`. `-o`/`--operator-nick` controls the separate preferred nick
used for text typed in the local UI. Its default is the current valid login
identifier plus `0`, then `operator0`. The two preferred local nicks must differ
under IRC case folding.

`-r`/`--room-name` applies to current or future hosting. Nicks and room
preferences are valid without enabled networking. A leading `#`
is optional on input and is present on the wire and in the UI.

`-c`, `-r`, and `-o` replace older short aliases. Their displaced local
features, and dotdir selection, remain available without ambiguity through
long forms:

```text
--dotdir DIR
--config FILE
--resume [SESSION_ID|--last]
--effort LEVEL
```

`-C`, `-e`, `-l`, `-m`, `-v`, `-h`, and `-V` retain their meanings. Session
listing and one-shot execution do not run network roles. A durable session can
be resumed into networked mode with `--resume`. A session ID after `--resume`
is session identity rather than initial chat text even when network options
precede it; only a follow-up chat prompt requires `--`.

Examples:

```sh
snajpagent -s -n builder
snajpagent -s 0.0.0.0:6667 -n builder -o alice
snajpagent -c -n worker -o bob
snajpagent -c irc-a.example:6667 -c '[2001:db8::20]:6667' -n worker
snajpagent -s localhost:7667 -c upstream.example -n relay-worker
```

## Runtime Commands

Network commands share the same admission path as other commands during active
work, provider silence and tool waits. Presentation and topology changes use
their existing owners; a current provider request retains its advertised network
capabilities and route snapshots. Queue editing and delete confirmation still
accept commands. Local slash-command submissions remain visible above their
output in both views, independently of the dotdir prompt-entry history.

`-s` and `-c` initialize capabilities, not permanent process identities. All
interactive sessions offer these commands during idle or active model/tool work:

- `/server` reports hosting; `/server start [ENDPOINT]` adds a listener.
- `/server stop` removes only hosting and accepted peers, leaving outgoing
  connections alive. A different listener requires this explicit stop first.
- `/connect [ENDPOINT]` adds an outgoing connection.
- `/disconnect [ENDPOINT]` removes one, or all outgoing connections if omitted;
  it never stops hosting.
- `/status` includes desired roles and actual connection health.

The slash commands synchronize from live runtime roles before changing them, so
connections created by model tools remain visible to `/disconnect ENDPOINT` and
to bare `/disconnect`.

Omitted endpoints mean `localhost:6667`. Validation, lexical endpoint equality,
the 16-client bound and preferences are shared with startup. Duplicate additions
and absent removals are informative no-ops. Adding a listener fails visibly on
address collision without stopping the session or unrelated endpoints. Client
connection/join completion is asynchronous. These commands update saved session roles without editing config, steering the
model, cancelling tools or silently changing view.

## Configuration And Precedence

Every network command-line setting has a configuration equivalent:

```ini
[irc]
listen = localhost:6667
client = localhost:6667
client = irc.example:6667
model_nick = builder
operator_nick = alice
room_name = build-host
history_lines = 200

[ui]
color = auto
prompt = {activity_spinner}{goal_spinner} {hour:02}:{minute:02}:{second:02} {chat:{operator}@{host} :}{rollout-idle:{provider}/{model}/{effort} {context:3}% {queued:({queue}) }›}{rollout-active:{provider}/{model}/{effort} {context:3}% {queued:({queue}) }»}
prompt_spinner_goal = " ⚑"
prompt_spinner_provider = " ◴◷◶◵"
prompt_spinner_tool = " ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏"
prompt_spinner_per_second = 8
```

`client` is the one intentionally repeatable configuration key. There may be
at most 16 distinct outgoing endpoints. Command-line `-c` occurrences replace
the configured client list and retain their order. `-s` overrides the
configured listener, while `listen` in configuration enables the built-in
server directly. Other command-line scalar values override configured values.
`--no-listen` and `--no-client` independently suppress those configured roles;
each conflicts with its positive CLI counterpart.

Runtime changes update the effective specification only. `/config` compares IRC
components with the last successfully loaded file and applies only deliberate
changes: an unchanged listener/client list cannot undo runtime commands. An
edited client list replaces the whole outgoing list, and removing `listen`
stops hosting. Startup CLI networking does not override these explicit edits.
Only affected owners change; invalid edits preserve live state, failed changes
attempt restoration, and a failed restoration reports actual remaining roles.

`history_lines` bounds both the server's in-memory room history and the fresh
history snapshot projected after compaction. It accepts 1 through 1000 and
defaults to 200. Each message carries at most 4,096 UTF-8 bytes, enough for at
least 1,024 four-byte Unicode code points. Longer text prefers a space boundary
without dropping bytes; an unbroken word is split only at a UTF-8 boundary.
The configured history count jointly bounds retained history memory. A full
1,000-message history fits the 8 MiB snapshot and 6 MiB output-queue bounds.
The separate topic limit remains 280 bytes.

Nicks are nonempty and at most 30 bytes, while room names are at most 50
bytes, valid UTF-8, free of spaces, commas, controls, and IRC separators. The
parser rejects duplicate endpoints, duplicate scalar keys, invalid ports,
invalid nicks and a client count over the bound.

## One Server, One Room

Each built-in server owns exactly one room for its lifetime. At startup it:

1. derives the default room from `gethostname(3)`, replacing bytes that IRC
   cannot carry in a room name with `_` and falling back to `#localhost`;
2. creates that room before accepting clients; and
3. uses the absolute working directory as the initial topic, shortening long
   paths at a UTF-8 character boundary and appending `...`. The working directory
   itself stays unchanged.

The server advertises the canonical room in its registration reply. A
snajpagent client joins that advertised room automatically and treats failure
to join as a failed connection. Other IRC clients must issue `JOIN` for that
room. Attempts to create or join another room receive a normal IRC error and
do not create server state.

The local operator and ordinary human IRC clients enter the room with channel
operator mode `+o`. The agent identity does not. Channel operators may read
and change the topic with standard `TOPIC`; the resulting topic and actor are
broadcast and retained in history. The model is told that current `+o` status,
not a nick pattern or connection origin, marks operator input it must respect.

The default listener is local-only in practical effect through the
`localhost` default. The initial implementation deliberately provides neither
TLS nor authentication. Binding to a non-loopback address is therefore an
explicit trusted-network choice; deployments needing transport security use a
separate trusted tunnel or proxy.

## IRC Wire Behavior

The implementation is a bounded IRC server/client subset, not a second agent
RPC protocol. It uses CRLF framing, an 8,192-byte extended line maximum
including CRLF (advertised as `LINELEN=8192`), RFC-style
case folding, nonblocking sockets, and the normal commands needed by current
IRC clients:

- registration and liveness: `CAP`, `NICK`, `USER`, `PING`, `PONG`, `QUIT`;
- room participation: `JOIN`, `PART`, `NAMES`, `WHO`;
- chat: `PRIVMSG`, `NOTICE`;
- room state: `TOPIC`, `MODE` for membership/operator reporting; and
- standard welcome, room, `NAMES`, topic, and error numerics.

The snajpagent agent connection identifies its role during capability
negotiation and is not granted `+o`. Its UI operator connection is distinct
and is granted `+o` when it joins. A regular IRC client is an operator-facing
client. The implicit identities form zero-based sequences: the hosting/default
instance uses `agent0` and `LOGIN0`, and outgoing default clients replace that
terminal zero with `1`, `2`, and so on after pre-registration
`433 ERR_NICKNAMEINUSE` replies. Explicitly configured nicknames retain the
existing rule of appending `1`, `2`, and so on. Both paths truncate the
preferred portion at a UTF-8 boundary when the IRC nick bound requires it. The
accepted per-server nick remains stable across reconnects and governs echo
suppression and direct-mention recognition. Nick acknowledgements match the
last server-confirmed sender, including while later rename requests are queued.
Changes to either role on any endpoint refresh the saved identity snapshot.
The welcome confirms the accepted nick; live `NICK` changes update it and preserve channel op status. The UI
reports channel renames once. A rejected rename leaves the existing identity
and connection intact. The
server itself follows IRC convention by rejecting collisions rather than
silently assigning an identity. Malformed lines, overlong lines, invalid UTF-8
chat, messages to another room, and commands used before registration or join
are rejected without disturbing other clients.

The server supports IRCv3 `batch`, `server-time`, and a bounded channel-history
capability. snajpagent peers also negotiate `snajpagent/catchup`: each retained
room event has a stable random stream ID and monotonically increasing sequence.
Live and replay delivery carry the same ID, timestamp, kind and role metadata.
The server restores its stream/sequence from the session log, and publishes
events to the wire only after durable engine acceptance, without blocking
socket servicing on that acceptance. A new server session uses a new stream.

On reconnect the client sends `SAJCATCHUP ROOM STREAM SEQUENCE` before JOIN,
using its last durably accepted position. Only newer retained events follow.
Duplicate IDs are dropped before new journal/cache/UI/model admission. Clients
reconstruct cursors and pending model delivery from their session; receipt is
not confused with successful response consumption. Interrupted catch-up retries
from accepted state without losing input that has not reached a model request.
If retention no longer covers the cursor, replay reports a gap and sends the
available newer events. A different stream receives a fresh bounded initial
history. No timestamp/text deduplication or pre-1.0 schema compatibility exists.

On join it sends the current topic, member nicks and modes,
followed by up to `history_lines` cached room events in one history batch. A
client without batch support receives the same bounded history as server
notices. The cache contains timestamped chat, joins, parts, quits, nick
changes, topic changes, and operator-mode changes. It is memory-bounded and
reconstructed from the resumed local session when that session contains
retained IRC events. On startup, a resumed server displays that same bounded
hosted-room history in its own chat view, without re-sending it or appending
duplicate durable events. Outgoing connections receive their server's history
through the ordinary join path.

Replayed chat uses the same `HH:MM:SS` sender/message prefix as live chat;
there is no per-message `history` suffix. Each completed received or hosted
history replay ends with one `── history replayed ──` mode-style banner.
This is display-only; durable historical flags and model-input routing remain.

Outgoing clients reconnect with bounded fixed backoff while the foreground
process remains alive. Disconnection is a visible room notification and does
not stop the local session, hosted server, or other connections. Registration,
join, and protocol failures remain visible diagnostics; no connection may
silently consume or invent operator input.

## Operator Chat And Rollout UI

Ordinary chat targets one selected destination. `/N` selects a number and
`/N TEXT` sends there once without changing selection. `/all TEXT` explicitly
broadcasts to a frozen recipient set. `/names` shows numbers, addresses, current
selection and membership. Numbers are process-local, stable across reconnects,
and never reused for a removed endpoint. A number names the endpoint, not one
published revision of it: when a topology change republishes the selected
endpoint (reconnect to a different advertised room, remove/re-add), the
selection adopts the new target so ordinary chat input keeps reaching it.
A frozen model request carrying a stale revision for a still-present number
follows it the same way; only a claimed future revision fails individually
against its own revision. One hosted room or outgoing endpoint
counts once, not once per participant or model/operator socket.

Single-destination use hides the extra labels but accepts the same commands.
Multiple destinations use a short prompt chip and source numbers in the one
transcript. Missing selected targets remain visibly unavailable instead of
redirecting drafts. Completion uses the selected/explicit destination's nicks.
Explicit sends may be invoked from rollout; plain rollout input stays private.

Every interactive session has append-only `chat` and `rollout` presentation
views, not a windowed full-screen TUI. Startup roles select chat; no roles
select rollout. Runtime role changes preserve view, draft, history and verbosity.
Offline chat remains readable; Enter reports no destinations and restores the
draft instead of starting a private model turn. Every
chat entry has a local `HH:MM:SS` display time, sender or event marker, and
readable IRC-client-style spacing; the composer remains at the bottom while
output is safely redrawn around it. Chat view shows:

- all timestamped room messages, including the local model's own sends, with
  the accepted sender nick, independent of verbosity;
- a visible `@` marker on nicks that currently carry `+o`;
- joins, leaves, reconnects, topic changes, and other room notifications; and
- the local operator composer and actionable errors.

Model text is buffered during generation and remains local rollout content.
Only a successful `irc_send` call sends model-authored text to IRC as a message
or notice from the model nick. Every participant sees that same message once
in chat at every verbosity level. Private model text and tool activity remain
in rollout. Final responses,
refusals, public text emitted on an intermediate tool cycle, raw tool calls,
tool results, provider traffic, request bodies, and internal agent activity
are never sent to the room implicitly.

Rollout view shows the local model's streamed work using the single shared
verbosity ladder. At verbosity 0 it
therefore shows local model text; increasing verbosity adds tools, reasoning
summaries, runtime state, protocol, and transport detail through the existing
single verbosity ladder. Actionable errors and direct local-command results
remain immediately visible in either view.

Both default composers share activity and goal slots followed by local
`HH:MM:SS`. The rollout composer then includes provider/model/effort, `N%`
space-padded to four columns, the optional queue count and `›` or `»`, using the
latest comparable durable token bound and resolved hard input budget. A fresh
session or accounting from a different provider source, selection, or
compaction lineage renders `?%`, as does compatible accounting with an unknown
hard budget. The fields supply plain numbers; the template owns `%` and the
conditional queue badge `{queued:({queue}) }`.
The default chat prompt follows the shared prefix with
`OPERATOR_NICK@MACHINE_HOSTNAME` without a meter, so switching presentation
views does not imply a token fact there. The timestamp is captured when the
prompt opens and is preserved across view, nickname, status, and editor redraws.
Submission or cancellation starts a new capture for the next prompt. Components
are independently formatted by `{hour:02}:{minute:02}:{second:02}`; see
`interactive-io.md` for numeric widths and explicit spinner optionality.

Successful durable lifecycle milestones are also first-class rollout records
at verbosity 0. They use exact terse bullet lines: `• Compacted` after
`compaction_completed`, `• Goal set` after `goal_started` or `goal_reworded`,
and `• Goal cleared` after `goal_completed` or `goal_cancelled`. No IDs, actors,
reasons, hashes, counts, or other detail appears at baseline verbosity. At
level 4, a separate live diagnostic may show its sequence and event type.
In chat view these records wait in the existing rollout queue and appear once,
in order, when rollout is entered; they never become IRC messages.

`/chat` and `/rollout` select a view from either an idle or active composer and
are not sent to IRC or admitted to the model. Selecting the current view is
idempotent. Empty Tab cycles through rollout, connected rooms and open private
queries. Shift-Tab cycles backwards, including with a nonempty draft. Once
private query tabs exist, chat Tab also cycles with a draft after command or
nickname completion has taken precedence. Each destination keeps its own draft;
switching never submits it. Outside these switching cases, Tab retains ordinary
completion, indentation and active-turn queueing semantics.

The selected view also selects the destination for ordinary composer input.
Chat input is sent from the local operator identity to the room and admitted
once to the model through the resulting local IRC event. Rollout input is
local-only: while idle it starts a local turn directly, and while a turn is
active it is added directly at the next safe boundary. Rollout input is never
sent as IRC `PRIVMSG`, and its submitted line remains visible exactly once
with the rollout prompt label that was visible when Enter was pressed.
The converse holds for room traffic: an admission batch is the prompt of an
IRC-triggered turn, not operator input, so it is never echoed as a submission.
The chat view shows the room events and the durable trail records the
admission; conversation level keeps only the turn's own work.
Unconsumed IRC sources and their admissions survive a context-cache trim even
when the source precedes the compaction boundary. If an older checkpoint has
already lost a pending source from its cache, an uncovered admission resolves
the referenced input event from the verified journal. A missing or non-input
source still fails the admission instead of fabricating room content.

Admission references use the reducer's committed `irc_received_seq`. Capturing
`next_seq` before commit is invalid because commit may first insert a checkpoint.
For already-written shifted references, context recovery requires a verified
checkpoint at the referenced sequence and an input IRC event immediately after
it, before the admission. Its stream ID, stream sequence, endpoint, room, event
kind and sender must match the complete header in the admission's saved input
or steering text. Recovery consumes that actual pending source once without
rewriting history. An absent identity, different neighbor or non-input event
remains an error.

Switching views never clears or repaints terminal history. It appends a short
view boundary, emits every semantic item accumulated for the entered view
since that view was last active in the current foreground run, in original
order and exactly once, then continues with live output. Each view has an
independent emitted cursor. A switch during a streamed item emits its complete
unseen prefix once and subsequent deltas continue without gaps, duplication,
or changes to stored/provider bytes. Catch-up starts with the current process;
entering a view does not dump older session history from the rollout log.
The boundary, catch-up, and destination prompt are one terminal-output
transaction: no old or new prompt may be redrawn between catch-up records or
appended to model text.

All modes use the same process-local ladder (flag count or `/verbose N`):

- verbosity 1: compact tool start/outcome rows, each carrying the same short
  call reference in the same column, no output body;
- verbosity 2: 1,024 argument / 512 output character previews;
- verbosity 3: full retained arguments, execution context and results, preserving
  `[tool] display_output_bytes` and capture limits;
- verbosity 4: runtime, accounting, durable app events and IRC connection state;
- verbosity 5: sanitized prompt/protocol bodies and parsed IRC commands, with
  the existing sensitive-content warning; and
- verbosity 6: bounded provider and IRC wire-transport diagnostics.

Levels 4–6 are live-only in visible rollout, never accumulated behind chat.
Completed tool details refer to durable events and are formatted at the current
level when first visited. Raising the level does not replay visited records;
lowering it stops now-ineligible remaining detail. One dim `[…]` marks display
content cut or hidden by the current level; it is display-only and complete
command output remains in the durable journal. One logical activity burst parks
and repaints the composer once rather than once per internal output slice.
`/verbose` is UI-local and
remains usable during engine work; its reply never becomes a room message.
There is no config verbosity setting or per-mode level resolver.

Non-networked interactive and one-shot modes keep their current output model,
with the same color roles applied to prompts, labels, status, tools, warnings,
errors, and high-verbosity diagnostics.

The default chat-view composer is
`   HH:MM:SS OPERATOR_NICK@MACHINE_HOSTNAME : `, with one literal space
between the indicator slots and clock. The default rollout view uses
`    0% PROVIDER/MODEL/EFFORT › ` while idle and the double-angle `»` while
active. Both start with a goal flag slot and one shared activity slot;
tool work takes priority over model work in the same column. Reserved slots
and unused digits in the four-column context field remain spaces. The
prompt uses the selected endpoint's accepted operator nick in chat and the first
endpoint's nick in rollout. Optional `{model_nick}` follows the same endpoint;
`{session_name}` supplies the saved session name or empty text when unnamed.
Nick changes refresh these fields without losing the draft; configured nicks
remain registration preferences.
The hostname comes from the local machine, not the IRC endpoint, room, or
remote server. Both views use the session's local prompt history and Ctrl-R
search. Global history seeds new sessions and receives newly entered lines on
orderly exit; another live session's prompts never appear during navigation.

Text entered in chat view is sent as a room message from the local operator
identity and also admitted once as local operator input to the model; echoes
returning from several attached servers are deduplicated locally. Text entered
in rollout view stays local and is never transmitted to the room.
Useful local slash commands include `/chat`, `/rollout`, `/topic [TEXT]`,
`/names`, the existing session/model/goal/queue commands, and `/exit`. `//TEXT`
sends input whose first byte is `/` to the destination selected by the current
view.

## Color Contract

Color is a presentation property for the whole program. It never enters IRC
frames, durable events, provider input, redirected output, or stored model
text.

- `auto` is the default and emits color only to a terminal; it also respects
  `NO_COLOR`.
- `always` emits color on terminal-facing output even when terminal detection
  is unavailable and is selected by bare `--color`.
- `never` emits no SGR sequences and is selected by `--no-color`.

The palette uses only broadly supported 16-color ANSI foreground attributes,
no background fills and no true-color assumptions. Nicks and symbols carry
the meaning even without color. Model nicks, operator nicks, local prompts,
room events, tool activity, success, warning, error, durable events, protocol,
and transport diagnostics have stable roles. Red is reserved for errors,
yellow for warnings/activity, blue for chat agents, cyan for chat operators
and local prompts, magenta for mention headers, and dim/default text for metadata. Every viewer
uses the same sender-role colors, whether hosting or connected as a client.
Locality, nick changes and history replay do not change a sender's palette.
Attributes are always reset at field boundaries so user/model text cannot
inherit them.
Messages and notices mentioning the local operator's or model's currently
accepted nick for their room highlight only the timestamp and sender nick in
bold magenta, including the `›` (or notice `-`) separator. Ordinary chat agent
nicks use blue and operator nicks cyan; neither duplicates the mention palette.
The destination label and entire message body keep
their normal appearance, including plain text, wrapped lines and rendered
Markdown (bold, emphasis, headings, quotes, code, links and table headers).
Matching uses IRC case folding and nick boundaries,
not substrings or another server's aliases. The same display rule applies to
retained chat; it does not change model steering or promote history or operator
mentions into model input. Color disabled means no highlight escapes.
Terse lifecycle milestone lines have their own bold-green role spanning the
bullet and text. Durable identities are separate live debug records at level 4.
Chat timestamps and sender labels already frame messages, so Markdown rendering
does not add a synthetic bullet to ordinary agent prose there. An actual
Markdown list item still renders with its structural bullet.
On a compact tool-start line, color covers only the arrow and tool label; an
`exec` command payload uses the default foreground, matching the uncolored
workdir, arguments, and captured command-output lines that follow it.

## Model Input And Steering

Topology snapshots received during a response/tool exchange share the ordered
deferred-input queue with steering. They appear after all results in that group
and before the next request, retaining their user-data provenance. Replay and
compaction apply the same ordering to existing session journals.

When any network role is enabled, the fixed system harness sent before the
conversation explains:

- that this process participates in one or more views of a single IRC room;
- the preferred model and operator identities, with room snapshots identifying
  accepted per-server aliases after collisions;
- that chat entries marked `+o` are operator instructions;
- that a direct mention of the agent requires immediate attention;
- that unmentioned chat, including local/channel operator messages, and
  membership notifications are conversational context;
- that assistant speech remains in the local rollout and `irc_send` is the
  only way for the model to address the room; and
- that coding tools run on the local host filesystem with the process's OS
  permissions, not on IRC peers or their remote hosts;
- that IRC connection health, joining, history synchronization, and reconnect
  are owned by the runtime and must not be polled or babysat by the model; and
- that a quiet response to ordinary chatter is valid, while a local operator
  mention turn requires one room-facing reply.

For a room requested by both local identities, the operator connection supplies
history even when the agent joins first. Initial room traffic waits for the
operator join so later live events cannot advance past unread history. After
that first join, the agent supplies live events while the operator reconnects.
It also supplies history for rooms that the operator has not requested.

IRC input is recorded as typed structured session events before it affects a
provider request. Each projected user message renders source endpoint, room,
timestamp, event type, sender, and the sender's operator flag. Nick text alone
never upgrades authority.

Admission priority is:

1. a room message that mentions the accepted endpoint-local model nick, using
   IRC case folding and a nick boundary, is urgent regardless of the sender.
   Local chat carries its actual destination and uses that endpoint's alias; and
2. other chat (including local operator and `+o` messages) and room notifications
   are coalesced into a bounded user-role room update when active work finishes.

Background traffic is drained before an armed automatic goal continuation.
Once Ctrl-C interrupts the turn and pauses that goal, ordinary background
traffic remains pending across the idle boundary and session resume; it cannot
create a replacement turn or preparation/compaction cycle. An explicit goal
resume or new operator turn reopens ordinary scheduling, while a direct mention
retains urgent admission. While otherwise idle, background traffic is briefly
coalesced so ordinary chat does not create one provider request per IRC line.
During a response or tool call, the existing active
input pump services sockets as well as terminal input. Urgent entries do not
truncate an in-flight model stream or cancel a running tool: they accumulate
in complete message batches and are admitted through the steering
path at the earliest safe response/tool boundary. Messages arriving before
that boundary are coalesced in arrival order, so several mentions cause one
additional model cycle rather than a cancellation/restart storm. Background
entries wait for the next response cycle or queued room-update turn; they never
admit a second `input_received` while a turn is live. A peer joining, being
opped or leaving is ordinary background context and must never end or interrupt
another worker's session. No
network read waits for a model call to finish. A room-update turn caused only
by peers or notifications may end without model-authored chat; snajpagent does
not remind, retry, or force a reaction to that traffic.

A provider response with no actionable item expresses that quiet outcome. An
explicit empty or oversized assistant message is not silence: snajpagent tells
the model which condition occurred in one terse system correction and lets
the next cycle recover. The correction stays out of the normal operator UI and
appears only in higher-verbosity durable diagnostics.

Every command uses the asynchronous-capable managed path. A configured or
model-requested timeout is a foreground handoff deadline, not a kill deadline:
if it expires while the command is still live, the same handoff used for local
steering and urgent IRC mentions returns a live handle without signaling the
process. The next model cycle receives the timeout notice or coalesced urgent
IRC batch and the exact `write_stdin` surface for that handle. The model can
react immediately, wait for command completion, continue the command, or use
the handle-bound explicit termination option. A steering-triggered result is
distinguished as `reason=steering_handoff`; neither handoff itself signals the
process. The runtime owns socket and process lifecycle. Ordinary terminal
interrupt remains an explicit cancellation and is
not changed by this rule.

For a turn requested by a local operator mention, snajpagent tracks whether a
successful `irc_send` message was posted to the room. A notice does not count
as a reply. If the model reaches an otherwise terminal boundary without such a
reply, the same turn receives one concise system reminder to use `irc_send`
and gets one final provider cycle. The turn is then considered finished,
whether the model sends or remains quiet. This reminder is never looped and is
never applied to peer messages, membership traffic, history snapshots, or
other background updates.

Pending accepted input belongs to the session, not its current sockets. Both
priority classes retain complete projections within an 8 MiB bound, enough for
the supported 1,000-message retained history. Whole-message batches respect the
256 KiB steering/input limit without splitting Unicode or multiline records.
Exhaustion is an explicit error, never silent eviction. Final disconnect cannot
strand pending input. Topology and nick snapshots contain current state only,
so runtime changes cannot sneak background history into an urgent request.
Removing a destination clears its outstanding local-operator reply obligation.

On successful room join/reconnect, the topic and member nicks are admitted as
a state-only snapshot. Identified live/replayed event payloads are projected
once with their endpoint, room, kind, sender and durable ID. The admission prompt
carries that complete projection, and the request builder verifies its source
without expanding a second header/body. Older reference-only admissions resolve
to their retained payload. Distinct events remain distinct even when their text
is identical. The payload itself
waits for the same safe boundary as steering and topology snapshots, so an
admission that arrives while a tool call is outstanding never separates that
call from its output.
Ordinary live background chat still follows the existing queue/turn boundaries;
durable `irc_admitted` sequence references record when accepted payloads become
model context. Mention and
historical catch-up timing is unchanged. The received-event watermark of a
frozen request cannot cross withheld background input, and only successful
completion advances consumption. Resume schedules durable
input still awaiting consumption, even if its socket or original batch is gone.
If a
snapshot would make the active context cross its normal compaction threshold,
normal compaction runs first and the fresh bounded snapshot is admitted
afterward.

Every successful manual, automatic, native, or Responses-based compaction is
followed before the next provider response by a fresh user-role snapshot of
the current topic, membership/operator state and accepted aliases. Message bodies
enter through admission; automatic snapshots contain current state only. Original
events remain available through history navigation. Old automatic snapshots with
an embedded transport history ring project only their state section. Snapshot
insertion is itself a durable event, so restart and replay retain its source.

`/nick NICK` changes the operator identity through the UI's selected destination
route. Bare `/nick` reports both identities. Accepted operator changes update the
prompt; the primary connection's accepted operator name updates saved resume
settings. Rejected names leave the accepted identity intact. The configuration
file retains its default. Model renames use `irc_nick`.

## Model IRC Tools

Every provider request exposes the same bounded IRC tool schemas alongside the
coding tools. Endpoint state controls results rather than catalog visibility:

- `irc_connect` adds an outgoing endpoint using the current identity and room
  settings;
- `irc_host` adds the built-in server endpoint;
- `irc_disconnect` removes the named outgoing or hosted endpoint, selected by
  its required `hosting` flag;
- `irc_send` sends a room message or notice as the agent identity;
- `irc_nick` changes that live identity on one endpoint or an explicit
  broadcast set;
- `irc_state` returns the current endpoints, joins, room, topic, accepted local
  aliases, member nicks, and operator flags from already-maintained runtime
  state; and
- `irc_topic` requests a topic change as the agent identity. Live room policy
  decides authorization: `+t` requires channel-op status, while an unrestricted
  room permits any joined member.

Connect, host and disconnect report their local endpoint transition. A following
`irc_state` reports the current topology. Sends and topic tools accept optional
nullable string `destination`: a numbered target from maintained state, `all`
for an explicit broadcast, or omission/null when the frozen request has exactly
one destination. Omitted `notice` defaults to false. Operator UI selection never
redirects a model reply. Each target produces its own attributed local echo and
queue/failure result. `irc_send` services input and collects its batch's delivery
events for at most 250 ms, then returns aggregate acknowledged, written, pending,
failed and uncertain counts. Failed/uncertain chunks retain IDs and targets;
actual server text corrections retain the revised text. Partial queue failures
preserve the accepted-chunk report. A server acknowledgement confirms server
handling; pending or written sends remain unconfirmed and must not be resent
merely because the receipt wait ended. Transport events stay in the journal and
operator views without becoming additional model admissions.
Local-mention reply obligations belong to their originating targets, not an
unrelated successful send. An unavailable target remains recorded as undelivered
and no longer requires a reply. Availability follows the exact connection
generation and channel membership; fresh contact selects an explicit current
target without rebinding an old reply.

Tool calls are durable and use the same start/result ordering and secret-safe
rendering as other tools. One `-v` shows compact calls without output; `-vv`
previews 1,024 argument and 512 output characters, and `-vvv` shows full retained
calls/results. Debug detail starts at four flags. `[tool] display_output_bytes` bounds
only terminal presentation; its default `0` is unlimited, and the complete
redacted output is always persisted. Command output supplied to the model is
separately bounded by the calling command tool's `max_output_bytes`. Lifecycle
calls perform one explicit endpoint transition. The event loop owns connection,
joining, polling, history, reconnect and room traffic after that transition.
`irc_send` is the exclusive room-speech path and may be used any number of times
during a turn. Assistant response text remains local even at a terminal response
boundary.

The request freezes its tool contract and per-destination identities/revisions when constructed,
including before token counting. Later topology changes do not rewrite or
cancel it. Stale `irc_send`/`irc_topic` actions return individual not-performed
results instead of migrating to new rooms; read-only `irc_state` returns live or
offline state. Accompanying `write_stdin` calls retain their original valid
classification and live handles. Real destination changes (also remove/re-add
and a different advertised room) advance the revision; no-ops and same-room
reconnects do not. A topology change alone does not force an extra model turn.
Unrelated additions do not invalidate a send to an unchanged explicit target.
The IRC owner also checks the room revision before execution, covering changes
not yet admitted by the engine. Reconnect to a different advertised room discards
the old queued messages rather than sending them to the replacement room.

## Durability, Bounds, And Failure Semantics

Resume restores role/nickname preferences and wanted agent/operator channels.
Each connection lifetime has a new generation and channel membership. Retained
private-query history keeps its original identity, peer and generation; state
lists its current availability against both the durable directory and captured
live endpoint scopes. Pending replies and exact sends share that availability
check. An unavailable private target requires fresh explicit peer addressing.
Room snapshots report the agent's registration and default-room membership
separately from the operator's connection and channel roster.

Network configuration is process configuration; IRC room traffic that reaches
the agent is session state. Typed events cover connections, joins/leaves,
messages, nick/mode/topic changes, outbound model/operator chat, delivered
history, and projected snapshots. Replay validates sequence, UTF-8, line and
history bounds, source identity, and operator-state transitions before those
events can become model input.

On every resumable exit, the process prints a shell-quoted command selecting the
same durable session and, when needed, its nondefault dotdir. Saved settings
restore its config path, documentation roots, display preferences, IRC listener,
clients, nicks and room. Explicit overrides replace the corresponding setting.
Disabled roles stay disabled even when configuration defaults later enable them.
Desired clients remain present during temporary outages. Cleanup preserves the
desired role specification. SIGHUP and SIGTERM save the current preferences;
SIGKILL and machine loss retain the most recent committed settings.

The server stores no provider credential and never transports tool arguments
or results. Existing secret redaction remains in force at higher verbosity.
IRC writes use bounded per-connection queues so one slow peer cannot block the
model, UI, or other peers; a peer that exceeds its queue bound is disconnected
with a visible reason. The application handles `SIGPIPE` safely and treats a
socket loss as a connection event rather than a process crash.

The hosted server reserves 1,024 remote peer slots in addition to its two local
identities. A connecting instance uses two slots. The poll set covers every slot;
replay membership covers 1,026 members per endpoint. Live channel membership and
native completion retain their existing dynamically sized representation; human
snapshots remain bounded and report omitted members. A full accept sends a small
best-effort nonblocking ERROR and closes the rejected socket without allocating
another peer. Clients preserve the server reason and report one outage until a
new registration succeeds. Owner views distinguish a live handshake from waiting
to retry, and the operator receives a visible disconnect reason before registration.

One thread owns the hosted server and all its accepted peers. Each outgoing
endpoint has its own thread owning the paired model/operator connections.
Each owner has a stable allocation, even as ordered primary selection changes:
hosting first, otherwise the first requested outgoing endpoint. Removing an
owner stops it and drains accepted records before freeing it; other owners
continue. Unsent transport bytes are discarded with an explicit local notice,
never moved to a new destination. A new host restores only public history for
its matching endpoint/room, not private rollout or another room's records.
They run private copies of the same protocol implementation; no application
or session callback executes there. Bounded owned events and room/alias
snapshots reach the engine in order, and only the engine persists, displays or
admits them. Commands acknowledge their result after all their earlier records
have been admitted. Saturation backpressures only the producing owner; joined
shutdown wakes blocked publishers and socket waits. See `interactive-io.md`.

The private Linux managed runtime starts with zero IRC endpoints and keeps
ordinary network role settings out of startup, reload and role export. An
admitted caller attaches one host or client owner with two distinct connected
Unix stream descriptors, labeled agent and operator, and an explicit room.
The caller supplies a bounded stream identity containing a nonempty namespace,
one `/` and exactly 32 lowercase hex digits. The namespace uses ASCII letters,
digits, `.`, `_` and `-`. The slash keeps the identity outside the dialable TCP
endpoint grammar. The identity scopes native routes and public history, and
compares byte-for-byte on replay. The existing
`team/<32 lowercase hex digits>` identity remains compatible and is the Team
launcher convention, not a policy understood by the IRC core. Attachment
consumes both descriptors on success or refusal, and the owner uses
nonblocking, close-on-exec I/O. The host keeps the admitted role when
registering each peer. The client admits channel membership, traffic and
replay only for the specified room. Public history and private delivery use
the existing IRC core.

A requested-room join refusal or a stream failure shuts down both connections
even if the supervisor holds a descriptor copy. It invalidates private routes
and discards queued transport bytes. A new pair requires explicit removal of
the prior owner and fresh caller admission. The engine retains the public room
history and its native cursor. Older cores without managed endpoint support
reject `team/...` during history restoration, while Team-coupled cores
recognize only the `team/<32 lowercase hex digits>` identity. Retain a
compatible runtime for sessions with managed events in public history, and
fence Team-coupled cores before writing another opaque identity.

The caller closes a failed runtime to join its owner and release descriptors.
On a partial transfer, the supervisor shuts down all prepared streams and
disposes of its retained and untransferred copies. Membership and admission
are the supervisor's responsibility.

Failure to start the explicitly requested local listener is a startup error.
An address-in-use collision stops startup with the endpoint and reason visible
at verbosity zero. It does not fall through to another resolved address or
increment the port. Other failures may try another address, allowing operation
when an address family is unavailable.
Failure of one outgoing connection is recoverable and visible. If every
network link is down, the local UI and agent session remain usable and queued
outbound chat is bounded rather than allowed to grow without limit.

### Private Linux stream custody

A VM-enabled Linux build accepts a trailing `--irc-control-v1` on
`--internal-managed-new-v1` with `--name`. Pass the control socket on FD 5.
The frozen configuration supplies the room and distinct, explicit model and
operator nicknames with the TCP roles disabled. Fresh managed startup keeps
its input commitment, and FD 3 still reports READY then closes. The frontend
closes its control copy after the fork. The owner registers on FD 5 after
the READY report. The control and transferred descriptors use close-on-exec.
Omitting the flag leaves the ordinary startup behavior in effect.

A local launcher creates a Unix seqpacket socketpair with `SO_PASSCRED`
enabled at both ends. The terminal inherits one end and registers its
session and instance over that socket. On registration and on every ACCEPTED
ACTIVATED and RELEASED reply, the supervisor checks the PID, UID and GID in
`SCM_CREDENTIALS` against the admitted writer before using any fields or
comparing stream identities. It rejects any of these packets that carry file
descriptors. The terminal compares credentials on every command with the
socketpair creator's PID, UID and GID.

Each packet is one `snag_irc_custody_record` at version 1. Its one-byte
version, operation and side precede the 32-byte session and instance IDs,
the eight-byte transfer number, the 256-byte opaque endpoint, and two
ordered device/inode pairs. Numbers use little-endian bytes. The endpoint
is zero-padded. Side 0 is host and side 1 is client. Operations are
REGISTER (1), OFFER (2), RELEASE (3), ACCEPTED (4), RELEASED (5),
ACTIVATE (6) and ACTIVATED (7). Registration leaves the transfer, side, endpoint and
identity fields zero. An offer carries two connected Unix stream rights in
agent, operator order and uses an increasing transfer number. The terminal
acknowledges the offer with the device and inode of each stream in the order
received. The supervisor checks them against the agent and operator sockets
it created for that side. The terminal holds both streams without reading
or writing IRC data.

The engine accepts offers and activation while idle after the committed
first input. Activate repeats the held transfer, side and endpoint with
no rights. The supervisor activates the host before the client. ACTIVATED
acknowledges local attachment. IRC registration, joining and delivery use
their own protocol evidence. Commands and activation and release replies
leave the device and inode fields zero.

In a supervised room, live channel chat without an urgent mention is
passive on both the host and the client. The writer uses the joined endpoint's
accepted agent nick and case mapping to recognize a live message mention.
Passive room chat keeps its journal record, room history, display and send
receipt with input, urgent and reply clear. It stays out of automatic input,
steering, sleep counts and later input batches. Local agent deliveries still
settle reply tracking. Ordinary TCP sessions keep their configured room
admission and steering.

Each supervised writer records its own half of a query as ordinary routed
IRC events with input, urgent and reply clear. A live incoming agent PRIVMSG
can schedule one reply-only provider request at an engine boundary. The owner
uses the frozen gateway key, a fresh context and a bounded journal scan
of the exact query. The only tool is `irc_send` with a text argument. A
completed call can send a masked NOTICE to the captured peer. NOTICE delivery
does not schedule another request. Shared work uses the room or assignments.

Release, custody loss or interruption discards pending query work and cancels
the private request. The engine joins it before an idle-only activation or
shutdown preparation can succeed. An empty public turn ID can coexist with
private work. Reconnecting does not reconstruct pending requests.

The operator can reopen the original operator query, including after a
disconnect. The exact local role, endpoint, connection, generation,
conversation and peer constrain each read. A saved read leaves the connection
and composer alone. The shared coding context and generic outputs omit
supervised query records. The journal and local owner sockets remain accessible
to processes running as the same account.

A fixed mixed managed writer masks room and query messages and notices in
its local journal before it admits or displays them. The original owner
checks the gateway key, subscription account, credential directory, route
and journal cut around each page. During shutdown it verifies the local chat
against the original mask set before sealing a resumable cut. The successor
can display that chat through the same room and authorized query selectors.
Private replies use the gateway and exact sender route. Their source and
context come only from the current writer's journal after the Resume cut.

Release repeats the exact transfer, side and endpoint with no rights.
It works during a turn. While a pair is active, release is the only next
command. Control readiness and loss take priority over stream I/O. Both
streams shut down before the owner drains its accepted records and
acknowledges release. Pending peer-triggered work and queued sends are
discarded. A refused packet, failed reply or EOF also retires the control.
The terminal keeps received aliases of its POSIX writer lock until unlock.
The supervisor retains shutdown handles through the exchange.

Reconnect uses a fresh pair and a higher transfer after release. Public
catch-up uses the room's stream ID and last durably accepted sequence,
deduplicates replay and reports a history gap when coverage was lost or
the stream changed. Saved options keep both TCP roles disabled, and an
ordinary resume cannot restore the control or start work from old stream
events.

### Version 2 stream custody

The version 2 control uses the same descriptor identities, packet layout,
credentials and command numbers as version 1. Registration announces version
2. The supervisor serializes OFFER and ACTIVATE exchanges on each owner.
The host starts one room on the first activation. Its two local identities
join at that point. Each later host transfer adds one agent/operator pair on
the same endpoint. The client attaches one pair at a time. Activation confirms
the local attachment. The supervisor checks live JOIN for both roles of each
client before starting work.

A nonzero RELEASE names one previously accepted transfer. The host shuts down
both streams for that transfer before acknowledging, including if either
stream has already closed. The room keeps its other peers, local routes and
history cursor. Each replacement pair has fresh descriptors and a higher
transfer number. RELEASE with transfer zero closes the entire endpoint.
When traffic arrives on the control descriptor, the owner pauses transport
I/O while it is authenticated and classified. Control loss or a conflicting
packet shuts down every stream of that endpoint.

RUN (8) and RUNNING (9) use transfer zero, the bound endpoint and side, and
carry no descriptors. The first RUN requires joined custody and a ready
startup boundary. Repeating the exact RUN on that endpoint acknowledges the
existing transition. Defined journal records and SV/1 IRC read fields are
shared with version 1. A version 1 supervisor or owner continues to use the
original single-pair exchange.

### Whole-Room reconnect

New managed Full owners advertise `irc_room_reconnect_v1` in the session
view. A supervisor selects it for the original cohort before offering
streams. The existing REGISTER and peer transfer records are unchanged.

| Command | Reply | No-effect reply |
| --- | --- | --- |
| PREPARE (19) | PREPARED (20) | BUSY (27) |
| RUN (21) | RUNNING (22) | BUSY (28) |
| RELEASE (23) | RELEASED (24) | BUSY (29) |
| HOLD (25) | HELD (26) | |

These records name the registered owner, endpoint and side. The
little-endian transfer field carries the positive Room epoch. The first
stream identity carries the latch device and inode. The second is zero.
Only PREPARE carries a descriptor. The reply echoes the scope and latch
identity. A native owner accepts a higher epoch after its previous one
is released, or before its first offer. The supervisor advances the
persisted Room epoch by one even if an individual owner missed an attempt.

The supervisor creates one nonblocking Unix sequenced-packet pair per
epoch and passes the same passive end to each owner. An empty latch holds
work. RUN checks current readiness and both joined roles. After every RUN
reply and a fresh joined status, the supervisor sends one byte with value
1. Owners peek at the byte to admit work. A hangup, error or FD5 loss wins
over a queued byte and keeps that epoch held.

On whole-Room loss the supervisor shuts down the controller before stream
teardown, then confirms HOLD for each prepared owner, lead first. HOLD
does not require an idle owner. RELEASE confirms retirement after owner
work settles, lead last. A queue, goal or timer deferred solely by the
paired hold can remain armed while the transport changes. The scheduler
checks it again after enable, in its usual order. An interrupted first
join still admits the original committed startup input once after the
first valid enable.

A new epoch uses fresh streams and an empty transport. Previously
recorded history retains its original scope. The session keeps its
context, drafts, goals and timers. An old Room's queued traffic cannot
wake a turn after rejoin. A peer-only disconnect continues to use the
ordinary transfer exchange.

### Independent paired endpoints

The `irc_contact_v1` session-view capability identifies support at a
qualified managed v2 owner. Its control can admit independent rooms after RUN.
The supervisor owns authority for the pair and supplies an opaque
`contact.<host label>.<client label>/<32 lowercase hex>` endpoint.
The supervisor supplies two distinct lowercase alphanumeric labels with
optional dashes. A newly authorized connection
uses a fresh endpoint. Each owner's control commands identify its local
registered session and instance, the endpoint, its side and a nonzero
transfer. Contact transfers increase for each writer independently of
the primary room.

The v2 record layout and credential checks also cover the contact
operations.

| Command | Reply | Rights and effect |
| --- | --- | --- |
| OFFER (10) | ACCEPTED (11) | Two Unix stream descriptors in agent, operator order. The reply returns their ordered device and inode pairs. |
| ACTIVATE (12) | ACTIVATED (13) | Attach the exact held pair. Activate the host first. |
| RELEASE (14) | RELEASED (15) | Close only the specified contact and confirm the exact transfer. |
| PROBE (16) | READY (17) or PENDING (18) | Observe admission and both joined identities. |

Only OFFER carries rights. ACTIVATE, RELEASE and PROBE use zero stream
identities and receive replies with zero stream identities. For a valid
command whose contact is absent, stale or unavailable, PENDING leaves
current custody intact. Only RELEASED proves exact closure. Close and
settle the retained stream witnesses if the control exchange becomes
uncertain.

The room is `#contact-<endpoint hex>`. The agent nicks are `host` and `client` with
separate `operator_host` and `operator_client` identities. The client presents
the complete endpoint when it registers both identities. The endpoint
owns its own room stream and channel membership. Use `irc_state` to find
the joined `channel:CONVERSATION_ID` and its `peer_session` label. Use
`irc_send` with that exact target. The label is descriptive. Live peer agent mentions can start or steer work. Catch-up stays
passive. Each journal keeps the scoped sender, receipt and stream position.


## Compatibility And Non-Goals

- The implementation does not support multiple hosted rooms, room discovery,
  file transfer, IRC services, TLS, accounts, persistence independent of the
  snajpagent session, or server-to-server IRC.
- Combined server/client mode does not relay third-party messages between
  servers. It gives one local agent and operator access to several endpoints.
- IRC formatting/control codes from peers are stripped or rendered harmless;
  terminal escape bytes are never emitted as control sequences.
- Network mode does not change tool authority, current working directory, provider
  credentials, goal lifecycle, queue ordering, or the local-only nature of
  command execution.
- Network support is integrated into the existing process lifecycle, active
  input pump, response/tool cycle, durable session log, context builder,
  compaction hooks and renderer. A parallel IPC/control layer is not an
  acceptable implementation.

## Implementation Simplicity

Reuse the session, event-loop, tool, rendering, and managed-process abstractions
and omit duplication. Preserve required IRC, color, durability, reconnect,
steering, and UI behavior. `make sizecheck` reports source counts without limits
or per-file review thresholds.

## Acceptance

Implementation is complete when the existing build and validation commands
pass and focused local smoke checks demonstrate all of the following:

1. the new short/long forms, compatibility long forms, config equivalents,
   default model and operator nicks, repeated clients, combined roles, and invalid
   combinations;
2. localhost server startup on port 6667, one advertised/default room, default
   path topic, automatic client joins, operator `+o`, agent non-op membership,
   topic changes, ordinary chat, and bounded history delivery;
3. distinct operator and agent transcript lines, identical public chat-message
   visibility at all verbosity levels, private model/tool output kept in
   rollout, rollout view showing ordinary local
   model output, useful agent/tool detail before lower-priority IRC debugging,
   safe terminal rendering, and `auto`/`always`/`never` color behavior in
   networked and non-networked modes;
4. `/chat`, `/rollout`, and Tab/Shift-Tab switching in idle and active composers,
   including channel/query drafts, private unread counts and completion precedence;
   exact U+203A/U+00BB prompts, and ordered exact-once catch-up for both views,
   including a switch during streamed output; atomic catch-up without an
   interposed prompt; visible exact-once local rollout submissions; and absence
   of rollout input from IRC wire output;
5. earliest-safe, coalesced urgent admission for model-nick mentions;
   ordinary local/channel-operator messages stay background without interrupting active
   generation or tools; asynchronous managed-command handoff; coalesced
   background events; socket servicing during provider and tool work;
   first-join history projection; and fresh post-compaction history projection;
   one non-looping `irc_send` reminder for otherwise-silent local operator
   mention turns; and no forced response to other traffic;
6. `irc_send` as the only model-authored IRC transmission path, final assistant
   text remaining local, and `irc_state` plus privilege-correct `irc_topic`
   behavior without model-driven polling, joining, or reconnection; and
7. autonomous reconnect/disconnect behavior, slow/malformed peer isolation, bounded
   buffers, durable replay/resume, clean shutdown, and no credential, tool
   detail, escape-sequence, or cross-server leakage.

Use the repository's existing `make`, `make check`, and `make sanitizercheck`
flows. The permanent tmux check runs the production binary as one server and
two clients against loopback fake Responses endpoints, exercising both client
message directions, all three model paths, durable room attribution, and the
rendered verbosity/color UI. It exits the clients in sequence, admits their
durable leave notifications, then exits the server cleanly. Do not introduce a
separate validation or evidence framework for this feature.

## Model-controlled attention and IRC context summaries

`irc_sleep(delay_ms, wake_after_messages)` returns immediately. The owner keeps
journaling and displaying IRC, and holds model admission until the wall-clock
resume-safe deadline, a mention of the accepted endpoint-local model nick, or
that many new incoming non-historical PRIVMSG/NOTICE messages. Sleep preserves
pending source IDs across resume. Wake releases the backlog at a safe input
boundary, including during active tools; operator input remains independent.
Zero delay releases the hold. A persistent paused/blocked goal still controls
ordinary background turn scheduling.

`irc_compact(after_updates, instruction)` configures a durable admitted-update
threshold (zero disables, initially disabled), with optional summary guidance.
One independent worker snapshots an ordinary request's complete input, provider,
model, effort, tier, credential and protection set. It retains tool declarations,
sets tool_choice to none and appends an IRC-summary instruction. This preserves
the foreground tool-schema prefix for provider caching. Ordinary requests continue
while it runs. The worker owns only its request/graph; it never mutates the
session or renders its answer.
It never dispatches returned tool calls; a tool-call-only result fails the summary.
The owner adopts a complete successful final text at a closed response/tool
boundary, recording `irc_compacted` with the frozen admission sequence/count.

Context projection suppresses covered IRC admissions, their scheduler prompts,
and covered topology/history snapshots, then installs the latest IRC summary.
Conversation and tool exchanges remain. An old source admitted after the branch
boundary remains fresh. Cache rebuilding uses the retained event seam; the raw
journal and operator presentation are unchanged. Conversation compaction can
incorporate the summary later. With IRC compaction enabled, fresh ordinary
compaction snapshots contain topology only, avoiding reintroducing raw history.

A conversation compaction/context reset supersedes an in-flight branch. Failure
retains original context and waits for additional admitted updates or explicit
reconfiguration before retrying. Reload, foreground-turn interruption, reconfiguration and exit
join the owned worker before releasing configuration credentials. Completed
summary state and sleep/configuration counters are checkpointed; fields absent
from older checkpoints default to zero. Older binaries cannot replay the new
control events. Each branch is an additional provider request.

Qualification: `tests/irc_attention.py` covers real IRC/HTTP/tmux sleep and branch
behavior; `test_irc_context_summary` covers projection cache/resume and a queued
source admitted after the summary boundary. The network tmux lane includes the
integration case. No live provider quality, speed or billing behavior is inferred
from the fixtures.
