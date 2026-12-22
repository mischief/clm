CLM\_AGENT(3) - Library Functions Manual

# NAME

**clm\_agent\_new**,
**clm\_agent\_free**,
**clm\_agent\_free\_ptr**,
**clm\_agent\_submit**,
**clm\_agent\_cancel**,
**clm\_agent\_compact**,
**clm\_agent\_check\_connection**,
**clm\_agent\_set\_provider**,
**clm\_agent\_get\_base\_url**,
**clm\_agent\_get\_api\_key**,
**clm\_agent\_get\_provider**,
**clm\_provider\_build\_url**,
**clm\_agent\_list\_models**,
**clm\_agent\_probe\_models**,
**clm\_agent\_notify**,
**clm\_agent\_set\_response\_schema**,
**clm\_agent\_set\_max\_tokens**,
**clm\_agent\_set\_request\_extra**,
**clm\_agent\_set\_system\_prompt\_suffix**,
**clm\_agent\_set\_compressor**,
**clm\_agent\_take\_history\_edited**,
**clm\_agent\_set\_effort**,
**clm\_agent\_get\_effort**,
**clm\_agent\_set\_compact\_effort**,
**clm\_agent\_set\_spool**,
**clm\_agent\_set\_cache\_system**,
**clm\_agent\_get\_history**,
**clm\_provider\_from\_str**,
**clm\_agent\_get\_state**,
**clm\_agent\_get\_ctx\_max**,
**clm\_agent\_get\_last\_error**,
**clm\_agent\_over\_autocompact\_threshold**,
**clm\_agent\_take\_mid\_chain\_compact\_started**,
**clm\_agent\_take\_mid\_chain\_compact\_succeeded**,
**clm\_agent\_take\_mid\_chain\_compact\_error**,
**clm\_agent\_add\_pre\_tool\_hook**,
**clm\_agent\_remove\_pre\_tool\_hook**,
**clm\_agent\_pre\_tool\_hook\_count**,
**clm\_agent\_set\_prompt\_part**,
**clm\_agent\_add\_turn\_hook**,
**clm\_agent\_remove\_turn\_hook**,
**clm\_tool\_gate\_name**,
**clm\_tool\_gate\_args**,
**clm\_tool\_gate\_respond**,
**clm\_permission\_req\_reason** - create and drive a clm agent

# SYNOPSIS

**#include &lt;clm/clm.h>**

*int*  
**clm\_agent\_new**(*const struct clm\_cfg \*cfg*,
*struct clm\_host \*host*,
*const struct clm\_callbacks \*cb*,
*void \*user*,
*struct clm\_agent \*\*out*);

*void*  
**clm\_agent\_free**(*struct clm\_agent \*agent*);

*void*  
**clm\_agent\_free\_ptr**(*struct clm\_agent \*\*agent*);

*int*  
**clm\_agent\_submit**(*struct clm\_agent \*agent*, *const char \*prompt*);

*int*  
**clm\_agent\_cancel**(*struct clm\_agent \*agent*);

*int*  
**clm\_agent\_compact**(*struct clm\_agent \*agent*);

*int*  
**clm\_agent\_check\_connection**(*struct clm\_agent \*agent*);

*int*  
**clm\_agent\_set\_provider**(*struct clm\_agent \*agent*, *const struct clm\_cfg \*cfg*);

*const char \*&zwnj;*  
**clm\_agent\_get\_base\_url**(*struct clm\_agent \*agent*);

*const char \*&zwnj;*  
**clm\_agent\_get\_api\_key**(*struct clm\_agent \*agent*);

*enum clm\_provider*  
**clm\_agent\_get\_provider**(*struct clm\_agent \*agent*);

*void*  
**clm\_provider\_build\_url**(*char \*buf*,
*size\_t bufsz*,
*const char \*base\_url*,
*enum clm\_provider provider*);

*int*  
**clm\_agent\_list\_models**(*struct clm\_agent \*agent*,
*void (\*on\_models)(char \*\*ids, void \*user)*,
*void (\*on\_error)(const char \*msg, void \*user)*,
*void \*user*);

