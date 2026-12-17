CLM\_HOST(3) - Library Functions Manual

# NAME

**clm\_host**,
**clm\_host\_uv\_new**,
**clm\_host\_uv\_free** - platform services for a clm agent

# SYNOPSIS

**#include &lt;clm/host.h>**  
**#include &lt;clm/host\_uv.h>**

*int*  
**clm\_host\_uv\_new**(*uv\_loop\_t \*loop*, *struct clm\_host \*\*out*);

*void*  
**clm\_host\_uv\_free**(*struct clm\_host \*host*);

# DESCRIPTION

The agent core does no I/O of its own.
It reaches the network, timers and child processes through a
*struct clm\_host*,
which the embedder passes to
**clm\_agent\_new**().
The agent makes one request at a time and never waits on a file
descriptor, so the interface is small:

	struct clm_host {
		int (*http_post)(void *ctx, const struct clm_http_req *req,
		    clm_http_success_cb success, clm_http_error_cb error,
		    clm_http_data_cb data, void *user,
		    struct clm_http_call **out);
		void (*http_cancel)(struct clm_http_call *call);
		int (*timer_set)(void *ctx, uint64_t ms, clm_timer_cb cb,
		    void *arg, struct clm_timer **out);
		void (*timer_cancel)(struct clm_timer *timer);
		void *ctx;
		void *native_loop;
		int (*proc_spawn)(void *ctx, const struct clm_proc_req *req,
		    clm_proc_data_cb data, clm_proc_exit_cb exit, void *user,
		    struct clm_proc **out);
		void (*proc_kill)(struct clm_proc *proc, int signal);
		void (*proc_detach)(struct clm_proc *proc);
	};

*ctx*
is passed to
*http\_post*,
*timer\_set*
and
*proc\_spawn*.
*native\_loop*
is the host's event loop, such as a
*uv\_loop\_t \*&zwnj;*,
for tools that need it, or
`NULL`;
see
**clm\_tool\_invocation\_loop**()
in
[clm_tool_add(3)](clm_tool_add.md).

## HTTP

*http\_post*
starts the request
*req*:

	struct clm_http_req {
		const char *url;
		const char *api_key;       /* Bearer auth; NULL or "" for none */
		const char *body;          /* NULL: GET, else POST */
		const char *const *headers; /* NULL-terminated, or NULL */
		const char *client_suffix; /* User-Agent "(tool: x)" tag */
		size_t body_len;           /* 0: strlen(body) */
	};

*headers*
are
"Name: Value"
strings sent besides the defaults; a
"Content-Type"
among them replaces
"application/json".

A negative return means the request did not start, and no callback
runs.
Otherwise exactly one of
*success*
and
*error*
runs, before
*http\_post*
returns or later.
*success*
gets a
*struct clm\_http\_response*
with the status code and body.
The structure may be on the host's stack, but
*body*
and
*error\_msg*
must come from
malloc(3):
the core frees them.
*error*
gets a negative
*errno*
value and a message.

*data*,
when not
`NULL`,
gets the body of a 2xx response in pieces as it arrives, and
*success*
then gets a
`NULL`
body.

*\*out*
is set only when the request is still running after
*http\_post*
returns.
*http\_cancel*
stops such a request; its
*error*
callback then runs with
`-ECANCELED`.

## Timers

*timer\_set*
calls
*cb*(*arg*)
once, after
*ms*
milliseconds, and sets
*\*out*
to a handle for
*timer\_cancel*,
which stops and frees a timer that has not fired.
A host without timers leaves
*timer\_set*
`NULL`;
the agent then has no tool timeouts and no rate-limit waits.

## Processes

*proc\_spawn*
is optional; a host that cannot run programs leaves it
`NULL`.
It starts
*req-&gt;argv*,
found in
`PATH`,
in a session and process group of its own.
*req-&gt;stdin\_data*,
when not
`NULL`,
is written to its standard input.
*data*
gets the output, with
*fd*
1 or 2.
*exit*
runs once, after the child exits and its output ends, with the exit
status, or -1 and the signal that killed it.
*proc\_kill*
signals the child's process group until
*exit*
runs.
*proc\_detach*
gives the handle back early: no more callbacks run, and the host stops
the child with SIGTERM, then SIGKILL after a grace period.

## The desktop host

**clm\_host\_uv\_new**()
returns a host in
*out*
that does HTTP with libcurl and timers and processes with libuv, on
*loop*.
It does not run or close
*loop*.
**clm\_host\_uv\_free**()
frees it; free the agents that use it first.
&lt;*clm/host\_uv.h*>
also declares the shell command tools; see
[clm_tools_register_shell(3)](clm_tools_register_shell.md).

# RETURN VALUES

**clm\_host\_uv\_new**()
returns 0, or a negative
*errno*
value.

# SEE ALSO

[clm(1)](clm.md),
[clm_agent(3)](clm_agent.md),
[clm_mcp_connect(3)](clm_mcp_connect.md),
[clm_tool_add(3)](clm_tool_add.md),
[clm_tools_register_shell(3)](clm_tools_register_shell.md)

clm - December 16, 2026
