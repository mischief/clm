// SPDX-License-Identifier: ISC
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <uv.h>

#include "clm/clm.h"
#include "clm/host_uv.h"
#include "clm/provider.h"
#include "frontend.h"
#include "version.h"
#include "clm/lua_plugin.h"
#include "plugin_setup.h"
#include "seed_plugins.h"
#include "clm/cleanup.h"
#include "clm/session.h"
#include "clm/peer.h"
#include "mcp_setup.h"
#include "sysinfo.h"

#include "cfg_tuning.h"
#include "bringup.h"
#include "conn.h"
#include "loop_drain.h"
#include "model_spec.h"
#include "templates.h"
#include "xdg.h"
#include "fileio.h"
#include "urlenc.h"
#include "banned.h"
#ifdef CLM_OAUTH
#include "oauth.h"
#endif

static void
usage(const char *prog)
{
	clm_dprintf(STDERR_FILENO,
	    "usage: %s setup\n"
	    "       %s models [--remote] [--json] [PROVIDER...]\n"
	    "       %s peer list [--json]\n"
	    "       %s peer send [--from ID | --wait SECS] TARGET [TEXT... | "
	    "-]\n"
	    "       %s peer listen --name ID [--timeout SECS] [--count N] "
	    "[--json]\n"
	    "       %s [-o|--oneshot PROMPT] [-f|--forever PROMPT] "
	    "[-H|--headless] [-D|--daemon PROMPT] [-u|--url BASE] "
	    "[-m|--model PROVIDER/MODEL-ID] [--provider NAME] [--effort LEVEL] "
	    "[-p|--plugins DIR] [-P|--plugin NAME] [-S|--no-stream] "
	    "[--allow-all-tools] [--auto] "
	    "[-r|--resume [ID]] "
	    "[-V|--version] [-h|--help]\n",
	    prog, prog, prog, prog, prog, prog);
	clm_dprintf(STDERR_FILENO,
	    "  setup                 write a starter config.lua and seed "
	    "builtin plugins\n"
	    "  models                list config.lua's provider/model "
	    "entries;\n"
	    "                        --remote asks each server for its models\n"
	    "  peer list             show the running clm sessions; --json "
	    "for the\n"
	    "                        raw listing\n"
	    "  peer send TARGET      message a running session\n"
	    "  peer listen --name ID receive messages sent to ID; see clm "
	    "peer -h\n"
	    "  -o, --oneshot PROMPT  run one prompt headless and exit; - reads "
	    "it\n"
	    "                        from stdin\n"
	    "  -f, --forever PROMPT  TUI mode: submit PROMPT, then "
	    "auto-resubmit it\n"
	    "                        every time a turn completes with nothing "
	    "queued,\n"
	    "                        so the agent keeps going without a human "
	    "re-prompting it\n"
	    "  -H, --headless        force the plain stdio REPL\n"
	    "  -D, --daemon PROMPT   run PROMPT headless, then keep running "
	    "on\n"
	    "                        monitor events until SIGINT or SIGTERM\n"
	    "  -u, --url BASE        base API endpoint "
	    "(default http://127.0.0.1:8081/v1);\n"
	    "                        \"/messages\" is appended for an "
	    "anthropic "
	    "provider,\n"
	    "                        \"/chat/completions\" otherwise\n"
	    "  -m, --model PROVIDER/MODEL-ID\n"
	    "                        a config.lua providers[PROVIDER].models"
	    "[MODEL-ID] entry,\n"
	    "                        or a literal model id (no \"/\") to "
	    "request "
	    "on whatever\n"
	    "                        connection is otherwise active\n"
	    "  --provider NAME       name of an entry in config.lua's "
	    "`providers` table,\n"
	    "                        overriding the connection --model's "
	    "provider half names\n"
	    "      --effort LEVEL    reasoning effort, passed to the provider "
	    "as is:\n"
	    "                        none, low, medium, high, xhigh, or max;\n"
	    "                        overrides config.lua's effort\n"
	    "  -p, --plugins DIR     plugin directory "
	    "(default $XDG_CONFIG_HOME/clm/plugins)\n"
	    "  -P, --plugin NAME     also load opt-in plugin "
	    "DIR/opt/NAME.lua;\n"
	    "                        repeatable\n"
	    "  -S, --no-stream       disable streamed (SSE) responses\n"
	    "      --allow-all-tools run every tool call without asking; for\n"
	    "                        an agent nobody is watching, in a\n"
	    "                        directory you can afford to lose\n"
	    "      --auto            run tool calls without asking; a hook\n"
	    "                        plugin, such as jev_guard, can block\n"
	    "                        them or ask\n"
	    "  -r, --resume [ID]     resume a saved session in the TUI; with "
	    "no ID,\n"
	    "                        pick from a list of saved sessions\n"
	    "  -V, --version         print version and exit\n"
	    "  -h, --help            show this help\n"
	    "\n"
	    "  With no options it runs the interactive ncurses UI on a "
	    "terminal.\n"
	    "  Set CLM_API_KEY in the environment to send a bearer token.\n");
}

/*
 * Escapes for the non-TUI output paths, one set each for stdout and stderr,
 * resolved once in main(): color, or attributes only under NO_COLOR, or
 * nothing when that descriptor is not a terminal.
 */
struct esc {
	const char *warn, *err, *dim, *reset;
};
static struct esc escs[3];

static const struct esc *
esc_for(int fd)
{
	return &escs[fd == STDERR_FILENO ? STDERR_FILENO : STDOUT_FILENO];
}

static void
init_escapes(void)
{
	const char *term = getenv("TERM");
	bool nocolor = getenv("NO_COLOR") != NULL;

	for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; fd++) {
		struct esc *e = &escs[fd];

		if (!isatty(fd) || term == NULL || strcmp(term, "dumb") == 0) {
			e->warn = e->err = e->dim = e->reset = "";
			continue;
		}
		e->warn = nocolor ? "\033[1m" : "\033[33m";
		e->err = nocolor ? "\033[1;7m" : "\033[31m";
		e->dim = "\033[2m";
		e->reset = "\033[0m";
	}
}

struct cli_state {
	uv_loop_t *loop;
	struct clm_host *host;
	struct clm_front_agent fa;
	struct clm_lua_cfg *lua_cfg;
	struct clm_session *session; /* daemon -r ID only; NULL otherwise */
	uv_pipe_t stdin_pipe;
	uv_timer_t pump_timer; /* submits the next queued line */
	uv_signal_t sigint, sigterm;
	char prompt_line[1024];
	char *inbuf; /* piped stdin read but not yet submitted */
	size_t inlen, incap;
	int in_eof;
	int piped; /* stdin is a pipe or socket, read by on_stdin_read */
	int oneshot;
	int daemon;
	int batch;
	int mid_reply;  /* "assistant> " already printed for this reply */
	int reasoning;  /* reasoning text came last */
	int midline[3]; /* stdout or stderr has an unended line */
	int stopping;   /* a stop signal arrived; the cancel is not an error */
	int compacting; /* daemon: a turn-end autocompact is running */
	int turn_done;
	int turn_status;
};

static void on_pump_timer(uv_timer_t *t);

static void
cb_mcp_status(const char *msg, bool error, void *user)
{
	(void)error;
	(void)user;
	clm_dprintf(STDERR_FILENO, "%s\n", msg);
}

/*
 * Where reasoning, stats and the tool trace go. In one-shot mode that is
 * stderr, so stdout holds only the answer.
 */
static int
trace_fd(const struct cli_state *state)
{
	return state->oneshot ? STDERR_FILENO : STDOUT_FILENO;
}

/* Write text to fd and note whether it left a line open. */
static void
put(struct cli_state *state, int fd, const char *text)
{
	size_t n = strlen(text);

	if (n == 0)
		return;
	clm_dprintf(fd, "%s", text);
	state->midline[fd] = text[n - 1] != '\n';
}

/* Start a new line on fd unless one is already started. */
static void
newline(struct cli_state *state, int fd)
{
	if (state->midline[fd])
		put(state, fd, "\n");
}

/* Write one whole trace line, in an escape set's color, on its own line. */
static void
trace(struct cli_state *state, const char *color, const char *text)
{
	int fd = trace_fd(state);
	const struct esc *e = esc_for(fd);
	char line[512];

	newline(state, fd);
	(void)snprintf(line, sizeof(line), "%s%s%s\n",
	    color != NULL ? color : "", text, color != NULL ? e->reset : "");
	put(state, fd, line);
}

static void
cb_assistant_text(const char *text, void *user)
{
	struct cli_state *state = (struct cli_state *)user;

	/* The answer starts on a line of its own after the reasoning. */
	if (state->reasoning) {
		newline(state, trace_fd(state));
		if (!state->oneshot)
			put(state, STDOUT_FILENO, "\n");
		state->reasoning = 0;
	}
	/* Streaming delivers a reply in many pieces: prefix only the first. */
	if (!state->oneshot && !state->mid_reply) {
		newline(state, STDOUT_FILENO);
		put(state, STDOUT_FILENO, "assistant> ");
	}
	state->mid_reply = 1;
	put(state, STDOUT_FILENO, text);
}

static void
cb_reasoning(const char *text, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	int fd = trace_fd(state);
	const struct esc *e = esc_for(fd);

	if (!state->reasoning)
		newline(state, fd);
	state->reasoning = 1;
	clm_dprintf(fd, "%s", e->dim);
	put(state, fd, text);
	clm_dprintf(fd, "%s", e->reset);
}

static void
cb_finish_reason(enum clm_finish_reason reason, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	const struct esc *e = esc_for(trace_fd(state));

	if (reason == CLM_FINISH_LENGTH)
		trace(state, e->warn, "[truncated: hit token limit]");
	else if (reason == CLM_FINISH_CONTENT_FILTER)
		trace(state, e->err, "[stopped: content filter]");
	else if (reason == CLM_FINISH_EMPTY)
		trace(state, e->warn, "[empty response]");
}

static void
cb_usage(const struct clm_usage *usage, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	char line[160];
	int n;

	state->mid_reply = 0;
	state->reasoning = 0;
	/* The answer on stdout ends before the stats line. */
	newline(state, STDOUT_FILENO);
	n = snprintf(line, sizeof(line), "[%d+%d tok", usage->prompt_tokens,
	    usage->completion_tokens);
	if (usage->cache_read_tokens > 0 && n > 0 && (size_t)n < sizeof(line))
		n += snprintf(line + n, sizeof(line) - (size_t)n, ", %d cached",
		    usage->cache_read_tokens);
	if (usage->tokens_per_sec > 0 && n > 0 && (size_t)n < sizeof(line))
		n += snprintf(line + n, sizeof(line) - (size_t)n,
		    ", %.1f tok/s", usage->tokens_per_sec);
	if (n > 0 && (size_t)n < sizeof(line))
		(void)snprintf(line + n, sizeof(line) - (size_t)n, "]");
	trace(state, esc_for(trace_fd(state))->dim, line);
}

