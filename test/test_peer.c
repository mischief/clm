// SPDX-License-Identifier: ISC
/*
 * Peer socket delivery: a sender learns whether the recipient took the
 * message. A refusal must come back as an answer, not as silence -- a
 * dropped message the sender believes it delivered is the bug this guards.
 */
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <uv.h>

#include "clm/clm.h"
#include "clm/host_uv.h"
#include "clm/peer.h"
#include "tap.h"
#include "tmpdir.h"

#define CHECK(cond, msg) TAP_CHECK(cond, msg)

#define BURST 25

static int delivered;
static char last_text[256];
static size_t last_len;

static void
on_peer_msg(const char *from, const char *name, const char *text, void *user)
{
	(void)from;
	(void)name;
	(void)user;
	delivered++;
	last_len = text ? strlen(text) : 0;
	(void)snprintf(last_text, sizeof(last_text), "%s", text ? text : "");
}

/*
 * Deliver one line and return the recipient's answer. The recipient is this
 * same process, so the loop is stepped while waiting for it.
 */
static int
send_and_ack(
    uv_loop_t *loop, const char *path, const char *line, char *ack, size_t len)
{
	struct sockaddr_un sa;
	struct pollfd pfd;
	ssize_t n;
	size_t off, len_line;
	int fd, i;

	ack[0] = '\0';
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	(void)snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		(void)close(fd);
		return -errno;
	}
	/* The line can exceed the socket buffer, and the recipient reads only
	 * while the loop runs, so step it between partial writes. */
	(void)fcntl(fd, F_SETFL, O_NONBLOCK);
	for (off = 0, len_line = strlen(line), i = 0;
	    off < len_line && i < 2000; i++) {
		ssize_t w = write(fd, line + off, len_line - off);

		if (w > 0) {
			off += (size_t)w;
			continue;
		}
		if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
			break; /* the recipient stopped reading; read its answer
			        */
		uv_run(loop, UV_RUN_NOWAIT);
		(void)poll(NULL, 0, 1);
	}
	(void)fcntl(fd, F_SETFL, 0);
	(void)shutdown(fd, SHUT_WR);

	for (i = 0; i < 500; i++) {
		uv_run(loop, UV_RUN_NOWAIT);
		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 5) > 0)
			break;
	}
	n = read(fd, ack, len - 1);
	(void)close(fd);
	if (n < 0)
		return -errno;
	ack[n] = '\0';
	return 0;
}

/* Child exit codes for the results send_text checks. */
static const int send_codes[] = {0, 1, -ENOENT, -EEXIST, -EMSGSIZE};
#define SEND_CODE_OTHER 5

/*
 * clm_peer_send blocks for the ack, so a child calls it while this process
 * steps the loop. With list set, the child checks clm_peer_list instead.
 * Returns the child's clm_peer_send result, or -EIO for any other result.
 */
static int
send_text(uv_loop_t *loop, const char *target, const char *text, int list)
{
	char to[64], err[128];
	pid_t pid;
	int st, i;

	pid = fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		char *peers;
		int r, k;

		/* The default action: a SIGPIPE must not reach the sender. */
		(void)signal(SIGPIPE, SIG_DFL);
		if (list) {
			peers = clm_peer_list();
			_exit(peers != NULL && strstr(peers, target) != NULL
			        ? 0
			        : SEND_CODE_OTHER);
		}
		r = clm_peer_send(
		    target, "api", "t", text, to, sizeof(to), err, sizeof(err));
		if (r == 0 && strcmp(to, "testpeer") != 0)
			_exit(SEND_CODE_OTHER);
		for (k = 0;
		    k < (int)(sizeof(send_codes) / sizeof(send_codes[0])); k++)
			if (send_codes[k] == r)
				_exit(k);
		_exit(SEND_CODE_OTHER);
	}
	for (i = 0; i < 2000; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			break;
		uv_run(loop, UV_RUN_NOWAIT);
		(void)poll(NULL, 0, 2);
	}
	if (i == 2000) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &st, 0);
		return -ETIMEDOUT;
	}
	if (!WIFEXITED(st) || WEXITSTATUS(st) >= SEND_CODE_OTHER)
		return -EIO;
	return send_codes[WEXITSTATUS(st)];
}

static int
send_api(uv_loop_t *loop, const char *target, int list)
{
	return send_text(loop, target, "via api", list);
}

