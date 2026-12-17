CLM\_LUA\_ENV\_NEW(3) - Library Functions Manual

# NAME

**clm\_lua\_env\_new**,
**clm\_lua\_env\_set\_config\_from**,
**clm\_lua\_env\_set\_config**,
**clm\_lua\_load\_plugins**,
**clm\_lua\_load\_plugin**,
**clm\_lua\_plugins**,
**clm\_lua\_commands**,
**clm\_lua\_command\_run**,
**clm\_lua\_env\_free**,
**clm\_lua\_cfg\_load**,
**clm\_lua\_cfg\_load\_agent**,
**clm\_lua\_cfg\_get\_agent\_name**,
**clm\_lua\_cfg\_get\_str**,
**clm\_lua\_cfg\_get\_int**,
**clm\_lua\_cfg\_get\_str\_list**,
**clm\_lua\_cfg\_free\_str\_list**,
**clm\_lua\_cfg\_provider\_str**,
**clm\_lua\_cfg\_provider\_int**,
**clm\_lua\_cfg\_provider\_model\_str**,
**clm\_lua\_cfg\_provider\_model\_int**,
**clm\_lua\_cfg\_list\_names**,
**clm\_lua\_cfg\_tools\_json**,
**clm\_lua\_cfg\_mcp\_servers\_json**,
**clm\_lua\_cfg\_free**,
**clm\_lua\_load\_config** - Lua plugins and config.lua

# SYNOPSIS

**#include &lt;clm/lua\_plugin.h>**

*int*  
**clm\_lua\_env\_new**(*struct clm\_agent \*agent*, *struct clm\_lua\_env \*\*out*);

*int*  
**clm\_lua\_env\_set\_config\_from**(*struct clm\_lua\_env \*env*, *struct clm\_lua\_cfg \*cfg*);

*int*  
**clm\_lua\_env\_set\_config**(*struct clm\_lua\_env \*env*, *const char \*tool\_config\_json*);

*int*  
**clm\_lua\_load\_plugins**(*struct clm\_lua\_env \*env*, *const char \*dir*);

*int*  
**clm\_lua\_load\_plugin**(*struct clm\_lua\_env \*env*,
*const char \*dir*,
*const char \*name*);

*void*  
**clm\_lua\_plugins**(*struct clm\_lua\_env \*env*,
*clm\_lua\_plugin\_fn fn*,
*void \*user*);

*void*  
**clm\_lua\_commands**(*struct clm\_lua\_env \*env*,
*clm\_lua\_command\_fn fn*,
*void \*user*);

*int*  
**clm\_lua\_command\_run**(*struct clm\_lua\_env \*env*,
*const char \*name*,
*const char \*arg*,
*clm\_lua\_command\_done\_fn done*,
*void \*user*);

*void*  
**clm\_lua\_env\_free**(*struct clm\_lua\_env \*env*);

*struct clm\_lua\_cfg \*&zwnj;*  
**clm\_lua\_cfg\_load**(*const char \*path*, *char \*\*errmsg*);

*int*  
**clm\_lua\_cfg\_load\_agent**(*struct clm\_lua\_cfg \*cfg*,
*const char \*agents\_dir*,
*const char \*agent\_name*);

*const char \*&zwnj;*  
**clm\_lua\_cfg\_get\_agent\_name**(*struct clm\_lua\_cfg \*cfg*);

*const char \*&zwnj;*  
**clm\_lua\_cfg\_get\_str**(*struct clm\_lua\_cfg \*cfg*, *const char \*key*);

*int64\_t*  
**clm\_lua\_cfg\_get\_int**(*struct clm\_lua\_cfg \*cfg*,
*const char \*key*,
*int64\_t fallback*);

*char \*\*&zwnj;*  
**clm\_lua\_cfg\_get\_str\_list**(*struct clm\_lua\_cfg \*cfg*, *const char \*key*);

*void*  
**clm\_lua\_cfg\_free\_str\_list**(*char \*\*list*);

*const char \*&zwnj;*  
**clm\_lua\_cfg\_provider\_str**(*struct clm\_lua\_cfg \*cfg*,
*const char \*provider\_name*,
*const char \*key*);

*int64\_t*  
**clm\_lua\_cfg\_provider\_int**(*struct clm\_lua\_cfg \*cfg*,
*const char \*provider\_name*,
*const char \*key*,
*int64\_t fallback*);

*const char \*&zwnj;*  
**clm\_lua\_cfg\_provider\_model\_str**(*struct clm\_lua\_cfg \*cfg*,
*const char \*provider\_name*,
*const char \*model\_id*,
*const char \*key*);

*int64\_t*  
**clm\_lua\_cfg\_provider\_model\_int**(*struct clm\_lua\_cfg \*cfg*,
*const char \*provider\_name*,
*const char \*model\_id*,
*const char \*key*,
*int64\_t fallback*);