static void
cb_tool_begin(const char *name, const char *args, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	int fd = trace_fd(state);

	state->mid_reply = 0;
	state->reasoning = 0;
	newline(state, fd);
	clm_dprintf(fd, "[tool: %s %s]\n", name, args ? args : "");
	state->midline[fd] = 0;
}

static void
cb_tool_result(const char *name, const char *content,
    enum clm_tool_outcome outcome, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	int fd = trace_fd(state);
	const struct esc *e = esc_for(fd);

	newline(state, fd);
	switch (outcome) {
	case CLM_TOOL_OK:
		clm_dprintf(
		    fd, "[result: %s]\n%s\n", name, content ? content : "");
		break;
	case CLM_TOOL_FAILED:
		clm_dprintf(fd, "%s[x %s]%s %s\n", e->err, name, e->reset,
		    content ? content : "");
		break;
	case CLM_TOOL_TIMEDOUT:
		clm_dprintf(fd, "%s[timeout %s]%s %s\n", e->warn, name,
		    e->reset, content ? content : "");
		break;
	}
	state->midline[fd] = 0;
}

static void
cb_tool_batch(size_t completed, size_t total, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	char line[64];

	(void)snprintf(line, sizeof(line), "[tools %zu/%zu]", completed, total);
	trace(state, NULL, line);
}

/*
 * Mirror appended history into the daemon's session log. A system message
 * becomes a prompt record: it is rebuilt from config on every start and
 * never replayed.
 */
/* A cut tool result goes whole to the session's spool. */
static int
cb_spool(const char *call_id, const char *tool, const void *data, size_t len,
    char *path, size_t pathsz, void *user)
{
	struct cli_state *state = user;

	(void)tool;
	if (state->session == NULL)
		return -ENOENT;
	return clm_session_spool(
	    state->session, call_id, data, len, path, pathsz);
}

static void
cb_message(const struct clm_message *msg, void *user)
{
	struct cli_state *state = (struct cli_state *)user;

	if (state->session == NULL)
		return;
	if (clm_session_append(state->session, msg, NULL) < 0) {
		clm_dprintf(STDERR_FILENO,
		    "warning: session logging failed; disabled\n");
		clm_session_free(state->session);
		state->session = NULL;
	}
}

/* A compaction or a dropped attachment rewrites history, which
 * on_message does not report. */
static void
session_after_compact(struct cli_state *state)
{
	const struct clm_history *h;

	if (state->session == NULL)
		return;
	h = clm_agent_get_history(state->fa.agent);
	if (h != NULL && clm_session_rewrite(state->session, h, NULL) < 0) {
		clm_dprintf(STDERR_FILENO,
		    "warning: session rewrite failed; disabled\n");
		clm_session_free(state->session);
		state->session = NULL;
	}
}

static void
cb_state(enum clm_agent_state st, void *user)
{
	struct cli_state *state = (struct cli_state *)user;

	(void)st;
	if (state->daemon &&
	    clm_agent_take_mid_chain_compact_succeeded(state->fa.agent))
		session_after_compact(state);
}

static void
cb_notice(const char *text, void *user)
{
	(void)user;
	clm_dprintf(STDERR_FILENO, "notice: %s\n", text ? text : "");
}

static void
cb_turn_done(int status, void *user)
{
	struct cli_state *state = (struct cli_state *)user;
	state->mid_reply = 0;
	state->reasoning = 0;
	if (clm_agent_take_history_edited(state->fa.agent))
		session_after_compact(state);
	if (status != 0 && !state->stopping) {
		newline(state, STDERR_FILENO);
		clm_dprintf(STDERR_FILENO, "error: %s\n",
		    clm_agent_get_last_error(state->fa.agent));
	}
	if (state->oneshot || state->batch) {
		state->turn_done = 1;
		state->turn_status = status;
	}
	if (state->oneshot)
		return;
	if (state->daemon) {
		/* A daemon has no human to run /compact, so compact here
		 * once a turn leaves the context over the threshold. */
		if (state->compacting) {
			state->compacting = 0;
			if (status == 0)
				session_after_compact(state);
		} else if ((status == 0 || status == -ECANCELED) &&
		    !state->stopping &&
		    clm_agent_over_autocompact_threshold(state->fa.agent) &&
		    clm_agent_compact(state->fa.agent) == 0) {
			state->compacting = 1;
		}
		clm_dprintf(STDOUT_FILENO, "\n");
		state->midline[STDOUT_FILENO] = 0;
		return;
	}
	clm_dprintf(STDOUT_FILENO, "\nuser> ");
	/* The user's Enter ends the prompt line. */
	state->midline[STDOUT_FILENO] = 0;
	/* Submit the next line from the loop, not from here: the agent
	 * submits its own queued notice after this callback. */
	if (state->piped)
		uv_timer_start(&state->pump_timer, on_pump_timer, 0, 0);
}

/*
 * Auto-allow permission handler: preserves the CLI's pre-gate behaviour under
 * the library's default-deny. A future refinement could gate this behind an
 * explicit --yes/--allow flag for unattended runs.
 */
static void
cb_permission(const struct clm_permission_req *req, void *user)
{
	struct cli_state *state = (struct cli_state *)user;

	/* Nobody is here to answer a hook that asked for a person. */
	clm_tool_permission_respond(state->fa.agent, req,
	    clm_permission_req_reason(req) != NULL ? CLM_PERM_DENY_ONCE
	                                           : CLM_PERM_ALLOW_ONCE);
}

static const struct clm_callbacks cli_callbacks = {
    .on_assistant_text = cb_assistant_text,
    .on_reasoning = cb_reasoning,
    .on_tool_begin = cb_tool_begin,
    .on_permission = cb_permission,
    .on_tool_result = cb_tool_result,
    .on_tool_batch = cb_tool_batch,
    .on_finish_reason = cb_finish_reason,
    .on_usage = cb_usage,
    .on_state = cb_state,
    .on_turn_done = cb_turn_done,
    .on_notice = cb_notice,
    .on_message = cb_message,
};

static void
on_alloc_buffer(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf)
{
	buf->base = malloc(suggested_size);
	if (buf->base == NULL) {
		buf->len = 0;
		return;
	}
	buf->len = suggested_size;
}

/* One byte from stdin, buffered in a file-scoped buffer, or -1 at EOF/error. */
static int
stdin_getc(void)
{
	static char rb[4096];
	static size_t len, pos;

	if (pos >= len) {
		ssize_t n;
		do {
			n = read(STDIN_FILENO, rb, sizeof(rb));
		} while (n < 0 && errno == EINTR);
		if (n <= 0)
			return -1;
		len = (size_t)n;
		pos = 0;
	}
	return (unsigned char)rb[pos++];
}

/* A line into buf (NUL-terminated, may keep the '\n'). Returns the length,
 * or 0 at EOF with nothing read. Replaces fgets over a raw stdin fd. */
static size_t
stdin_getline(char *buf, size_t size)
{
	size_t out = 0;
	int c = -1;

	while (size > 0 && out < size - 1) {
		c = stdin_getc();
		if (c < 0)
			break;
		buf[out++] = (char)c;
		if (c == '\n')
			break;
	}
	if (size > 0)
		buf[out] = '\0';
	return out;
}

/*
 * Line-at-a-time REPL over a stdin that epoll cannot watch: a regular file,
 * /dev/null, anything uv_guess_handle() reports as UV_FILE. uv_pipe_open()
 * takes such a descriptor, then libuv aborts the process when the kernel
 * refuses to poll it. Read raw, run the loop only during a turn.
 */
static void
run_stdin_batch(struct cli_state *state, uv_loop_t *loop)
{
	state->batch = 1;

	while (
	    stdin_getline(state->prompt_line, sizeof(state->prompt_line)) > 0) {
		size_t n = strcspn(state->prompt_line, "\r\n");

		/* Longer than the buffer: submit what fits and drop the
		 * rest of the line, as the streaming path does. */
		if (state->prompt_line[n] == '\0') {
			int c;
			while ((c = stdin_getc()) >= 0 && c != '\n')
				;
		}
		state->prompt_line[n] = '\0';

		if (state->prompt_line[0] == '\0')
			continue;
		if (strcmp(state->prompt_line, "quit") == 0 ||
		    strcmp(state->prompt_line, "exit") == 0)
			break;

		state->turn_done = 0;
		if (clm_agent_submit(state->fa.agent, state->prompt_line) < 0) {
			clm_dprintf(STDERR_FILENO, "error: %s\n",
			    clm_agent_get_last_error(state->fa.agent));
			continue;
		}
		while (!state->turn_done)
			uv_run(loop, UV_RUN_ONCE);
	}

	clm_dprintf(STDOUT_FILENO, "\n");
}

static void
on_stop_signal(uv_signal_t *handle, int signum)
{
	struct cli_state *state = (struct cli_state *)handle->data;

	clm_dprintf(STDERR_FILENO, "clm: signal %d, stopping\n", signum);
	state->stopping = 1;
	uv_stop(state->loop);
}

static void
on_stdin_close(uv_handle_t *handle)
{
	struct cli_state *state = (struct cli_state *)handle->data;
	uv_stop(state->loop);
}

static bool
agent_running(struct clm_agent *agent)
{
	enum clm_agent_state st = clm_agent_get_state(agent);

	return st == CLM_STATE_THINKING || st == CLM_STATE_CALLING_TOOL ||
	    st == CLM_STATE_RATE_LIMITED;
}

/*
 * Submit the next queued line of piped stdin if the agent is idle. At EOF,
 * a last line without a newline counts. Once the queue is empty at EOF and
 * no turn runs, close stdin, which stops the loop.
 */
static void
pump_stdin(struct cli_state *state)
{
	uv_handle_t *in = (uv_handle_t *)&state->stdin_pipe;

	while (!uv_is_closing(in) && !agent_running(state->fa.agent)) {
		char *nl = state->inlen > 0
		    ? memchr(state->inbuf, '\n', state->inlen)
		    : NULL;
		size_t len, used;

		if (nl != NULL) {
			len = (size_t)(nl - state->inbuf);
			used = len + 1;
		} else if (state->in_eof) {
			len = used = state->inlen;
		} else {
			return;
		}
		if (used == 0) {
			clm_dprintf(STDOUT_FILENO, "\n");
			uv_close(in, on_stdin_close);
			return;
		}
		if (len > 0 && state->inbuf[len - 1] == '\r')
			len--;
		state->inbuf[len] = '\0';

		if (strcmp(state->inbuf, "quit") == 0 ||
		    strcmp(state->inbuf, "exit") == 0) {
			state->inlen = 0;
			state->in_eof = 1;
			continue;
		}
		if (len > 0 &&
		    clm_agent_submit(state->fa.agent, state->inbuf) < 0)
			clm_dprintf(STDERR_FILENO, "error: %s\n",
			    clm_agent_get_last_error(state->fa.agent));
		memmove(state->inbuf, state->inbuf + used, state->inlen - used);
		state->inlen -= used;
	}
}