/* Read the "started" field of a peer's metadata, or -1. */
static long
meta_started(const char *path)
{
	char buf[1024];
	ssize_t n;
	char *s;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	(void)close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	s = strstr(buf, "\"started\":");
	return s != NULL ? strtol(s + 10, NULL, 10) : -1;
}

/* Leave a socket file that nothing listens on, as a crashed run does. */
static int
stale_socket(const char *path)
{
	struct sockaddr_un sa;
	size_t len = strlen(path);
	int fd;

	if (len >= sizeof(sa.sun_path))
		return -ENAMETOOLONG;
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, path, len + 1);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		(void)close(fd);
		return -errno;
	}
	(void)close(fd);
	return 0;
}

static char *
msg_line(const char *from, const char *text)
{
	char *line = NULL;

	if (asprintf(&line,
	        "{\"v\":1,\"from\":\"%s\",\"from_name\":\"t\",\"text\":\"%s\"}"
	        "\n",
	        from, text) < 0)
		return NULL;
	return line;
}

static int
test_peer(void *arg)
{
	uv_loop_t *loop = arg;
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm-peer-test-XXXXXX");
	char sock[512], ack[256];
	struct clm_cfg cfg = {0};
	struct clm_host *host = NULL;
	struct clm_agent *agent = NULL;
	struct clm_peer *peer = NULL, *peer2 = NULL;
	char meta[512], stale[512];
	char *line, *big;
	long started;
	int i, n, accepted = 0;

	CHECK(mkdtemp(dir) != NULL, "temp runtime dir");
	(void)setenv("XDG_RUNTIME_DIR", dir, 1);

	/* Nothing listens on port 1: a delivered message starts a turn that
	 * fails at once, which is all this test wants from the agent. */
	cfg.api_key = "test";
	cfg.base_url = "http://127.0.0.1:1/v1/chat/completions";
	cfg.provider = CLM_PROVIDER_OPENAI;
	cfg.model = "test-model";
	CHECK(clm_host_uv_new(loop, &host) == 0, "clm_host_uv_new");
	CHECK(clm_agent_new(&cfg, host, NULL, NULL, &agent) == 0,
	    "clm_agent_new");
	CHECK(clm_peer_start(agent, loop, "testpeer", "t", "m", on_peer_msg,
	          NULL, &peer) == 0,
	    "clm_peer_start");
	(void)snprintf(sock, sizeof(sock), "%s/clm/testpeer.sock", dir);

	line = msg_line("sender", "hello");
	CHECK(line != NULL, "build message");
	CHECK(send_and_ack(loop, sock, line, ack, sizeof(ack)) == 0,
	    "send one message");
	CHECK(strstr(ack, "\"ok\":true") != NULL, "accepted message is acked");
	CHECK(delivered == 1, "message reached the agent");
	CHECK(strcmp(last_text, "hello") == 0, "text arrived intact");
	free(line);

	CHECK(send_and_ack(loop, sock, "{not json}\n", ack, sizeof(ack)) == 0,
	    "send garbage");
	CHECK(strstr(ack, "\"ok\":false") != NULL, "garbage is refused");
	CHECK(strstr(ack, "malformed") != NULL, "refusal says why");

	/* A burst is delivered in full: nothing throttles or drops it. */
	for (i = 0; i < BURST; i++) {
		line = msg_line("sender", "flood");
		if (line == NULL)
			break;
		if (send_and_ack(loop, sock, line, ack, sizeof(ack)) == 0 &&
		    strstr(ack, "\"ok\":true") != NULL)
			accepted++;
		free(line);
	}
	CHECK(accepted == BURST, "every message in a burst is accepted");
	CHECK(delivered == BURST + 1, "every message reached the agent");

	CHECK(send_api(loop, "stpe", 0) == 0, "clm_peer_send by id part");
	CHECK(delivered == BURST + 2, "clm_peer_send reached the agent");
	CHECK(strcmp(last_text, "via api") == 0, "clm_peer_send text intact");
	CHECK(send_api(loop, "nobody", 0) == -ENOENT, "unknown target");
	CHECK(send_api(loop, "testpeer", 1) == 0, "clm_peer_list sees it");
	CHECK(send_api(loop, "", 0) == -ENOENT, "an empty target matches none");

	/* Escaping grows these past the raw text limit on the wire. */
	big = malloc(8194);
	CHECK(big != NULL, "allocate a long message");
	memset(big, '\n', 5000);
	big[5000] = '\0';
	n = delivered;
	CHECK(send_text(loop, "testpeer", big, 0) == 0,
	    "a message of newlines is accepted");
	CHECK(delivered == n + 1 && last_len == 5000,
	    "the newlines arrive intact");
	memset(big, 1, 8192);
	big[8192] = '\0';
	CHECK(send_text(loop, "testpeer", big, 0) == 0,
	    "a message of control bytes at the limit is accepted");
	CHECK(delivered == n + 2 && last_len == 8192,
	    "the control bytes arrive intact");
	memset(big, 'x', 8193);
	big[8193] = '\0';
	CHECK(send_text(loop, "testpeer", big, 0) == -EMSGSIZE,
	    "a message over the limit is refused before sending");
	free(big);

	/* A line longer than the recipient's buffer must not crash it. */
	big = malloc(70000);
	CHECK(big != NULL, "allocate an oversized line");
	memset(big, 'x', 69998);
	big[69998] = '\n';
	big[69999] = '\0';
	CHECK(send_and_ack(loop, sock, big, ack, sizeof(ack)) == 0,
	    "send an oversized line");
	CHECK(strstr(ack, "malformed") != NULL, "an oversized line is refused");
	free(big);
	CHECK(send_api(loop, "testpeer", 0) == 0,
	    "the recipient still works after an oversized line");

	/* A whole id wins over a part of a longer one. */
	CHECK(clm_peer_start(agent, loop, "xtestpeerx", "other", "m", NULL,
	          NULL, &peer2) == 0,
	    "start a second peer");
	CHECK(send_api(loop, "testpeer", 0) == 0,
	    "a whole id wins over a part of another");
	CHECK(
	    send_api(loop, "stpe", 0) == -EEXIST, "a shared part is ambiguous");
	clm_peer_free(peer2);
	peer2 = NULL;

	/* A live session keeps its socket when a second process opens it. */
	CHECK(clm_peer_start(agent, loop, "testpeer", "t", "m", NULL, NULL,
	          &peer2) == -EADDRINUSE,
	    "a live id is not taken over");
	CHECK(access(sock, F_OK) == 0, "the live socket is left in place");
	CHECK(
	    send_api(loop, "testpeer", 0) == 0, "the live peer still answers");

	/* A model switch keeps the start time. */
	(void)snprintf(meta, sizeof(meta), "%s/clm/testpeer.json", dir);
	started = meta_started(meta);
	CHECK(started > 0, "metadata has a start time");
	(void)sleep(1);
	clm_peer_set_model(peer, "other-model");
	CHECK(meta_started(meta) == started, "a model switch keeps started");

	/* A crashed run's socket is reaped by a listing. */
	(void)snprintf(stale, sizeof(stale), "%s/clm/deadpeer.sock", dir);
	CHECK(stale_socket(stale) == 0, "leave a stale socket");
	CHECK(send_api(loop, "deadpeer", 1) == -EIO,
	    "the stale socket is not listed");
	CHECK(access(stale, F_OK) != 0, "the stale socket is removed");

	/* Let the turns the deliveries started fail and unwind: freeing the
	 * agent under an in-flight request leaks it. */
	for (i = 0; i < 2000; i++) {
		enum clm_agent_state st = clm_agent_get_state(agent);

		if (st != CLM_STATE_THINKING && st != CLM_STATE_CALLING_TOOL)
			break;
		uv_run(loop, UV_RUN_ONCE);
	}

	clm_peer_free(peer);
	clm_agent_free(agent);
	clm_host_uv_free(host);
	uv_run(loop, UV_RUN_DEFAULT);
	test_rm_runtime(dir);
	return 0;
}

