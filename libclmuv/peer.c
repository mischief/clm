// SPDX-License-Identifier: ISC
/*
 * Agent-to-agent messaging over a unix socket, one per running clm.
 * Discovery is a readdir of <runtime>/clm: each instance binds
 * <session-id>.sock and writes a sibling .json describing itself. A message
 * is one JSON line, delivered through clm_agent_notify() so it lands at the
 * recipient's next model call. The recipient answers each line, so a sender
 * is told when its message was refused. The two tool schemas never mention
 * peers, so the cached prompt prefix does not move as agents come and go.
 */
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include <uv.h>

#include "clm/clm.h"
#include "clm/cleanup.h"
#include "clm/peer.h"
#include "clm/tools.h"
#include "fileio.h"
#include "banned.h"

/* Longest message text a peer may deliver. */
#define PEER_MSG_MAX 8192
/*
 * Longest encoded line. JSON escaping writes a control byte as \uXXXX, so
 * the text can grow six times; the rest covers the other fields.
 */
#define PEER_LINE_MAX (6 * PEER_MSG_MAX + 2048)
#define PEER_SEND_TIMEOUT_MS 250
#define PEER_ACK_TIMEOUT_MS 1000
/* A sender that does not half-close in this time is dropped. */
#define PEER_CONN_TIMEOUT_MS 5000

#ifdef MSG_NOSIGNAL
#define PEER_SEND_FLAGS MSG_NOSIGNAL
#else
#define PEER_SEND_FLAGS 0 /* macOS: SO_NOSIGPIPE on the socket instead */
#endif

struct clm_peer {
	struct clm_agent *agent;
	uv_loop_t *loop;
	uv_pipe_t server;
	bool listening;
	char dir[256];
	char sock_path[320];
	char meta_path[320];
	char id[64];
	char name[64];
	time_t started;
	/* The bound socket, so free removes it only if it is still ours. */
	dev_t sock_dev;
	ino_t sock_ino;
	struct peer_conn *conns; /* open connections, closed by free */
	clm_peer_msg_cb cb;
	void *cb_user;
};

/* The one live instance, so the tool callbacks can reach it: tools carry a
 * user pointer, but the invocation hands it back per call, and both tools
 * need the same state. */
static struct clm_peer *the_peer;

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

/*
 * Where sockets live: $XDG_RUNTIME_DIR/clm, or /tmp/clm-<uid> where that is
 * unset (every BSD, and any Linux without a session manager). Created 0700
 * and refused if it already exists owned by anyone else -- a shared /tmp is
 * exactly where that matters.
 */
static int
peer_dir(char *buf, size_t len)
{
	const char *run = getenv("XDG_RUNTIME_DIR");
	struct stat st;

	if (run != NULL && run[0] != '\0')
		(void)snprintf(buf, len, "%s/clm", run);
	else
		(void)snprintf(buf, len, "/tmp/clm-%ld", (long)getuid());

	if (mkdir(buf, 0700) != 0 && errno != EEXIST)
		return -errno;
	if (lstat(buf, &st) != 0)
		return -errno;
	if (!S_ISDIR(st.st_mode) || st.st_uid != getuid())
		return -EACCES;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Receiving                                                           */
/* ------------------------------------------------------------------ */

/*
 * Hand a delivered message to the agent. The text is framed so the model can
 * see it came from another agent rather than from the user, and carries the
 * sender's id so a reply can be addressed.
 */
static void
deliver(struct clm_peer *p, const char *from, const char *name,
    const char *text, bool wants_reply)
{
	autofree char *framed = NULL;
	int r;

	/* Nothing listens on an empty id either. */
	if (from[0] == '\0')
		from = CLM_PEER_CLI_ID;
	if (strcmp(from, CLM_PEER_CLI_ID) == 0)
		r = asprintf(&framed,
		    "[message from agent %s (%s)]\n%s\n"
		    "(The sender cannot receive messages; "
		    "answer in your normal reply.)",
		    from, name != NULL ? name : "?", text);
	else if (wants_reply)
		r = asprintf(&framed,
		    "[message from agent %s (%s)]\n%s\n"
		    "(The sender waits for one reply. Send it with agent_send "
		    "to \"%s\"; this is not the user of this session.)",
		    from, name != NULL ? name : "?", text, from);
	else
		r = asprintf(&framed,
		    "[message from agent %s (%s)]\n%s\n"
		    "(Reply with agent_send to \"%s\" if a reply is warranted; "
		    "this is another agent, not the user.)",
		    from, name != NULL ? name : "?", text, from);
	if (r < 0)
		return;
	if (p->cb != NULL)
		p->cb(from, name, text, p->cb_user);
	(void)clm_agent_notify(p->agent, framed);
}

/*
 * One accepted connection. It owns two handles, the pipe and its timeout
 * timer, and is freed when both have closed.
 */
struct peer_conn {
	uv_pipe_t pipe;
	uv_timer_t timer;
	uv_write_t wreq;
	struct clm_peer *peer; /* NULL once the peer is freed */
	struct peer_conn *next;
	int open_handles;
	bool handled; /* the line was parsed and the answer started */
	bool closing;
	size_t len;
	char ack[160];
	char buf[PEER_LINE_MAX + 1];
};

static void
conn_closed(uv_handle_t *h)
{
	struct peer_conn *c = h->data;

	if (--c->open_handles == 0)
		free(c);
}

static void
conn_close(struct peer_conn *c)
{
	if (c->closing)
		return;
	c->closing = true;
	if (c->peer != NULL) {
		for (struct peer_conn **pp = &c->peer->conns; *pp != NULL;
		    pp = &(*pp)->next) {
			if (*pp == c) {
				*pp = c->next;
				break;
			}
		}
		c->peer = NULL;
	}
	(void)uv_read_stop((uv_stream_t *)&c->pipe);
	(void)uv_timer_stop(&c->timer);
	uv_close((uv_handle_t *)&c->pipe, conn_closed);
	uv_close((uv_handle_t *)&c->timer, conn_closed);
}

static void
conn_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf)
{
	struct peer_conn *c = h->data;

	(void)suggested;
	/* One byte short of the buffer: conn_handle terminates the line. */
	buf->base = c->buf + c->len;
	buf->len = sizeof(c->buf) - 1 - c->len;
}

