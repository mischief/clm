CLM(1) - General Commands Manual

# NAME

**clm** - LLM agent with a Lua plugin system

# SYNOPSIS

**clm**
**setup**  
**clm**
**models**
\[**--remote**]
\[**--json**]
\[*provider&nbsp;...*]  
**clm**
**peer&nbsp;list**
\[**--json**]  
**clm**
**peer&nbsp;send**
\[**--from**&nbsp;*id*&nbsp;|&nbsp;**--wait**&nbsp;*secs*]
*target*
\[*text&nbsp;...*&nbsp;|&nbsp;**-**]  
**clm**
**peer&nbsp;listen**
**--name**&nbsp;*id*
\[**--timeout**&nbsp;*secs*]
\[**--count**&nbsp;*n*]
\[**--json**]  
**clm**
\[**-H**&nbsp;|&nbsp;**--headless**]
\[**-D**&nbsp;*prompt*&nbsp;|&nbsp;**--daemon**&nbsp;*prompt*]
\[**-S**&nbsp;|&nbsp;**--no-stream**]
\[**-V**&nbsp;|&nbsp;**--version**]
\[**-a**&nbsp;*name*&nbsp;|&nbsp;**--agent**&nbsp;*name*]
\[**-f**&nbsp;*prompt*&nbsp;|&nbsp;**--forever**&nbsp;*prompt*]
\[**-m**&nbsp;*provider/model-id*&nbsp;|&nbsp;**--model**&nbsp;*provider/model-id*]
\[**--provider**&nbsp;*name*]
\[**--effort**&nbsp;*level*]
\[**-o**&nbsp;*prompt*&nbsp;|&nbsp;**--oneshot**&nbsp;*prompt*]
\[**-p**&nbsp;*dir*&nbsp;|&nbsp;**--plugins**&nbsp;*dir*]
\[**-P**&nbsp;*name*&nbsp;|&nbsp;**--plugin**&nbsp;*name*]
\[**-r**&nbsp;\[*id*&nbsp;|&nbsp;**--resume**&nbsp;\[*id*]]]
\[**-u**&nbsp;*base*&nbsp;|&nbsp;**--url**&nbsp;*base*]

# DESCRIPTION

**clm**
runs a conversational LLM agent against any OpenAI-compatible chat
completions endpoint (llama.cpp, Ollama, OpenAI, Anthropic's
OpenAI-compatible endpoint), with a Lua plugin system for custom
tools; see
[clm-tool(5)](clm-tool.md).
With no options, and when both standard input and standard output are
a terminal,
**clm**
runs its interactive
curses(3)
UI.
Otherwise it falls back to a plain line-oriented REPL on standard
input/output, which is also what
**--oneshot**
uses.

In the terminal UI,
**^G**
or
**/help**
opens a popup that lists the keys and the slash commands.
Arrows and PgUp/PgDn scroll it,
**^G**
or Escape closes it, and any other key closes it and goes to the input
line.
When the terminal is too narrow for the whole status bar, the bar drops
its least useful parts first: the help hint, the connection state, the
provider and agent names, then the session id.
The live state and the context gauge stay longest.

**clm** **setup**
writes a starter
*config.lua*
and
*secrets.lua*
into
`XDG_CONFIG_HOME`*/clm*
(or
*~/.config/clm*
if
`XDG_CONFIG_HOME`
is unset) and seeds the builtin plugins into its
*plugins*
subdirectory; see
[clm-config(5)](clm-config.md).
Safe to re-run: it never overwrites a file that already exists.