static void
on_pump_timer(uv_timer_t *t)
{
	pump_stdin((struct cli_state *)t->data);
}

static void
on_stdin_read(uv_stream_t *stream, ssize_t n_read, const uv_buf_t *buf)
{
	struct cli_state *state = (struct cli_state *)stream->data;

	if (n_read == UV_EOF) {
		state->in_eof = 1;
	} else if (n_read < 0) {
		clm_dprintf(
		    STDERR_FILENO, "read error: %s\n", uv_err_name(n_read));
		state->in_eof = 1;
	} else if (n_read > 0) {
		size_t need = state->inlen + (size_t)n_read + 1;

		if (need > state->incap) {
			size_t cap = state->incap ? state->incap : 4096;
			char *p;

			while (cap < need)
				cap *= 2;
			p = realloc(state->inbuf, cap);
			if (p == NULL) {
				clm_dprintf(
				    STDERR_FILENO, "error: out of memory\n");
				free(buf->base);
				uv_close((uv_handle_t *)stream, on_stdin_close);
				return;
			}
			state->inbuf = p;
			state->incap = cap;
		}
		memcpy(state->inbuf + state->inlen, buf->base, (size_t)n_read);
		state->inlen += (size_t)n_read;
	}
	free(buf->base);
	if (state->in_eof)
		uv_read_stop(stream);
	pump_stdin(state);
}

/* Writes content to path unless it already exists. Returns 0 if written,
 * 1 if it already existed (left untouched), or -errno on failure. */
static int
write_new_file(const char *path, const char *content, mode_t mode)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
	if (fd < 0)
		return errno == EEXIST ? 1 : -errno;

	size_t len = strlen(content);
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, content + off, len - off);
		if (n < 0) {
			int err = -errno;
			close(fd);
			(void)unlink(path);
			return err;
		}
		off += (size_t)n;
	}
	close(fd);
	return 0;
}

/*
 * --resume with no id: print a numbered listing of saved sessions and read
 * a choice from stdin. Returns a malloc'd session id, or NULL (no sessions,
 * bad choice, or EOF).
 */
/*
 * Expand a fragment of a session id into the full one. Matches any session
 * whose id contains the fragment, so the 8-hex tail shown in the status bar
 * is enough. Returns NULL (after reporting) when nothing or more than one
 * session matches.
 */
/* Drop scratch directories whose session log no longer exists, and any
 * left behind past the retention window. */

static char *
resolve_session_prefix(const char *frag)
{
	struct clm_session_info *infos = NULL;
	size_t n = 0, i, hits = 0;
	char *match = NULL;

	if (frag == NULL || clm_session_list(NULL, &infos, &n) != 0)
		return NULL;
	for (i = 0; i < n; i++) {
		if (strstr(infos[i].id, frag) == NULL)
			continue;
		hits++;
		if (hits == 1)
			match = strdup(infos[i].id);
	}
	if (hits > 1) {
		clm_dprintf(STDERR_FILENO, "error: %s matches %zu sessions:\n",
		    frag, hits);
		for (i = 0; i < n; i++)
			if (strstr(infos[i].id, frag) != NULL)
				clm_dprintf(
				    STDERR_FILENO, "  %s\n", infos[i].id);
		free(match);
		match = NULL;
	} else if (hits == 0) {
		clm_dprintf(
		    STDERR_FILENO, "error: no session matching %s\n", frag);
	}
	clm_session_list_free(infos, n);
	return match;
}

/* The terminal size on stdout, or 24x80 when it is unknown. */
static void
term_size(int *rows, int *cols)
{
	struct winsize ws;

	*rows = 24;
	*cols = 80;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
		if (ws.ws_row > 0)
			*rows = ws.ws_row;
		if (ws.ws_col > 0)
			*cols = ws.ws_col;
	}
}

/*
 * Print s and a newline, cut to at most max bytes. A UTF-8 byte is at most
 * one cell, so the line fits in max cells. Do not cut inside a sequence.
 */
static void
print_cut(const char *s, size_t max)
{
	size_t len = strlen(s);

	if (len > max) {
		len = max;
		while (len > 0 && ((unsigned char)s[len] & 0xc0) == 0x80)
			len--;
	}
	clm_dprintf(STDOUT_FILENO, "%.*s\n", (int)len, s);
}

/* Print one picker entry in two lines, each cut to cols. */
static void
print_session_entry(size_t i, const struct clm_session_info *info, int cols)
{
	char when[32] = "?", head[256];
	time_t created = (time_t)info->created;
	struct tm tm;

	if (created > 0 && localtime_r(&created, &tm) != NULL)
		(void)strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
	(void)snprintf(head, sizeof(head), "%3zu) %s  %s  %s", i + 1, info->id,
	    when, info->model != NULL ? info->model : "");
	print_cut(head, (size_t)cols);
	clm_dprintf(STDOUT_FILENO, "     ");
	print_cut(info->first_user != NULL ? info->first_user : "(empty)",
	    cols > 6 ? (size_t)cols - 6 : 1);
}

/* True when pat, ignoring case, is in the entry's id, model or snippet. */
static bool
session_matches(const struct clm_session_info *info, const char *pat)
{
	return strcasestr(info->id, pat) != NULL ||
	    (info->model != NULL && strcasestr(info->model, pat) != NULL) ||
	    (info->first_user != NULL &&
	        strcasestr(info->first_user, pat) != NULL);
}

/*
 * Ask the user to pick a saved session, newest first. The list shows one
 * screen at a time: Enter shows the next screen, /TEXT shows only the
 * sessions that contain TEXT, a lone / shows all again, and q quits. A
 * number picks any session, also one not shown.
 */
static char *
pick_session(void)
{
	struct clm_session_info *infos = NULL;
	autofree size_t *view = NULL;
	size_t n = 0, vn, start = 0, end = 0, page, i, m;
	char line[256], *endp, *id = NULL;
	unsigned long choice;
	int rows, cols, r;

	r = clm_session_list(NULL, &infos, &n);
	if (r < 0) {
		clm_dprintf(STDERR_FILENO, "error: listing sessions: %s\n",
		    strerror(-r));
		return NULL;
	}
	if (n == 0) {
		clm_dprintf(STDERR_FILENO, "no saved sessions\n");
		return NULL;
	}
	/* view holds the indexes into infos that the list shows. */
	view = calloc(n, sizeof(*view));
	if (view == NULL) {
		clm_session_list_free(infos, n);
		return NULL;
	}
	for (i = 0; i < n; i++)
		view[i] = i;
	vn = n;

	for (;;) {
		if (start == end) {
			/* Two lines per entry, one line for the prompt. */
			term_size(&rows, &cols);
			page = rows > 3 ? (size_t)(rows - 1) / 2 : 1;
			end = start + page < vn ? start + page : vn;
			for (i = start; i < end; i++)
				print_session_entry(
				    view[i], &infos[view[i]], cols);
		}
		clm_dprintf(STDOUT_FILENO,
		    "resume which session? [1-%zu, %s/text to search, "
		    "q to quit] ",
		    n, end < vn ? "Enter for more, " : "");

		if (stdin_getline(line, sizeof(line)) == 0)
			break;
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '\0') {
			if (end == vn)
				break;
			start = end;
			continue;
		}
		if (strcmp(line, "q") == 0)
			break;
		if (line[0] == '/') {
			for (i = 0, m = 0; i < n; i++)
				if (session_matches(&infos[i], line + 1))
					m++;
			if (m == 0) {
				clm_dprintf(STDERR_FILENO,
				    "no session matches %s\n", line + 1);
				continue;
			}
			for (i = 0, m = 0; i < n; i++)
				if (session_matches(&infos[i], line + 1))
					view[m++] = i;
			vn = m;
			start = end = 0;
			continue;
		}
		errno = 0;
		choice = strtoul(line, &endp, 10);
		if (errno == 0 && endp != line && *endp == '\0' &&
		    choice >= 1 && choice <= n) {
			id = strdup(infos[choice - 1].id);
			break;
		}
		clm_dprintf(STDERR_FILENO, "no such session\n");
	}
	clm_session_list_free(infos, n);
	return id;
}

/* The agent profile and last model a saved session ran under, malloc'd,
 * or NULL. A model record updates meta while loading, so these name the
 * last model used rather than the one the session started with. */
static void
session_settings(const char *id, char **agent, char **model, char **provider)
{
	struct clm_history h;
	cJSON *meta = NULL;
	const char *s;

	*agent = NULL;
	*model = NULL;
	*provider = NULL;
	clm_history_init(&h);
	if (clm_session_load(NULL, id, &h, &meta) == 0) {
		s = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(meta, "agent"));
		if (s != NULL)
			*agent = strdup(s);
		s = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(meta, "model"));
		if (s != NULL)
			*model = strdup(s);
		s = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(meta, "provider"));
		if (s != NULL)
			*provider = strdup(s);
	}
	cJSON_Delete(meta);
	clm_history_free(&h);
}

/*
 * Turn a --resume argument into a full session id: pick from a list when
 * there is none, else expand a fragment. Returns 0, or -1 after it tells
 * the user why.
 */
static int
resume_resolve(const char **resume_id, char **ret_picked)
{
	struct clm_history h;
	int r;

	*ret_picked = NULL;
	if (*resume_id == NULL) {
		*ret_picked = pick_session();
		if (*ret_picked == NULL)
			return -1;
		*resume_id = *ret_picked;
		return 0;
	}
	clm_history_init(&h);
	r = clm_session_load(NULL, *resume_id, &h, NULL);
	clm_history_free(&h);
	if (r == 0)
		return 0;
	*ret_picked = resolve_session_prefix(*resume_id);
	if (*ret_picked == NULL)
		return -1;
	*resume_id = *ret_picked;
	return 0;
}

#ifdef CLM_OAUTH
/* Read the whole of stdin, trim surrounding whitespace. Returns a malloc'd
 * NUL-terminated string, or NULL on error/empty. */
static char *
oauth_read_stdin(void)
{
	char buf[512];
	size_t len = 0;
	size_t cap = 0;
	char *all = NULL;
	ssize_t r;

	for (;;) {
		r = read(STDIN_FILENO, buf, sizeof(buf));
		if (r < 0)
			break;
		if (r == 0)
			break;
		if (len + (size_t)r + 1 > cap) {
			size_t ncap = cap ? cap * 2 : 8192;
			char *np = realloc(all, ncap);
			if (np == NULL) {
				free(all);
				return NULL;
			}
			all = np;
			cap = ncap;
		}
		memcpy(all + len, buf, (size_t)r);
		len += (size_t)r;
		all[len] = '\0';
	}
	if (all == NULL)
		return NULL;
	/* trim leading space */
	{
		char *p = all;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			p++;
		if (p != all)
			memmove(all, p, strlen(p) + 1);
	}
	/* trim trailing space */
	{
		size_t l = strlen(all);
		while (l > 0 &&
		    (all[l - 1] == ' ' || all[l - 1] == '\t' ||
		        all[l - 1] == '\r' || all[l - 1] == '\n'))
			all[--l] = '\0';
	}
	if (all[0] == '\0') {
		free(all);
		return NULL;
	}
	return all;
}

