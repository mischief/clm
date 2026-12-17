CLM\_TOOLS\_REGISTER\_SHELL(3) - Library Functions Manual

# NAME

**clm\_tools\_register\_shell**,
**clm\_tools\_register\_bg**,
**clm\_tools\_register\_monitor** - register the shell command tools

# SYNOPSIS

**#include &lt;clm/host\_uv.h>**

*int*  
**clm\_tools\_register\_shell**(*struct clm\_agent \*agent*);

*int*  
**clm\_tools\_register\_bg**(*struct clm\_agent \*agent*);

*int*  
**clm\_tools\_register\_monitor**(*struct clm\_agent \*agent*);

# DESCRIPTION

These functions add tools that run shell commands to
*agent*.
They are in libclmuv, not in the core, because a child process needs
libuv.
Each function is independent of the others.
A caller that wants all of the tools calls all three.

The tools run each command as
`SHELL`
**-c** *command*,
or
*/bin/sh*
when
`SHELL`
is not set, in a process group of its own.
The tools use the loop that
**clm\_tool\_invocation\_loop**()
returns.
Thus the agent's host must come from
**clm\_host\_uv\_new**(),
or must set
*native\_loop*
to a
*uv\_loop\_t \*&zwnj;*.
To stop a command, the tools send SIGTERM to its process group, then
SIGKILL after a grace period; see
`CLM_SHELL_KILL_GRACE_MS`
in
[clm(1)](clm.md).

## shell\_exec

**clm\_tools\_register\_shell**()
adds
**shell\_exec**.
Its arguments are
*command*
and an optional
*stdin*,
which is written to the command's standard input.
The call ends when the command exits.
The result is the standard output and standard error of the command.
A nonzero exit status or a signal does not make the call fail: the
result ends with a line that gives the status or the signal.
The default timeout is 30 seconds.
The model can change it for one call, because the tool has the
`CLM_TOOL_TIMEOUT_OVERRIDABLE`
flag; see
[clm_tool_add(3)](clm_tool_add.md).

## bg\_exec

**clm\_tools\_register\_bg**()
adds
**bg\_exec**.
Its arguments are
*command*
and an optional
*label*.
The call completes at once with a job id.
When the command exits, the agent gets its output and exit status as a
new message through
**clm\_agent\_notify**().
Of the output, the first 4 KiB and the last 12 KiB are kept.

When the agent is freed, its jobs continue to run.
Their results are then discarded.

## monitor\_start, monitor\_stop and monitor\_list

**clm\_tools\_register\_monitor**()
adds three tools.
**monitor\_start**
starts
*command*
and completes at once with a monitor id.
Each line that the command writes to standard output becomes a new
message through
**clm\_agent\_notify**(),
while the command runs.
Lines that arrive within 200 milliseconds become one message.
Standard error is counted, not delivered.
The optional
*description*
labels each message.
The optional
*timeout\_ms*
stops the monitor after that time.
The default and the maximum are 1800000 (30 minutes).
A monitor that sends more than 60 messages in one minute is stopped.
When a monitor stops, the agent gets one more message that tells why.

**monitor\_stop**
stops the monitor with the given
*id*.
**monitor\_list**
lists the monitors that run.

When the agent is freed, its monitors stop.

## Threads

Call these functions on the thread that runs the loop.
The jobs and the monitors are kept in one list for each process.
Thus
**monitor\_list**
and
**monitor\_stop**
also see the monitors of the other agents in the same process.

# RETURN VALUES

The functions return 0, or a negative
*errno*
value from
**clm\_tool\_add**().
If
**clm\_tools\_register\_monitor**()
fails, the tools that it added before the failure stay registered.

# ERRORS

\[`EEXIST`]

A tool of the same name is registered.

\[`ENOMEM`]

Out of memory.

# SEE ALSO

[clm(1)](clm.md),
[clm_agent(3)](clm_agent.md),
[clm_host(3)](clm_host.md),
[clm_tool_add(3)](clm_tool_add.md),
[clm-tool(5)](clm-tool.md)

clm - December 17, 2026
