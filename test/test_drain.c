// SPDX-License-Identifier: ISC
/*
 * Peer, MCP and HTTP teardown all finish inside uv_close callbacks, so a
 * frontend that abandons the loop after the last *_free frees none of them.
 * Guard: a frontend's teardown leaves no handle on the loop.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <uv.h>

#include "clm/clm.h"
#include "clm/host_uv.h"
#include "clm/mcp.h"
#include "clm/peer.h"
#include "canned.h"
#include "loop_drain.h"
#include "tap.h"
#include "tmpdir.h"

#define CHECK(cond, msg) TAP_CHECK(cond, msg)

static void
count_handle(uv_handle_t *h, void *arg)
{
	(void)h;
	(*(int *)arg)++;
}

static int
live_handles(uv_loop_t *loop)
{
	int n = 0;

	uv_walk(loop, count_handle, &n);
	return n;
}

static int
test_drain(void *arg)
{
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm-drain-test-XXXXXX");
	struct clm_cfg cfg = {0};
	struct clm_host *host = NULL;
	struct clm_agent *agent = NULL;
	struct clm_peer *peer = NULL;
	struct clm_mcp_client *mcp = NULL;
	struct clm_mcp_server_cfg mcp_cfg = {0};
	char *const argv[] = {(char *)"/bin/cat", NULL};
	uv_loop_t loop;
	int i;

	(void)arg;
	CHECK(uv_loop_init(&loop) == 0, "loop init");
	CHECK(mkdtemp(dir) != NULL, "temp runtime dir");
	(void)setenv("XDG_RUNTIME_DIR", dir, 1);

	/* Nothing listens on port 1, so the health probe this starts fails
	 * fast; the point is the handles it leaves behind. */
	cfg.api_key = "test";
	cfg.base_url = "http://127.0.0.1:1/v1/chat/completions";
	cfg.provider = CLM_PROVIDER_OPENAI;
	cfg.model = "test-model";
	CHECK(clm_host_uv_new(&loop, &host) == 0, "clm_host_uv_new");
	CHECK(clm_agent_new(&cfg, host, NULL, NULL, &agent) == 0,
	    "clm_agent_new");
	CHECK(clm_peer_start(
	          agent, &loop, "draintest", "t", "m", NULL, NULL, &peer) == 0,
	    "clm_peer_start");

	/* cat speaks no MCP, so the handshake never completes -- what matters
	 * is the spawned child and its pipes. */
	mcp_cfg.name = "drain";
	mcp_cfg.transport = CLM_MCP_STDIO;
	mcp_cfg.argv = argv;
	CHECK(clm_mcp_connect(agent, &loop, &mcp_cfg, NULL, NULL, NULL, &mcp) ==
	        0,
	    "clm_mcp_connect");

	for (i = 0; i < 10; i++)
		uv_run(&loop, UV_RUN_NOWAIT);
	CHECK(live_handles(&loop) > 0, "the loop is carrying handles");

	clm_mcp_client_free(mcp);
	clm_peer_free(peer);
	clm_agent_free(agent);
	clm_host_uv_free(host);
	CHECK(clm_drain_loop(&loop) == 0, "the drain leaves no handle behind");
	test_rm_runtime(dir);
	return 0;
}

/*
 * A turn still in flight at exit belongs to a completion callback that an
 * abandoned loop never runs, so the exit path cancels it first.
 */
static int
test_settle(void *arg)
{
	struct clm_cfg cfg = {0};
	struct clm_host *host = NULL;
	struct clm_agent *agent = NULL;
	struct canned_server *srv;
	char url[128];
	uv_loop_t loop;
	int i;

	(void)arg;
	CHECK(uv_loop_init(&loop) == 0, "loop init");
	srv = canned_start(&loop);
	CHECK(srv != NULL, "canned server");
	if (srv == NULL)
		return 1;
	/* Held open, so the turn is still waiting on the model. */
	canned_pause_next(srv);
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));

	cfg.api_key = "test";
	cfg.base_url = url;
	cfg.provider = CLM_PROVIDER_OPENAI;
	cfg.model = "test-model";
	CHECK(clm_host_uv_new(&loop, &host) == 0, "clm_host_uv_new");
	CHECK(clm_agent_new(&cfg, host, NULL, NULL, &agent) == 0,
	    "clm_agent_new");
	CHECK(clm_agent_submit(agent, "hi") == 0, "submit");
	for (i = 0; i < 200 && canned_request_count(srv) == 0; i++)
		uv_run(&loop, UV_RUN_NOWAIT);
	CHECK(canned_request_count(srv) == 1, "the request is with the server");
	CHECK(clm_agent_get_state(agent) == CLM_STATE_THINKING,
	    "the turn is in flight");

	clm_settle_turn(agent, &loop);
	CHECK(clm_agent_get_state(agent) != CLM_STATE_THINKING,
	    "the turn is settled before teardown");

	clm_agent_free(agent);
	clm_host_uv_free(host);
	canned_stop(srv);
	CHECK(clm_drain_loop(&loop) == 0, "the drain leaves no handle behind");
	return 0;
}