/* `clm oauth login`: print the authorize URL, read the pasted code, and
 * exchange it for tokens stored in clm's own store. */
static int
run_oauth_login(void)
{
	char verifier[128], challenge[64], state[128];
	char encscope[512];
	autofree char *err = NULL;
	autofree char *code = NULL;
	autofree char *path = NULL;
	int rc;

	if (clm_oauth_pkce(verifier, sizeof(verifier), challenge,
	        sizeof(challenge)) != 0 ||
	    clm_oauth_pkce(state, sizeof(state), NULL, 0) != 0) {
		clm_dprintf(STDERR_FILENO, "oauth: failed to generate PKCE\n");
		return 1;
	}

	(void)clm_url_escape(
	    CLM_ANTHROPIC_OAUTH_SCOPE, encscope, sizeof(encscope));

	clm_dprintf(STDOUT_FILENO,
	    "\n"
	    "  Claude subscription login\n"
	    "\n"
	    "  Open the URL below in your browser and sign in. After you\n"
	    "  authorize, the page shows a code -- paste it here.\n"
	    "\n"
	    "  https://claude.com/cai/oauth/authorize?code=true"
	    "&client_id=%s"
	    "&response_type=code"
	    "&redirect_uri=%s"
	    "&scope=%s"
	    "&code_challenge=%s"
	    "&code_challenge_method=S256"
	    "&state=%s\n"
	    "\n"
	    "  Paste code here: ",
	    CLM_ANTHROPIC_OAUTH_CLIENT_ID,
	    "https%3A%2F%2Fplatform.claude.com%2Foauth%2Fcode%2Fcallback",
	    encscope, challenge, state);

	code = oauth_read_stdin();
	if (code == NULL) {
		clm_dprintf(STDERR_FILENO, "\noauth: no code received\n");
		return 1;
	}

	/* The site presents "code#state". Split on the first '#': the part
	 * before it is the authorization code; the part after is the OAuth
	 * state, which must match what we put in the authorize URL. */
	{
		char *frag = strchr(code, '#');

		if (frag != NULL) {
			*frag = '\0';
			frag++;
			if (*frag != '\0' && strcmp(frag, state) != 0) {
				clm_dprintf(STDERR_FILENO,
				    "\noauth: state mismatch; re-run "
				    "`clm oauth login`\n");
				return 1;
			}
		}
	}

	path = xdg_config_path("clm/oauth-anthropic.json");
	if (path == NULL) {
		clm_dprintf(STDERR_FILENO,
		    "\noauth: no config dir ($XDG_CONFIG_HOME or $HOME)\n");
		return 1;
	}

	rc = clm_oauth_exchange_and_save(path, code, verifier, state, &err);
	if (rc != 0) {
		clm_dprintf(STDERR_FILENO,
		    "\noauth: token exchange failed (%s)\n",
		    err != NULL ? err : "unknown error");
		return 1;
	}

	clm_dprintf(STDOUT_FILENO,
	    "\n"
	    "  Stored subscription tokens in %s\n"
	    "  (access + refresh token saved; clm will refresh them)\n",
	    path);
	return 0;
}
#endif /* CLM_OAUTH */

/* `clm setup`: writes a starter config.lua and secrets.lua, and seeds the
 * builtin plugins, without silently doing any of that on a normal run.
 * Safe to re-run: never overwrites a config, secrets, or plugin file
 * that's already there. */
static int
run_setup(void)
{
	autofree char *cfg_path = xdg_config_path("clm/config.lua");
	autofree char *secrets_path = xdg_config_path("clm/secrets.lua");
	autofree char *agents_dir = xdg_config_path("clm/agents");
	autofree char *plugins_dir = xdg_config_path("clm/plugins");

	if (cfg_path == NULL || secrets_path == NULL || agents_dir == NULL ||
	    plugins_dir == NULL) {
		clm_dprintf(STDERR_FILENO,
		    "setup: could not determine config path "
		    "($XDG_CONFIG_HOME or $HOME not set)\n");
		return 1;
	}

	/* Also creates the parent clm/ dir. */
	int sr = clm_seed_default_plugins(plugins_dir);
	if (sr < 0) {
		clm_dprintf(STDERR_FILENO, "setup: seeding %s: %s\n",
		    plugins_dir, strerror(-sr));
		return 1;
	}
	clm_dprintf(STDOUT_FILENO, "plugins in %s\n", plugins_dir);

	if (mkdir(agents_dir, 0755) != 0 && errno != EEXIST) {
		clm_dprintf(STDERR_FILENO, "setup: mkdir %s: %s\n", agents_dir,
		    strerror(errno));
		return 1;
	}
	clm_dprintf(STDOUT_FILENO, "agent profiles in %s\n", agents_dir);

	/* 0600: secrets.lua holds API keys, unlike config.lua. */
	int xr = write_new_file(
	    secrets_path, (const char *)secrets_lua_tpl_data, 0600);
	if (xr < 0) {
		clm_dprintf(STDERR_FILENO, "setup: writing %s: %s\n",
		    secrets_path, strerror(-xr));
		return 1;
	}
	clm_dprintf(STDOUT_FILENO, "%s %s\n",
	    xr == 1 ? "kept existing" : "wrote", secrets_path);

	int cr =
	    write_new_file(cfg_path, (const char *)config_lua_tpl_data, 0644);
	if (cr < 0) {
		clm_dprintf(STDERR_FILENO, "setup: writing %s: %s\n", cfg_path,
		    strerror(-cr));
		return 1;
	}
	clm_dprintf(STDOUT_FILENO, "%s %s\n",
	    cr == 1 ? "kept existing" : "wrote", cfg_path);
	return 0;
}

static int
cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The provider kind as the agent reads it: unset means openai. */
static const char *
models_kind(struct clm_lua_cfg *lcfg, const char *spec)
{
	char prov[128];
	size_t n = strcspn(spec, "/");
	const char *kind;

	if (n >= sizeof(prov))
		return "openai";
	memcpy(prov, spec, n);
	prov[n] = '\0';
	kind = clm_lua_cfg_provider_str(lcfg, prov, "kind");
	return kind != NULL ? kind : "openai";
}

/* One provider's GET /models, for `clm models --remote`. */
struct models_probe {
	const char *provider; /* borrowed from the provider list */
	struct clm_front_conn conn;
	struct clm_agent *agent;
	char **ids; /* "provider/id", owned */
	size_t nids;
	char *err;
	bool done;
};

static void
models_probe_ok(char **ids, void *user)
{
	struct models_probe *p = user;
	size_t n = 0;

	while (ids != NULL && ids[n] != NULL)
		n++;
	p->ids = calloc(n + 1, sizeof(*p->ids));
	if (p->ids == NULL)
		p->err = strdup("out of memory");
	for (size_t i = 0; p->ids != NULL && i < n; i++) {
		if (asprintf(&p->ids[p->nids], "%s/%s", p->provider, ids[i]) >=
		    0)
			p->nids++;
		else
			p->ids[p->nids] = NULL;
	}
	p->done = true;
}

static void
models_probe_fail(const char *msg, void *user)
{
	struct models_probe *p = user;

	p->err = strdup(msg != NULL ? msg : "the request failed");
	p->done = true;
}

static size_t
models_pending(const struct models_probe *p, size_t n)
{
	size_t left = 0;

	for (size_t i = 0; i < n; i++)
		left += !p[i].done;
	return left;
}

/*
 * Ask the server of each provider in provs for its models, all at once.
 * Returns the "provider/id" list, or NULL when there are none. Each provider
 * that fails gets a line on stderr and counts in *nfail.
 */
static char **
models_remote(
    struct clm_lua_cfg *lcfg, char **provs, size_t nprov, size_t *nfail)
{
	struct models_probe *p = calloc(nprov + 1, sizeof(*p));
	const struct clm_callbacks cb = {0};
	struct clm_host *host = NULL;
	uv_loop_t loop;
	char **out = NULL;
	size_t total = 0, k = 0;

	*nfail = nprov;
	if (p == NULL || uv_loop_init(&loop) != 0) {
		free(p);
		return NULL;
	}
	if (clm_host_uv_new(&loop, &host) < 0) {
		free(p);
		(void)uv_loop_close(&loop);
		return NULL;
	}
	for (size_t i = 0; i < nprov; i++) {
		p[i].provider = provs[i];
		if (clm_front_conn_resolve(
		        lcfg, provs[i], NULL, NULL, &p[i].conn) < 0 ||
		    !p[i].conn.found)
			p[i].err = strdup("no url in config.lua");
		else if (clm_agent_new(&p[i].conn.cfg, host, &cb, NULL,
		             &p[i].agent) < 0 ||
		    clm_agent_list_models(p[i].agent, models_probe_ok,
		        models_probe_fail, &p[i]) < 0)
			p[i].err = strdup("cannot start the request");
		if (p[i].err != NULL)
			p[i].done = true;
	}
	while (models_pending(p, nprov) > 0 && uv_run(&loop, UV_RUN_ONCE) != 0)
		;

	*nfail = 0;
	for (size_t i = 0; i < nprov; i++) {
		if (!p[i].done)
			p[i].err = strdup("no answer");
		if (p[i].err != NULL || !p[i].done) {
			clm_dprintf(STDERR_FILENO, "models: %s: %s\n",
			    p[i].provider,
			    p[i].err != NULL ? p[i].err : "no answer");
			(*nfail)++;
		}
		total += p[i].nids;
	}
	if (total > 0)
		out = calloc(total + 1, sizeof(*out));
	for (size_t i = 0; i < nprov; i++) {
		for (size_t j = 0; j < p[i].nids; j++) {
			if (out != NULL)
				out[k++] = p[i].ids[j];
			else
				free(p[i].ids[j]);
		}
		free(p[i].ids);
		free(p[i].err);
		if (p[i].agent != NULL)
			clm_agent_free(p[i].agent);
	}
	free(p);
	clm_host_uv_free(host);
	(void)clm_drain_loop(&loop);
	return out;
}

/* Keep the entries of names whose provider is in want; NULL want keeps all.
 * Frees what it drops. Returns the new count. */
static size_t
models_filter(char **names, size_t n, char **want, size_t nwant)
{
	size_t k = 0;

	for (size_t i = 0; i < n; i++) {
		size_t pl = strcspn(names[i], "/");
		bool keep = nwant == 0;

		for (size_t j = 0; !keep && j < nwant; j++)
			keep = strlen(want[j]) == pl &&
			    strncmp(want[j], names[i], pl) == 0;
		if (keep)
			names[k++] = names[i];
		else
			free(names[i]);
	}
	if (names != NULL)
		names[k] = NULL;
	return k;
}

