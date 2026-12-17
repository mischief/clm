CLM\_HISTORY\_INIT(3) - Library Functions Manual

# NAME

**clm\_history\_init**,
**clm\_history\_free**,
**clm\_history\_add\_system**,
**clm\_history\_add\_user**,
**clm\_history\_add\_assistant\_text**,
**clm\_history\_add\_assistant\_tool\_calls**,
**clm\_history\_add\_tool\_result**,
**clm\_message\_add\_tool\_call**,
**clm\_message\_add\_attachment**,
**clm\_history\_supersede\_tool**,
**clm\_history\_repair\_dangling\_tool\_calls**,
**clm\_history\_drop\_recent\_attachments**,
**clm\_history\_compact**,
**clm\_history\_compact\_within**,
**clm\_history\_to\_json**,
**clm\_tool\_result\_free** - build and change a conversation history

# SYNOPSIS

**#include &lt;clm/history.h>**

*void*  
**clm\_history\_init**(*struct clm\_history \*h*);

*void*  
**clm\_history\_free**(*struct clm\_history \*h*);

*struct clm\_message \*&zwnj;*  
**clm\_history\_add\_system**(*struct clm\_history \*h*,
*const char \*content*,
*const struct clm\_compressor \*cz*);

*struct clm\_message \*&zwnj;*  
**clm\_history\_add\_user**(*struct clm\_history \*h*,
*const char \*content*,
*const struct clm\_compressor \*cz*);

*struct clm\_message \*&zwnj;*  
**clm\_history\_add\_assistant\_text**(*struct clm\_history \*h*,
*const char \*content*,
*const struct clm\_compressor \*cz*);

*struct clm\_message \*&zwnj;*  
**clm\_history\_add\_assistant\_tool\_calls**(*struct clm\_history \*h*);

*struct clm\_message \*&zwnj;*  
**clm\_history\_add\_tool\_result**(*struct clm\_history \*h*,
*const char \*tool\_call\_id*,
*const char \*tool\_name*,
*const char \*content*,
*size\_t content\_len*,
*const struct clm\_compressor \*cz*);

*struct clm\_tool\_call \*&zwnj;*  
**clm\_message\_add\_tool\_call**(*struct clm\_message \*m*,
*const char \*id*,
*const char \*name*,
*const char \*args*);

*int*  
**clm\_message\_add\_attachment**(*struct clm\_message \*m*,
*const char \*media\_type*,
*const uint8\_t \*data*,
*size\_t len*);

*int*  
**clm\_history\_supersede\_tool**(*struct clm\_history \*h*,
*const char \*tool\_name*,
*const char \*stub*);

*int*  
**clm\_history\_repair\_dangling\_tool\_calls**(*struct clm\_history \*h*);

*int*  
**clm\_history\_drop\_recent\_attachments**(*struct clm\_history \*h*);

*int*  
**clm\_history\_compact**(*struct clm\_history \*h*,
*const char \*summary*,
*size\_t keep\_recent*,
*const struct clm\_compressor \*cz*);

*int*  
**clm\_history\_compact\_within**(*struct clm\_history \*h*,
*const char \*summary*,
*size\_t keep\_bytes*,
*size\_t keep\_min\_turns*,
*const struct clm\_compressor \*cz*);

*cJSON \*&zwnj;*  
**clm\_history\_to\_json**(*const struct clm\_history \*h*,
*const struct clm\_compressor \*cz*);

*void*  
**clm\_tool\_result\_free**(*struct clm\_tool\_result \*r*);

# DESCRIPTION

A
*struct clm\_history*
is a
queue(3)
TAILQ of
*struct clm\_message*.
Each message has a
*role*,
`CLM_ROLE_SYSTEM`, `USER`, `ASSISTANT`
or
`TOOL`,
and
*content*.
An assistant message may hold a list of
*tool\_calls*,
each with an
*id*,
a
*name*
and its JSON
*args*.
A tool message holds the
*tool\_call\_id*
of the call it answers.
A stored message is at most 64 KiB less one byte; longer content is cut
at a character boundary.
An agent keeps its own history; see
**clm\_agent\_get\_history**()
in
[clm_agent(3)](clm_agent.md).

