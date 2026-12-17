CLM\_PEER\_START(3) - Library Functions Manual

# NAME

**clm\_peer\_start**,
**clm\_peer\_register\_tools**,
**clm\_peer\_set\_model**,
**clm\_peer\_free**,
**clm\_peer\_list**,
**clm\_peer\_send**,
**clm\_peer\_request**,
**clm\_peer\_listen\_open**,
**clm\_peer\_listen\_id**,
**clm\_peer\_listen\_next**,
**clm\_peer\_listen\_close** - send messages between clm agents

# SYNOPSIS

**#include &lt;clm/peer.h>**

*int*  
**clm\_peer\_start**(*struct clm\_agent \*agent*,
*struct uv\_loop\_s \*loop*,
*const char \*id*,
*const char \*name*,
*const char \*model*,
*clm\_peer\_msg\_cb cb*,
*void \*user*,
*struct clm\_peer \*\*out*);

*int*  
**clm\_peer\_register\_tools**(*struct clm\_agent \*agent*);

*void*  
**clm\_peer\_set\_model**(*struct clm\_peer \*p*, *const char \*model*);

*void*  
**clm\_peer\_free**(*struct clm\_peer \*p*);

*char \*&zwnj;*  
**clm\_peer\_list**(*void*);

*int*  
**clm\_peer\_send**(*const char \*target*,
*const char \*from*,
*const char \*from\_name*,
*const char \*text*,
*char \*to*,
*size\_t tolen*,
*char \*err*,
*size\_t errlen*);

*int*  
**clm\_peer\_request**(*const char \*target*,
*const char \*from\_name*,
*const char \*text*,
*int timeout\_ms*,
*char \*\*reply*,
*char \*to*,
*size\_t tolen*,
*char \*err*,
*size\_t errlen*);

*int*  
**clm\_peer\_listen\_open**(*const char \*id*,
*const char \*name*,
*struct clm\_peer\_listener \*\*out*);

*const char \*&zwnj;*  
**clm\_peer\_listen\_id**(*const struct clm\_peer\_listener \*l*);

*int*  
**clm\_peer\_listen\_next**(*struct clm\_peer\_listener \*l*,
*int timeout\_ms*,
*const char \*only\_from*,
*struct clm\_peer\_msg \*msg*);

*void*  
**clm\_peer\_listen\_close**(*struct clm\_peer\_listener \*l*);

# DESCRIPTION

Each clm agent can bind a unix socket, so that other agents of the same
user can find it and send it text.
The sockets are in
`XDG_RUNTIME_DIR`*/clm*,
or in
*/tmp/clm-*&zwnj;*uid*
when that variable is not set.
The directory must belong to the user.
Each socket
*id*&zwnj;*.sock*
has a metadata file
*id*&zwnj;*.json*
next to it.
A message is one line of JSON.
The recipient answers each line, so the sender knows if the message was
refused.
A message holds at most 8192 bytes of text.

These functions are in libclmuv.

## Agents

**clm\_peer\_start**()
binds the socket of
*agent*
on
*loop*,
and sets
*\*out*.
*id*
names the socket; clm uses the session id.
*name*
and
*model*
are written to the metadata for listings.
*name*
defaults to
"clm".
When
*id*
is
`NULL`,
the agent does not bind a socket.
It can find and send to other agents, but they cannot send to it.

A message that arrives goes to the agent through
**clm\_agent\_notify**(),
with a header that names the sender.
The model sees it at its next call.
Before that,
*cb*,
when not
`NULL`,
is called:

	typedef void (*clm_peer_msg_cb)(const char *from,
	    const char *name, const char *text, void *user);

It gets the sender id, the sender name (which can be
`NULL`),
the text and
*user*.
The strings are valid only during the call.

**clm\_peer\_register\_tools**()
adds two tools to
*agent*:
**agents\_list**
lists the other agents, and
**agent\_send**
sends one of them a message.
Their schemas do not change when agents come and go, so the cached
prompt prefix stays the same.
The tools act for the
*struct clm\_peer*
that was started last in the process.
They fail while no peer is started.

**clm\_peer\_set\_model**()
writes a new model name to the metadata, for example after a model
switch.
It does nothing for a peer without an id.

**clm\_peer\_free**()
removes the socket and the metadata, if the socket is still the one
that this peer bound, and closes the connections.
It accepts
`NULL`.
Free the peer before the agent.
The last part of the memory is released on a later iteration of the
loop.

## Without an agent

These functions do not need an agent or a loop.
They use blocking sockets with short time limits.

