CLM-CONFIG(5) - File Formats Manual

# NAME

**clm-config** - clm configuration file format

# DESCRIPTION

[clm(1)](clm.md)
reads its configuration from
*~/.config/clm/config.lua*
(or
`XDG_CONFIG_HOME`*/clm/config.lua*
if that variable is set).
The file is plain Lua: it must
**return**
a table, evaluated once at startup by a long-lived interpreter that
also backs agent profile loading and the
*clm.secrets*
table
([clm-tool(5)](clm-tool.md)).
Without the file,
[clm(1)](clm.md)
uses built-in defaults.
If the file exists but fails to load,
[clm(1)](clm.md)
reports the error.
The interactive interface then continues on defaults and shows the error;
**-o**,
**-H**,
**-D**
and piped standard input exit with status 1.

The file and the agent profiles run with the base library and
**string**,
**table**,
**math**,
**utf8**,
**coroutine**
and
**json**.
From
**os**
they get
**getenv**,
**time**,
**date**,
**clock**
and
**difftime**.
From
**io**
they get
**open**
in modes
"r"
and
"rb",
and
**lines**
with a file name.
**require**
loads Lua modules from the
*lua*
directory beside
*config.lua*,
as
*lua/*&zwnj;*name*&zwnj;*.lua*
or
*lua/*&zwnj;*name*&zwnj;*/init.lua*.
Loading the file cannot run a program, write a file, or load a C module.

Top-level keys:

*agent*

Name of the default agent profile to load from
*~/.config/clm/agents/*&zwnj;*name*&zwnj;*.lua*.
Overridden by
[clm(1)](clm.md)'s
**--agent**
flag.
If neither is set, the top-level
*model*
and
*system\_prompt*
below apply directly with no named profile.

*model*

A
"*provider*/*model-id*"
spec: which
*providers*
(below) entry to connect through, and the literal wire model id to
request, which doubles as the key into that provider's own
*models*
subtable (if it has a matching entry there -- see below).
Overridden by
[clm(1)](clm.md)'s
**--model**
flag, which takes the same
"*provider*/*model-id*"
form.
A bare id with no
"/"
is also accepted, meaning "request this literal wire id on whatever
connection is otherwise active" -- useful for an id a server reports
live that was never added to any provider's
*models*
table.
There is no separate top-level
*provider*
key: failing over to a different connection for the current model,
without changing which wire model id is requested or editing
*providers*,
is done at runtime only, via
[clm(1)](clm.md)'s
**--provider**
flag or the TUI's
**/provider**
command -- both read directly from
*providers*
(below) by name.

*providers*

A table of provider (connection) definitions, keyed by name.
Each entry may set:

*kind*

Wire dialect to speak:
"openai",
"anthropic",
"ollama",
or
"openai-responses".
Defaults to
"openai"
if unset.
"ollama"
is the same wire dialect as
"openai"
(every OpenAI-compatible server, Ollama included, speaks it directly);
it exists as a separate value only to name the connection for its own
sake.
"anthropic"
speaks Anthropic's own Messages API instead -- a structurally
different request, response, and streaming-event shape, translated
internally -- and gets Anthropic's
*x-api-key*/*anthropic-version*
auth headers instead of a bearer token, and prompt caching enabled on
every request automatically (a no-op below the model's minimum
cacheable prefix, so this is free to leave on).
"openai-responses"
speaks OpenAI's Responses API instead of chat/completions -- also
translated internally -- needed for models that reject function tools
on chat/completions
(e.g. gpt-5.6-luna, gpt-5.6-sol).

*url*

Base API endpoint, e.g.
"http://127.0.0.1:8081/v1".
Include any path prefix the endpoint itself needs (e.g. a gateway that
routes multiple wire dialects under
"/anthropic/v1"
or
"/openai/v1")
up through the segment just before the request path proper, which is
appended automatically and depends on
*kind*:
*/messages*
for
"anthropic",
*/responses*
for
"openai-responses",
*/chat/completions*
otherwise.