/* One parsed message line. The strings point into msg. */
struct peer_line {
	cJSON *msg;
	const char *from;
	const char *name; /* NULL if the sender gave none */
	const char *text;
	bool wants_reply;
};

/* Parse a message line. Returns false if it is malformed. */
static bool
parse_line(const char *buf, struct peer_line *l)
{
	cJSON *from, *name, *text, *reply;

	memset(l, 0, sizeof(*l));
	l->msg = cJSON_Parse(buf);
	if (!cJSON_IsObject(l->msg))
		return false;
	from = cJSON_GetObjectItemCaseSensitive(l->msg, "from");
	name = cJSON_GetObjectItemCaseSensitive(l->msg, "from_name");
	text = cJSON_GetObjectItemCaseSensitive(l->msg, "text");
	reply = cJSON_GetObjectItemCaseSensitive(l->msg, "reply");
	if (!cJSON_IsString(from) || !cJSON_IsString(text))
		return false;
	l->from = from->valuestring;
	l->name = cJSON_IsString(name) ? name->valuestring : NULL;
	l->text = text->valuestring;
	l->wants_reply = cJSON_IsTrue(reply);
	return true;
}

/*
 * Parse one delivered line and hand it to the agent. Fills c->ack with the
 * answer the sender reads back, so a message this side refuses is reported
 * as a failure by the agent_send that sent it instead of vanishing.
 */
static void
conn_handle(struct peer_conn *c)
{
	struct peer_line l;

	c->buf[c->len] = '\0';
	if (!parse_line(c->buf, &l)) {
		cJSON_Delete(l.msg);
		(void)snprintf(c->ack, sizeof(c->ack),
		    "{\"ok\":false,\"error\":\"malformed message\"}\n");
		return;
	}
	deliver(c->peer, l.from, l.name, l.text, l.wants_reply);
	cJSON_Delete(l.msg);
	(void)snprintf(c->ack, sizeof(c->ack), "{\"ok\":true}\n");
}

static void
conn_after_write(uv_write_t *req, int status)
{
	(void)status;
	conn_close(req->data);
}

/*
 * Answer the line read so far, once. Reading stops first: with the buffer
 * full, libuv would call conn_read again with UV_ENOBUFS, and a second
 * uv_write on the same request while the first is in flight corrupts it.
 */
static void
conn_respond(struct peer_conn *c)
{
	uv_buf_t out;

	if (c->handled || c->closing || c->peer == NULL)
		return;
	c->handled = true;
	(void)uv_read_stop((uv_stream_t *)&c->pipe);
	(void)uv_timer_stop(&c->timer);
	if (c->len == 0) {
		conn_close(c);
		return;
	}
	conn_handle(c);
	out = uv_buf_init(c->ack, (unsigned int)strlen(c->ack));
	c->wreq.data = c;
	if (uv_write(&c->wreq, (uv_stream_t *)&c->pipe, &out, 1,
	        conn_after_write) != 0)
		conn_close(c);
}

static void
conn_read(uv_stream_t *s, ssize_t nread, const uv_buf_t *buf)
{
	struct peer_conn *c = s->data;

	(void)buf;
	if (nread == 0)
		return; /* no data ready; not EOF, not an error */
	if (nread > 0) {
		c->len += (size_t)nread;
		if (c->len < sizeof(c->buf) - 1)
			return; /* wait for EOF, the sender half-closes */
	}
	conn_respond(c);
}

static void
conn_timeout(uv_timer_t *t)
{
	conn_close(t->data);
}

static void
on_connection(uv_stream_t *server, int status)
{
	struct clm_peer *p = server->data;
	struct peer_conn *c;

	if (status != 0)
		return;
	c = calloc(1, sizeof(*c));
	if (c == NULL)
		return;
	c->peer = p;
	if (uv_pipe_init(p->loop, &c->pipe, 0) != 0) {
		free(c);
		return;
	}
	c->pipe.data = c;
	c->open_handles = 1;
	if (uv_timer_init(p->loop, &c->timer) != 0) {
		uv_close((uv_handle_t *)&c->pipe, conn_closed);
		return;
	}
	c->timer.data = c;
	c->open_handles = 2;
	c->next = p->conns;
	p->conns = c;
	if (uv_accept(server, (uv_stream_t *)&c->pipe) != 0 ||
	    uv_timer_start(&c->timer, conn_timeout, PEER_CONN_TIMEOUT_MS, 0) !=
	        0 ||
	    uv_read_start((uv_stream_t *)&c->pipe, conn_alloc, conn_read) != 0)
		conn_close(c);
}

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