/*
 * `clm models [--remote] [--json] [PROVIDER...]`: the provider/model entries
 * of config.lua, or with --remote the models each provider's server lists.
 * Sorted; the default model has a star.
 */
static int
run_models(int argc, char *argv[])
{
	autofree char *cpath = xdg_config_path("clm/config.lua");
	autofree char *err = NULL;
	struct clm_lua_cfg *lcfg;
	autofreev char **names = NULL;
	autofreev char **provs = NULL;
	char **want = argv + 2;
	const char *def;
	bool json = false, remote = false;
	size_t n = 0, nwant = 0, nprov = 0, nfail = 0, width = 0;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--json") == 0)
			json = true;
		else if (strcmp(argv[i], "--remote") == 0)
			remote = true;
		else if (argv[i][0] == '-') {
			clm_dprintf(STDERR_FILENO,
			    "usage: %s models [--remote] [--json] "
			    "[PROVIDER...]\n",
			    argv[0]);
			return 2;
		} else
			want[nwant++] = argv[i];
	}
	if (cpath == NULL)
		return 1;
	lcfg = clm_lua_cfg_load(cpath, &err);
	if (lcfg == NULL) {
		if (err != NULL)
			clm_dprintf(STDERR_FILENO,
			    "models: config.lua failed to load: %s\n", err);
		else
			clm_dprintf(STDERR_FILENO, "models: no %s\n", cpath);
		return 1;
	}
	for (size_t i = 0; i < nwant; i++) {
		if (clm_lua_cfg_provider_str(lcfg, want[i], "url") == NULL) {
			clm_dprintf(STDERR_FILENO,
			    "models: no provider %s in config.lua\n", want[i]);
			clm_lua_cfg_free(lcfg);
			return 1;
		}
	}
	if (remote) {
		provs = clm_lua_cfg_list_names(lcfg, "providers");
		while (provs != NULL && provs[nprov] != NULL)
			nprov++;
		nprov = models_filter(provs, nprov, want, nwant);
		if (nprov > 0)
			qsort(provs, nprov, sizeof(*provs), cmp_str);
		names = models_remote(lcfg, provs, nprov, &nfail);
	} else {
		names = clm_lua_cfg_list_names(lcfg, "models");
	}
	while (names != NULL && names[n] != NULL)
		n++;
	n = models_filter(names, n, want, nwant);
	for (size_t i = 0; i < n; i++)
		if (strlen(names[i]) > width)
			width = strlen(names[i]);
	if (n > 0)
		qsort(names, n, sizeof(*names), cmp_str);
	def = clm_lua_cfg_get_str(lcfg, "model");

	if (json) {
		json_cleanup cJSON *arr = cJSON_CreateArray();
		autofree char *text = NULL;

		for (size_t i = 0; arr != NULL && i < n; i++) {
			cJSON *o = cJSON_CreateObject();
			size_t pl = strcspn(names[i], "/");

			if (o == NULL)
				break;
			cJSON_AddItemToArray(arr, o);
			cJSON_AddStringToObject(o, "name", names[i]);
			cJSON_AddStringToObject(o, "model", names[i] + pl + 1);
			names[i][pl] = '\0';
			cJSON_AddStringToObject(o, "provider", names[i]);
			names[i][pl] = '/';
			cJSON_AddStringToObject(
			    o, "kind", models_kind(lcfg, names[i]));
			cJSON_AddBoolToObject(o, "default",
			    def != NULL && strcmp(def, names[i]) == 0);
		}
		text = arr != NULL ? cJSON_PrintUnformatted(arr) : NULL;
		if (text != NULL)
			clm_dprintf(STDOUT_FILENO, "%s\n", text);
		clm_lua_cfg_free(lcfg);
		return text != NULL && nfail == 0 ? 0 : 1;
	}
	if (n == 0 && nfail == 0)
		clm_dprintf(STDOUT_FILENO, "no models\n");
	for (size_t i = 0; i < n; i++)
		clm_dprintf(STDOUT_FILENO, "%c %-*s  %s\n",
		    def != NULL && strcmp(def, names[i]) == 0 ? '*' : ' ',
		    (int)width, names[i], models_kind(lcfg, names[i]));
	clm_lua_cfg_free(lcfg);
	return nfail == 0 ? 0 : 1;
}

/* `clm peer list [--json]`: the running clm agents of this user. */
static int
run_peer_list(int argc, char *argv[])
{
	autofree char *text = clm_peer_list();
	json_cleanup cJSON *peers = NULL;
	time_t now = time(NULL);
	cJSON *e;

	if (text == NULL) {
		clm_dprintf(STDERR_FILENO,
		    "peer list: cannot read the peer directory\n");
		return 1;
	}
	if (argc >= 3 && strcmp(argv[2], "--json") == 0) {
		clm_dprintf(STDOUT_FILENO, "%s\n", text);
		return 0;
	}
	peers = cJSON_Parse(text);
	if (cJSON_GetArraySize(peers) == 0) {
		clm_dprintf(STDOUT_FILENO, "no clm agents are running\n");
		return 0;
	}
	cJSON_ArrayForEach(e, peers)
	{
		const char *id = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "short"));
		const char *name = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "name"));
		const char *model = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "model"));
		const char *kind = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "kind"));
		const char *cwd = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "cwd"));
		cJSON *started = cJSON_GetObjectItemCaseSensitive(e, "started");
		long mins = cJSON_IsNumber(started)
		    ? (long)(now - (time_t)cJSON_GetNumberValue(started)) / 60
		    : -1;

		clm_dprintf(STDOUT_FILENO, "%-8s  %-12s  %-24s  %5ldm  %s\n",
		    id ? id : "?", name ? name : "?",
		    kind != NULL ? kind
		        : model  ? model
		                 : "?",
		    mins, cwd ? cwd : "?");
	}
	return 0;
}

/* Set by SIGINT and SIGTERM while a peer command waits. */
static volatile sig_atomic_t peer_stop;

static void
peer_on_signal(int sig)
{
	(void)sig;
	peer_stop = 1;
}

/* Let SIGINT and SIGTERM interrupt a blocking wait, so it can clean up. */
static void
peer_catch_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = peer_on_signal;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)sigaction(SIGTERM, &sa, NULL);
}

/*
 * Parse a seconds argument into milliseconds for clm_peer_listen_next:
 * 0 means wait forever. Returns false if it is not a whole number.
 */
static bool
peer_parse_secs(const char *s, int *ms)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < 0)
		return false;
	*ms = v == 0 ? -1 : v > INT_MAX / 1000 ? INT_MAX : (int)v * 1000;
	return true;
}

/* Take "--opt VALUE" or "--opt=VALUE" at argv[*i]; NULL if not opt. */
static const char *
peer_opt(int argc, char *argv[], int *i, const char *opt)
{
	size_t n = strlen(opt);

	if (strncmp(argv[*i], opt, n) != 0)
		return NULL;
	if (argv[*i][n] == '=')
		return argv[*i] + n + 1;
	if (argv[*i][n] != '\0' || *i + 1 >= argc)
		return NULL;
	return argv[++*i];
}

/* True if a live listener or session has the id `id`. */
static bool
peer_listening(const char *id)
{
	autofree char *text = clm_peer_list();
	json_cleanup cJSON *peers = text != NULL ? cJSON_Parse(text) : NULL;
	cJSON *e;

	cJSON_ArrayForEach(e, peers)
	{
		const char *pid = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "id"));

		if (pid != NULL && strcmp(pid, id) == 0)
			return true;
	}
	return false;
}

/* Read the message text from argv[first..] or, with none or "-", stdin. */
static char *
peer_read_text(int argc, char *argv[], int first)
{
	enum { TEXT_MAX = 8192 + 2 };
	char *text = malloc(TEXT_MAX);
	size_t len = 0;

	if (text == NULL)
		return NULL;
	if (first == argc ||
	    (first + 1 == argc && strcmp(argv[first], "-") == 0)) {
		while (len < TEXT_MAX - 1) {
			ssize_t rd =
			    read(STDIN_FILENO, text + len, TEXT_MAX - 1 - len);
			if (rd < 0 && errno == EINTR)
				continue;
			if (rd <= 0)
				break;
			len += (size_t)rd;
		}
		if (len == TEXT_MAX - 1) {
			clm_dprintf(
			    STDERR_FILENO, "peer send: message too long\n");
			free(text);
			return NULL;
		}
	} else {
		for (int i = first; i < argc; i++) {
			int n = snprintf(text + len, TEXT_MAX - len, "%s%s",
			    i > first ? " " : "", argv[i]);

			if (n < 0 || (size_t)n >= TEXT_MAX - len) {
				clm_dprintf(STDERR_FILENO,
				    "peer send: message too long\n");
				free(text);
				return NULL;
			}
			len += (size_t)n;
		}
	}
	if (len >= TEXT_MAX) /* unreachable; the loops cap at -1 */
		len = TEXT_MAX - 1;
	text[len] = '\0';
	while (len > 0 && text[len - 1] == '\n')
		text[--len] = '\0';
	return text;
}

/*
 * `clm peer send [--from ID | --wait SECS] TARGET [TEXT...]`: one message
 * to a running agent. Without TEXT, or with "-", the message is stdin.
 */