**clm** **models**
lists the
*provider*/*model*
entries of
*config.lua*,
one per line with the provider kind, sorted.
A star marks the default model.
With
**--remote**
it asks the server of each provider for the models it serves
(`GET /models`),
all at once, with the URL and key the provider uses for a session.
A server that fails gets a line on standard error, and the others
still list.
Names of providers limit the list to those providers.
With
**--json**
it prints an array of objects with the keys
`name`, `model`, `provider`, `kind`
and
`default`.
The exit status is 1 if a provider is not in
*config.lua*
or a server failed.

The options are as follows:

**-a** *name*, **--agent** *name*

Use the agent profile named
*name*
(*~/.config/clm/agents/*&zwnj;*name*&zwnj;*.lua*)
.
If omitted, the
*agent*
key in
*config.lua*
is used, or otherwise the top-level
*model*
setting applies directly with no named profile.

**-f** *prompt*, **--forever** *prompt*

Interactive UI mode only.
Submit
*prompt*
immediately, then automatically resubmit it every time a turn
completes with nothing else queued, so the agent keeps going without
a human re-prompting it each turn.

**-D** *prompt*, **--daemon** *prompt*

Run
*prompt*
headlessly, then keep running without reading standard input.
Each event from a monitor
(the **monitor\_start** tool)
starts a new turn.
The process stops on
`SIGINT`
or
`SIGTERM`.
A daemon compacts its context at the end of a turn that leaves it over
the autocompact threshold.
With
**-r** *id*,
the daemon keeps one session log under the exact
*id*
across restarts: it replays that session if it exists, and creates it
if not.
Without
**-r**,
nothing is logged.
Incompatible with
**--oneshot**.

**-H**, **--headless**

Force the plain stdio REPL even when standard input and standard
output are both a terminal.

**-m** *provider/model-id*, **--model** *provider/model-id*

A
"*provider*/*model-id*"
spec, same form and meaning as
*config.lua*'s
top-level
*model*
([clm-config(5)](clm-config.md)):
*provider*
names an entry in
*providers*
to connect through, and
*model-id*
is the literal wire model id requested (also the key into that
provider's
*models*
subtable, if it has a matching override entry there).
A bare
*model-id*
with no
"/"
is instead used directly as a literal model id to request from
**--url**,
with no provider lookup and no per-model overrides applied.
When
*config.lua*
is loaded, a bare
*model-id*
without
**--url**,
or a
*provider*
with no
*url*,
is an error.
Overrides whatever the active agent profile or
*config.lua*'s
top-level
*model*
would otherwise supply.

**--provider** *name*

Name of an entry in
*config.lua*'s
*providers*
table
([clm-config(5)](clm-config.md)),
overriding which provider connection (endpoint, key, wire dialect)
backs the selected model, independent of
**-m**.
Useful for failing over to a backup endpoint for the current model.

**--effort** *level*

Reasoning effort to ask of the model, such as
**none**, **low**, **medium**, **high**, **xhigh**,
or
**max**.
The level goes to the provider as is, so the server, not clm, rejects a
level its model does not accept.
Overrides the
*effort*
setting in
*config.lua*
([clm-config(5)](clm-config.md)).
In the interactive UI it acts as an
**/effort**
override.

**-o** *prompt*, **--oneshot** *prompt*

Run a single prompt headlessly and exit.
A
*prompt*
of
'`-`'
reads the whole prompt from standard input.
Only the assistant's reply goes to standard output.
Reasoning, tool calls, token counts and errors go to standard error.
The process exits 0 if the turn completed successfully, or 1 otherwise.

**-p** *dir*, **--plugins** *dir*

	Load Lua plugins from
	*dir*
	instead of the default
	`XDG\_CONFIG\_HOME`*/clm/plugins*.

**-P** *name*, **--plugin** *name*

	Also load the opt-in plugin
	*opt/**name**.lua*
	from the plugin directory.
	Can be given more than once.
	In the terminal UI,
	**/plugin load** *name*
	loads one later, and
	**/plugin list**
	shows the loaded plugins.
	Once the session has history, it asks first: the new tools reset the
	prompt cache once.
	See
	[clm-tool(5)](clm-tool.md).