/*
 * Read the recipient's answer. Returns 0 if it accepted the message, -EPERM
 * with the reason in `err` if it refused, and -EPIPE or -EPROTO if it closed
 * or answered nonsense. Returns 1 if it did not answer in time: the line is
 * in its socket, and a busy recipient reads it when its loop runs again.
 */
static int
read_ack(int fd, char *err, size_t errlen)
{
	json_cleanup cJSON *ack = NULL;
	struct pollfd pfd;
	char buf[256];
	size_t len = 0;
	cJSON *ok, *msg;

	while (len < sizeof(buf) - 1) {
		ssize_t n;

		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, PEER_ACK_TIMEOUT_MS) <= 0)
			return len == 0 ? 1 : -EPROTO;
		n = read(fd, buf + len, sizeof(buf) - 1 - len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		len += (size_t)n;
		if (memchr(buf + len - (size_t)n, '\n', (size_t)n) != NULL)
			break;
	}
	if (len == 0) {
		(void)snprintf(
		    err, errlen, "recipient closed without answering");
		return -EPIPE;
	}
	buf[len] = '\0';
	ack = cJSON_Parse(buf);
	if (ack == NULL) {
		(void)snprintf(err, errlen, "recipient answered nonsense");
		return -EPROTO;
	}
	ok = cJSON_GetObjectItemCaseSensitive(ack, "ok");
	if (cJSON_IsTrue(ok))
		return 0;
	msg = cJSON_GetObjectItemCaseSensitive(ack, "error");
	(void)snprintf(err, errlen, "%s",
	    cJSON_IsString(msg) ? msg->valuestring : "recipient refused it");
	return -EPERM;
}

/* Keep a write to a closed peer from raising SIGPIPE where MSG_NOSIGNAL is
 * missing. */
static void
no_sigpipe(int fd)
{
#ifdef SO_NOSIGPIPE
	int one = 1;

	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
	(void)fd;
#endif
}

/* Write one line to a peer's socket and read back whether it took it. */
/* Plain sockets, not the loop: a wedged peer must not park the loop. */
static int
send_line(const char *path, const char *line, char *err, size_t errlen)
{
	struct sockaddr_un sa;
	struct pollfd pfd;
	size_t left = strlen(line);
	const char *p = line;
	int fd, r;

	if (strlen(path) >= sizeof(sa.sun_path))
		return -ENAMETOOLONG;
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	(void)fcntl(fd, F_SETFL, O_NONBLOCK);
	no_sigpipe(fd);

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, path, strlen(path) + 1);

	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		if (errno == EAGAIN) {
			/* Linux: its listen queue is full. */
			(void)close(fd);
			(void)snprintf(err, errlen,
			    "recipient is busy and not accepting messages");
			return -EAGAIN;
		}
		if (errno != EINPROGRESS) {
			r = -errno;
			(void)close(fd);
			return r;
		}
		pfd.fd = fd;
		pfd.events = POLLOUT;
		if (poll(&pfd, 1, PEER_SEND_TIMEOUT_MS) <= 0) {
			(void)close(fd);
			return -ETIMEDOUT;
		}
	}

	while (left > 0) {
		/* A recipient that closes early must not raise SIGPIPE: clm
		 * send installs no handler for it. */
		ssize_t w = send(fd, p, left, PEER_SEND_FLAGS);

		if (w > 0) {
			p += w;
			left -= (size_t)w;
			continue;
		}
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			pfd.fd = fd;
			pfd.events = POLLOUT;
			if (poll(&pfd, 1, PEER_SEND_TIMEOUT_MS) <= 0)
				break;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		break;
	}
	if (left > 0) {
		/* A recipient that stopped reading may have said why. */
		r = read_ack(fd, err, errlen);
		(void)close(fd);
		return r < 0 && r != -EPIPE ? r : -EIO;
	}
	/* Half-close: the recipient reads to EOF, then answers. */
	(void)shutdown(fd, SHUT_WR);
	r = read_ack(fd, err, errlen);
	(void)close(fd);
	return r;
}

/* ------------------------------------------------------------------ */
/* Discovery                                                           */
/* ------------------------------------------------------------------ */

/* Read a peer's sibling metadata file, or NULL. */
static cJSON *
read_meta(const char *dir, const char *id)
{
	char path[400];
	autofree char *buf = NULL;

	(void)snprintf(path, sizeof(path), "%s/%s.json", dir, id);
	if (clm_read_file(path, &buf, NULL) != 0)
		return NULL;
	return cJSON_Parse(buf);
}

/* True if the process that wrote the peer's metadata still runs. */
static bool
meta_pid_alive(const char *dir, const char *id)
{
	json_cleanup cJSON *meta = read_meta(dir, id);
	cJSON *pid =
	    meta != NULL ? cJSON_GetObjectItemCaseSensitive(meta, "pid") : NULL;

	if (pid == NULL || !cJSON_IsNumber(pid) || pid->valuedouble < 1)
		return false;
	return kill((pid_t)pid->valuedouble, 0) == 0 || errno == EPERM;
}