*int*  
**clm\_agent\_probe\_models**(*struct clm\_agent \*agent*,
*const char \*base\_url*,
*enum clm\_provider provider*,
*const char \*api\_key*,
*void (\*on\_models)(char \*\*ids, void \*user)*,
*void (\*on\_error)(const char \*msg, void \*user)*,
*void \*user*);

*int*  
**clm\_agent\_notify**(*struct clm\_agent \*agent*, *const char \*text*);

*int*  
**clm\_agent\_set\_response\_schema**(*struct clm\_agent \*agent*, *const char \*schema*);

*int*  
**clm\_agent\_set\_max\_tokens**(*struct clm\_agent \*agent*, *int64\_t max\_tokens*);

*int*  
**clm\_agent\_set\_request\_extra**(*struct clm\_agent \*agent*, *const char \*json*);

*int*  
**clm\_agent\_set\_system\_prompt\_suffix**(*struct clm\_agent \*agent*, *const char \*suffix*);

*void*  
**clm\_agent\_set\_compressor**(*struct clm\_agent \*agent*, *const struct clm\_compressor \*cz*);

*bool*  
**clm\_agent\_take\_history\_edited**(*struct clm\_agent \*agent*);

*int*  
**clm\_agent\_set\_effort**(*struct clm\_agent \*agent*, *const char \*effort*);

*const char \*&zwnj;*  
**clm\_agent\_get\_effort**(*const struct clm\_agent \*agent*);

*int*  
**clm\_agent\_set\_compact\_effort**(*struct clm\_agent \*agent*, *const char \*effort*);

*void*  
**clm\_agent\_set\_spool**(*struct clm\_agent \*agent*, *clm\_spool\_fn fn*, *void \*user*);

*void*  
**clm\_agent\_set\_cache\_system**(*struct clm\_agent \*agent*, *bool on*);

*const struct clm\_history \*&zwnj;*  
**clm\_agent\_get\_history**(*const struct clm\_agent \*agent*);

*int*  
**clm\_agent\_restore\_history**(*struct clm\_agent \*agent*,
*const struct clm\_history \*h*);

*cJSON \*&zwnj;*  
**clm\_message\_to\_json\_full**(*const struct clm\_message \*m*,
*const struct clm\_compressor \*cz*);

*int*  
**clm\_message\_from\_json**(*struct clm\_history \*h*,
*const cJSON \*obj*,
*const struct clm\_compressor \*cz*);

*int*  
**clm\_message\_set\_reasoning**(*struct clm\_message \*m*,
*const char \*text*,
*size\_t len*,
*bool key\_reasoning*);

*enum clm\_provider*  
**clm\_provider\_from\_str**(*const char \*kind*);

*enum clm\_agent\_state*  
**clm\_agent\_get\_state**(*const struct clm\_agent \*agent*);

*int64\_t*  
**clm\_agent\_get\_ctx\_max**(*const struct clm\_agent \*agent*);

*const char \*&zwnj;*  
**clm\_agent\_get\_last\_error**(*const struct clm\_agent \*agent*);

*bool*  
**clm\_agent\_over\_autocompact\_threshold**(*const struct clm\_agent \*agent*);

*bool*  
**clm\_agent\_take\_mid\_chain\_compact\_started**(*struct clm\_agent \*agent*);

*bool*  
**clm\_agent\_take\_mid\_chain\_compact\_succeeded**(*struct clm\_agent \*agent*);

*bool*  
**clm\_agent\_take\_mid\_chain\_compact\_error**(*struct clm\_agent \*agent*);

*int*  
**clm\_agent\_add\_pre\_tool\_hook**(*struct clm\_agent \*agent*,
*clm\_pre\_tool\_hook fn*,
*void \*user*);

*int*  
**clm\_agent\_remove\_pre\_tool\_hook**(*struct clm\_agent \*agent*,
*clm\_pre\_tool\_hook fn*,
*void \*user*);

