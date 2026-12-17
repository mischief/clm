CLM\_SESSION\_OPEN(3) - Library Functions Manual

# NAME

**clm\_session\_state\_dir**,
**clm\_session\_create**,
**clm\_session\_create\_id**,
**clm\_session\_open**,
**clm\_session\_append**,
**clm\_session\_log\_model**,
**clm\_session\_rewrite**,
**clm\_session\_spool**,
**clm\_session\_id**,
**clm\_session\_is\_empty**,
**clm\_session\_discard**,
**clm\_session\_free**,
**clm\_session\_load**,
**clm\_session\_list**,
**clm\_session\_list\_free**,
**clm\_session\_gc** - save and resume conversations

# SYNOPSIS

**#include &lt;clm/session.h>**

*int*  
**clm\_session\_state\_dir**(*char \*buf*, *size\_t bufsz*);

*int*  
**clm\_session\_create**(*const char \*dir*,
*const char \*model*,
*const char \*provider\_name*,
*const char \*agent\_name*,
*struct clm\_session \*\*out*);

*int*  
**clm\_session\_create\_id**(*const char \*dir*,
*const char \*id*,
*const char \*model*,
*const char \*provider\_name*,
*const char \*agent\_name*,
*struct clm\_session \*\*out*);

*int*  
**clm\_session\_open**(*const char \*dir*,
*const char \*id*,
*struct clm\_session \*\*out*);

*int*  
**clm\_session\_append**(*struct clm\_session \*s*,
*const struct clm\_message \*m*,
*const struct clm\_compressor \*cz*);

*int*  
**clm\_session\_log\_model**(*struct clm\_session \*s*,
*const char \*model*,
*const char \*provider\_name*);

*int*  
**clm\_session\_rewrite**(*struct clm\_session \*s*,
*const struct clm\_history \*h*,
*const struct clm\_compressor \*cz*);

*int*  
**clm\_session\_spool**(*struct clm\_session \*s*,
*const char \*name*,
*const void \*data*,
*size\_t len*,
*char \*path*,
*size\_t pathsz*);

*const char \*&zwnj;*  
**clm\_session\_id**(*const struct clm\_session \*s*);

*bool*  
**clm\_session\_is\_empty**(*const struct clm\_session \*s*);

*int*  
**clm\_session\_discard**(*struct clm\_session \*s*);

*void*  
**clm\_session\_free**(*struct clm\_session \*s*);

*int*  
**clm\_session\_load**(*const char \*dir*,
*const char \*id*,
*struct clm\_history \*hist*,
*cJSON \*\*out\_meta*);

*int*  
**clm\_session\_list**(*const char \*dir*,
*struct clm\_session\_info \*\*out*,
*size\_t \*out\_n*);

*void*  
**clm\_session\_list\_free**(*struct clm\_session\_info \*infos*, *size\_t n*);

*int*  
**clm\_session\_gc**(*const char \*dir*,
*unsigned max\_age\_days*,
*size\_t \*removed*);

# DESCRIPTION

A session is a log of one conversation, so that a later run can resume
it.
The log is the file
*dir*&zwnj;*/*&zwnj;*id*&zwnj;*.jsonl*,
with one JSON object on each line;
[clm-session(5)](clm-session.md)
describes the format.
These functions are in libclmsession.

Each function that takes
*dir*
uses the default directory when
*dir*
is
`NULL`.
**clm\_session\_state\_dir**()
writes the default directory to
*buf*
and makes it, with its parents, mode 0700.
The default is
`XDG_STATE_HOME`*/clm*,
or
`HOME`*/.local/state/clm*.
A directory that the caller gives must exist.

A session id has 1 to 64 of the characters
**0-9 A-Z a-z**
and
**-**.
A function that gets an id outside that set returns
`-EINVAL`
before it builds a path.

## Writing

**clm\_session\_create**()
makes an id of the form
*YYYYMMDD-HHMMSS-xxxxxxxx*,
creates the log with mode 0600, and writes the meta line.
*model*,
*provider\_name*
and
*agent\_name*
are recorded for listings.
Each can be
`NULL`.
**clm\_session\_create\_id**()
does the same with the id that the caller gives, for a frontend that
keeps one session across restarts.

**clm\_session\_open**()
opens a log that exists, to append to it.