/*
 * uv_spawn runs uv__handle_init on the uv_process_t before anything that can
 * fail and does not undo it on its error path, and the stdio pipes are on the
 * loop before that. A connect that fails to exec must still get all three off
 * the loop -- freeing the client outright left the handle queue pointing into
 * freed memory, which only surfaced at uv_loop_close.
 */
static int
test_mcp_spawn_failure(void *arg)
{
	struct clm_cfg cfg = {0};
	struct clm_host *host = NULL;
	struct clm_agent *agent = NULL;
	struct clm_mcp_client *mcp = (struct clm_mcp_client *)1;
	struct clm_mcp_server_cfg mcp_cfg = {0};
	char *const argv[] = {(char *)"/nonexistent/clm-test-mcp-server", NULL};
	uv_loop_t loop;
	int before, i;

	(void)arg;
	CHECK(uv_loop_init(&loop) == 0, "loop init");
	cfg.api_key = "test";
	cfg.base_url = "http://127.0.0.1:1/v1/chat/completions";
	cfg.provider = CLM_PROVIDER_OPENAI;
	cfg.model = "test-model";
	CHECK(clm_host_uv_new(&loop, &host) == 0, "clm_host_uv_new");
	CHECK(clm_agent_new(&cfg, host, NULL, NULL, &agent) == 0,
	    "clm_agent_new");

	for (i = 0; i < 10; i++)
		uv_run(&loop, UV_RUN_NOWAIT);
	before = live_handles(&loop);

	mcp_cfg.name = "nosuch";
	mcp_cfg.transport = CLM_MCP_STDIO;
	mcp_cfg.argv = argv;
	CHECK(clm_mcp_connect(agent, &loop, &mcp_cfg, NULL, NULL, NULL, &mcp) !=
	        0,
	    "connecting to a missing binary fails");
	CHECK(mcp == NULL, "and hands back no client");

	/* The closes it started land on the next turns of the loop. */
	for (i = 0; i < 10; i++)
		uv_run(&loop, UV_RUN_NOWAIT);
	CHECK(live_handles(&loop) == before,
	    "the failed spawn leaves nothing extra on the loop");

	clm_agent_free(agent);
	clm_host_uv_free(host);
	CHECK(clm_drain_loop(&loop) == 0, "the drain leaves no handle behind");
	return 0;
}

/*
 * The drain's return value is what the frontends read before freeing the
 * struct their handles live in, so a handle it could not settle has to come
 * back as UV_EBUSY rather than success.
 */
static void
tick(uv_timer_t *t)
{
	(void)t;
}

static int
test_drain_reports_busy(void *arg)
{
	uv_loop_t loop;
	uv_timer_t stuck;

	(void)arg;
	CHECK(uv_loop_init(&loop) == 0, "loop init");
	/* Never closed, and repeating, so the loop is never out of work. */
	CHECK(uv_timer_init(&loop, &stuck) == 0, "timer init");
	CHECK(uv_timer_start(&stuck, tick, 10, 10) == 0, "timer start");

	CHECK(clm_drain_loop(&loop) == UV_EBUSY,
	    "a handle the drain cannot settle is reported, not ignored");

	uv_close((uv_handle_t *)&stuck, NULL);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "loop close");
	return 0;
}

int
main(void)
{
	TAP_ADD("teardown settles every uv handle", test_drain, NULL);
	TAP_ADD("teardown settles a turn in flight", test_settle, NULL);
	TAP_ADD("a failed MCP spawn leaves no handle behind",
	    test_mcp_spawn_failure, NULL);
	TAP_ADD("the drain reports a handle it could not settle",
	    test_drain_reports_busy, NULL);
	return tap_run();
}