*api\_key*

Bearer token
(*x-api-key* for "anthropic").
Prefer
*clm.secrets.\*&zwnj;*
(see [clm-tool(5)](clm-tool.md))
over a literal key here, since
*config.lua*
often ends up shared or checked into dotfiles.
Overridden by the
`CLM_API_KEY`
environment variable if set.

*rate\_tokens\_per\_sec*, *rate\_burst*

Token-bucket rate limiter for outgoing LLM requests, paced by an
estimate of each request's size (roughly one token per four bytes of
the full serialized body -- the whole conversation history resent
every turn, not just the newest message).
Guards against bursting past a backend's requests- or
tokens-per-minute limit when a single logical turn chains several
tool-calling round-trips back to back; unrelated to tool
*dispatch*
itself, which has its own small, fixed, unconfigurable limiter.
Unset, or either left at
0,
falls back to a rate high enough to never bind in normal use -- lower
these only for a backend with a real, tight quota (a free-tier proxy,
typically).

*disable\_parallel\_tool\_calls*

Ask the model to make at most one tool call per turn instead of
however many it likes at once
(unset means *1*, the default).
clm dispatches a multi-call batch concurrently, so two calls of one
tool in the same batch race each other, and a tool host that can only
advance one action at a time (e.g. a game bridge advancing one action
per game turn) deadlocks; set to
*0*
to let the model batch tool calls as it likes.

*effort*

Reasoning effort asked of the model:
"low",
"medium",
"high",
"xhigh",
or
"max"
on current Anthropic and OpenAI models.
Unset sends nothing and takes the backend's own default, which is
"high"
on Anthropic models today.
The string is passed through as the provider spells it
(*output\_config.effort*, *reasoning.effort*, or *reasoning\_effort*),
so the server, not clm, rejects a level its model does not accept.
Backends with no such control ignore it.
A per-model entry overrides this provider-wide value, and the TUI's
**/effort**
command overrides both for one session.

*compact\_effort*

Reasoning effort of compaction requests only.
Unset or
"session"
keeps
*effort*.
A different effort can miss the prompt cache: some chat templates put
the effort in the system prompt.
A per-model entry overrides this provider-wide value.

*context\_size*, *autocompact\_pct*, *autocompact\_tokens*, *vision*, *audio*, *file\_uploads*

Context tuning for every model on this connection; see the
*models*
entries of the same name below, which override these per model.

*models*

A table of per-model overrides nested under this provider, keyed by
the literal wire model id (the same string sent on the wire and used
as the second half of a
*model*
spec -- there is no separate field repeating it).
An entry here is optional: a provider can be requested with any model
id, configured or not, and only gets these overrides applied when one
happens to match.
Each entry may set:

*context\_size*

Override the context window size (tokens) the agent assumes, instead
of learning it from the backend, and instead of the provider-wide
value of the same name.

*autocompact\_pct*

Override the percentage of the context window that triggers automatic
conversation summarization
(default 50),
and the provider-wide value of the same name.
Every turn re-reads the whole history, so a lower value trades more
frequent summarization for a cheaper turn.
Compaction then keeps the newest turns that fit a tenth of the window.

*autocompact\_tokens*

Compact once the conversation reaches this many tokens, whatever the
window allows.
For a connection whose throughput limit binds before its context window
does: a share of a million-token window never fires when the practical
ceiling is a tenth of that.
Unset takes the provider-wide value of the same name, and with neither
set the decision is left to
*autocompact\_pct*.

*vision*

Whether the model takes images:
`true`
or
`false`.
Unset,
[clm(1)](clm.md)
asks the server: llama.cpp reports it in
*/props*,
and in
*/v1/models*
some servers list a
"multimodal"
or
"vision"
capability,
"image"
in
*input\_modalities*
or
*architecture.input\_modalities*,
or set
*capabilities.image\_input.supported*.
The first turn after startup or a model switch waits up to three
seconds for these answers, and the tool list is then fixed for that
model.
Unless it is known to be true, the
*read\_image*
tool is not offered to the model, and images that other tools return
are replaced by a note.
Servers that report nothing, such as OpenAI and Google, need
*vision = true*
for their image models.