/* Run clm_peer_send in a child; returns its result, or -EIO. */
static pid_t
child_send(const char *target, const char *from, const char *text)
{
	pid_t pid = fork();

	if (pid == 0) {
		char to[64], err[128];
		int r = clm_peer_send(
		    target, from, from, text, to, sizeof(to), err, sizeof(err));

		_exit(r == 0 ? 0 : r == -EPERM ? 1 : 2);
	}
	return pid;
}

static int
child_status(pid_t pid)
{
	int st;

	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return -1;
	return WEXITSTATUS(st);
}

/*
 * A listener without an agent: names are checked, a filter refuses other
 * senders, and clm_peer_request gets one reply.
 */
static int
test_listener(void *arg)
{
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm-listen-test-XXXXXX");
	char path[512];
	struct clm_peer_listener *l = NULL, *l2 = NULL;
	struct clm_peer_msg msg;
	char *list;
	pid_t pid;

	(void)arg;
	CHECK(mkdtemp(dir) != NULL, "temp runtime dir");
	(void)setenv("XDG_RUNTIME_DIR", dir, 1);

	CHECK(clm_peer_listen_open("bad name", NULL, &l) == -EINVAL,
	    "a name with a space is refused");
	CHECK(clm_peer_listen_open("cli", NULL, &l) == -EINVAL,
	    "cli is reserved");
	CHECK(clm_peer_listen_open("", NULL, &l) == -EINVAL,
	    "an empty name is refused");
	CHECK(clm_peer_listen_open("lx", NULL, &l) == 0, "open a listener");
	CHECK(clm_peer_listen_open("lx", NULL, &l2) == -EADDRINUSE,
	    "a live name is not taken twice");
	list = clm_peer_list();
	CHECK(list != NULL && strstr(list, "\"kind\":\"listener\"") != NULL,
	    "the listing marks it as a listener");
	free(list);

	CHECK(clm_peer_listen_next(l, 100, NULL, &msg) == -ETIMEDOUT,
	    "a wait with nothing sent times out");

	/* Another sender is refused while the filter waits for b. */
	pid = child_send("lx", "a", "from a");
	CHECK(clm_peer_listen_next(l, 400, "b", &msg) == -ETIMEDOUT,
	    "a filtered wait ignores other senders");
	CHECK(
	    child_status(pid) == 1, "the other sender is told it was refused");
	pid = child_send("lx", "b", "from b");
	CHECK(clm_peer_listen_next(l, 3000, "b", &msg) == 0,
	    "the awaited sender gets through");
	CHECK(child_status(pid) == 0, "the awaited sender is accepted");
	CHECK(msg.text != NULL && strcmp(msg.text, "from b") == 0 &&
	        strcmp(msg.from, "b") == 0 && !msg.wants_reply,
	    "the message arrives intact");
	free(msg.text);

	/* A request: the reply must come from the target. */
	pid = fork();
	if (pid == 0) {
		char to[64], err[128];
		char *reply = NULL;
		int r = clm_peer_request("lx", "t", "ping", 5000, &reply, to,
		    sizeof(to), err, sizeof(err));

		_exit(r == 0 && reply != NULL && strcmp(reply, "pong") == 0
		        ? 0
		        : 1);
	}
	CHECK(clm_peer_listen_next(l, 3000, NULL, &msg) == 0,
	    "the request arrives");
	CHECK(msg.wants_reply && strncmp(msg.from, "cli-", 4) == 0,
	    "the request asks for a reply from a temporary id");
	{
		char to[64], err[128];

		CHECK(clm_peer_send(msg.from, "lx", "lx", "pong", to,
		          sizeof(to), err, sizeof(err)) == 0,
		    "the reply is delivered");
	}
	free(msg.text);
	CHECK(child_status(pid) == 0, "clm_peer_request returns the reply");
	(void)snprintf(
	    path, sizeof(path), "%s/clm/cli-%ld.sock", dir, (long)pid);
	CHECK(access(path, F_OK) != 0, "the temporary listener is removed");

	/* No reply: the request times out and cleans up. */
	pid = fork();
	if (pid == 0) {
		char to[64], err[128];
		char *reply = NULL;

		_exit(clm_peer_request("lx", "t", "ping", 300, &reply, to,
		          sizeof(to), err, sizeof(err)) == -ETIMEDOUT
		        ? 0
		        : 1);
	}
	CHECK(clm_peer_listen_next(l, 3000, NULL, &msg) == 0,
	    "the unanswered request arrives");
	free(msg.text);
	CHECK(child_status(pid) == 0, "an unanswered request times out");

	(void)snprintf(path, sizeof(path), "%s/clm/lx.sock", dir);
	clm_peer_listen_close(l);
	CHECK(access(path, F_OK) != 0, "close removes the socket");
	test_rm_runtime(dir);
	return 0;
}

int
main(void)
{
	uv_loop_t *loop = uv_default_loop();

	TAP_ADD("peer delivery is acknowledged", test_peer, loop);
	TAP_ADD(
	    "a listener takes messages without an agent", test_listener, NULL);
	return tap_run();
}