*size\_t*  
**clm\_agent\_pre\_tool\_hook\_count**(*const struct clm\_agent \*agent*);

*int*  
**clm\_agent\_set\_prompt\_part**(*struct clm\_agent \*agent*,
*const char \*key*,
*const char \*text*);

*int*  
**clm\_agent\_add\_turn\_hook**(*struct clm\_agent \*agent*,
*clm\_turn\_hook fn*,
*void \*user*);

*int*  
**clm\_agent\_remove\_turn\_hook**(*struct clm\_agent \*agent*,
*clm\_turn\_hook fn*,
*void \*user*);

*const char \*&zwnj;*  
**clm\_tool\_gate\_name**(*const struct clm\_tool\_gate \*gate*);

*const char \*&zwnj;*  
**clm\_tool\_gate\_args**(*const struct clm\_tool\_gate \*gate*);

*int*  
**clm\_tool\_gate\_respond**(*struct clm\_tool\_gate \*gate*,
*enum clm\_gate\_verdict verdict*,
*const char \*reason*,
*const char \*args*);

*const char \*&zwnj;*  
**clm\_permission\_req\_reason**(*const struct clm\_permission\_req \*req*);

# DESCRIPTION

A
*struct clm\_agent*
is a single conversational agent: an OpenAI-compatible chat loop, a tool
registry, and conversation history, all driven asynchronously through a
caller-supplied
*struct clm\_host*
(transport and timers; see
[clm_host(3)](clm_host.md)).

**clm\_agent\_new**()
creates an agent bound to
*host*
and returns it in
*out*.
*cfg*
is copied at the call, so the caller does not need to keep it alive
afterward
*but*
every string field inside it
(*api\_key*,
*base\_url*,
*model*,
*system\_prompt*,
*system\_prompt\_suffix*,
*volatile\_tools*)
is
*borrowed*,
not copied, and must stay valid for the life of the agent.
*system\_prompt\_suffix*,
if set, is appended to the end of every system message the agent builds,
including the rebuild after
**clm\_agent\_clear\_history**():
it carries facts about the host that the model cannot otherwise see.
*cb*
may be
`NULL`
if the caller wants no events at all; otherwise every field in it is
optional, since the library checks each callback pointer before calling
it, so a minimal caller can set only
*on\_turn\_done*.
*user*
is an opaque pointer passed back to every callback.
The caller owns
*host*
and whatever it wraps (e.g. an event loop);
**clm\_agent\_new**()
never tears it down.

**clm\_agent\_free**()
releases an agent and everything it owns: the tool registry, conversation
history, and any turn state.
Does not touch the
*clm\_host*
it was created with.

**clm\_agent\_free\_ptr**()
calls
**clm\_agent\_free**()
on
*\*agent*
and sets
*\*agent*
to
`NULL`.
It is intended for use with the
`_cleanup_clm_`
attribute, which arranges for automatic release when a variable goes out
of scope:

	_cleanup_clm_ struct clm_agent *agent = NULL;
	int r;
	
	r = clm_agent_new(&cfg, host, &cb, NULL, &agent);
	if (r < 0) {
	        errno = -r;
	        err(1, "clm_agent_new");
	}
	/* agent is released automatically on all exit paths */

**clm\_agent\_submit**()
starts a user turn.
It returns immediately; the turn itself runs asynchronously as the
caller drives
*host*'s
event loop, emitting events through the callbacks passed to
**clm\_agent\_new**()
and ending with
*on\_turn\_done*.
Callers must not submit a new turn until
*on\_turn\_done*
has fired for the previous one.

**clm\_agent\_cancel**()
aborts whatever is in flight for the current turn (the model request
itself, or any running tool calls) and ends the turn via
*on\_turn\_done*
with status
`ECANCELED`.
Safe to call from inside a callback, e.g. a UI's key handler.
A cancel from a callback that runs after a reply arrives, such as
*on\_usage*,
ends the turn before the reply's tool calls run.

