CLM\_MCP\_CONNECT(3) - Library Functions Manual

# NAME

**clm\_mcp\_connect**,
**clm\_mcp\_client\_free** - use the tools of an MCP server

# SYNOPSIS

**#include &lt;clm/mcp.h>**

*int*  
**clm\_mcp\_connect**(*struct clm\_agent \*agent*,
*struct uv\_loop\_s \*loop*,
*const struct clm\_mcp\_server\_cfg \*server\_cfg*,
*void (\*on\_ready)(int status, size\_t tool\_count, void \*user)*,
*void \*user*,
*void (\*free\_user)(void \*user)*,
*struct clm\_mcp\_client \*\*out*);

*void*  
**clm\_mcp\_client\_free**(*struct clm\_mcp\_client \*client*);

# DESCRIPTION

An MCP client connects to one Model Context Protocol server.
It registers each tool of the server on an agent.
When the model calls one of these tools, the client sends
"tools/call"
to the server and completes the call with the answer.
The client is in libclmuv and runs on a libuv loop.

*server\_cfg*
describes the server:

	enum clm_mcp_transport {
		CLM_MCP_STDIO,
		CLM_MCP_HTTP,
	};
	
	struct clm_mcp_server_cfg {
		const char *name;
		enum clm_mcp_transport transport;
		char *const *argv;    /* CLM_MCP_STDIO */
		const char *url;      /* CLM_MCP_HTTP */
		const char *api_key;  /* CLM_MCP_HTTP, or NULL */
		uint64_t timeout_ms;  /* 0: 30000 */
	};

*name*
is short and unique.
Each tool is registered as
"mcp\_\_*name*\_\_*tool*".

With
`CLM_MCP_STDIO`,
the client starts
*argv*,
a
`NULL`-terminated
vector.
*argv\[0]*
is found in
`PATH`.
The client sends JSON-RPC messages to the standard input of the server,
one on each line, and reads the answers from its standard output.
The standard error of the server is discarded.
This transport sets SIGPIPE to
`SIG_IGN`
for the whole process.

With
`CLM_MCP_HTTP`,
the client sends each message as an HTTP POST to
*url*,
with
*api\_key*
as a bearer token.
The client reads one JSON body for each request.
It does not read server-sent events.

*timeout\_ms*
is the time limit for one tool call.
**clm\_mcp\_connect**()
copies all of the strings in
*server\_cfg*.
They need not stay valid after it returns.

## Connection

**clm\_mcp\_connect**()
starts the transport and sends
"initialize",
then
"tools/list".
It returns before the server answers, and it sets
*\*out*
at once.
When the tools are registered,
*on\_ready*
gets status 0 and the number of tools.
When the handshake fails,
*on\_ready*
gets a negative
*errno*
value and 0.
*on\_ready*
can run again later: a stdio server that exits causes a call with a
negative status, and its tools are removed.
The client then starts the server again and calls
*on\_ready*
when the new handshake ends.
It can restart a server three times in quick succession.
After that, it restarts the server at most once every 30 seconds.
*on\_ready*
can be
`NULL`.

## Ownership

If
**clm\_mcp\_connect**()
returns 0 and
*free\_user*
is not
`NULL`,
the client owns
*user*.
The client calls
*free\_user*
once, when it is destroyed, after the last call to
*on\_ready*.
If
**clm\_mcp\_connect**()
fails, the caller keeps
*user*.
If
*free\_user*
is
`NULL`,
*user*
must stay valid until
**clm\_mcp\_client\_free**()
is called.

**clm\_mcp\_client\_free**()
removes the tools of the client from the agent and fails each call that
is in progress.
It does these before it returns, so the caller can free the agent
immediately after.
No call to
*on\_ready*
occurs after it starts.
A stdio server gets SIGKILL.
The client releases its memory on a later iteration of
*loop*,
when the server process is collected.
The caller does nothing more than run the loop, or exit.
**clm\_mcp\_client\_free**()
accepts
`NULL`.

## Threads

Call both functions on the thread that runs
*loop*.
*loop*
must be the loop of the agent's host.

# RETURN VALUES

**clm\_mcp\_connect**()
returns 0 when the connection started, or a negative
*errno*
value when the transport did not start.

# ERRORS

\[`EINVAL`]

*agent*,
*loop*,
*server\_cfg*
or
*name*
is
`NULL`;
or the transport is HTTP and
*url*
is
`NULL`;
or the transport is stdio and
*argv*
is
`NULL`
or empty.

\[`ENOMEM`]

Out of memory.

The stdio transport can also return the error from
execvp(3),
such as
`ENOENT`.

# SEE ALSO

[clm_agent(3)](clm_agent.md),
[clm_host(3)](clm_host.md),
[clm_tool_add(3)](clm_tool_add.md),
[clm-config(5)](clm-config.md)

clm - December 17, 2026