/*
 * True if a peer answers on the socket. The connect does not block, so a
 * stuck peer cannot stall the caller. With a full listen queue, Linux says
 * EAGAIN and the BSDs say ECONNREFUSED. A dead peer's socket and metadata
 * are removed.
 */
static bool
peer_alive(const char *dir, const char *id)
{
	char sock[400], meta[400];
	struct sockaddr_un sa;
	int fd, e;

	(void)snprintf(sock, sizeof(sock), "%s/%s.sock", dir, id);
	if (strlen(sock) >= sizeof(sa.sun_path))
		return false;
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return true; /* cannot tell; do not reap */
	(void)fcntl(fd, F_SETFL, O_NONBLOCK);
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, sock, strlen(sock) + 1);
	e = connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 ? 0 : errno;
	(void)close(fd);
	if (e != ECONNREFUSED && e != ENOENT)
		return true;
#ifdef __linux__
	/* Linux refuses only when nothing listens. */
	if (e == ECONNREFUSED || !meta_pid_alive(dir, id)) {
#else
	if (!meta_pid_alive(dir, id)) {
#endif
		(void)unlink(sock);
		(void)snprintf(meta, sizeof(meta), "%s/%s.json", dir, id);
		(void)unlink(meta);
		return false;
	}
	return e != ENOENT;
}

static bool
is_listener(const cJSON *meta)
{
	const char *kind = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(meta, "kind"));

	return kind != NULL && strcmp(kind, "listener") == 0;
}

/*
 * Every live peer in dir as a JSON array, without self_id (NULL lists all).
 * Also reaps sockets left by an instance that died, since a failed connect
 * is the only way to tell.
 */
static cJSON *
list_peers(const char *dir, const char *self_id)
{
	cJSON *arr = cJSON_CreateArray();
	DIR *d;
	struct dirent *de;

	if (arr == NULL)
		return NULL;
	d = opendir(dir);
	if (d == NULL)
		return arr;
	while ((de = readdir(d)) != NULL) {
		char id[64];
		size_t n = strlen(de->d_name);
		cJSON *meta, *entry;

		if (n <= 5 || strcmp(de->d_name + n - 5, ".sock") != 0)
			continue;
		if (n - 5 >= sizeof(id))
			continue;
		memcpy(id, de->d_name, n - 5);
		id[n - 5] = '\0';
		if (self_id != NULL && strcmp(id, self_id) == 0)
			continue;
		if (!peer_alive(dir, id))
			continue;

		entry = cJSON_CreateObject();
		if (entry == NULL)
			break;
		cJSON_AddStringToObject(entry, "id", id);
		meta = read_meta(dir, id);
		/* A listener id is a name; a session id is shown by its tail.
		 */
		cJSON_AddStringToObject(entry, "short",
		    strlen(id) > 8 && !is_listener(meta) ? id + strlen(id) - 8
		                                         : id);
		if (meta != NULL) {
			cJSON *k;
			static const char *keys[] = {
			    "name", "model", "cwd", "started", "kind"};
			size_t i;

			for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
				k = cJSON_GetObjectItemCaseSensitive(
				    meta, keys[i]);
				if (k != NULL)
					cJSON_AddItemToObject(entry, keys[i],
					    cJSON_Duplicate(k, 1));
			}
			cJSON_Delete(meta);
		}
		cJSON_AddItemToArray(arr, entry);
	}
	(void)closedir(d);
	return arr;
}

/*
 * Resolve a caller-supplied target to a full session id. A whole id or a
 * whole name wins over a part of an id. *nhits says how many peers matched
 * at the level that decided; the id is returned only when exactly one did.
 */
static char *
resolve_target(
    const char *dir, const char *self_id, const char *want, int *nhits)
{
	json_cleanup cJSON *peers = NULL;
	cJSON *e;
	const char *exact = NULL, *part = NULL;
	int nexact = 0, npart = 0;

	*nhits = 0;
	if (want == NULL || want[0] == '\0')
		return NULL;
	peers = list_peers(dir, self_id);
	if (peers == NULL)
		return NULL;
	cJSON_ArrayForEach(e, peers)
	{
		cJSON *id = cJSON_GetObjectItemCaseSensitive(e, "id");
		cJSON *name = cJSON_GetObjectItemCaseSensitive(e, "name");

		if (!cJSON_IsString(id))
			continue;
		if (strcmp(id->valuestring, want) == 0 ||
		    (cJSON_IsString(name) &&
		        strcmp(name->valuestring, want) == 0)) {
			if (nexact++ == 0)
				exact = id->valuestring;
		} else if (strstr(id->valuestring, want) != NULL) {
			if (npart++ == 0)
				part = id->valuestring;
		}
	}
	if (nexact > 0) {
		*nhits = nexact;
		return nexact == 1 ? strdup(exact) : NULL;
	}
	*nhits = npart;
	return npart == 1 ? strdup(part) : NULL;
}

/*
 * Send text to the one peer in dir that want names, signed from/from_name;
 * to (tolen bytes) gets its full session id. Returns what clm_peer_send
 * documents, with the recipient's reason in err.
 */