**-r** [*id*, **--resume** [*id*]]

	Resume the saved session
	*id*
	in the interactive UI, replaying its transcript and continuing the
	conversation in the same session log.
	*id*
	may be any unambiguous part of a session id, such as the eight-character
	short id shown in the status bar and by the
	**/session**
	command.
	With no
	*id*,
	present a numbered list of saved sessions, newest first, one screen at a
	time.
	Enter a number to pick a session, an empty line to show the next screen, or
	**q**
	to quit.
	**/***text*
	shows only the sessions whose id, model or first prompt contains
	*text*,
	ignoring case; a lone
	**/**
	shows all again.
	The session keeps the agent profile it ran under, unless
	**-a**
	names another.
	It also keeps the model and provider from its last model record, unless
	**-m**
	or
	**--provider**
	names another.
	The system prompt is built again from that profile and the current
	configuration.
	Sessions are logged automatically to
	`XDG\_STATE\_HOME`*/clm*
	(default
	*~/.local/state/clm*)
	,
	one
	*.jsonl*
	file per session, appended to as the conversation goes; on exit the
	session id is printed for later resumption, and a session in which
	nothing was said is deleted.
	A compaction rewrites the file to match the shortened history, so a
	resumed session starts compacted rather than replaying what was folded
	away; the pre-compaction contents stay beside it as
	*.bak*
	until the next compaction.
	Logs untouched for longer than
	*session_keep_days*
	(default 90)
	are deleted when a new session starts, see
	[clm-config(5)](clm-config.md).

	Each session also gets a private scratch directory under
	`XDG\_CACHE\_HOME`*/clm/scratch*
	(default
	*~/.cache/clm/scratch*)
	,
	named after the session and exported to tools as
	`CLM\_SCRATCH`.
	The system prompt points the model at it, so working files land there
	instead of in the user's tree.
	The cache dir rather than
	*/tmp*
	because /tmp is a memory filesystem on many machines.
	Directories whose session log is gone are removed when a new session
	starts, subject to the same retention window.
	The
	**/clear**
	command starts a fresh session file, leaving the old one resumable.
	Incompatible with
	**--oneshot**
	and
	**--headless**;
	see
	**--daemon**
	for its use there.

**--allow-all-tools**

	Run every tool call without asking.
	The permission gate exists because a model can be talked into running
	something you would not have approved, so this is for an agent nobody is
	watching, in a directory whose contents you can afford to lose.
	The status bar carries
	**[allow-all]**
	for as long as the session runs this way.
	**--oneshot**,
	**--headless**
	and
	**--daemon**
	runs already allow every call, with or without this flag.

**--auto**

	Run tool calls without asking, but let a plugin with a
	*pre_tool*
	hook, such as
	*jev_guard*,
	block a call or ask about it
	(see [clm-tool(5)](clm-tool.md)).
	Without such a hook, each tool call runs, and
	**clm**
	warns that no hook is loaded.
	The status bar shows
	**[auto]**.
	In the terminal UI,
	**/auto**
	turns the mode on and off.
	The config key
	*permissions* = "auto"
	does the same as this flag
	(see [clm-config(5)](clm-config.md)).

**-S**, **--no-stream**

	Request non-streamed responses instead of the default
	server-sent-events streaming.

**-u** *base*, **--url** *base*

	Base API endpoint.
	*/chat/completions*
	is appended automatically; do not include it in
	*base*.
	Defaults to
	*http://127.0.0.1:8081/v1*.

**-V**, **--version**

	Print the version number and exit.

**-h**, **--help**

	Print usage and exit.

# ENVIRONMENT

`CLM_API_KEY`

	Bearer token sent as
	`Authorization: Bearer` *key*
	on every request to the configured endpoint.
	Takes precedence over any
	*api_key*
	set in
	*config.lua*
	or an agent profile.
	Servers that need no authentication (most local llama.cpp/Ollama
	setups) can leave this unset.

`CLM_DEBUG_LOG`

	Path to a file that internal debug logging is appended to.
	Unset (the default) disables logging entirely, nothing is written,
	and the check is cheap enough to leave alone in production.