*char \*\*&zwnj;*  
**clm\_lua\_cfg\_list\_names**(*struct clm\_lua\_cfg \*cfg*, *const char \*table*);

*char \*&zwnj;*  
**clm\_lua\_cfg\_tools\_json**(*struct clm\_lua\_cfg \*cfg*);

*char \*&zwnj;*  
**clm\_lua\_cfg\_mcp\_servers\_json**(*struct clm\_lua\_cfg \*cfg*);

*void*  
**clm\_lua\_cfg\_free**(*struct clm\_lua\_cfg \*cfg*);

*char \*&zwnj;*  
**clm\_lua\_load\_config**(*const char \*path*);

# DESCRIPTION

libclmlua has two parts.
A plugin environment loads Lua files that add tools, hooks and slash
commands to an agent.
A config state reads
*config.lua*
and answers queries about it.
[clm-tool(5)](clm-tool.md)
describes the Lua API of a plugin, and
[clm-config(5)](clm-config.md)
describes
*config.lua*.

## Plugins

**clm\_lua\_env\_new**()
makes an empty environment for
*agent*
and sets
*\*out*.

**clm\_lua\_env\_set\_config\_from**()
gives each plugin its section of the
*tools*
table of
*cfg*,
as
*clm.config*.
An entry of the agent profile replaces the top-level entry of the same
name.
**clm\_lua\_env\_set\_config**()
does the same from a JSON object that maps plugin names to tables.
Call one of them before the plugins load.
A
`NULL`
*cfg*
or
*tool\_config\_json*
does nothing.

**clm\_lua\_load\_plugins**()
loads each
*\*.lua*
file in
*dir*,
in name order.
It does not load the files in
*dir*&zwnj;*/opt*.
Each plugin gets its own Lua state, with a sandbox, a memory limit of
8 MiB and a time limit of 500 milliseconds for the load.
A plugin that fails to load is skipped.
A missing
*dir*
is not an error.

**clm\_lua\_load\_plugin**()
loads the one plugin
*dir*&zwnj;*/opt/*&zwnj;*name*&zwnj;*.lua*.
*name*
is a name, not a path.

**clm\_lua\_plugins**()
calls
*fn*
with the path of each plugin, in load order:

	typedef void (*clm_lua_plugin_fn)(const char *path, void *user);

**clm\_lua\_commands**()
calls
*fn*
for each slash command that a plugin added with
**clm.command\_register**(),
in load order:

	typedef void (*clm_lua_command_fn)(const char *name,
	    const char *args, const char *help, const char *plugin,
	    void *user);

*plugin*
is the file name of the plugin, up to the first
'`.`'.
When two plugins add the same name, the first one keeps it.
The strings are valid only during the call.
Both functions accept a
`NULL`
*env*.

**clm_lua_command_run**()
starts the command
*name*
with the text
*arg*.
When it returns 0,
*done*
is called once:

	typedef void (\*clm\_lua\_command\_done\_fn)(int status,
	    const char \*text, void \*user);

*status*
is 0, and
*text*
is what the command returned, or
`NULL`.
Or
*status*
is
`-EIO`,
and
*text*
is the error.
Or
*status*
is
`-ETIMEDOUT`,
or
`-ECANCELED`
when the plugin unloads.
*text*
is valid only during the call.
When the host has timers,
*done*
runs after
**clm\_lua\_command\_run**()
returns.

**clm\_lua\_env\_free**()
frees the Lua states and the environment.
It removes the hooks and prompt parts that the plugins added.
It does not remove their tools from the agent, and these tools then
refer to freed memory.
Thus free the agent next, and do not start a turn between the two
calls.
It accepts
`NULL`.

## Configuration

**clm\_lua\_cfg\_load**()
runs the Lua file
*path*
and keeps its Lua state for queries.
The file must return a table.
It first runs
*secrets.lua*
from the same directory, if it exists, and makes its table
*clm.secrets*.
A
*secrets.lua*
that is missing or fails gives an empty table.

When
*path*
does not exist, the function returns
`NULL`
and sets
*\*errmsg*
to
`NULL`.
When the file exists but fails, the function returns
`NULL`
and sets
*\*errmsg*
to a message that the caller frees with
free(3).
*errmsg*
can be
`NULL`.

**clm\_lua\_cfg\_load\_agent**()
selects an agent profile.
When
*agent\_name*
is
`NULL`,
it uses the
*agent*
key of the configuration.
It looks first in the
*agents*
table, then runs
*agents\_dir*&zwnj;*/*&zwnj;*name*&zwnj;*.lua*.
**clm\_lua\_cfg\_get\_agent\_name**()
returns the name of the last profile selected, or
`NULL`.