static int
run_peer_send(int argc, char *argv[])
{
	autofree char *text = NULL;
	autofree char *reply = NULL;
	char from_name[160];
	char to[64], err[128];
	const char *user = getenv("USER");
	const char *from = NULL, *target;
	int wait_ms = 0, i, r;
	bool wait = false;

	for (i = 2; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
		const char *v;

		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		}
		if ((v = peer_opt(argc, argv, &i, "--from")) != NULL) {
			from = v;
		} else if ((v = peer_opt(argc, argv, &i, "--wait")) != NULL) {
			if (!peer_parse_secs(v, &wait_ms)) {
				clm_dprintf(STDERR_FILENO,
				    "peer send: --wait takes seconds\n");
				return 2;
			}
			wait = true;
		} else {
			clm_dprintf(STDERR_FILENO,
			    "peer send: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	if (i >= argc || (from != NULL && wait)) {
		clm_dprintf(STDERR_FILENO,
		    "usage: clm peer send [--from ID | --wait SECS] TARGET "
		    "[TEXT... | -]\n");
		return 2;
	}
	target = argv[i];
	text = peer_read_text(argc, argv, i + 1);
	if (text == NULL)
		return 1;
	if (text[0] == '\0') {
		clm_dprintf(STDERR_FILENO, "peer send: empty message\n");
		return 2;
	}
	if (from != NULL && !peer_listening(from)) {
		clm_dprintf(STDERR_FILENO,
		    "peer send: nothing listens on %s; start clm peer listen "
		    "--name %s first\n",
		    from, from);
		return 1;
	}

	if (wait) {
		(void)snprintf(from_name, sizeof(from_name),
		    "%s on the command line", user != NULL ? user : "a user");
		peer_catch_signals();
		r = clm_peer_request(target, from_name, text, wait_ms, &reply,
		    to, sizeof(to), err, sizeof(err));
	} else if (from != NULL) {
		(void)snprintf(from_name, sizeof(from_name),
		    "%s on the command line, who reads replies to %s",
		    user != NULL ? user : "a user", from);
		r = clm_peer_send(target, from, from_name, text, to, sizeof(to),
		    err, sizeof(err));
	} else {
		/* The command line cannot take a reply, so the name says so. */
		(void)snprintf(from_name, sizeof(from_name),
		    "%s on the command line, who cannot receive replies",
		    user != NULL ? user : "a user");
		r = clm_peer_send(target, CLM_PEER_CLI_ID, from_name, text, to,
		    sizeof(to), err, sizeof(err));
	}
	if (r == -ENOENT) {
		clm_dprintf(STDERR_FILENO,
		    "peer send: no running agent matches %s\n", target);
		return 1;
	}
	if (r == -EEXIST) {
		clm_dprintf(STDERR_FILENO,
		    "peer send: %s matches more than one agent; see clm peer "
		    "list\n",
		    target);
		return 1;
	}
	if (r == -ETIMEDOUT && wait) {
		clm_dprintf(STDERR_FILENO, "peer send: no reply from %s\n", to);
		return 3;
	}
	if (r == -EINTR && wait)
		return 1;
	if (r < 0) {
		clm_dprintf(STDERR_FILENO, "peer send: %s\n",
		    err[0] != '\0' ? err : strerror(-r));
		return 1;
	}
	if (wait)
		clm_dprintf(STDOUT_FILENO, "%s\n", reply);
	else if (r > 0)
		clm_dprintf(STDOUT_FILENO,
		    "sent to %s; it is busy and has not answered yet\n", to);
	else
		clm_dprintf(STDOUT_FILENO, "delivered to %s\n", to);
	return 0;
}

/*
 * `clm peer listen --name ID [--timeout SECS] [--count N] [--json]`: print
 * the messages sent to ID until the count or the timeout is reached.
 */
static int
run_peer_listen(int argc, char *argv[])
{
	struct clm_peer_listener *l = NULL;
	const char *name = NULL;
	int timeout_ms = -1, i, r = 0;
	long count = 0, got = 0;
	long long deadline = 0;
	bool json = false;

	for (i = 2; i < argc; i++) {
		const char *v;

		if (strcmp(argv[i], "--json") == 0) {
			json = true;
		} else if ((v = peer_opt(argc, argv, &i, "--name")) != NULL) {
			name = v;
		} else if ((v = peer_opt(argc, argv, &i, "--timeout")) !=
		    NULL) {
			if (!peer_parse_secs(v, &timeout_ms)) {
				clm_dprintf(STDERR_FILENO,
				    "peer listen: --timeout takes seconds\n");
				return 2;
			}
		} else if ((v = peer_opt(argc, argv, &i, "--count")) != NULL) {
			char *end;

			count = strtol(v, &end, 10);
			if (end == v || *end != '\0' || count < 0) {
				clm_dprintf(STDERR_FILENO,
				    "peer listen: --count takes a number\n");
				return 2;
			}
		} else {
			clm_dprintf(STDERR_FILENO,
			    "peer listen: unknown argument %s\n", argv[i]);
			return 2;
		}
	}
	if (name == NULL) {
		clm_dprintf(STDERR_FILENO,
		    "usage: clm peer listen --name ID [--timeout SECS] "
		    "[--count N] [--json]\n");
		return 2;
	}
	r = clm_peer_listen_open(name, NULL, &l);
	if (r == -EINVAL) {
		clm_dprintf(STDERR_FILENO,
		    "peer listen: %s is not a valid name; use letters, digits, "
		    "'.', '_' and '-'\n",
		    name);
		return 2;
	}
	if (r < 0) {
		clm_dprintf(STDERR_FILENO, "peer listen: %s: %s\n", name,
		    r == -EADDRINUSE ? "a running agent already uses that name"
		                     : strerror(-r));
		return 1;
	}
	peer_catch_signals();
	clm_dprintf(STDERR_FILENO, "listening as %s\n", name);
	if (timeout_ms >= 0) {
		struct timespec ts;

		(void)clock_gettime(CLOCK_MONOTONIC, &ts);
		deadline = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 +
		    timeout_ms;
	}
	while (!peer_stop && (count == 0 || got < count)) {
		struct clm_peer_msg msg;
		int left = -1;

		if (timeout_ms >= 0) {
			struct timespec ts;
			long long now;

			(void)clock_gettime(CLOCK_MONOTONIC, &ts);
			now =
			    (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
			left = deadline > now ? (int)(deadline - now) : 0;
		}
		r = clm_peer_listen_next(l, left, NULL, &msg);
		if (r < 0)
			break;
		got++;
		if (json) {
			json_cleanup cJSON *o = cJSON_CreateObject();
			autofree char *s = NULL;

			cJSON_AddStringToObject(o, "from", msg.from);
			cJSON_AddStringToObject(o, "from_name", msg.from_name);
			cJSON_AddStringToObject(o, "text", msg.text);
			cJSON_AddBoolToObject(o, "reply", msg.wants_reply);
			s = cJSON_PrintUnformatted(o);
			if (s != NULL)
				clm_dprintf(STDOUT_FILENO, "%s\n", s);
		} else {
			clm_dprintf(STDOUT_FILENO, "from %s (%s):\n%s\n\n",
			    msg.from, msg.from_name, msg.text);
		}
		free(msg.text);
	}
	clm_peer_listen_close(l);
	if (count > 0 && got < count) {
		if (r == -ETIMEDOUT)
			return 3;
		return 1;
	}
	if (r < 0 && r != -ETIMEDOUT && r != -EINTR) {
		clm_dprintf(STDERR_FILENO, "peer listen: %s\n", strerror(-r));
		return 1;
	}
	return 0;
}

static void
peer_usage(int fd)
{
	clm_dprintf(fd,
	    "usage: clm peer list [--json]\n"
	    "       clm peer send [--from ID | --wait SECS] TARGET "
	    "[TEXT... | -]\n"
	    "       clm peer listen --name ID [--timeout SECS] [--count N] "
	    "[--json]\n"
	    "       clm peer -h\n"
	    "  list     show the running clm sessions and listeners of this "
	    "user\n"
	    "  send     deliver one message to the session TARGET names: any\n"
	    "           part of its id, or its whole id or name. Without "
	    "TEXT,\n"
	    "           or with -, the message is read from standard input\n"
	    "    --from ID    sign it as ID, so replies reach clm peer listen\n"
	    "                 --name ID\n"
	    "    --wait SECS  wait for one reply and print it; 0 waits "
	    "forever.\n"
	    "                 Exits 3 if no reply comes in time\n"
	    "  listen   print the messages sent to ID until N arrive or SECS\n"
	    "           pass; 0 or no option means no limit. Exits 3 if fewer\n"
	    "           than N arrive in time\n");
}

/* `clm peer COMMAND ...`: talk to the running clm sessions. */
static int
run_peer(int argc, char *argv[])
{
	const char *cmd = argc >= 3 ? argv[2] : NULL;

	/* The handlers read their arguments from argv[2] on. */
	if (cmd != NULL && strcmp(cmd, "list") == 0)
		return run_peer_list(argc - 1, argv + 1);
	if (cmd != NULL && strcmp(cmd, "send") == 0)
		return run_peer_send(argc - 1, argv + 1);
	if (cmd != NULL && strcmp(cmd, "listen") == 0)
		return run_peer_listen(argc - 1, argv + 1);
	if (cmd != NULL &&
	    (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0)) {
		peer_usage(STDOUT_FILENO);
		return 0;
	}
	if (cmd != NULL)
		clm_dprintf(STDERR_FILENO, "peer: unknown command %s\n", cmd);
	peer_usage(STDERR_FILENO);
	return 2;
}

int
main(int argc, char *argv[])
{
	const char *api_base = NULL;   /* -u: replaces the provider's url */
	const char *model_name = NULL; /* -m/--model: a "provider/model-id"
	                                  spec, or a literal wire id */
	const char *effort = NULL;
	const char *compact_effort = NULL;
	bool allow_all = false;
	bool auto_mode = false;
	char **volatile_tools = NULL;
	const char *provider_name =
	    NULL; /* --provider: a config providers[] name override */
	/* Owned copy of a "provider/model-id" spec's provider half (see
	 * split_provider_model() in model_spec.h). cfg.provider_name may
	 * alias it and cfg is read as late as tui_run(), so it is released
	 * on the way out rather than at any block scope. */
	char *spec_provider = NULL;
	const char *plugin_dir = NULL;
	autofree const char **opt_plugins =
	    NULL; /* -P names, NULL-terminated */
	size_t nopt_plugins = 0;
	const char *agent_name = NULL;
	char *oneshot = NULL;
	char *forever_prompt = NULL;
	char *daemon_prompt = NULL;
	struct clm_session *sess = NULL; /* -r ID, or a new session */
	struct clm_history restore;      /* its log, replayed at start */
	int drepaired = 0;
	int stream = 1;
	int headless = 0;
	/* Serial tool dispatch by default: a model that batches two calls of
	 * one tool races itself. A provider entry can ask for batching back
	 * with disable_parallel_tool_calls = 0. */
	struct clm_cfg cfg = {.disable_parallel_tool_calls = true};
	struct cli_state *state;
	uv_loop_t *loop;
	/* Heap, to keep the frame small. Freed on every way out; cfg points
	 * into conn, which holds the url, provider and model names. */
	autofree struct clm_front_conn *conn = calloc(1, sizeof(*conn));
	autofree struct clm_front_opts *fo = calloc(1, sizeof(*fo));
	const char *spec_model = NULL;
	const char *prov_name = NULL;
	const char *endpoint;
	int opt, r;
	struct clm_lua_cfg *lcfg = NULL;
	autofree char *config_load_err = NULL;

	init_escapes();

	if (argc >= 3 && strcmp(argv[1], "oauth") == 0 &&
	    strcmp(argv[2], "login") == 0) {
#ifdef CLM_OAUTH
		return run_oauth_login();
#else
		clm_dprintf(STDERR_FILENO,
		    "clm: built without OAuth support (reconfigure with "
		    "-Doauth=enabled)\n");
		return 1;
#endif
	}
	if (argc >= 2 && strcmp(argv[1], "setup") == 0)
		return run_setup();
	if (argc >= 2 && strcmp(argv[1], "models") == 0)
		return run_models(argc, argv);
	if (argc >= 2 && strcmp(argv[1], "peer") == 0)
		return run_peer(argc, argv);

	int resume = 0;
	const char *resume_id = NULL;

	autofree char *picked = NULL;
	autofree char *resumed_agent = NULL;
	autofree char *resumed_model = NULL;
	autofree char *resumed_provider = NULL;
	const char *cli_effort = NULL;

	enum { OPT_PROVIDER = 256, OPT_ALLOW_ALL, OPT_AUTO, OPT_EFFORT };
	const struct option opts[] = {
	    {"oneshot", required_argument, NULL, 'o'},
	    {"forever", required_argument, NULL, 'f'},
	    {"url", required_argument, NULL, 'u'},
	    {"model", required_argument, NULL, 'm'},
	    {"provider", required_argument, NULL, OPT_PROVIDER},
	    {"effort", required_argument, NULL, OPT_EFFORT},
	    {"plugins", required_argument, NULL, 'p'},
	    {"plugin", required_argument, NULL, 'P'},
	    {"agent", required_argument, NULL, 'a'},
	    {"resume", optional_argument, NULL, 'r'},
	    {"headless", no_argument, NULL, 'H'},
	    {"daemon", required_argument, NULL, 'D'},
	    {"no-stream", no_argument, NULL, 'S'},
	    {"allow-all-tools", no_argument, NULL, OPT_ALLOW_ALL},
	    {"auto", no_argument, NULL, OPT_AUTO},
	    {"version", no_argument, NULL, 'V'},
	    {"help", no_argument, NULL, 'h'},
	    {NULL, 0, NULL, 0},
	};

	while ((opt = getopt_long(
	            argc, argv, "a:o:f:u:m:p:P:r::HD:SVh", opts, NULL)) != -1) {
		switch (opt) {
		case OPT_ALLOW_ALL:
			allow_all = true;
			break;
		case OPT_AUTO:
			auto_mode = true;
			break;
		case 'a':
			agent_name = optarg;
			break;
		case 'r':
			resume = 1;
			/* getopt's optional_argument only binds --resume=ID /
			 * -rID; also accept a detached "--resume ID". */
			if (optarg != NULL)
				resume_id = optarg;
			else if (optind < argc && argv[optind][0] != '-')
				resume_id = argv[optind++];
			break;
		case 'o':
			oneshot = optarg;
			break;
		case 'f':
			forever_prompt = optarg;
			break;
		case 'u':
			api_base = optarg;
			break;
		case 'm':
			model_name = optarg;
			break;
		case OPT_PROVIDER:
			provider_name = optarg;
			break;
		case OPT_EFFORT:
			cli_effort = optarg;
			break;
		case 'p':
			plugin_dir = optarg;
			break;
		case 'P': {
			const char **np = realloc(
			    opt_plugins, (nopt_plugins + 2) * sizeof(*np));

			if (np == NULL) {
				clm_dprintf(
				    STDERR_FILENO, "error: out of memory\n");
				return 1;
			}
			opt_plugins = np;
			opt_plugins[nopt_plugins++] = optarg;
			opt_plugins[nopt_plugins] = NULL;
			break;
		}
		case 'H':
			headless = 1;
			break;
		case 'D':
			daemon_prompt = optarg;
			headless = 1;
			break;
		case 'V':
			clm_dprintf(STDOUT_FILENO, "clm %s\n", CLM_VERSION);
			return 0;
		case 'S':
			stream = 0;
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	/* -o - reads the whole prompt from stdin. */
	autofree char *stdin_prompt = NULL;
	if (oneshot != NULL && strcmp(oneshot, "-") == 0) {
		size_t plen = 0;

		r = clm_read_fd(STDIN_FILENO, &stdin_prompt, &plen);
		if (r < 0) {
			clm_dprintf(STDERR_FILENO, "error: reading stdin: %s\n",
			    strerror(-r));
			return 1;
		}
		if (plen == 0 || strspn(stdin_prompt, " \t\r\n") == plen) {
			clm_dprintf(STDERR_FILENO, "error: empty prompt\n");
			return 1;
		}
		oneshot = stdin_prompt;
	}

	/* Find the session before the agent profile loads: a resumed session
	 * keeps the agent and last model it ran under, unless the command line
	 * names replacements. */
	if (resume && daemon_prompt == NULL && oneshot == NULL && !headless &&
	    isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) &&
	    resume_resolve(&resume_id, &picked) < 0)
		return 1;
	if (resume && resume_id != NULL &&
	    (agent_name == NULL || model_name == NULL)) {
		session_settings(resume_id, &resumed_agent, &resumed_model,
		    &resumed_provider);
		if (agent_name == NULL)
			agent_name = resumed_agent;
		if (model_name == NULL) {
			model_name = resumed_model;
			if (provider_name == NULL)
				provider_name = resumed_provider;
		}
	}

	/* Load config early so agent profile + model/provider inform cfg. */
	{
		autofree char *cpath = xdg_config_path("clm/config.lua");
		if (cpath != NULL)
			lcfg = clm_lua_cfg_load(cpath, &config_load_err);
	}
	/* A NULL lcfg with a non-NULL config_load_err means config.lua exists
	 * but failed to load; no config.lua at all gives defaults silently.
	 * Without a person to read the error, a run on defaults would send
	 * the prompt to the default server without the config's guard
	 * plugins and permissions, so it stops. The TUI shows a banner. */
	if (lcfg == NULL && config_load_err != NULL) {
		clm_dprintf(STDERR_FILENO,
		    "%serror: config.lua failed to load: %s%s\n",
		    esc_for(STDERR_FILENO)->err, config_load_err,
		    esc_for(STDERR_FILENO)->reset);
		if (oneshot != NULL || headless || !isatty(STDIN_FILENO) ||
		    !isatty(STDOUT_FILENO))
			return 1;
	}
	if (lcfg != NULL) {
		autofree char *adir = xdg_config_path("clm/agents");
		const char *perm;

		clm_lua_cfg_load_agent(lcfg, adir, agent_name);
		perm = clm_lua_cfg_get_str(lcfg, "permissions");
		if (perm != NULL && strcmp(perm, "auto") == 0)
			auto_mode = true;

		/* Resolve the model (agent profile, or top-level default,
		 * unless -m gave one directly) -- a "provider/model-id" spec,
		 * see libclmfront/model_spec.h -- down to a provider
		 * connection.
		 * --provider overrides which provider entry supplies the
		 * connection (e.g. failing over to a mirror endpoint)
		 * without changing which wire model id is requested. */
		if (model_name == NULL)
			model_name = clm_lua_cfg_get_str(lcfg, "model");

		split_provider_model(model_name, &spec_provider, &spec_model);
		prov_name =
		    provider_name != NULL ? provider_name : spec_provider;
		if (spec_model != NULL)
			model_name = spec_model;
	}

	/* Provider, model and the connection they name, in one place. */
	r = conn == NULL || fo == NULL ? -ENOMEM
	                               : clm_front_conn_resolve(lcfg, prov_name,
	                                     spec_provider, model_name, conn);
	if (r < 0) {
		clm_dprintf(STDERR_FILENO,
		    "error: cannot resolve the provider or model\n");
		clm_lua_cfg_free(lcfg);
		free(spec_provider);
		return 1;
	}
	/* A named model or provider with no url in config is a mistake, not
	 * a request for the local default. -u supplies the url itself. */
	if (lcfg != NULL && api_base == NULL && !conn->found &&
	    (model_name != NULL || prov_name != NULL)) {
		if (prov_name != NULL)
			clm_dprintf(STDERR_FILENO,
			    "error: provider %s has no url in config.lua\n",
			    prov_name);
		else if (clm_lua_cfg_provider_str(lcfg, model_name, "url") !=
		    NULL)
			clm_dprintf(STDERR_FILENO,
			    "error: %s is a provider; name a model too: "
			    "-m %s/MODEL\n",
			    model_name, model_name);
		else
			clm_dprintf(STDERR_FILENO,
			    "error: model %s names no provider; use "
			    "-m PROVIDER/%s, or give -u\n",
			    model_name, model_name);
		clm_lua_cfg_free(lcfg);
		free(spec_provider);
		return 1;
	}
	/* -u takes the base endpoint; the provider-specific path is appended
	 * by clm_provider_build_url() -- see clm/provider.h's endpoint_path
	 * for why this must be the one place that logic lives. */
	if (api_base != NULL)
		clm_provider_build_url(
		    conn->url, sizeof(conn->url), api_base, conn->cfg.provider);
	effort = conn->effort;
	compact_effort = conn->compact_effort;

	/* --effort wins over config. */
	if (cli_effort != NULL)
		effort = cli_effort;

	/* The connection resolved above, less what -u and --effort changed. */
	cfg = conn->cfg;
	endpoint = conn->url;
	model_name = conn->model;
	cfg.max_iterations = 0;
	cfg.stream = stream;
	autofree char *sysinfo = clm_cli_sysinfo();
	/* Grown below with the scratch directory, once the session that
	 * names it exists. */
	autofree char *scratch = NULL;
	autofree char *host_block = NULL;

	cfg.system_prompt_suffix = sysinfo;
	if (lcfg != NULL) {
		cfg.system_prompt = clm_lua_cfg_get_str(lcfg, "system_prompt");
		/* Agent policy: fnmatch patterns for tools whose old results
		 * get stubbed once a newer one lands (see clm_cfg). The agent
		 * borrows this, so it outlives every agent and is released
		 * once they are all gone. */
		volatile_tools =
		    clm_lua_cfg_get_str_list(lcfg, "volatile_tools");
		cfg.volatile_tools = (const char *const *)volatile_tools;
	}

	/*
	 * Default to the ncurses UI when we're interactive: no oneshot, not
	 * forced headless, and stdin+stdout are both a terminal. Otherwise fall
	 * through to the plain stdio path (works for pipes and --oneshot).
	 */
	if (oneshot != NULL && daemon_prompt != NULL) {
		clm_dprintf(
		    STDERR_FILENO, "error: --oneshot and --daemon conflict\n");
		return 1;
	}
	if (resume &&
	    (oneshot != NULL || (headless && daemon_prompt == NULL))) {
		clm_dprintf(STDERR_FILENO,
		    "error: --resume needs the interactive TUI or "
		    "--daemon (not --oneshot/--headless)\n");
		return 1;
	}
	if (resume && daemon_prompt != NULL && resume_id == NULL) {
		clm_dprintf(
		    STDERR_FILENO, "error: --daemon --resume needs an id\n");
		return 1;
	}

	if (oneshot == NULL && !headless && isatty(STDIN_FILENO) &&
	    isatty(STDOUT_FILENO)) {
		struct clm_history *restorep = NULL;
		int rc;
		int repaired_tool_calls = 0;

		clm_history_init(&restore);
		if (resume) {
			/* resume_resolve() above already found the id. */
			r = clm_session_load(NULL, resume_id, &restore, NULL);
			/* Patch any dangling tool call left by a crash before
			 * it reaches a provider (see clm_history_repair_
			 * dangling_tool_calls's doc comment); tui_run() reports
			 * the count once curses is up. */
			if (r == 0)
				repaired_tool_calls =
				    clm_history_repair_dangling_tool_calls(
				        &restore);
			if (r == 0)
				r = clm_session_open(NULL, resume_id, &sess);
			if (r < 0) {
				clm_dprintf(STDERR_FILENO,
				    "error: resuming %s: %s\n", resume_id,
				    strerror(-r));
				clm_history_free(&restore);
				return 1;
			}
			restorep = &restore;
		} else {
			/* Sweep stale logs before starting a new one, so the
			 * directory does not grow forever. Config decides how
			 * long to keep them; 0 keeps everything. */
			clm_front_sweep_old(lcfg);

			/* Session logging is best-effort: a read-only HOME
			 * shouldn't keep the TUI from running at all. */
			r = clm_session_create(NULL, model_name,
			    cfg.provider_name, clm_lua_cfg_get_agent_name(lcfg),
			    &sess);
			if (r < 0)
				clm_dprintf(STDERR_FILENO,
				    "warning: session logging "
				    "disabled: %s\n",
				    strerror(-r));
		}

		/* Named after the session so the sweep below can tell a
		 * directory whose session is gone from one still in use. */
		if (sess != NULL) {
			host_block = clm_cli_scratch_attach(
			    clm_session_id(sess), sysinfo, true, &scratch);
			if (host_block != NULL)
				cfg.system_prompt_suffix = host_block;
		}

		rc = tui_run(&cfg, plugin_dir, opt_plugins, lcfg,
		    config_load_err, forever_prompt, sess, restorep,
		    repaired_tool_calls, cli_effort, allow_all, auto_mode);
		clm_history_free(&restore);
		clm_lua_cfg_free_str_list(volatile_tools);
		clm_lua_cfg_free(lcfg);
		free(spec_provider);
		return rc;
	}

	/*
	 * A daemon with -r keeps one session under a fixed id across
	 * restarts: resume it if it exists, create it if not.
	 */
	clm_history_init(&restore);
	if (daemon_prompt != NULL && resume_id != NULL) {
		r = clm_session_load(NULL, resume_id, &restore, NULL);
		if (r == 0) {
			drepaired =
			    clm_history_repair_dangling_tool_calls(&restore);
			r = clm_session_open(NULL, resume_id, &sess);
		} else if (r == -ENOENT) {
			r = clm_session_create_id(NULL, resume_id, model_name,
			    cfg.provider_name, clm_lua_cfg_get_agent_name(lcfg),
			    &sess);
		}
		if (r < 0) {
			clm_dprintf(STDERR_FILENO, "error: session %s: %s\n",
			    resume_id, strerror(-r));
			clm_history_free(&restore);
			return 1;
		}
	}

	/* Heap-allocated so the 1 KB input buffer stays off main's stack frame.
	 */
	state = calloc(1, sizeof(*state));
	if (state == NULL) {
		clm_dprintf(STDERR_FILENO, "error: out of memory\n");
		clm_session_free(sess);
		clm_history_free(&restore);
		return 1;
	}
	state->session = sess;

	loop = uv_default_loop();
	state->loop = loop;

	state->oneshot = (oneshot != NULL);
	state->daemon = (daemon_prompt != NULL);

	/* A daemon with a session keys the directory by the session id, so the
	 * system prompt stays the same across restarts and the server's
	 * prompt cache still matches. Otherwise key it by pid; the empty ones
	 * are removed on the way out and the sweep takes the rest. */
	if (sess != NULL) {
		host_block = clm_cli_scratch_attach(
		    clm_session_id(sess), sysinfo, true, &scratch);
		if (host_block != NULL)
			cfg.system_prompt_suffix = host_block;
	} else {
		char key[32];

		(void)snprintf(key, sizeof(key), "run-%ld", (long)getpid());
		host_block =
		    clm_cli_scratch_attach(key, sysinfo, false, &scratch);
		if (host_block != NULL)
			cfg.system_prompt_suffix = host_block;
	}

	r = clm_host_uv_new(loop, &state->host);
	if (r < 0) {
		clm_dprintf(
		    STDERR_FILENO, "error: failed to create host (%d)\n", r);
		free(state);
		return 1;
	}

	fo->cfg = &cfg;
	fo->host = state->host;
	fo->loop = loop;
	fo->callbacks = &cli_callbacks;
	fo->user = state;
	fo->lcfg = lcfg;
	fo->effort = effort;
	fo->compact_effort = compact_effort;
	fo->spool = cb_spool;
	fo->spool_user = state;
	/* Client-only peer messaging: a headless run can find and message the
	 * agents that are running, but does not advertise itself -- it exits
	 * as soon as its turn does. */
	fo->peer_id = NULL;
	fo->plugin_dir = plugin_dir;
	fo->seed_plugins = true;
	fo->opt_plugins = opt_plugins;
	fo->status = cb_mcp_status;
	fo->status_user = state;
	r = clm_front_agent_start(fo, &state->fa);
	if (r < 0) {
		clm_dprintf(
		    STDERR_FILENO, "error: failed to create agent (%d)\n", r);
		clm_host_uv_free(state->host);
		(void)clm_drain_loop(loop);
		free(state);
		return 1;
	}
	/* Learn what the model takes before the first turn; the turn waits
	 * for the answer. */
	(void)clm_agent_check_connection(state->fa.agent);
	if (!TAILQ_EMPTY(&restore)) {
		if (clm_agent_restore_history(state->fa.agent, &restore) < 0)
			clm_dprintf(STDERR_FILENO,
			    "warning: could not restore session %s; "
			    "starting fresh\n",
			    resume_id);
		else
			clm_dprintf(STDERR_FILENO,
			    "resumed session %s (%d dangling tool calls "
			    "repaired)\n",
			    resume_id, drepaired);
	}
	clm_history_free(&restore);
	/* A guard plugin that failed to load leaves auto mode with no hook. */
	if (auto_mode && clm_agent_pre_tool_hook_count(state->fa.agent) == 0)
		clm_dprintf(STDERR_FILENO,
		    "warning: auto mode: no pre_tool hook loaded; every tool "
		    "call runs\n");
	clm_front_agent_connect_mcp(&state->fa, fo);
	clm_cli_wait_mcp_ready(loop, CLM_MCP_READY_WAIT_MS);

	if (oneshot != NULL) {
		r = clm_agent_submit(state->fa.agent, oneshot);
		if (r < 0) {
			clm_dprintf(STDERR_FILENO, "error: %s\n",
			    clm_agent_get_last_error(state->fa.agent));
			clm_front_agent_stop(&state->fa);
			clm_host_uv_free(state->host);
			(void)clm_drain_loop(loop);
			free(state);
			return 1;
		}

		while (!state->turn_done)
			uv_run(loop, UV_RUN_ONCE);

		newline(state, STDOUT_FILENO);
		newline(state, STDERR_FILENO);
		clm_front_agent_stop(&state->fa);
		clm_host_uv_free(state->host);
		(void)clm_drain_loop(loop);
		r = state->turn_status;
		free(state);
		if (scratch != NULL)
			(void)rmdir(scratch); /* only if nothing was left */
		clm_lua_cfg_free_str_list(volatile_tools);
		clm_lua_cfg_free(lcfg);
		free(spec_provider);
		return r == 0 ? 0 : 1;
	}

	if (daemon_prompt != NULL) {
		/* No stdin: monitor events drive every turn after the first.
		 * The signal handles keep the loop alive while none run. */
		clm_dprintf(STDOUT_FILENO, "clm daemon. api: %s\n", endpoint);
		uv_signal_init(loop, &state->sigint);
		uv_signal_init(loop, &state->sigterm);
		state->sigint.data = state;
		state->sigterm.data = state;
		uv_signal_start(&state->sigint, on_stop_signal, SIGINT);
		uv_signal_start(&state->sigterm, on_stop_signal, SIGTERM);

		if (clm_agent_submit(state->fa.agent, daemon_prompt) < 0)
			clm_dprintf(STDERR_FILENO, "error: %s\n",
			    clm_agent_get_last_error(state->fa.agent));
		else
			uv_run(loop, UV_RUN_DEFAULT);

		clm_settle_turn(state->fa.agent, loop);
		uv_close((uv_handle_t *)&state->sigint, NULL);
		uv_close((uv_handle_t *)&state->sigterm, NULL);
	} else if (uv_guess_handle(STDIN_FILENO) == UV_FILE) {
		clm_dprintf(STDOUT_FILENO, "clm agent. api: %s\n", endpoint);
		clm_dprintf(
		    STDOUT_FILENO, "type 'quit' or 'exit' to stop.\n\n");
		clm_dprintf(STDOUT_FILENO, "user> ");
		run_stdin_batch(state, loop);
	} else {
		clm_dprintf(STDOUT_FILENO, "clm agent. api: %s\n", endpoint);
		clm_dprintf(
		    STDOUT_FILENO, "type 'quit' or 'exit' to stop.\n\n");
		clm_dprintf(STDOUT_FILENO, "user> ");
		uv_pipe_init(loop, &state->stdin_pipe, 0);
		uv_pipe_open(&state->stdin_pipe, STDIN_FILENO);
		state->stdin_pipe.data = (uv_handle_t *)state;
		uv_timer_init(loop, &state->pump_timer);
		state->pump_timer.data = state;
		state->piped = 1;
		uv_read_start((uv_stream_t *)&state->stdin_pipe,
		    on_alloc_buffer, on_stdin_read);

		uv_run(loop, UV_RUN_DEFAULT);

		clm_settle_turn(state->fa.agent, loop);

		/* Ours to close: nothing else does, and they must be down
		 * before the drain runs the loop again. */
		state->piped = 0;
		uv_close((uv_handle_t *)&state->pump_timer, NULL);
		if (!uv_is_closing((uv_handle_t *)&state->stdin_pipe))
			uv_close((uv_handle_t *)&state->stdin_pipe, NULL);
		free(state->inbuf);
		state->inbuf = NULL;
	}

	clm_front_agent_stop(&state->fa);
	clm_session_free(state->session);
	clm_host_uv_free(state->host);
	/*
	 * stdin_pipe and the signal handles live in `state`, so a drain that
	 * timed out may have left libuv holding a pointer into it: strand the
	 * struct rather than free it, the same call the tui makes. The earlier
	 * exit paths above free it unconditionally because they never reach
	 * the branches that initialize those handles -- nothing of theirs is
	 * ever on the loop.
	 */
	if (clm_drain_loop(loop) == 0)
		free(state);
	if (scratch != NULL)
		(void)rmdir(scratch); /* only if nothing was left */
	clm_lua_cfg_free_str_list(volatile_tools);
	clm_lua_cfg_free(lcfg);
	free(spec_provider);

	return 0;
}