**clm\_history\_init**()
makes
*h*
empty.
**clm\_history\_free**()
frees every message in it.

**clm\_history\_add\_system**(),
**clm\_history\_add\_user**()
and
**clm\_history\_add\_assistant\_text**()
append a message with a copy of
*content*.
**clm\_history\_add\_assistant\_tool\_calls**()
appends an empty assistant message, and
**clm\_message\_add\_tool\_call**()
adds a call to it.
**clm\_history\_add\_tool\_result**()
appends the result of the call
*tool\_call\_id*.
Its
*content*
is
*content\_len*
bytes and may hold NUL bytes.
*tool\_name*
may be
`NULL`;
it is kept only for
**clm\_history\_supersede\_tool**().

**clm\_message\_add\_attachment**()
adds a copy of an image or audio file to
*m*.
A request sends an image as an OpenAI
"image\_url"
part with a data URL, and audio as an
"input\_audio"
part; each provider converts them.

Each adder takes an optional compressor
*cz*
(see
&lt;*clm/compress.h*>).
Content at least
*cz-&gt;min\_len*
bytes long is stored compressed when that makes it smaller.
Pass
`NULL`
to store content as it is.

## Changing a history

**clm\_history\_supersede\_tool**()
replaces the content of every earlier result of
*tool\_name*,
before the latest tool batch, with
*stub*.
Each call keeps its result, so the history stays valid, and results
replaced before keep their bytes, so a cached prompt prefix stays valid.

**clm\_history\_repair\_dangling\_tool\_calls**()
adds a
"\[tool result missing: ...]"
result after each tool call that has none.
A history saved in the middle of a tool batch needs this before a
provider sees it, since every provider rejects a call without a result.

**clm\_history\_drop\_recent\_attachments**()
removes the images and audio of every message after the last assistant
message: media no reply has accepted yet.
A note takes the place of each one.

**clm\_history\_compact**()
replaces old turns with one message holding
*summary*.
It keeps the leading system messages and the last
*keep\_recent*
user turns.
It cuts only between turns, so a call is never split from its result.
A history with one user turn is cut between tool exchanges instead, and
keeps its first user message.
**clm\_history\_compact\_within**()
does the same, but keeps the newest turns and exchanges that fit in
*keep\_bytes*,
at least
*keep\_min\_turns*
of them and never more than half the history.

**clm\_history\_to\_json**()
returns the history as a cJSON array for the
"messages"
field of a chat completions request.
The array borrows the history's strings, so it must not outlive
*h*.
*cz*
must be the compressor that stored any compressed messages, or
`NULL`.

**clm\_tool\_result\_free**()
frees
*r*
and its strings.

# RETURN VALUES

The adders return the new message or call, or
`NULL`
when memory runs out.
**clm\_message\_add\_attachment**()
returns 0 or
`-ENOMEM`.
**clm\_history\_supersede\_tool**(),
**clm\_history\_repair\_dangling\_tool\_calls**()
and
**clm\_history\_drop\_recent\_attachments**()
return how many messages they changed or added, or a negative
*errno*
value.
**clm\_history\_compact**()
and
**clm\_history\_compact\_within**()
return how many messages they folded into the summary.
0 means the history is unchanged, which a caller must not treat as
progress.
They return a negative
*errno*
value when memory runs out.
**clm\_history\_to\_json**()
returns
`NULL`
on failure; the caller frees the array with
**cJSON\_Delete**().

# SEE ALSO

[clm_agent(3)](clm_agent.md),
queue(3),
[clm-session(5)](clm-session.md)

clm - December 16, 2026