static int
send_message(const char *dir, const char *self_id, const char *want,
    const char *from, const char *from_name, const char *text, bool wants_reply,
    char *to, size_t tolen, char *err, size_t errlen)
{
	json_cleanup cJSON *msg = NULL;
	autofree char *target = NULL;
	autofree char *body = NULL;
	autofree char *line = NULL;
	char path[400];
	int hits;

	err[0] = '\0';
	if (strlen(text) > PEER_MSG_MAX)
		return -EMSGSIZE;
	msg = cJSON_CreateObject();
	if (msg == NULL)
		return -ENOMEM;
	cJSON_AddNumberToObject(msg, "v", 1);
	cJSON_AddStringToObject(msg, "from", from);
	cJSON_AddStringToObject(msg, "from_name", from_name);
	cJSON_AddStringToObject(msg, "text", text);
	if (wants_reply)
		cJSON_AddTrueToObject(msg, "reply");
	body = cJSON_PrintUnformatted(msg);
	if (body == NULL || asprintf(&line, "%s\n", body) < 0)
		return -ENOMEM;
	/* The recipient's buffer bounds the encoded line, not the text. */
	if (strlen(line) > PEER_LINE_MAX)
		return -EMSGSIZE;
	target = resolve_target(dir, self_id, want, &hits);
	if (target == NULL)
		return hits == 0 ? -ENOENT : -EEXIST;
	(void)snprintf(to, tolen, "%s", target);
	(void)snprintf(path, sizeof(path), "%s/%s.sock", dir, target);
	return send_line(path, line, err, errlen);
}

/* ------------------------------------------------------------------ */
/* Without a running agent                                             */
/* ------------------------------------------------------------------ */

char *
clm_peer_list(void)
{
	json_cleanup cJSON *peers = NULL;
	char dir[256];

	if (peer_dir(dir, sizeof(dir)) < 0)
		return NULL;
	peers = list_peers(dir, NULL);
	return peers != NULL ? cJSON_PrintUnformatted(peers) : NULL;
}

int
clm_peer_send(const char *target, const char *from, const char *from_name,
    const char *text, char *to, size_t tolen, char *err, size_t errlen)
{
	char dir[256];
	int r;

	if (target == NULL || from == NULL || text == NULL || to == NULL ||
	    tolen == 0 || err == NULL || errlen == 0)
		return -EINVAL;
	r = peer_dir(dir, sizeof(dir));
	if (r < 0)
		return r;
	return send_message(dir, NULL, target, from,
	    from_name != NULL ? from_name : from, text, false, to, tolen, err,
	    errlen);
}

/* ------------------------------------------------------------------ */
/* Tools                                                               */
/* ------------------------------------------------------------------ */

static void
tool_agents_list(struct clm_tool_invocation *inv, void *user)
{
	json_cleanup cJSON *peers = NULL;
	autofree char *out = NULL;

	(void)user;
	if (the_peer == NULL) {
		clm_tool_fail(inv, "peer messaging is not running");
		return;
	}
	peers = list_peers(the_peer->dir, the_peer->id);
	if (peers == NULL) {
		clm_tool_fail(inv, "out of memory");
		return;
	}
	if (cJSON_GetArraySize(peers) == 0) {
		clm_tool_complete(inv, "no other agents are running");
		return;
	}
	out = cJSON_PrintUnformatted(peers);
	clm_tool_complete(inv, out != NULL ? out : "[]");
}