`CLM_LUA_CALLBACK_TIMEOUT_MS`

	The time limit on one plugin event callback, in milliseconds.
	The default is 2000.
	See
	[clm-tool(5)](clm-tool.md).

`CLM_SCRATCH`

	Set by clm, not read: the session's scratch directory, exported to the
	commands that tools run.
	See
	**-r**.

`CLM_SHELL_KILL_GRACE_MS`

	The time between the SIGTERM and the SIGKILL that stop a command clm
	started, in milliseconds.
	This applies to a cancelled or timed-out
	**shell_exec**,
	background job, monitor or plugin
	**clm.exec**().
	The default is 5000.

`DISPLAY`, `WAYLAND_DISPLAY`

	When either is set,
	**/oauth start**
	opens the authorize URL with
	xdg-open(1).

`HOME`

	Base of the default
	`XDG\_\*`
	directories, and what a leading
	*~*
	in a path expands to.

`NO_COLOR`

	When set, to any value, clm draws without color.

`SHELL`

	The shell that runs
	**shell_exec**
	commands and plugin
	**clm.exec**()
	commands.
	The default is
	*/bin/sh*.

`TERM`

	On the command line, a
	`TERM`
	of
	"dumb",
	or none, turns color off.

`USER`

	The name that
	**clm** **peer send**
	gives as the sender.

`XDG_CACHE_HOME`

	Base directory for the session scratch directories,
	*clm/scratch/*.
	Defaults to
	*~/.cache*.

`XDG_CONFIG_HOME`

	Base directory for
	*clm/config.lua*,
	*clm/secrets.lua*,
	*clm/plugins/*,
	and
	*clm/agents/*.
	Defaults to
	*~/.config*
	if unset.

`XDG_RUNTIME_DIR`

	Base directory for the agent sockets,
	*clm/*.
	Defaults to
	*/tmp/clm-<uid>*.
	See
	*AGENT MESSAGING*.

`XDG_STATE_HOME`

	Base directory for the session logs,
	*clm/*.
	Defaults to
	*~/.local/state*.

# FILES

*~/.config/clm/config.lua*

	Provider, model, agent, and per-tool plugin configuration; see
	[clm-config(5)](clm-config.md).

*~/.config/clm/secrets.lua*

	API keys and other secrets, kept separate from
	*config.lua*
	so the latter can be shared or checked into dotfiles.
	Mode 0600;
	**clm**
	warns (via
	`CLM\_DEBUG\_LOG`)
	if it is readable by group or other.

*~/.config/clm/agents/*.lua*

	Per-agent profiles, each overriding or extending
	*config.lua*'s
	settings; see
	[clm-config(5)](clm-config.md).

*~/.config/clm/plugins/*.lua*

	Lua plugins, each registering one or more tools; see
	[clm-tool(5)](clm-tool.md).

# EXIT STATUS

The **clm** utility exits0 on success, and>0 if an error occurs.
Under
**--oneshot**,
the exit status instead reflects whether that single turn completed
successfully (0) or not (1).

# RATE LIMITS

A backend that answers with a rate limit is not a failed turn: the wait
is served and the same request is sent again, up to five times, honouring
the delay the server names in its reply and capping any single wait at a
minute.
The status line shows the same waiting state the outgoing token bucket
uses.
Whether a request is admitted depends on the tokens it carries, not on
the size of the reply it is allowed to generate, so trimming what the
conversation carries -- see
*autocompact_tokens*
and
*volatile_tools*
in
[clm-config(5)](clm-config.md)
-- is what buys throughput.

# CONVERSATION STATE

Every request carries the whole conversation: these APIs keep no session,
so the transcript is the state.
Against an
"openai-responses"
provider clm continues the server's own chain instead, sending only the
new turn and pointing at the previous response, which cuts the request
body without changing what the model processes or what it costs.
The chain is abandoned whenever the history stops being an append-only
extension of what the server holds
(compaction, superseded tool results, **/clear**, a provider switch),
and the next request carries everything again.