**clm\_peer\_list**()
returns a JSON array of the live agents and listeners.
Each entry has the keys
*id*,
*short*,
*name*,
*model*,
*cwd*,
*started*
and, for a listener,
*kind*.
The function removes the sockets of processes that died.
The caller frees the string with
free(3).

**clm\_peer\_send**()
sends
*text*
to the one agent that
*target*
names.
A whole id or a whole name matches before a part of an id.
The message is signed with
*from*
and
*from\_name*;
*from\_name*
defaults to
*from*.
*to*
gets the full id of the recipient.
When the recipient refuses the message,
*err*
gets its reason.
No socket has the id
`CLM_PEER_CLI_ID`
("cli"),
so a message signed with it cannot get a reply.

**clm\_peer\_request**()
opens a temporary listener with the id
"cli-*pid*",
sends
*text*
to
*target*
with a request for a reply, and waits up to
*timeout\_ms*
for one message from the recipient.
A negative
*timeout\_ms*
waits without a limit.
On success,
*\*reply*
gets the text, which the caller frees with
free(3).

**clm\_peer\_listen\_open**()
binds a listener that other agents address as
*id*.
*id*
has 1 to 63 letters, digits,
'`.`',
'`_`'
and
'`-`'.
It does not start with
'`.`'
and is not
"cli".
*name*
is shown in listings and defaults to
*id*.
**clm_peer_listen_id**()
returns the id of
*l*,
valid until the listener is closed.

**clm_peer_listen_next**()
waits for the next message, answers it, and fills
*msg*:

	struct clm_peer_msg {
		char from[64];
		char from_name[128];
		char *text;         /* the caller frees it */
		bool wants_reply;
	};

When
*only_from*
is not
`NULL`,
the listener refuses messages from other ids and continues to wait.
A negative
*timeout_ms*
waits without a limit.

**clm_peer_listen_close**()
closes the listener and removes its socket and metadata.
It accepts
`NULL`.

## Threads

Call
**clm_peer_start**(),
**clm_peer_set_model**()
and
**clm_peer_free**()
on the thread that runs
*loop*.
**clm_peer_send**(),
**clm_peer_request**()
and
**clm_peer_listen_next**()
block.
**clm_peer_send**()
waits up to about 1.25 seconds for the recipient.
The
**agent_send**
tool calls it on the loop thread.

# RETURN VALUES

**clm_peer_start**(),
**clm_peer_register_tools**(),
**clm_peer_listen_open**()
and
**clm_peer_listen_next**()
return 0, or a negative
*errno*
value.

**clm_peer_send**()
returns 0 when the recipient took the message.
It returns 1 when the message was sent but the recipient did not answer
in time; a busy recipient reads it later.
Otherwise it returns a negative
*errno*
value.

**clm_peer_request**()
returns 0 when a reply arrived, or a negative
*errno*
value from the send or from the wait.
When the recipient is busy and does not take the message at once, it
still waits for the reply.

**clm_peer_list**()
returns
`NULL`
on error.
**clm_peer_listen_id**()
returns
`NULL`
for a
`NULL`
listener.

# ERRORS

[`EACCES`]

	The socket directory is not a directory that belongs to the user.

[`EADDRINUSE`]

	**clm_peer_start**():
	a live process serves
	*id*
	already, or the socket could not be bound.
	**clm_peer_listen_open**():
	a live agent or listener answers to
	*id*
	as its id or its name.

[`EAGAIN`]

	The listen queue of the recipient is full.

[`EEXIST`]

	*target*
	matches more than one agent.

[`EINTR`]

	**clm_peer_listen_next**():
	a signal arrived.

[`EINVAL`]

	A required argument is
	`NULL`,
	or the listener id is not valid.

[`EIO`]

	**clm_peer_start**()
	could not listen on the socket, or the recipient stopped reading
	before the whole message was sent.

[`EMSGSIZE`]

	The text is too long.

[`ENOENT`]

	*target*
	matches no agent.

[`EPERM`]

	The recipient refused the message;
	*err*
	tells why.

[`EPIPE`]

	The recipient closed the connection without an answer.

[`EPROTO`]

	The recipient sent an answer that is not valid.

[`ETIMEDOUT`]

	The connection to the recipient did not complete in time, or
	**clm_peer_listen_next**()
	got no message in time.

# SEE ALSO

[clm(1)](clm.md),
[clm_agent(3)](clm_agent.md),
[clm_tool_add(3)](clm_tool_add.md)

clm - December 17, 2026