static void
tool_agent_send(struct clm_tool_invocation *inv, void *user)
{
	const char *args = clm_tool_invocation_args(inv);
	json_cleanup cJSON *in = NULL;
	cJSON *to, *text;
	char note[256];
	char err[128];
	char id[64];
	int r;

	(void)user;
	if (the_peer == NULL) {
		clm_tool_fail(inv, "peer messaging is not running");
		return;
	}
	in = args != NULL ? cJSON_Parse(args) : NULL;
	to = in ? cJSON_GetObjectItemCaseSensitive(in, "to") : NULL;
	text = in ? cJSON_GetObjectItemCaseSensitive(in, "text") : NULL;
	if (!cJSON_IsString(to) || !cJSON_IsString(text)) {
		clm_tool_fail(inv, "need 'to' and 'text'");
		return;
	}
	if (strcmp(to->valuestring, CLM_PEER_CLI_ID) == 0) {
		clm_tool_fail(inv,
		    "cli is a sender that cannot receive messages; put your "
		    "answer in your normal reply");
		return;
	}
	/* A client-only run has no socket, so it signs as one that cannot
	 * take a reply. */
	r = send_message(the_peer->dir, the_peer->id, to->valuestring,
	    the_peer->id[0] != '\0' ? the_peer->id : CLM_PEER_CLI_ID,
	    the_peer->name, text->valuestring, false, id, sizeof(id), err,
	    sizeof(err));
	if (r == -ENOENT || r == -EEXIST) {
		clm_tool_fail(
		    inv, "no single agent matches that id; call agents_list");
		return;
	}
	if (r == -EMSGSIZE) {
		clm_tool_fail(inv, "message too long");
		return;
	}
	if (r < 0) {
		(void)snprintf(note, sizeof(note), "delivery failed: %s",
		    err[0] != '\0' ? err : strerror(-r));
		clm_tool_fail(inv, note);
		return;
	}
	if (r > 0) {
		(void)snprintf(note, sizeof(note),
		    "sent to %s, which has not answered; it is busy and reads "
		    "the message when it is free. Do not send it again",
		    id);
		clm_tool_complete(inv, note);
		return;
	}
	(void)snprintf(note, sizeof(note), "delivered to %s", id);
	clm_tool_complete(inv, note);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* The listening handle lives inside the peer, so the peer must outlive the
 * close that libuv finishes on a later turn of the loop. */
static void
peer_server_closed(uv_handle_t *h)
{
	free(h->data);
}

/* Write the metadata to a temporary file and rename it into place, so a
 * listing never reads it half-written. */
static void
write_meta_file(const char *path, const char *id, const char *name,
    const char *model, const char *kind, time_t started)
{
	json_cleanup cJSON *meta = cJSON_CreateObject();
	autofree char *text = NULL;
	char cwd[256], tmp[340];
	size_t tlen;
	char *nt;
	int fd, r;

	if (meta == NULL)
		return;
	if (getcwd(cwd, sizeof(cwd)) == NULL)
		(void)snprintf(cwd, sizeof(cwd), "?");
	cJSON_AddStringToObject(meta, "id", id);
	cJSON_AddStringToObject(meta, "name", name);
	cJSON_AddStringToObject(meta, "model", model != NULL ? model : "?");
	cJSON_AddStringToObject(meta, "cwd", cwd);
	if (kind != NULL)
		cJSON_AddStringToObject(meta, "kind", kind);
	cJSON_AddNumberToObject(meta, "pid", (double)getpid());
	cJSON_AddNumberToObject(meta, "started", (double)started);
	text = cJSON_PrintUnformatted(meta);
	if (text == NULL)
		return;
	tlen = strlen(text);
	nt = realloc(text, tlen + 2); /* room for a trailing newline */
	if (nt == NULL)
		return;
	text = nt;
	text[tlen] = '\n';
	text[tlen + 1] = '\0';
	(void)snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	r = clm_write_all(fd, text, tlen + 1);
	if (close(fd) != 0 || r != 0 || rename(tmp, path) != 0)
		(void)unlink(tmp);
}

static void
write_meta(struct clm_peer *p, const char *model)
{
	write_meta_file(p->meta_path, p->id, p->name, model, NULL, p->started);
}

int
clm_peer_start(struct clm_agent *agent, uv_loop_t *loop, const char *id,
    const char *name, const char *model, clm_peer_msg_cb cb, void *user,
    struct clm_peer **out)
{
	struct clm_peer *p;
	int r;

	if (agent == NULL || loop == NULL || out == NULL)
		return -EINVAL;
	*out = NULL;

	p = calloc(1, sizeof(*p));
	if (p == NULL)
		return -ENOMEM;
	p->agent = agent;
	p->loop = loop;
	p->cb = cb;
	p->cb_user = user;
	p->started = time(NULL);
	(void)snprintf(p->id, sizeof(p->id), "%s", id != NULL ? id : "");
	(void)snprintf(
	    p->name, sizeof(p->name), "%s", name != NULL ? name : "clm");

	r = peer_dir(p->dir, sizeof(p->dir));
	if (r < 0) {
		free(p);
		return r;
	}
	/* No id means client only: this process can find and message the
	 * agents that are running, but does not announce itself. A oneshot
	 * exits in seconds, and a socket that answers for that long is worse
	 * than no socket at all. */
	if (id == NULL) {
		the_peer = p;
		*out = p;
		return 0;
	}

	(void)snprintf(
	    p->sock_path, sizeof(p->sock_path), "%s/%s.sock", p->dir, id);
	(void)snprintf(
	    p->meta_path, sizeof(p->meta_path), "%s/%s.json", p->dir, id);

	/* The same session can be open in another process. Leave its socket
	 * alone: removing it would cut that process off. peer_alive removes
	 * the socket of a session whose process died. */
	if (peer_alive(p->dir, id)) {
		free(p);
		return -EADDRINUSE;
	}
	(void)unlink(p->sock_path);

	if (uv_pipe_init(loop, &p->server, 0) != 0) {
		free(p);
		return -EIO;
	}
	p->server.data = p;
	r = uv_pipe_bind(&p->server, p->sock_path);
	if (r != 0) {
		uv_close((uv_handle_t *)&p->server, peer_server_closed);
		return -EADDRINUSE;
	}
	r = uv_listen((uv_stream_t *)&p->server, 8, on_connection);
	if (r != 0) {
		uv_close((uv_handle_t *)&p->server, peer_server_closed);
		(void)unlink(p->sock_path);
		return -EIO;
	}
	p->listening = true;
	(void)chmod(p->sock_path, 0600);
	{
		struct stat st;

		if (stat(p->sock_path, &st) == 0) {
			p->sock_dev = st.st_dev;
			p->sock_ino = st.st_ino;
		}
	}
	write_meta(p, model);

	the_peer = p;
	*out = p;
	return 0;
}

void
clm_peer_set_model(struct clm_peer *p, const char *model)
{
	if (p == NULL || p->meta_path[0] == '\0')
		return;
	write_meta(p, model);
}

int
clm_peer_register_tools(struct clm_agent *agent)
{
	const struct clm_tool_def list_def = {
	    .name = "agents_list",
	    .description = "list the other clm agents running for this user, "
	                   "with their session id, name, model, and directory",
	    .params_schema = "{\"type\":\"object\",\"properties\":{}}",
	    .invoke = tool_agents_list,
	    .flags = CLM_TOOL_NO_PROMPT, /* read-only */
	};
	const struct clm_tool_def send_def = {
	    .name = "agent_send",
	    .description =
	        "send a text message to another clm agent; it reaches that "
	        "agent at its next model call and cannot make it run "
	        "anything. The "
	        "recipient is told your session id and can reply to it, but "
	        "say in the text that you want a reply, and include your own "
	        "session id when asking it to tell someone else where to "
	        "reach you",
	    .params_schema = "{\"type\":\"object\","
	                     "\"properties\":{"
	                     "\"to\":{\"type\":\"string\",\"description\":"
	                     "\"session id (or any unambiguous part of one) "
	                     "from agents_list\"},"
	                     "\"text\":{\"type\":\"string\",\"description\":"
	                     "\"what to say\"}},"
	                     "\"required\":[\"to\",\"text\"]}",
	    .invoke = tool_agent_send,
	};
	int r = clm_tool_add(agent, &list_def);

	if (r < 0)
		return r;
	return clm_tool_add(agent, &send_def);
}

void
clm_peer_free(struct clm_peer *p)
{
	struct stat st;

	if (p == NULL)
		return;
	/* Remove the socket only if it is still the one this peer bound. */
	if (p->sock_path[0] != '\0' && stat(p->sock_path, &st) == 0 &&
	    st.st_dev == p->sock_dev && st.st_ino == p->sock_ino) {
		(void)unlink(p->sock_path);
		(void)unlink(p->meta_path);
	}
	while (p->conns != NULL)
		conn_close(p->conns);
	if (the_peer == p)
		the_peer = NULL;
	if (p->listening && !uv_is_closing((uv_handle_t *)&p->server)) {
		uv_close((uv_handle_t *)&p->server, peer_server_closed);
		return;
	}
	free(p);
}

/* ------------------------------------------------------------------ */
/* Listening without an agent                                          */
/* ------------------------------------------------------------------ */

struct clm_peer_listener {
	int fd;
	char dir[256];
	char id[64];
	char sock_path[320];
	char meta_path[320];
	dev_t sock_dev;
	ino_t sock_ino;
};

/* A name others can address: letters, digits, '.', '_' and '-'. */
static bool
valid_name(const char *s)
{
	size_t n = strlen(s);

	if (n == 0 || n >= 64 || s[0] == '.' || strcmp(s, CLM_PEER_CLI_ID) == 0)
		return false;
	for (; *s != '\0'; s++)
		if (!isalnum((unsigned char)*s) && *s != '.' && *s != '_' &&
		    *s != '-')
			return false;
	return true;
}

/* True if a live peer already answers to name, as its id or its name. */
static bool
name_taken(const char *dir, const char *name)
{
	json_cleanup cJSON *peers = list_peers(dir, NULL);
	cJSON *e;

	cJSON_ArrayForEach(e, peers)
	{
		const char *id = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "id"));
		const char *nm = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(e, "name"));

		if ((id != NULL && strcmp(id, name) == 0) ||
		    (nm != NULL && strcmp(nm, name) == 0))
			return true;
	}
	return false;
}

