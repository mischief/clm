CLM\_TOOL\_ADD(3) - Library Functions Manual

# NAME

**clm\_tool\_add**,
**clm\_tool\_remove**,
**clm\_tool\_invocation\_name**,
**clm\_tool\_invocation\_args**,
**clm\_tool\_invocation\_loop**,
**clm\_tool\_invocation\_output\_cap**,
**clm\_tool\_invocation\_timeout\_ms**,
**clm\_tool\_invocation\_set\_cancel**,
**clm\_tool\_complete**,
**clm\_tool\_complete\_buf**,
**clm\_tool\_complete\_image**,
**clm\_tool\_complete\_image\_base64**,
**clm\_tool\_complete\_audio**,
**clm\_tool\_complete\_audio\_base64**,
**clm\_tool\_fail**,
**clm\_tool\_permission\_respond**,
**clm\_permission\_req\_name**,
**clm\_permission\_req\_args**,
**clm\_permission\_req\_schema** - register tools and answer their calls

# SYNOPSIS

**#include &lt;clm/clm.h>**

*int*  
**clm\_tool\_add**(*struct clm\_agent \*agent*, *const struct clm\_tool\_def \*def*);

*int*  
**clm\_tool\_remove**(*struct clm\_agent \*agent*, *const char \*name*);

*const char \*&zwnj;*  
**clm\_tool\_invocation\_name**(*const struct clm\_tool\_invocation \*inv*);

*const char \*&zwnj;*  
**clm\_tool\_invocation\_args**(*const struct clm\_tool\_invocation \*inv*);

*void \*&zwnj;*  
**clm\_tool\_invocation\_loop**(*const struct clm\_tool\_invocation \*inv*);

*size\_t*  
**clm\_tool\_invocation\_output\_cap**(*const struct clm\_tool\_invocation \*inv*);

*uint64\_t*  
**clm\_tool\_invocation\_timeout\_ms**(*const struct clm\_tool\_invocation \*inv*);

*void*  
**clm\_tool\_invocation\_set\_cancel**(*struct clm\_tool\_invocation \*inv*,
*void (\*cancel)(struct clm\_tool\_invocation \*inv, void \*user)*,
*void \*user*);

*void*  
**clm\_tool\_complete**(*struct clm\_tool\_invocation \*inv*, *const char \*content*);

*void*  
**clm\_tool\_complete\_buf**(*struct clm\_tool\_invocation \*inv*, *struct clm\_buffer buf*);

*void*  
**clm\_tool\_complete\_image**(*struct clm\_tool\_invocation \*inv*,
*const char \*text*,
*const char \*media\_type*,
*const uint8\_t \*data*,
*size\_t len*);

*void*  
**clm\_tool\_complete\_image\_base64**(*struct clm\_tool\_invocation \*inv*,
*const char \*text*,
*const char \*b64*,
*size\_t b64len*);

*void*  
**clm\_tool\_complete\_audio**(*struct clm\_tool\_invocation \*inv*,
*const char \*text*,
*const char \*media\_type*,
*const uint8\_t \*data*,
*size\_t len*);

*void*  
**clm\_tool\_complete\_audio\_base64**(*struct clm\_tool\_invocation \*inv*,
*const char \*text*,
*const char \*b64*,
*size\_t b64len*);

*void*  
**clm\_tool\_fail**(*struct clm\_tool\_invocation \*inv*, *const char \*msg*);

*int*  
**clm\_tool\_permission\_respond**(*struct clm\_agent \*agent*,
*const struct clm\_permission\_req \*req*,
*enum clm\_permission\_decision decision*);

*const char \*&zwnj;*  
**clm\_permission\_req\_name**(*const struct clm\_permission\_req \*req*);

*const char \*&zwnj;*  
**clm\_permission\_req\_args**(*const struct clm\_permission\_req \*req*);

*const char \*&zwnj;*  
**clm\_permission\_req\_schema**(*const struct clm\_permission\_req \*req*);

# DESCRIPTION

A tool is a function the model may call.
**clm\_tool\_add**()
registers one with
*agent*,
described by
*def*:

	struct clm_tool_def {
		const char *name;          /* the model's function name */
		const char *description;
		const char *params_schema; /* JSON "parameters", or NULL */
		clm_tool_fn invoke;
		void *user;
		size_t output_cap;   /* result clamp in bytes; 0: default */
		uint64_t timeout_ms; /* per-call deadline; 0: none */
		unsigned flags;      /* enum clm_tool_flags */
		clm_tool_detach_fn detach;
	};

The agent copies
*def*
and its strings, so neither has to outlive the call.
A name may be registered once.
The default
*output\_cap*
is 16 KiB, and no cap is larger than 60 KiB.
*detach*,
if set, is called with
*user*
when the tool is removed or the agent is freed; a tool whose work
outlives a call uses it to drop its references to the agent.

*flags*
is a bitwise OR of:

`CLM_TOOL_NO_PROMPT`

The tool runs without asking.
Without it, every call goes to the permission gate, described below.