**clm\_agent\_compact**()
summarizes the conversation so far and folds older turns into that
summary, keeping the system prompt and the most recent turns intact.
This is one extra asynchronous model round-trip; it fires
*on\_turn\_done*
when it finishes, unless it was triggered internally, mid-chain,
between tool batches, in which case the interrupted tool chain simply
resumes instead of ending a turn.

**clm\_agent\_check\_connection**()
probes the configured endpoint for reachability with an asynchronous
`GET /v1/models`.
The result arrives later through the
*on\_connection*
callback.
Safe to call at any time, including while a turn is already in flight.

**clm\_agent\_set\_provider**()
reconfigures the LLM provider/model on a live agent, swapping the
endpoint, API key, wire dialect, model, and per-model context/rate-limit
overrides, without tearing down history, tools, or MCP clients
(contrast a full **clm\_agent\_free**() + **clm\_agent\_new**(), needed)
only when the system prompt or tool set also changes; see
[clm-config(5)](clm-config.md)'s
agents vs. models split .
Safe to call between turns, not while one is in flight.
Only
*cfg-&gt;base\_url*,
*api\_key*,
*provider*,
*model*,
*context\_size*,
*autocompact\_pct*,
*rate\_tokens\_per\_sec*,
and
*rate\_burst*
are read; the rest of
*\*cfg*
(*system\_prompt*, *tools*, *max\_iterations*, ...)
is ignored, since this only ever changes the connection, not the
agent's behavior.
*cfg-&gt;base\_url*
is the full chat completions URL (e.g.
"http://host/v1/chat/completions").
*cfg-&gt;api\_key*
may be
`NULL`
for a server that requires no authentication.
*context\_size*,
*autocompact\_pct*,
*rate\_tokens\_per\_sec*,
and
*rate\_burst*
of 0 leave the library default in place, same as at
**clm\_agent\_new**()
time.

**clm\_agent\_get\_base\_url**(),
**clm\_agent\_get\_api\_key**()
and
**clm\_agent\_get\_provider**()
return the active connection.
The strings belong to the agent and stay valid until the next
**clm\_agent\_set\_provider**()
or
**clm\_agent\_free**().
They may be passed back to
**clm\_agent\_set\_provider**()
to change only the model.

**clm\_provider\_build\_url**()
writes the request URL for
*provider*
into
*buf*:
*base\_url*
without trailing slashes, then
'/'
and the provider's endpoint path.
It truncates, as
snprintf(3)
does, when
*buf*
is too small.

**clm\_agent\_list\_models**()
fetches the model catalog of the active connection with a GET of its
*/models*
URL.
**clm\_agent\_probe\_models**()
does the same for another
*base\_url*,
*provider*
and
*api\_key*,
which are used only during the call.
Exactly one callback runs, once, from the event loop:
*on\_models*
with a
`NULL`-terminated
array of model ids, valid only during the call, or
*on\_error*
with the reason: the server cannot be reached, it answers with an
error status, or the body has no
`{"data":[{"id":...}]}`.

**clm\_agent\_notify**()
delivers
*text*
from outside a turn, for example from a background job.
When the agent is idle, it is the same as
**clm\_agent\_submit**().
During a turn,
*text*
goes into the history as a user message before the turn's next request,
or starts a new turn if the turn ends first.
Each notification is a message of its own.
Notifications that wait for the turn to end start only one new turn.

**clm\_agent\_set\_response\_schema**()
holds every reply to the JSON Schema
*schema*,
a JSON string, until it is changed;
`NULL`
clears it.
It is sent as
*response\_format*
to OpenAI and as
*output\_config.format*
to Anthropic.

**clm\_agent\_set\_max\_tokens**()
limits the output tokens of each reply;
0 restores the provider default.
It is sent as
*max\_completion\_tokens*
for OpenAI chat completions,
*max\_tokens*
for Ollama and Anthropic, and
*max\_output\_tokens*
for the Responses API.