*audio*

Whether the model takes audio:
`true`
or
`false`.
Few models do, so audio goes only to a model known to take it: set
`true`
here, or the server says so.
llama.cpp reports it in
*/props*,
and a server's
*/v1/models*
can list an
"audio"
capability or, as OpenRouter does,
"audio"
in the model's
*architecture.input\_modalities*.
Then the
*read\_audio*
tool is offered, and WAV, MP3, FLAC, Ogg and AIFF files up to 20 MiB
go to the model as
"input\_audio"
parts in an OpenAI-compatible request.
The Anthropic and Responses APIs take no audio; there the model gets a
note in its place.

*file\_uploads*

Whether to upload each image once to the provider's
*/v1/files*
endpoint and send it by file id:
`true`
or
`false`.
This keeps the request small, and a long session full of screenshots
stays under the server's request size limit.
Only an
"anthropic"
provider can do this.
Unset, it is on for
*https://api.anthropic.com/*
and off for other servers.
Uploaded files expire after 30 days.
An image whose upload fails is sent inline.
The session log keeps each image itself, so a resumed session uploads
its images again.

*send\_reasoning*

Which reasoning to send back to the model:
`true`
(the default),
"task",
or
`false`.
With an
"openai"
provider, clm keeps the reasoning of each reply in the history and the
session log.
With
`true`,
each request repeats the reasoning of all replies, under the field name
the server used:
*reasoning\_content*
or
*reasoning*.
The model then keeps what it worked out, and the request prefix does not
change, so the server's prompt cache stays valid.
The chat template decides which reasoning the model sees.
With
"task",
a request repeats only the reasoning of the replies after the last user
message.
This uses less context, but each new user message changes the prompt and
the server must process it again.
Set
`false`
for a server or chat template that rejects the field.
The Anthropic and Responses APIs return only a summary of the
reasoning, which clm shows but does not keep as text.
An
"openai-responses"
provider asks for the encrypted reasoning items, and clm keeps them with
each reply.
A request that continues the server's stored chain does not send them.
When the chain breaks, for example after a model switch, compaction, or
a resume, clm sends them back to the model and URL that made them.
Some servers keep no chain and take no
*include*
field, for example Groq and OpenRouter.
After the first refusal of each, clm stops sending that field on the
connection and sends the whole conversation with each request.

*effort*

Reasoning effort for this model, overriding the provider-wide
*effort*.

*compact\_effort*

Compaction effort for this model, overriding the provider-wide
*compact\_effort*.

*session\_keep\_days*

How many days a session log outlives its last write.
Logs older than this, their
*.bak*
companions, and any
*.tmp*
left by an interrupted rewrite are deleted when a new session starts.
Defaults to 90;
*0*
keeps everything.
Age comes from the file's modification time, so resuming an old session
renews it.

*system\_prompt*

The system message sent to the model.
A built-in default is used if unset.

*tools*

Per-plugin configuration, keyed by tool/plugin name.
Each plugin sees only its own subtable, as
*clm.config*
(see
[clm-tool(5)](clm-tool.md)).
An agent file's entry for a plugin replaces the top-level entry.

*plugins*

