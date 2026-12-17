// SPDX-License-Identifier: ISC

/*
 * Agent-to-agent messaging over a unix socket, one per running clm. Needs
 * libuv, so it lives in the desktop layer beside shell_exec, not in the
 * portable core. See libclmuv/peer.c.
 */
#ifndef CLM_PEER_H
#define CLM_PEER_H

#include <stdbool.h>
#include <stddef.h>

#include "clm/clm_export.h"

struct clm_agent;
struct clm_peer;
struct uv_loop_s;

/*
 * Bind this agent's socket so other clm instances of the same user can find
 * and message it. `id` names the socket (the session id); `name` and `model`
 * are recorded for listings. A NULL id is client only: this agent can find
 * and message others without announcing itself, which is what a run too
 * short to be worth answering wants. Returns 0 or a negative errno;
 * -EADDRINUSE when another live process already serves this id.
 */
typedef void (*clm_peer_msg_cb)(
    const char *from, const char *name, const char *text, void *user);

CLM_API int clm_peer_start(struct clm_agent *agent, struct uv_loop_s *loop,
    const char *id, const char *name, const char *model, clm_peer_msg_cb cb,
    void *user, struct clm_peer **out);

/*
 * Register agents_list and agent_send. Their schemas do not vary with the
 * peers present, so the prompt prefix a provider caches stays put.
 */
CLM_API int clm_peer_register_tools(struct clm_agent *agent);

/*
 * Rewrite the model this agent announces to the others. The metadata file
 * is read by every listing, so a /model switch is otherwise reported as the
 * model the session started with.
 */
CLM_API void clm_peer_set_model(struct clm_peer *p, const char *model);

/* Stop listening and remove the socket and its metadata. */
CLM_API void clm_peer_free(struct clm_peer *p);

/*
 * The live agents of this user as a JSON array (id, short, name, model,
 * cwd, started), without a running agent of one's own. Reaps the sockets
 * of instances that died. The caller frees the string; NULL on error.
 */
CLM_API char *clm_peer_list(void);

/*
 * Send text, signed from/from_name, to the one agent that target names (any
 * part of its session id, or its whole id or name, which win over a part);
 * to gets its full id. Returns 0 when the recipient took it, 1 when it was
 * sent but the recipient did not answer in time (it is busy and reads it
 * later), or -ENOENT (no match), -EEXIST (several), -EMSGSIZE, or another
 * negative errno; err holds the recipient's reason when it refuses.
 */
CLM_API int clm_peer_send(const char *target, const char *from,
    const char *from_name, const char *text, char *to, size_t tolen, char *err,
    size_t errlen);

/* The sender id of `clm peer send` without --from. Nothing listens on it. */
#define CLM_PEER_CLI_ID "cli"

/*
 * A socket that receives messages without an agent, for a shell or a
 * script. It blocks; it needs no event loop.
 */
struct clm_peer_listener;

struct clm_peer_msg {
	char from[64];
	char from_name[128];
	char *text; /* the caller frees it */
	bool wants_reply;
};

/*
 * Bind a listener that other agents address as `id`: letters, digits, '.',
 * '_' and '-', not "cli". `name` is shown in listings, NULL for the id.
 * Returns 0, -EINVAL for a bad id, -EADDRINUSE when a live session or
 * listener already answers to it, or another negative errno.
 */
CLM_API int clm_peer_listen_open(
    const char *id, const char *name, struct clm_peer_listener **out);

CLM_API const char *clm_peer_listen_id(const struct clm_peer_listener *l);

/*
 * Wait for the next message, answer it, and fill msg. With only_from, a
 * message from any other id is refused and the wait goes on. timeout_ms < 0
 * waits forever. Returns 0, -ETIMEDOUT, -EINTR when a signal arrives, or
 * another negative errno.
 */
CLM_API int clm_peer_listen_next(struct clm_peer_listener *l, int timeout_ms,
    const char *only_from, struct clm_peer_msg *msg);

/* Close the listener and remove its socket and metadata. */
CLM_API void clm_peer_listen_close(struct clm_peer_listener *l);

/*
 * Send text to target and wait for one reply from it. A temporary listener
 * signs the message, and the message asks the recipient to reply. *reply
 * gets the text, which the caller frees. Returns 0, or the negative errno
 * of clm_peer_send or clm_peer_listen_next. A busy recipient that does not
 * take the message at once may still reply, so the wait goes on.
 */
CLM_API int clm_peer_request(const char *target, const char *from_name,
    const char *text, int timeout_ms, char **reply, char *to, size_t tolen,
    char *err, size_t errlen);

#endif /* CLM_PEER_H */
