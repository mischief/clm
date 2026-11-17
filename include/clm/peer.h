// SPDX-License-Identifier: ISC

/*
 * Agent-to-agent messaging over a unix socket, one per running clm. Needs
 * libuv, so it lives in the desktop layer beside shell_exec, not in the
 * portable core. See libclmuv/peer.c.
 */
#ifndef CLM_PEER_H
#define CLM_PEER_H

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

/* The sender id of `clm send`. Nothing listens on it, so no reply reaches it.
 */
#define CLM_PEER_CLI_ID "cli"

#endif /* CLM_PEER_H */