**clm\_session\_append**()
adds
*m*
as one line, with one
write(2).
Thus a crash cannot damage the lines before it.
*cz*
is the compressor that
*m*
was stored with, or
`NULL`.
The log always holds the plain content.
A system message becomes a prompt record.
The function writes the prompt record only when the prompt is different
from the last one.
Images of the message go into the directory
*id*&zwnj;*.blobs*.
Call this function from the
*on\_message*
callback of the agent; see
[clm_agent(3)](clm_agent.md).

**clm\_session\_log\_model**()
records a model switch.
The meta line keeps the first model.
**clm\_session\_load**()
and
**clm\_session\_list**()
report the last switch.
*model*
or
*provider\_name*
can be
`NULL`.

An append-only log cannot show a compaction.
After a compaction,
**clm\_session\_rewrite**()
replaces the log with
*h*.
It keeps the meta line and the current model.
It writes a temporary file and renames it over the log, so a crash
leaves the old log or the new one.
The old log stays as
*id*&zwnj;*.jsonl.bak*
until the next rewrite.

**clm\_session\_spool**()
writes
*data*
to
*id*&zwnj;*.spool/*&zwnj;*name*&zwnj;*.txt*
and writes that path to
*path*.
In
*name*,
each byte that is not a letter, a digit or
'`-`'
becomes
'`_`',
and only the first 128 bytes are used.
A spool function given to
**clm_agent_set_spool**()
can call it.
The directory goes away with the log.

**clm_session_id**()
returns the id of
*s*,
valid until
*s*
is freed.

**clm_session_is_empty**()
returns
`true`
until a user or an assistant message is appended.
A session from
**clm_session_open**()
is never empty.
An empty session is not worth a resume: discard it at exit.

**clm_session_discard**()
deletes the log, its backup, and its image and spool directories, then
frees
*s*.
**clm_session_free**()
closes the log and frees
*s*.
It accepts
`NULL`.

## Reading

**clm_session_load**()
reads the messages of a log into
*hist*.
The caller initializes
*hist*
first, with
**clm_history_init**(),
and frees it after, also on failure, when it can hold part of the log.
The function skips lines that it cannot parse, lines of an unknown
type, and prompt records.
When
*out_meta*
is not
`NULL`,
it gets the meta object, with the model of the last switch, or
`NULL`
when the log has none.
The caller frees it with
**cJSON_Delete**().

**clm_session_list**()
sets
**out*
to an array of
**out_n*
entries, the newest first:

	struct clm_session_info {
		char *id;
		char *model;
		char *agent;
		int64_t created;
		char *first_user;  /* first user message, cut short */
	};

Each string can be
`NULL`.
Free the array with
**clm_session_list_free**().
With no sessions,
**out*
is
`NULL`.
A directory that does not exist gives an empty list.
A log that cannot be read is left out.

**clm_session_gc**()
deletes the logs and backups that were last written more than
*max_age_days*
days ago, and the image and spool directories of the logs it deleted.
It also deletes temporary files of a rewrite that are older than one
day.
The age comes from the modification time, so a session that is in use
stays.
With
*max_age_days*
0, the function deletes nothing.
When
*removed*
is not
`NULL`,
it gets the number of files deleted.

## Threads

A
*struct clm_session*
is not safe for use by more than one thread at a time.
The functions do blocking file I/O.

# RETURN VALUES

The functions that return
*int*
return 0, or a negative
*errno*
value.
**clm_session_id**()
returns
`NULL`
for a
`NULL`
session, and
**clm_session_is_empty**()
returns
`true`
for it.

# ERRORS

[`EEXIST`]

	**clm_session_create_id**():
	the session exists.

[`EINVAL`]

	An id is not valid, or a required argument is
	`NULL`.

[`EIO`]

	A write was short, or
	**clm_session_rewrite**()
	could not read the meta line.

[`ENAMETOOLONG`]

	A path does not fit in its buffer.

[`ENOENT`]

	The session does not exist, or
	`HOME`
	is not set when the default directory is needed.

[`ENOMEM`]

	Out of memory.

[`EPROTONOSUPPORT`]

	**clm_session_load**():
	the log has a newer format version than the library knows.

The functions also return errors from the file system calls that they
make, such as
`EACCES`.

# SEE ALSO

[clm(1)](clm.md),
[clm_agent(3)](clm_agent.md),
[clm_history_init(3)](clm_history_init.md),
[clm-session(5)](clm-session.md)

clm - December 17, 2026