# AGENT MESSAGING

Each interactive session binds a unix socket named after its session id
under
`XDG_RUNTIME_DIR`*/clm*
(or */tmp/clm-<uid>* where that is unset),
alongside a
*.json*
file describing the session.
Other clm instances running as the same user find it by reading that
directory: the
**agents_list**
tool reports who is running, and
**agent_send**
delivers a line of text to one of them.

A headless or
**--oneshot**
run gets the same two tools but binds no socket of its own: it can find
and message the agents that are running, and exits too quickly to be
worth answering.
Its messages come from
"cli",
which cannot receive replies.

A session that is already open in another process keeps its socket;
the second process runs without one.

A delivered message reaches the receiving agent at its next model call,
the same way typed input does, and appears in its transcript marked as
coming from a peer.
An agent in the middle of a chain of tool calls therefore reads it on the
next step, not after the whole turn.
It carries text only: a peer cannot make another agent run anything, and
the receiving model decides whether to answer.
The recipient answers every message, so
**agent_send**
reports a refusal instead of reporting a delivery that did not happen.
A recipient that is busy and does not answer within a second still gets
the message when it is free;
**agent_send**
says so, and the sender should not send it again.
A message is limited to 8192 bytes of text.

**clm** **peer list**
lists the running sessions: short id, name, model, minutes running and
working directory.
With
**--json**
it prints the raw listing.
It removes the sockets of sessions that died.

**clm** **peer send** [**--from** *id* | **--wait** *secs*] *target* [*text ...* | **-**]
delivers one message from the shell.
*target*
is any part of a session id, or a whole session id or name, and must
match one session.
A whole id or name wins over a part of an id.
Without
*text*,
or with
**-**,
the message is read from standard input.
The recipient sees it as coming from
"cli",
which cannot receive replies.
With
**--from** *id*,
the message is signed as
*id*,
so a reply reaches a
**clm** **peer listen**
that runs with that name.
Something must already listen on
*id*.
With
**--wait** *secs*,
**clm**
listens on a temporary id, asks the recipient for one reply, and prints
the reply.
Only a reply from the recipient is taken.
A
*secs*
of 0 waits forever.
The exit status is 0 when the recipient took the message or is busy and
will read it later, or with
**--wait**
when the reply came;
1 when no session matches, several do, or the recipient refused;
2 on a usage error;
and 3 when
**--wait**
got no reply in time.

**clm** **peer listen** **--name** *id*
receives the messages that agents send to
*id*
and prints each one: a line with the sender's id and name, the text,
and a blank line.
With
**--json**
it prints one JSON object per message, with the keys
"from",
"from_name",
"text"
and
"reply",
which is true when the sender waits for a reply.
The name takes letters, digits,
''.,
'_'
and
'-',
and no running session or listener may already use it.
It stops after
**--count** *n*
messages, after
**--timeout** *secs*,
or on
`SIGINT`
or
`SIGTERM`;
0 means no limit for either.
The exit status is 0, 1 on an error or a name in use, 2 on a usage
error, and 3 when fewer than
*n*
messages came before the timeout.
Listeners appear in
**clm** **peer list**
and in
**agents_list**.

**clm** **peer** **-h**
prints a summary of these commands.

# SEE ALSO

[clm_agent(3)](clm_agent.md),
[clm_history_init(3)](clm_history_init.md),
[clm_host(3)](clm_host.md),
[clm_lua_env_new(3)](clm_lua_env_new.md),
[clm_mcp_connect(3)](clm_mcp_connect.md),
[clm_peer_start(3)](clm_peer_start.md),
[clm_session_open(3)](clm_session_open.md),
[clm_tool_add(3)](clm_tool_add.md),
[clm_tools_register_shell(3)](clm_tools_register_shell.md),
[clm-config(5)](clm-config.md),
[clm-session(5)](clm-session.md),
[clm-tool(5)](clm-tool.md)

clm - July 6, 2026