**clm\_lua\_cfg\_get\_str**(),
**clm\_lua\_cfg\_get\_int**()
and
**clm\_lua\_cfg\_get\_str\_list**()
read a key of the agent profile, then of the top level.
**clm\_lua\_cfg\_get\_str**()
returns
`NULL`
when the key is not set or is not a string.
**clm\_lua\_cfg\_get\_int**()
returns
*fallback*
when the key is not set or is not a number.
**clm\_lua\_cfg\_get\_str\_list**()
returns a
`NULL`-terminated
copy of the string entries of an array, or
`NULL`
when there are none.
Free it with
**clm\_lua\_cfg\_free\_str\_list**(),
which accepts
`NULL`.

**clm\_lua\_cfg\_provider\_str**()
and
**clm\_lua\_cfg\_provider\_int**()
read
*providers\[provider\_name]\[key]*.
**clm\_lua\_cfg\_provider\_model\_str**()
and
**clm\_lua\_cfg\_provider\_model\_int**()
read
*providers\[provider\_name].models\[model\_id]\[key]*.
A model is always addressed by its provider and its id.
The integer functions read a boolean as 1 or -1, and return
*fallback*
when the key is not set.

**clm\_lua\_cfg\_list\_names**()
lists the names in
*table*.
With
"providers",
it lists the keys of the
*providers*
table.
With
"models",
it lists each model of each provider as
"*provider*/*model-id*".
Other values list the keys of that top-level table.
The order is not defined.
The result is
`NULL`-terminated;
free it with
**clm\_lua\_cfg\_free\_str\_list**().

**clm\_lua\_cfg\_tools\_json**()
returns the
*tools*
tables of the top level and of the agent profile as one JSON object,
for
**clm\_lua\_env\_set\_config**().
**clm\_lua\_cfg\_mcp\_servers\_json**()
returns the
*mcp\_servers*
array as JSON; see
[clm_mcp_connect(3)](clm_mcp_connect.md).
The caller frees both strings with
free(3).

**clm\_lua\_cfg\_free**()
frees
*cfg*.
It accepts
`NULL`.
**clm\_lua\_load\_config**()
loads
*path*,
returns the result of
**clm\_lua\_cfg\_tools\_json**(),
and frees the state.
It is an older interface.

## Lifetimes

The strings from
**clm\_lua\_cfg\_get\_str**(),
**clm\_lua\_cfg\_provider\_str**(),
**clm\_lua\_cfg\_provider\_model\_str**()
and
**clm\_lua\_cfg\_get\_agent\_name**()
belong to
*cfg*.
They are valid until
**clm\_lua\_cfg\_free**().
The lists and the JSON strings belong to the caller.

Only
**clm\_lua\_cfg\_get\_int**(),
**clm\_lua\_cfg\_get\_agent\_name**()
and
**clm\_lua\_cfg\_free**()
accept a
`NULL`
*cfg*.

## Threads

A plugin environment uses the host of its agent for timers and HTTP.
Call its functions on the thread that runs the agent.
A
*struct clm\_lua\_cfg*
is not safe for use by more than one thread at a time.

# RETURN VALUES

**clm\_lua\_env\_new**(),
**clm\_lua\_env\_set\_config\_from**(),
**clm\_lua\_env\_set\_config**(),
**clm\_lua\_load\_plugins**(),
**clm\_lua\_load\_plugin**()
and
**clm\_lua\_command\_run**()
return 0, or a negative
*errno*
value.

**clm\_lua\_cfg\_load\_agent**()
returns 0, or -1 when the profile is not found or fails to run.

**clm\_lua\_cfg\_load**()
returns
`NULL`
on failure.
**clm\_lua\_cfg\_tools\_json**(),
**clm\_lua\_cfg\_mcp\_servers\_json**()
and
**clm\_lua\_load\_config**()
return
`NULL`
when the table is not set.

# ERRORS

\[`EEXIST`]

**clm\_lua\_load\_plugin**():
the plugin is loaded already.

\[`EINVAL`]

A required argument is
`NULL`;
or
*tool\_config\_json*
is not a JSON object;
or
**clm\_lua\_load\_plugin**()
got a
*name*
that is empty, starts with
'`.`'
or has a
'`/`',
or the plugin failed to load or run.

[`ENOENT`]

	**clm_lua_load_plugin**():
	the file does not exist.
	**clm_lua_command_run**():
	no plugin has the command.

[`ENOMEM`]

	Out of memory.

**clm_lua_load_plugins**()
also returns the error from
opendir(3)
when
*dir*
exists but cannot be read.

# SEE ALSO

[clm(1)](clm.md),
[clm_agent(3)](clm_agent.md),
[clm_mcp_connect(3)](clm_mcp_connect.md),
[clm_tool_add(3)](clm_tool_add.md),
[clm-config(5)](clm-config.md),
[clm-tool(5)](clm-tool.md)

clm - December 17, 2026