static int
listen_bind(struct clm_peer_listener *l)
{
	struct sockaddr_un sa;
	struct stat st;
	int r;

	if (strlen(l->sock_path) >= sizeof(sa.sun_path))
		return -ENAMETOOLONG;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, l->sock_path, strlen(l->sock_path) + 1);
	l->fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (l->fd < 0)
		return -errno;
	(void)fcntl(l->fd, F_SETFD, FD_CLOEXEC);
	r = bind(l->fd, (struct sockaddr *)&sa, sizeof(sa));
	/* A socket left by a dead listener: peer_alive removes it. */
	if (r != 0 && errno == EADDRINUSE && !peer_alive(l->dir, l->id))
		r = bind(l->fd, (struct sockaddr *)&sa, sizeof(sa));
	if (r != 0)
		return -errno;
	(void)chmod(l->sock_path, 0600);
	if (listen(l->fd, 8) != 0) {
		r = -errno;
		(void)unlink(l->sock_path);
		return r;
	}
	if (stat(l->sock_path, &st) == 0) {
		l->sock_dev = st.st_dev;
		l->sock_ino = st.st_ino;
	}
	return 0;
}

int
clm_peer_listen_open(
    const char *id, const char *name, struct clm_peer_listener **out)
{
	struct clm_peer_listener *l;
	int r;

	if (id == NULL || out == NULL)
		return -EINVAL;
	*out = NULL;
	if (!valid_name(id))
		return -EINVAL;
	l = calloc(1, sizeof(*l));
	if (l == NULL)
		return -ENOMEM;
	l->fd = -1;
	(void)snprintf(l->id, sizeof(l->id), "%s", id);
	r = peer_dir(l->dir, sizeof(l->dir));
	if (r == 0 && name_taken(l->dir, id))
		r = -EADDRINUSE;
	if (r == 0) {
		(void)snprintf(l->sock_path, sizeof(l->sock_path), "%s/%s.sock",
		    l->dir, id);
		(void)snprintf(l->meta_path, sizeof(l->meta_path), "%s/%s.json",
		    l->dir, id);
		r = listen_bind(l);
	}
	if (r < 0) {
		if (l->fd >= 0)
			(void)close(l->fd);
		free(l);
		return r;
	}
	write_meta_file(l->meta_path, id, name != NULL ? name : id, "-",
	    "listener", time(NULL));
	*out = l;
	return 0;
}