A list of opt-in plugin names to load from the
*opt/*
subdirectory of the plugin directory, in addition to
**-P**.
An agent file's list replaces the top-level list.

*permissions*

"auto"
starts in auto mode, as
**--auto**
does
(see [clm(1)](clm.md)).
Load a guard plugin with it, for example
`plugins = { "jev_guard" }`.

*volatile\_tools*

A list of
fnmatch(3)
patterns naming tools whose results go stale as soon as a newer
result exists (a map read, a status query).
When a matching tool completes, every prior result from that same
tool is replaced in place with a short stub of the form
"\[superseded by newer X]"
(where
'X'
is the tool's name)
before the new result is recorded, keeping the request prefix
byte-stable for backend prompt caching while bounding history growth.

*mcp\_servers*

A list of
[MCP](https://modelcontextprotocol.io)
server definitions to connect to at startup.
Each entry is a table with:

*name*

Used to namespace the server's tools as
"mcp\_\_X\_\_Y"
(where
'X'
is this
*name*
and
'Y'
is the tool's own name),
matching the scheme Claude Code uses for MCP-sourced tools, so
identically-named tools from different servers, or from a builtin
tool, never collide.

*transport*

Either
"stdio"
(the default if omitted) or
"http".

*command*

For
"stdio":
an argv array; the server is spawned as a subprocess and speaks
JSON-RPC over its stdin/stdout.
A crashing stdio server is automatically restarted, with a small
backoff budget so a genuine crash loop does not turn into a
fork/exec storm; its tools disappear from the model's view while it
is down and reappear once it is back.

*url*

For
"http":
the server's endpoint.
One JSON-RPC POST per call, no persistent connection.
This transport is newer and less exercised than
"stdio";
it expects a plain JSON response per call, not an SSE-streamed one.

*api\_key*

Optional bearer token for an
"http"
server.

*timeout\_ms*

Optional per-call deadline for either transport.
Defaults to 30000 (30s).

Agent profile files under
*~/.config/clm/agents/*
share the same schema as the top level (they are merged over it,
profile values winning) and may set any of the same keys except
*agent*
itself.

# SECRETS

*~/.config/clm/secrets.lua*,
mode 0600, is loaded automatically (if present) alongside
*config.lua*
and exposed as the global
*clm.secrets*
table to
*config.lua*
and to agent profile files, letting them write
*api\_key = clm.secrets.provider\_name*
instead of a literal key.
It must also
**return**
a table; there is no required schema beyond that, since keys are
referenced by whatever name the rest of the configuration expects.
[clm(1)](clm.md)
warns, via
`CLM_DEBUG_LOG`,
if this file is readable by group or other.

# EXAMPLES

A minimal single-provider, single-model configuration:

	return {
	    model = "ollama/qwen3-32b",
	    providers = {
	        ollama = {
	            kind = "ollama",
	            url = "http://127.0.0.1:8081/v1",
	            api_key = clm.secrets.ollama,
	        },
	    },
	    tools = {
	        web_search = { api_key = clm.secrets.tavily },
	        weather = { units = "metric" },
	    },
	    volatile_tools = { "local_map", "character_status" },
	}

A second model sharing the same connection, with per-model context
overrides, plus a backup provider for failover
([clm(1)](clm.md)'s **--provider**, or the TUI's **/provider command**):

	return {
	    model = "ollama/qwen3-8b",
	    providers = {
	        ollama = {
	            kind = "ollama",
	            url = "http://127.0.0.1:8081/v1",
	            api_key = clm.secrets.ollama,
	            models = {
	                ["qwen3-8b"] = {
	                    context_size = 32768,
	                },
	                ["qwen3-32b"] = {
	                    context_size = 131072,
	                    autocompact_pct = 80,
	                    effort = "low",
	                },
	            },
	        },
	        ollama_backup = {
	            kind = "ollama",
	            url = "http://10.0.0.2:8081/v1",
	            api_key = clm.secrets.ollama,
	        },
	    },
	}

Direct first-party Anthropic API access
(*kind* = "anthropic"):

	return {
	    model = "anthropic/claude-sonnet-5",
	    providers = {
	        anthropic = {
	            kind = "anthropic",
	            url = "https://api.anthropic.com/v1",
	            api_key = clm.secrets.anthropic,
	        },
	    },
	}

The corresponding
*secrets.lua*:

	return {
	    tavily = "tvly-...",
	    ollama = "...",
	    anthropic = "sk-ant-...",
	}

# SEE ALSO

[clm(1)](clm.md),
[clm-session(5)](clm-session.md),
[clm-tool(5)](clm-tool.md)

clm - July 6, 2026