**clm\_agent\_set\_request\_extra**()
adds the keys of the JSON object
*json*
to the body of each turn request, for example sampler settings such as
*temperature*
or
*seed*.
A key that clm already set keeps clm's value.
`NULL`
clears it.
Compaction requests do not get these keys.

**clm\_agent\_set\_system\_prompt\_suffix**()
replaces the host facts that
*cfg-&gt;system\_prompt\_suffix*
set, or removes them when
*suffix*
is
`NULL`.
The next turn sends them in a context update.

**clm\_agent\_set\_compressor**()
installs a compressor for history content (see
&lt;*clm/compress.h*>),
for embedders short of memory.
*cz*
is not copied and must outlive the agent.
Install it before the first turn: content stored under one compressor
cannot be read with another.

**clm\_agent\_take\_history\_edited**()
returns
`true`,
once, when the agent changed earlier messages in place.
This happens when a server refuses a request and the agent drops the
media added since the last reply.
*on\_message*
does not report it, so a frontend that keeps a session log rewrites it
from
**clm\_agent\_get\_history**().

**clm\_provider\_from\_str**()
maps a
[clm-config(5)](clm-config.md)
provider's
*kind*
string
("openai, "anthropic, or "ollama""")
to the corresponding
*enum clm\_provider*
value, for use in
*cfg-&gt;provider*.
An unrecognized or
`NULL`
*kind*
defaults to
`CLM_PROVIDER_OPENAI`.

**clm\_agent\_get\_state**()
returns the agent's current
*enum clm\_agent\_state*
( Dv CLM\_STATE\_IDLE , CLM\_STATE\_THINKING , CLM\_STATE\_CALLING\_TOOL ,
`CLM_STATE_RATE_LIMITED`, `CLM_STATE_COMPLETE`,
or
`CLM_STATE_ERROR`).

**clm\_agent\_get\_ctx\_max**()
returns the context window size in tokens, as learned from the backend
(e.g. llama.cpp's
*/props*
endpoint), or a non-positive value if it is not yet known.

**clm\_agent\_get\_last\_error**()
returns a description of the most recent failure, valid until the next
call that can fail.

**clm\_agent\_over\_autocompact\_threshold**()
reports whether the agent's last known context usage is at or above the
autocompaction threshold.
**clm\_agent\_tools\_done**()
already checks this internally between tool batches to trigger
compaction mid-chain; it is exposed here too so a frontend (e.g. a
status bar) can reflect the same threshold without keeping its own
separate copy of the calculation.

**clm\_agent\_take\_mid\_chain\_compact\_started**(),
**clm\_agent\_take\_mid\_chain\_compact\_succeeded**(),
and
**clm\_agent\_take\_mid\_chain\_compact\_error**()
each report, once, whether a mid-chain autocompaction (one triggered
internally between tool batches, not by an explicit
**clm\_agent\_compact**()
call) has just started, just succeeded, or just failed, respectively.
Every one of these is consuming: it clears its flag on read, so
calling it twice in a row without an intervening event returns
`false`
the second time.
There is no dedicated event for any of this
(the whole point of a mid-chain compaction is that the tool chain it
interrupted resumes silently rather than ending the turn)
,
so a caller that wants to
surface
"compacting..."
or
"autocompact failed, continuing anyway"
messages should poll these, for instance from the
*on\_state*
callback, rather than expecting a dedicated event.
**clm\_agent\_get\_last\_error**()
holds the actual error message when
**clm\_agent\_take\_mid\_chain\_compact\_error**()
returns
`true`.

**clm\_agent\_restore\_history**()
appends a copy of every non-system message in
*h*
to the agent's history, re-applying the agent's compressor on store.
It is meant for resuming a persisted session: the agent keeps its own
freshly built system prologue, a saved system prompt never overrides
the current configuration, and the replay does not fire the
*on\_message*
callback.