const char *
clm_peer_listen_id(const struct clm_peer_listener *l)
{
	return l != NULL ? l->id : NULL;
}

static long long
now_ms(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * Read one message from an accepted connection and answer it. Returns 0
 * with msg filled, or -1 if the message was refused or never finished.
 */
static int
listen_take(int c, const char *only_from, struct clm_peer_msg *msg)
{
	autofree char *buf = malloc(PEER_LINE_MAX + 1);
	struct peer_line l = {0};
	struct pollfd pfd;
	size_t len = 0;
	char ack[192];
	int r = -1;

	if (buf == NULL)
		return -1;
	no_sigpipe(c);
	while (len < PEER_LINE_MAX) {
		ssize_t n;

		pfd.fd = c;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, PEER_CONN_TIMEOUT_MS) <= 0)
			return -1; /* the sender stalled */
		n = read(c, buf + len, PEER_LINE_MAX - len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		len += (size_t)n;
	}
	buf[len] = '\0';
	if (len == 0)
		return -1;
	if (!parse_line(buf, &l))
		(void)snprintf(ack, sizeof(ack),
		    "{\"ok\":false,\"error\":\"malformed message\"}\n");
	else if (only_from != NULL && strcmp(l.from, only_from) != 0)
		(void)snprintf(ack, sizeof(ack),
		    "{\"ok\":false,\"error\":\"this listener takes a reply "
		    "from %.64s only\"}\n",
		    only_from);
	else if ((msg->text = strdup(l.text)) == NULL)
		(void)snprintf(ack, sizeof(ack),
		    "{\"ok\":false,\"error\":\"out of memory\"}\n");
	else {
		(void)snprintf(msg->from, sizeof(msg->from), "%s", l.from);
		(void)snprintf(msg->from_name, sizeof(msg->from_name), "%s",
		    l.name != NULL ? l.name : "");
		msg->wants_reply = l.wants_reply;
		(void)snprintf(ack, sizeof(ack), "{\"ok\":true}\n");
		r = 0;
	}
	cJSON_Delete(l.msg);
	(void)send(c, ack, strlen(ack), PEER_SEND_FLAGS);
	return r;
}

int
clm_peer_listen_next(struct clm_peer_listener *l, int timeout_ms,
    const char *only_from, struct clm_peer_msg *msg)
{
	long long deadline = now_ms() + timeout_ms;

	if (l == NULL || msg == NULL)
		return -EINVAL;
	memset(msg, 0, sizeof(*msg));
	for (;;) {
		struct pollfd pfd;
		int wait = -1, pr, c;

		if (timeout_ms >= 0) {
			long long left = deadline - now_ms();

			if (left <= 0)
				return -ETIMEDOUT;
			wait = left > 60000 ? 60000 : (int)left;
		}
		pfd.fd = l->fd;
		pfd.events = POLLIN;
		pr = poll(&pfd, 1, wait);
		if (pr < 0)
			return -errno; /* -EINTR on a signal */
		if (pr == 0)
			continue;
		c = accept(l->fd, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR)
				return -EINTR;
			continue;
		}
		pr = listen_take(c, only_from, msg);
		(void)close(c);
		if (pr == 0)
			return 0;
	}
}

void
clm_peer_listen_close(struct clm_peer_listener *l)
{
	struct stat st;

	if (l == NULL)
		return;
	if (l->fd >= 0)
		(void)close(l->fd);
	if (stat(l->sock_path, &st) == 0 && st.st_dev == l->sock_dev &&
	    st.st_ino == l->sock_ino) {
		(void)unlink(l->sock_path);
		(void)unlink(l->meta_path);
	}
	free(l);
}

int
clm_peer_request(const char *target, const char *from_name, const char *text,
    int timeout_ms, char **reply, char *to, size_t tolen, char *err,
    size_t errlen)
{
	struct clm_peer_listener *l = NULL;
	struct clm_peer_msg msg;
	char id[64];
	int r;

	if (target == NULL || text == NULL || reply == NULL || to == NULL ||
	    tolen == 0 || err == NULL || errlen == 0)
		return -EINVAL;
	*reply = NULL;
	err[0] = '\0';
	/* A pid is unique among live processes, and a dead one's socket is
	 * removed when found. */
	(void)snprintf(
	    id, sizeof(id), "%s-%ld", CLM_PEER_CLI_ID, (long)getpid());
	r = clm_peer_listen_open(id, from_name, &l);
	if (r < 0)
		return r;
	/* Bound before sending, so a fast reply has somewhere to go. */
	r = send_message(l->dir, l->id, target, l->id,
	    from_name != NULL ? from_name : l->id, text, true, to, tolen, err,
	    errlen);
	if (r >= 0)
		r = clm_peer_listen_next(l, timeout_ms, to, &msg);
	if (r == 0)
		*reply = msg.text;
	clm_peer_listen_close(l);
	return r;
}