`CLM_TOOL_HIDDEN`

The tool is not offered to the model.
It stays callable from inside the library, by plugins for example.

`CLM_TOOL_TIMEOUT_OVERRIDABLE`, `CLM_TOOL_OUTPUT_CAP_OVERRIDABLE`

The tool's schema gains a
*timeout\_ms*
or
*output\_cap*
parameter, so the model can set them for one call.

`CLM_TOOL_VISION`, `CLM_TOOL_AUDIO`

The tool returns images or audio.
It is offered only to a model known to take them.

**clm\_tool\_remove**()
unregisters the tool
*name*.
It is safe while a call of that tool is still running: the tool leaves
the schema at once, and its state is freed when the call ends.

## Invocations

The agent calls
*invoke*
once per tool call, with
*user*
from the definition:

	typedef void (*clm_tool_fn)(struct clm_tool_invocation *inv,
	    void *tool_user);

*invoke*
must not block.
It starts the work and returns, and the work later reports the result
exactly once with one of the
**clm\_tool\_complete**()
functions or
**clm\_tool\_fail**().
It may also report before it returns.

**clm\_tool\_invocation\_name**()
and
**clm\_tool\_invocation\_args**()
return the tool's name and the call's JSON arguments.
**clm\_tool\_invocation\_loop**()
returns the host's native loop, such as a
*uv\_loop\_t \*&zwnj;*,
or
`NULL`
when the host has none.
**clm\_tool\_invocation\_output\_cap**()
and
**clm\_tool\_invocation\_timeout\_ms**()
return the limits for this call, after any override by the model.

**clm\_tool\_invocation\_set\_cancel**()
registers
*cancel*,
which the agent calls when the call times out, the turn is cancelled
or the agent is freed, so the tool can stop its work.
The tool must still report a result afterward.
Call it from
*invoke*.

## Results

**clm\_tool\_complete**()
reports
*content*,
a NUL-terminated string.
**clm\_tool\_complete\_buf**()
reports
*buf*,
which may hold NUL bytes:

	struct clm_buffer {
		const uint8_t *data; /* may be NULL when len is 0 */
		size_t len;
	};

**clm\_tool\_complete\_image**()
reports
*text*
and one image of
*media\_type*,
which goes to the model in each provider's shape.
**clm\_tool\_complete\_image\_base64**()
takes the image as padded base64 and finds its type from its bytes.
Bad data, an unknown type or an image over 5 MB is replaced by a note
after
*text*.

**clm\_tool\_complete\_audio**()
and
**clm\_tool\_complete\_audio\_base64**()
do the same for one WAV, MP3, FLAC, Ogg or AIFF file, up to 20 MiB.
The audio goes to the model only when it is known to take audio;
otherwise a note takes its place.

**clm\_tool\_fail**()
reports a failure.
The model sees it as
"\[tool failed: *msg*"].

All of these copy what they are given before they return, and clamp the
text to the call's output cap.

## Permission

A call of a tool without
`CLM_TOOL_NO_PROMPT`
waits until the frontend answers it.
The agent passes a request to the
*on\_permission*
callback of
*struct clm\_callbacks*;
an agent with no such callback denies the call.
**clm\_permission\_req\_name**()
and
**clm\_permission\_req\_args**()
return the tool's name and the call's JSON arguments, for display.
**clm\_permission\_req\_schema**()
returns the tool's JSON
"parameters"
object, from which a frontend can show the arguments in the order the
tool declares them, or
`NULL`.

**clm\_tool\_permission\_respond**()
answers
*req*
with one of:

`CLM_PERM_ALLOW_ONCE`, `CLM_PERM_DENY_ONCE`

Allow or deny this call.

`CLM_PERM_ALLOW_ALWAYS`, `CLM_PERM_DENY_ALWAYS`

Allow or deny this call and every later call of the same tool, for the
life of the agent.

The answer frees
*req*;
it may come at any later time, from the agent's event loop.

# RETURN VALUES

**clm\_tool\_add**(),
**clm\_tool\_remove**()
and
**clm\_tool\_permission\_respond**()
return 0, or a negative
*errno*
value.
The accessors return pointers that stay valid until the call reports its
result, or until
*req*
is answered.

# ERRORS

\[`EEXIST`]

**clm\_tool\_add**():
a tool of that name is registered.

\[`EINVAL`]

**clm\_tool\_add**():
*def*
has no name or no
*invoke*.
**clm\_tool\_permission\_respond**():
*req*
was answered already.

\[`ENOENT`]

**clm\_tool\_remove**():
no tool of that name.

\[`ENOMEM`]

Out of memory.

# SEE ALSO

[clm_agent(3)](clm_agent.md),
[clm_lua_env_new(3)](clm_lua_env_new.md),
[clm_mcp_connect(3)](clm_mcp_connect.md),
[clm_tools_register_shell(3)](clm_tools_register_shell.md),
[clm-tool(5)](clm-tool.md)

clm - December 16, 2026