**clm\_message\_to\_json\_full**()
serializes a single history message losslessly (including
*tool\_name*
and tool calls, unlike the wire format) into a caller-owned cJSON
object;
**clm\_message\_from\_json**()
parses such an object and appends the message it describes to
*h*.
Together they are the round-trip used by
[clm(1)](clm.md)'s
session persistence.

**clm\_message\_set\_reasoning**()
sets the reasoning of an assistant message to a copy of the first
*len*
bytes of
*text*,
or clears it when
*text*
is
`NULL`
or
*len*
is 0.
*key\_reasoning*
is true when the server named the field
*reasoning*
instead of
*reasoning\_content*.
The agent sets it on each chat completions reply that carries reasoning.
An OpenAI-compatible request repeats the reasoning of the assistant
messages as the
*send\_reasoning*
field of
*struct clm\_cfg*
selects:
`CLM_REASONING_ALL`
(or 0)
for all of them,
`CLM_REASONING_TASK`
for those after the last user message, or
`CLM_REASONING_NONE`
for none.
It returns 0, or
`EINVAL`
negated for a message that is not an assistant message, or
`ENOMEM`
negated.

**clm\_agent\_set\_effort**()
sets the reasoning effort sent with every later request
("low, "medium, "high, "xhigh, or "max on current models"""""),
or clears it with
`NULL`
so the backend applies its own default.
Each provider spells the field its own way
(*output\_config.effort*, *reasoning.effort*, or *reasoning\_effort*),
and the server, not clm, rejects a level its model does not accept.
**clm\_agent\_get\_effort**()
returns the effort in force, or
`NULL`,
borrowed from the agent.

**clm\_agent\_set\_compact\_effort**()
sets the effort of compaction requests only.
With
`NULL`
or
"session",
the default, a compaction request keeps the agent effort.
A different effort can miss the prompt cache: some chat templates put
the effort in the system prompt, and on Anthropic a change of thinking
settings drops the cached messages.
When the server refuses the compaction effort with a 400 that names the
reasoning field, clm sends the request once more with the agent effort.

A tool result larger than its cap, 16 KiB by default or the
*output\_cap*
of its tool definition, at most 60 KiB, or larger than about a quarter
of that cap in
estimated tokens, keeps its first and last lines with a marker line
between them.
The marker gives the estimated tokens left out, the lines, and the size.
**clm\_agent\_set\_spool**()
installs
*fn*,
which receives the whole output first, with the tool call id and the
tool name.
It stores the bytes, writes their path into
*path*,
and returns 0; the marker then names that path.
`NULL`
removes it.
A shell command keeps at most
`CLM_TOOL_SPOOL_MAX`
bytes of output, 1 MiB.

**clm\_agent\_set\_cache\_system**()
with
*on*
true makes the
"openai-responses"
provider send the system prompt as a developer message that ends in an
explicit cache breakpoint.
The server otherwise places its breakpoint after the latest user message,
so a new conversation writes the shared prompt to the cache again
instead of reading it.
Other providers ignore the setting.

**clm\_agent\_set\_prompt\_part**()
sets the system prompt part named
*key*,
or removes it when
*text*
is
`NULL`.
Each request carries the parts after the system prompt, in key order.
They are not in the history, so compaction keeps them.
Each change starts a new prompt prefix, so they suit state that rarely
changes.

**clm\_agent\_get\_history**()
returns the agent's live history, borrowed and valid until the next turn
changes it.
It exists for persisting a rewrite the
*on\_message*
callback never sees, such as the fold a compaction performs.

## Hooks

A hook is a function pair
(*fn*, *user*).
The agent calls hooks in the order they were added.
The remove functions take the same pair as the add functions.

A pre\_tool hook runs for each tool call, before the permission prompt.
It gets a
*struct clm\_tool\_gate*
and must answer it exactly once with
**clm\_tool\_gate\_respond**(),
now or later.
**clm\_tool\_gate\_name**()
and
**clm\_tool\_gate\_args**()
return the tool name and its JSON arguments.
*verdict*
is one of:

`CLM_GATE_PASS`

Go on to the next hook, then to the permission prompt.
A non-NULL
*reason*
goes to
*on\_notice*
as
"allowed by hook: reason".

`CLM_GATE_DENY`

Fail the call with
*reason*.
The model sees it.

`CLM_GATE_ASK`

Send the call to
*on\_permission*,
also for a tool that has no prompt and after an
"always"
answer.
**clm\_permission\_req\_reason**()
then returns
*reason*.
A frontend with no person to answer must deny such a request.

A non-NULL
*args*
replaces the arguments the tool gets.
The history keeps the arguments the model sent.
When the turn is cancelled or the agent is freed before the answer, the
answer only frees the gate.
After hooks deny 3 calls in one turn, the turn ends with
`EPERM`.
**clm\_agent\_pre\_tool\_hook\_count**()
returns how many pre\_tool hooks the agent has.

A turn hook gets a
*struct clm\_turn\_info*.
`CLM_TURN_START`
comes from
**clm\_agent\_submit**(),
with
*prompt*.
`CLM_TURN_END`
comes just before
*on\_turn\_done*,
with
*status*
and
*text*,
the final reply of the model or
`NULL`.

# RETURN VALUES

**clm\_agent\_new**(),
**clm\_agent\_submit**(),
**clm\_agent\_cancel**(),
**clm\_agent\_compact**(),
**clm\_agent\_check\_connection**(),
**clm\_agent\_set\_provider**(),
**clm\_agent\_list\_models**(),
**clm\_agent\_probe\_models**(),
**clm\_agent\_notify**(),
**clm\_agent\_set\_response\_schema**(),
**clm\_agent\_set\_max\_tokens**(),
**clm\_agent\_set\_request\_extra**(),
**clm\_agent\_set\_system\_prompt\_suffix**(),
the hook add and remove functions, and
**clm\_tool\_gate\_respond**()
return 0 on success, or a negative
errno(2)
value on failure.
A negative return from any of these means the action itself never
started; it is not a report of the turn's own eventual outcome, which
always arrives later through
*on\_turn\_done*.

**clm\_agent\_free**()
and
**clm\_agent\_free\_ptr**()
return nothing.

**clm\_agent\_get\_state**()
returns the agent's current state.
**clm\_agent\_get\_ctx\_max**()
returns the context window size in tokens, or a non-positive value if
unknown.
**clm\_agent\_get\_last\_error**()
returns a borrowed string describing the most recent failure.

**clm\_agent\_over\_autocompact\_threshold**(),
**clm\_agent\_take\_mid\_chain\_compact\_started**(),
**clm\_agent\_take\_mid\_chain\_compact\_succeeded**(),
and
**clm\_agent\_take\_mid\_chain\_compact\_error**()
return
`true`
or
`false`.

# ERRORS

\[`ENOMEM`]

**clm\_agent\_new**()
failed to allocate memory.

\[`ECANCELED`]

**clm\_agent\_cancel**()
successfully cancelled a turn that was in flight; this is reported to
*on\_turn\_done*
as the turn's status, not returned directly by
**clm\_agent\_cancel**()
itself.

\[`E2BIG`]

The turn reached
*max\_iterations*.
This is reported to
*on\_turn\_done*
as the turn's status.
It is not an error: the agent state is
`CLM_STATE_COMPLETE`,
and turn hooks get the last assistant text.

\[`ENOENT`]

A remove function found no hook with that pair.

\[`EBUSY`]

**clm\_agent\_submit**()
or
**clm\_agent\_compact**()
was called while a turn was already in flight.

# SEE ALSO

[clm_host(3)](clm_host.md),
[clm_lua_env_new(3)](clm_lua_env_new.md),
[clm_mcp_connect(3)](clm_mcp_connect.md),
[clm_peer_start(3)](clm_peer_start.md),
[clm_session_open(3)](clm_session_open.md),
[clm_tool_add(3)](clm_tool_add.md),
[clm_tools_register_shell(3)](clm_tools_register_shell.md)

clm - July 6, 2026
