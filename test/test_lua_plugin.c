// SPDX-License-Identifier: ISC
/*
 * test_lua_plugin -- verify that Lua plugins load and tools get registered.
 * Only built at all when lib/'s lua feature is enabled (test/meson.build);
 * see the clmlua split in lib/meson.build.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <uv.h>

#include "clm/clm.h"
#include "clm/host_uv.h"
#include "clm/internal.h"
#include "clm/lua_plugin.h"
#include "canned.h"
#include "tap.h"
#include "tmpdir.h"

#include "cfg_tuning.h"

#define CHECK(cond, msg) TAP_CHECK(cond, msg)

struct pending_host;

struct clm_http_call {
	struct pending_host *owner;
	int active;
};

struct clm_timer {
	struct pending_host *owner;
	clm_timer_cb cb;
	void *arg;
	uint64_t ms;
	int active;
};

struct pending_host {
	struct clm_http_call http_call;
	struct clm_timer timer;
	clm_http_success_cb http_success;
	clm_http_error_cb http_error;
	void *http_user;
	clm_timer_cb timer_cb;
	void *timer_arg;
	int http_cancelled;
	int timer_cancelled;
};

static int
pending_http_post(void *ctx, const struct clm_http_req *req,
    clm_http_success_cb success, clm_http_error_cb error, clm_http_data_cb data,
    void *user, struct clm_http_call **out)
{
	struct pending_host *pending = ctx;

	(void)req;
	(void)data;
	pending->http_call.owner = pending;
	pending->http_success = success;
	pending->http_error = error;
	pending->http_user = user;
	*out = &pending->http_call;
	return 0;
}

static void
pending_http_cancel(struct clm_http_call *call)
{
	call->owner->http_cancelled++;
}

static int
pending_timer_set(
    void *ctx, uint64_t ms, clm_timer_cb cb, void *arg, struct clm_timer **out)
{
	struct pending_host *pending = ctx;

	(void)ms;
	pending->timer.owner = pending;
	pending->timer_cb = cb;
	pending->timer_arg = arg;
	*out = &pending->timer;
	return 0;
}

static void
pending_timer_cancel(struct clm_timer *timer)
{
	timer->owner->timer_cancelled++;
}

static int
start_pending_tool(
    struct clm_agent *agent, struct pending_host *pending, const char *name)
{
	clm_http_success_cb completion;
	struct clm_http_response response = {0};
	char json[512];
	void *completion_user;
	int r;

	r = clm_agent_submit(agent, "run the pending tool");
	if (r < 0 || pending->http_success == NULL)
		return r < 0 ? r : -EIO;
	completion = pending->http_success;
	completion_user = pending->http_user;
	/* The turn is gone after its completion: keep only a later call. */
	pending->http_success = NULL;
	pending->http_error = NULL;
	pending->http_user = NULL;
	(void)snprintf(json, sizeof(json),
	    "{\"choices\":[{\"message\":{\"role\":\"assistant\","
	    "\"content\":null,\"tool_calls\":[{\"id\":\"pending-1\","
	    "\"type\":\"function\",\"function\":{\"name\":\"%s\","
	    "\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}",
	    name);
	response.status_code = 200;
	response.body = strdup(json);
	if (response.body == NULL)
		return -ENOMEM;
	completion(&response, completion_user);
	return 0;
}

static int
pending_setup(struct pending_host *pending, struct clm_host *host,
    struct clm_agent **agent, struct clm_lua_env **env)
{
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://pending.invalid/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	    .stream = 0,
	};
	int r;

	memset(host, 0, sizeof(*host));
	host->http_post = pending_http_post;
	host->http_cancel = pending_http_cancel;
	host->timer_set = pending_timer_set;
	host->timer_cancel = pending_timer_cancel;
	host->ctx = pending;
	r = clm_agent_new(&cfg, host, NULL, NULL, agent);
	if (r < 0)
		return r;
	r = clm_lua_env_new(*agent, env);
	if (r < 0)
		return r;
	return clm_lua_load_plugins(*env, "test/plugins_teardown");
}

static int
test_pending_http_teardown(void)
{
	struct pending_host pending = {0};
	struct clm_host host;
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	clm_http_error_cb late_error;
	void *late_user;
	int r;

	r = pending_setup(&pending, &host, &agent, &env);
	CHECK(r == 0, "pending http setup");
	if (r < 0)
		return 1;
	r = start_pending_tool(agent, &pending, "pending_http");
	CHECK(r == 0, "pending http dispatch");
	CHECK(pending.http_error != NULL, "pending http request started");
	late_error = pending.http_error;
	late_user = pending.http_user;

	clm_lua_env_free(env);
	CHECK(pending.http_cancelled == 1, "pending http request cancelled");
	clm_agent_free(agent);
	if (late_error != NULL)
		late_error(-ECANCELED, "cancelled", late_user);
	return 0;
}

static int
test_pending_sleep_teardown(void)
{
	struct pending_host pending = {0};
	struct clm_host host;
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	int r;

	r = pending_setup(&pending, &host, &agent, &env);
	CHECK(r == 0, "pending sleep setup");
	if (r < 0)
		return 1;
	r = start_pending_tool(agent, &pending, "pending_sleep");
	CHECK(r == 0, "pending sleep dispatch");
	CHECK(pending.timer_cb != NULL, "pending sleep timer started");

	clm_lua_env_free(env);
	CHECK(pending.timer_cancelled == 1, "pending sleep timer cancelled");
	clm_agent_free(agent);
	return 0;
}

static int
test_plugin_loads(void)
{
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	uv_loop_t *loop = uv_default_loop();
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://127.0.0.1:1/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	    .stream = 0,
	};
	int r;

	struct clm_host *host = NULL;
	r = clm_host_uv_new(loop, &host);
	CHECK(r == 0, "host creation");
	r = clm_agent_new(&cfg, host, NULL, NULL, &agent);
	CHECK(r == 0, "agent creation");
	if (r != 0)
		return 1;

	r = clm_lua_env_new(agent, &env);
	CHECK(r == 0, "lua env creation");

	r = clm_lua_load_plugins(env, "plugins");
	CHECK(r == 0, "plugin loading");

	/* Verify the reverse_string tool was registered. */
	int found = 0;
	struct clm_tool *rt;
	TAILQ_FOREACH(rt, &agent->tools, entries)
	{
		if (strcmp(rt->name, "reverse_string") == 0) {
			found = 1;
			CHECK(rt->description != NULL, "tool has description");
			CHECK(rt->params_schema != NULL,
			    "tool has params_schema");
			CHECK(rt->invoke != NULL, "tool has invoke function");
			break;
		}
	}
	CHECK(found, "reverse_string tool found in registry");

	/* Verify the schema is valid JSON. */
	if (found) {
		TAILQ_FOREACH(rt, &agent->tools, entries)
		{
			if (strcmp(rt->name, "reverse_string") != 0)
				continue;
			cJSON *schema = cJSON_Parse(rt->params_schema);
			CHECK(schema != NULL, "params_schema is valid JSON");
			if (schema) {
				cJSON *props = cJSON_GetObjectItemCaseSensitive(
				    schema, "properties");
				CHECK(props != NULL, "schema has properties");
				if (props) {
					cJSON *text_prop =
					    cJSON_GetObjectItemCaseSensitive(
					        props, "text");
					CHECK(text_prop != NULL,
					    "schema has 'text' property");
				}
				cJSON_Delete(schema);
			}
		}
	}

	clm_lua_env_free(env);
	CHECK(clm_tool_remove(agent, "reverse_string") == -ENOENT,
	    "freeing the env takes its tools off the agent");
	clm_agent_free(agent);
	clm_host_uv_free(host);
	return 0;
}

static int
test_nonexistent_dir(void)
{
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	uv_loop_t *loop = uv_default_loop();
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://127.0.0.1:1/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	    .stream = 0,
	};
	int r;

	struct clm_host *host = NULL;
	r = clm_host_uv_new(loop, &host);
	CHECK(r == 0, "host creation");
	r = clm_agent_new(&cfg, host, NULL, NULL, &agent);
	CHECK(r == 0, "agent creation (nonexistent)");
	if (r != 0)
		return 1;

	r = clm_lua_env_new(agent, &env);
	CHECK(r == 0, "lua env creation (nonexistent)");

	/* Should succeed gracefully when directory doesn't exist. */
	r = clm_lua_load_plugins(env, "/nonexistent/path/to/plugins");
	CHECK(r == 0, "nonexistent dir returns 0");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(host);
	return 0;
}

static void
count_extra(const char *path, void *user)
{
	const char *tail = "/opt/extra.lua";
	size_t n = strlen(path), m = strlen(tail);

	if (n >= m && strcmp(path + n - m, tail) == 0)
		(*(int *)user)++;
}

static int
tool_registered(struct clm_agent *agent, const char *name)
{
	struct clm_tool *t;
	TAILQ_FOREACH(t, &agent->tools, entries)
	if (strcmp(t->name, name) == 0)
		return 1;
	return 0;
}

/*
 * Load the self-test plugin dir, which contains one clean plugin plus three
 * that must fail to load gracefully: an explicit error(), an indirect nil
 * call, and an infinite loop at file scope (bounded by the load-time CPU cap).
 * The clean plugin's marker tool must be registered; reaching this point at
 * all proves the loop plugin did not hang the process.
 */
static int
test_sandbox_and_load_failures(void)
{
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	uv_loop_t *loop = uv_default_loop();
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://127.0.0.1:1/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	    .stream = 0,
	};
	int r;

	struct clm_host *host = NULL;
	r = clm_host_uv_new(loop, &host);
	CHECK(r == 0, "host creation");
	r = clm_agent_new(&cfg, host, NULL, NULL, &agent);
	CHECK(r == 0, "agent creation (sandbox)");
	if (r != 0)
		return 1;

	r = clm_lua_env_new(agent, &env);
	CHECK(r == 0, "lua env creation (sandbox)");

	/* Returns 0 even though individual plugins fail; failures are skipped.
	 * Reaching the next line proves loop_at_load.lua did not hang. */
	r = clm_lua_load_plugins(env, "test/plugins");
	CHECK(r == 0, "self-test plugin dir loads (failures skipped, no hang)");

	/* The clean, sandbox-asserting plugin loaded and registered its marker:
	 * the sandbox denies os/io/require/load and exposes only safe libs. */
	CHECK(tool_registered(agent, "sandbox_ok_marker"),
	    "sandbox-clean plugin loaded (no unsafe globals reachable)");

	/* The failing plugins registered nothing (they raised before/instead of
	 * registering); they must not have leaked tools into the registry. */
	CHECK(!tool_registered(agent, "fail_explicit_marker"),
	    "explicit-error load failure registered no tool");
	CHECK(!tool_registered(agent, "fail_indirect_marker"),
	    "indirect-error load failure registered no tool");
	CHECK(!tool_registered(agent, "loop_marker"),
	    "infinite-loop load failure registered no tool");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(host);
	return 0;
}

struct inline_http_host {
	struct clm_host host;
	struct clm_host *uv_host;
	int calls;
};

struct inline_http_state {
	int done;
	int status;
	int results;
	char content[256];
};

static int
inline_http_post(void *ctx, const struct clm_http_req *req,
    clm_http_success_cb success, clm_http_error_cb error, clm_http_data_cb data,
    void *user, struct clm_http_call **out)
{
	struct inline_http_host *host = ctx;

	if (out != NULL)
		*out = NULL;
	if (strcmp(req->url, "test://inline/success") == 0) {
		struct clm_http_response resp = {
		    .status_code = 200,
		    .body = strdup("inline body"),
		};
		host->calls++;
		if (resp.body == NULL)
			error((int)CURLE_OUT_OF_MEMORY,
			    "curl error: out of memory", user);
		else
			success(&resp, user);
		return 0;
	}
	if (strcmp(req->url, "test://inline/connect-error") == 0) {
		host->calls++;
		error((int)CURLE_COULDNT_CONNECT,
		    "curl error: could not connect", user);
		return 0;
	}
	return host->uv_host->http_post(
	    host->uv_host->ctx, req, success, error, data, user, out);
}

static int
inline_timer_set(
    void *ctx, uint64_t ms, clm_timer_cb cb, void *arg, struct clm_timer **out)
{
	struct inline_http_host *host = ctx;

	return host->uv_host->timer_set(host->uv_host->ctx, ms, cb, arg, out);
}

static void
inline_on_tool_result(const char *name, const char *content,
    enum clm_tool_outcome outcome, void *user)
{
	struct inline_http_state *state = user;

	(void)name;
	(void)outcome;
	state->results++;
	(void)snprintf(state->content, sizeof(state->content), "%s",
	    content != NULL ? content : "");
}

static void
inline_on_turn_done(int status, void *user)
{
	struct inline_http_state *state = user;

	state->done = 1;
	state->status = status;
}

static int
test_inline_http_completion(void)
{
	uv_loop_t loop;
	struct canned_server *srv;
	struct inline_http_host host = {0};
	struct inline_http_state state = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_callbacks callbacks = {
	    .on_tool_result = inline_on_tool_result,
	    .on_turn_done = inline_on_turn_done,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 2,
	};
	char url[128];
	int r;

	CHECK(uv_loop_init(&loop) == 0, "inline loop init");
	srv = canned_start(&loop);
	CHECK(srv != NULL, "inline canned server");
	if (srv == NULL)
		return 1;
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;

	r = clm_host_uv_new(&loop, &host.uv_host);
	CHECK(r == 0, "inline uv host creation");
	host.host.http_post = inline_http_post;
	host.host.http_cancel = host.uv_host->http_cancel;
	host.host.timer_set = inline_timer_set;
	host.host.timer_cancel = host.uv_host->timer_cancel;
	host.host.ctx = &host;

	r = clm_agent_new(&cfg, &host.host, &callbacks, &state, &agent);
	CHECK(r == 0, "inline agent creation");
	r = clm_lua_env_new(agent, &env);
	CHECK(r == 0, "inline lua env creation");
	r = clm_lua_load_plugins(env, "test/plugins");
	CHECK(r == 0, "inline plugin loading");

	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"http_inline\","
	    "\"arguments\":\"{}\"}}]}}]}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}");

	CHECK(clm_agent_submit(agent, "run inline http") == 0, "inline submit");
	while (!state.done)
		uv_run(&loop, UV_RUN_ONCE);
	CHECK(state.status == 0, "inline turn status");
	CHECK(state.results == 1, "inline tool result count");
	CHECK(strcmp(state.content,
	          "inline body:curl error: could not connect") == 0,
	    "inline tool result content");
	CHECK(host.calls == 2, "inline host call count");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(host.uv_host);
	canned_stop(srv);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "inline loop close");
	return 0;
}

struct fake_host {
	struct clm_host host;
	clm_http_success_cb http_success;
	clm_http_error_cb http_error;
	void *http_user;
	struct clm_http_call http_call;
	struct clm_timer timers[4];
	size_t timer_count;
};

struct timeout_result {
	int count;
	enum clm_tool_outcome outcome;
	char content[256];
};

static int
fake_http_post(void *arg, const struct clm_http_req *req,
    clm_http_success_cb success, clm_http_error_cb error, clm_http_data_cb data,
    void *user, struct clm_http_call **out)
{
	struct fake_host *fake = arg;

	(void)req;
	(void)data;
	fake->http_success = success;
	fake->http_error = error;
	fake->http_user = user;
	fake->http_call.active = 1;
	if (out != NULL)
		*out = &fake->http_call;
	return 0;
}

static void
fake_http_cancel(struct clm_http_call *call)
{
	call->active = 0;
}

static int
fake_timer_set(
    void *arg, uint64_t ms, clm_timer_cb cb, void *user, struct clm_timer **out)
{
	struct fake_host *fake = arg;
	struct clm_timer *timer;

	if (fake->timer_count >= sizeof(fake->timers) / sizeof(fake->timers[0]))
		return -1;
	timer = &fake->timers[fake->timer_count++];
	timer->cb = cb;
	timer->arg = user;
	timer->ms = ms;
	timer->active = 1;
	if (out != NULL)
		*out = timer;
	return 0;
}

static void
fake_timer_cancel(struct clm_timer *timer)
{
	timer->active = 0;
}

static void
fake_host_init(struct fake_host *fake)
{
	memset(fake, 0, sizeof(*fake));
	fake->host.http_post = fake_http_post;
	fake->host.http_cancel = fake_http_cancel;
	fake->host.timer_set = fake_timer_set;
	fake->host.timer_cancel = fake_timer_cancel;
	fake->host.ctx = fake;
}

static int
fake_http_complete(struct fake_host *fake, const char *body)
{
	struct clm_http_response response = {
	    .status_code = 200,
	    .body = strdup(body),
	};
	clm_http_success_cb cb = fake->http_success;
	void *user = fake->http_user;

	if (cb == NULL || response.body == NULL)
		return -1;
	fake->http_success = NULL;
	fake->http_error = NULL;
	fake->http_user = NULL;
	fake->http_call.active = 0;
	cb(&response, user);
	free(response.body);
	return 0;
}

static int
fake_fire_sleep_timer(struct fake_host *fake)
{
	for (size_t i = 0; i < fake->timer_count; i++) {
		struct clm_timer *timer = &fake->timers[i];
		if (!timer->active || timer->ms != 0)
			continue;
		timer->active = 0;
		timer->cb(timer->arg);
		return 0;
	}
	return -1;
}

static void
on_timeout_result(const char *name, const char *content,
    enum clm_tool_outcome outcome, void *user)
{
	struct timeout_result *result = user;

	(void)name;
	result->count++;
	result->outcome = outcome;
	(void)snprintf(result->content, sizeof(result->content), "%s",
	    content ? content : "");
}

static int
start_timeout_tool(
    struct clm_agent *agent, struct fake_host *fake, const char *name)
{
	char response[512];

	(void)snprintf(response, sizeof(response),
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"yield-timeout\",\"type\":\"function\","
	    "\"function\":{\"name\":\"%s\",\"arguments\":\"{}\"}}]}}]}",
	    name);
	if (clm_agent_submit(agent, "run timeout regression") != 0)
		return -1;
	return fake_http_complete(fake, response);
}

static int
run_yield_timeout_case(const char *name, int use_http)
{
	struct fake_host fake;
	struct timeout_result result = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	const struct clm_callbacks callbacks = {
	    .on_tool_result = on_timeout_result,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://test.invalid/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	};
	int ok = 0;

	fake_host_init(&fake);
	if (clm_agent_new(&cfg, &fake.host, &callbacks, &result, &agent) != 0)
		goto out;
	if (clm_lua_env_new(agent, &env) != 0)
		goto out;
	if (clm_lua_load_plugins(env, "test/plugins_after_yield") != 0)
		goto out;
	if (start_timeout_tool(agent, &fake, name) != 0 || result.count != 0)
		goto out;
	if (use_http) {
		if (fake_http_complete(&fake, "{}") != 0)
			goto out;
	} else if (fake_fire_sleep_timer(&fake) != 0) {
		goto out;
	}
	ok = result.count == 1 && result.outcome == CLM_TOOL_FAILED &&
	    strstr(result.content, "plugin exceeded execution time budget") !=
	        NULL;
out:
	clm_lua_env_free(env);
	clm_agent_free(agent);
	return ok;
}

/*
 * run each infinite-loop regression in a child so a missing hook fails in a
 * bounded time instead of hanging the test process.
 */
static int
run_yield_timeout_subprocess(const char *name, int use_http)
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return 0;
	if (pid == 0) {
		alarm(2);
		_exit(run_yield_timeout_case(name, use_http) ? 0 : 1);
	}
	if (waitpid(pid, &status, 0) != pid)
		return 0;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void
test_deadline_rearmed_after_yield(void)
{
	CHECK(run_yield_timeout_subprocess("loop_after_http", 1),
	    "execution deadline rearmed after http yield");
	CHECK(run_yield_timeout_subprocess("loop_after_sleep", 0),
	    "execution deadline rearmed after sleep yield");
}

/* Dispatch a tool call whose arguments are large enough that the invocation
 * prologue cannot fit their Lua representation alongside a heap deliberately
 * filled to its cap.  One MiB was not sufficient on all Lua allocator builds:
 * table/hash slack left by the ballast can exceed that amount, turning this
 * OOM regression into a flaky success. */
static int
start_big_args_tool(
    struct clm_agent *agent, struct fake_host *fake, const char *name)
{
	const size_t payload = 2 * 1024 * 1024;
	char *response;
	size_t off;
	int r;

	response = malloc(payload + 512);
	if (response == NULL)
		return -1;
	off = (size_t)snprintf(response, 512,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"oom\",\"type\":\"function\","
	    "\"function\":{\"name\":\"%s\",\"arguments\":\"{\\\"a\\\":\\\"",
	    name);
	memset(response + off, 'x', payload);
	off += payload;
	off += (size_t)snprintf(response + off, 64, "\\\"}\"}}]}}]}");
	response[off] = '\0';

	if (clm_agent_submit(agent, "run oom regression") != 0) {
		free(response);
		return -1;
	}
	r = fake_http_complete(fake, response);
	free(response);
	return r;
}

/* A plugin at its memory cap must fail the tool call rather than abort: the
 * invocation prologue is unprotected Lua C API, so without a panic handler
 * an allocation refused there kills the process. */
static int
run_oom_case(void)
{
	struct fake_host fake;
	struct timeout_result result = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	const struct clm_callbacks callbacks = {
	    .on_tool_result = on_timeout_result,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://test.invalid/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	};
	int ok = 0;

	fake_host_init(&fake);
	if (clm_agent_new(&cfg, &fake.host, &callbacks, &result, &agent) != 0)
		goto out;
	if (clm_lua_env_new(agent, &env) != 0)
		goto out;
	if (clm_lua_load_plugins(env, "test/plugins_oom") != 0)
		goto out;
	if (start_big_args_tool(agent, &fake, "ballast") != 0)
		goto out;
	ok = result.count == 1 && result.outcome == CLM_TOOL_FAILED;
out:
	clm_lua_env_free(env);
	clm_agent_free(agent);
	return ok;
}

static void
test_oom_does_not_abort(void)
{
	pid_t pid;
	int status;
	int ok = 0;

	pid = fork();
	if (pid == 0)
		_exit(run_oom_case() ? 0 : 1);
	if (pid > 0 && waitpid(pid, &status, 0) == pid)
		ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
	CHECK(
	    ok, "plugin at its memory cap fails the call instead of aborting");
}

/* Write s to dir/name. Returns 0, or -1. */
static int
put_file(const char *dir, const char *name, const char *s)
{
	char path[TEST_TMPL_MAX + 32];
	size_t len = strlen(s);
	int fd;
	ssize_t n;

	(void)snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	n = write(fd, s, len);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

/* config.lua reads the environment, files and its own Lua modules, and
 * cannot run programs, write files or load C code. */
static void
test_cfg_libs(void)
{
	static const char cfg_lua[] =
	    "local dir = os.getenv('CLM_TEST_CFG_DIR')\n"
	    "local f = assert(io.open(dir .. '/prompt.md'))\n"
	    "local text = f:read('a')\n"
	    "f:close()\n"
	    "local n = 0\n"
	    "for _ in io.lines(dir .. '/prompt.md') do n = n + 1 end\n"
	    "local function yes(b) return b and 'yes' or 'no' end\n"
	    "return {\n"
	    "  mod = require('helper').value,\n"
	    "  prompt = text,\n"
	    "  lines = n,\n"
	    "  when = os.date('!%Y', 0),\n"
	    "  run = yes(os.execute or os.remove or os.exit or io.popen\n"
	    "      or io.write or io.read or io.output),\n"
	    "  write = yes(pcall(io.open, dir .. '/w', 'w')),\n"
	    "  stdin = yes(pcall(io.lines)),\n"
	    "  c = yes(package.cpath ~= '' or package.loadlib\n"
	    "      or #package.searchers ~= 2),\n"
	    "  reqio = yes(require('io').popen or require('os').execute),\n"
	    "  utf = utf8.len('\xc3\xa9'),\n"
	    "  co = coroutine.wrap(function() coroutine.yield(7) end)(),\n"
	    "}\n";
	char dir[TEST_TMPL_MAX], sub[TEST_TMPL_MAX + 8];
	char path[TEST_TMPL_MAX + 32];
	struct clm_lua_cfg *lcfg;
	char *err = NULL;
	const char *s;

	test_tmpl(dir, sizeof(dir), "clm-cfglibs-XXXXXX");
	if (mkdtemp(dir) == NULL) {
		CHECK(false, "cfg libs: temp dir");
		return;
	}
	(void)snprintf(sub, sizeof(sub), "%s/lua", dir);
	(void)mkdir(sub, 0700);
	CHECK(put_file(dir, "config.lua", cfg_lua) == 0 &&
	        put_file(dir, "prompt.md", "be brief\nand kind\n") == 0 &&
	        put_file(
	            sub, "helper.lua", "return { value = 'from lua/' }\n") == 0,
	    "cfg libs: files written");
	(void)setenv("CLM_TEST_CFG_DIR", dir, 1);
	(void)snprintf(path, sizeof(path), "%s/config.lua", dir);
	lcfg = clm_lua_cfg_load(path, &err);
	CHECK(lcfg != NULL, "cfg libs: config loads");
	if (lcfg == NULL) {
		tap_diag("%s", err ? err : "?");
		free(err);
	} else {
		s = clm_lua_cfg_get_str(lcfg, "mod");
		CHECK(s && strcmp(s, "from lua/") == 0,
		    "cfg libs: require finds a module in lua/");
		s = clm_lua_cfg_get_str(lcfg, "prompt");
		CHECK(s && strcmp(s, "be brief\nand kind\n") == 0,
		    "cfg libs: io.open reads a file");
		CHECK(clm_lua_cfg_get_int(lcfg, "lines", 0) == 2,
		    "cfg libs: io.lines reads a named file");
		s = clm_lua_cfg_get_str(lcfg, "when");
		CHECK(s && strcmp(s, "1970") == 0, "cfg libs: os.date works");
		s = clm_lua_cfg_get_str(lcfg, "run");
		CHECK(s && strcmp(s, "no") == 0,
		    "cfg libs: no os.execute, os.remove, os.exit or io.popen");
		s = clm_lua_cfg_get_str(lcfg, "write");
		CHECK(s && strcmp(s, "no") == 0,
		    "cfg libs: io.open refuses a write mode");
		s = clm_lua_cfg_get_str(lcfg, "stdin");
		CHECK(s && strcmp(s, "no") == 0,
		    "cfg libs: io.lines refuses standard input");
		s = clm_lua_cfg_get_str(lcfg, "c");
		CHECK(
		    s && strcmp(s, "no") == 0, "cfg libs: no C module loader");
		s = clm_lua_cfg_get_str(lcfg, "reqio");
		CHECK(s && strcmp(s, "no") == 0,
		    "cfg libs: require gives the restricted io and os");
		CHECK(clm_lua_cfg_get_int(lcfg, "utf", 0) == 1,
		    "cfg libs: utf8 is there");
		CHECK(clm_lua_cfg_get_int(lcfg, "co", 0) == 7,
		    "cfg libs: coroutine is there");
		clm_lua_cfg_free(lcfg);
	}
	(void)unsetenv("CLM_TEST_CFG_DIR");
	(void)snprintf(path, sizeof(path), "%s/config.lua", dir);
	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/prompt.md", dir);
	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/helper.lua", sub);
	(void)unlink(path);
	(void)rmdir(sub);
	(void)rmdir(dir);
}

/*
 * Context tuning falls back from the model entry to the provider, so one
 * value can cover every model on a connection.
 */
static void
test_cfg_tuning(void)
{
	static const char cfg_lua[] = "return {\n"
	                              "  providers = {\n"
	                              "    p = {\n"
	                              "      url = 'http://127.0.0.1:0/v1',\n"
	                              "      context_size = 200000,\n"
	                              "      autocompact_pct = 40,\n"
	                              "      autocompact_tokens = 1000,\n"
	                              "      models = {\n"
	                              "        picky = {\n"
	                              "          autocompact_pct = 75,\n"
	                              "          send_reasoning = false,\n"
	                              "        },\n"
	                              "        plain = {},\n"
	                              "        tasky = {\n"
	                              "          send_reasoning = 'task',\n"
	                              "        },\n"
	                              "      },\n"
	                              "    },\n"
	                              "  },\n"
	                              "}\n";
	char path[TEST_TMPL_MAX];
	test_tmpl(path, sizeof(path), "clm-tuning-XXXXXX");
	struct clm_lua_cfg *lcfg;
	struct clm_cfg cfg;
	char *err = NULL;
	int fd;

	fd = mkstemp(path);
	if (fd < 0) {
		CHECK(false, "tuning: temp config created");
		return;
	}
	CHECK(write(fd, cfg_lua, sizeof(cfg_lua) - 1) ==
	        (ssize_t)(sizeof(cfg_lua) - 1),
	    "tuning: temp config written");
	close(fd);

	lcfg = clm_lua_cfg_load(path, &err);
	unlink(path);
	CHECK(lcfg != NULL, "tuning: config loads");
	if (lcfg == NULL) {
		free(err);
		return;
	}

	/* A model with no entry of its own takes the provider's values. */
	memset(&cfg, 0, sizeof(cfg));
	clm_cfg_apply_tuning(lcfg, "p", "plain", &cfg);
	CHECK(cfg.context_size == 200000,
	    "tuning: provider context_size reaches a model without one");
	CHECK(cfg.autocompact_pct == 40,
	    "tuning: provider autocompact_pct reaches a model without one");
	CHECK(cfg.autocompact_tokens == 1000,
	    "tuning: provider autocompact_tokens reaches a model without one");
	CHECK(cfg.send_reasoning == 1, "tuning: reasoning is sent by default");

	/* An entry of its own wins, key by key. */
	memset(&cfg, 0, sizeof(cfg));
	clm_cfg_apply_tuning(lcfg, "p", "picky", &cfg);
	CHECK(cfg.autocompact_pct == 75,
	    "tuning: a model entry overrides the provider value");
	CHECK(cfg.send_reasoning == -1,
	    "tuning: send_reasoning = false turns reasoning off");
	CHECK(cfg.context_size == 200000,
	    "tuning: keys it does not set still come from the provider");

	memset(&cfg, 0, sizeof(cfg));
	clm_cfg_apply_tuning(lcfg, "p", "tasky", &cfg);
	CHECK(cfg.send_reasoning == CLM_REASONING_TASK,
	    "tuning: send_reasoning = 'task' limits reasoning to the task");

	/* A model that is not configured at all is still covered. */
	memset(&cfg, 0, sizeof(cfg));
	clm_cfg_apply_tuning(lcfg, "p", "unlisted", &cfg);
	CHECK(cfg.autocompact_pct == 40,
	    "tuning: an unconfigured model takes the provider values");

	/* No provider addressed: nothing to apply. */
	memset(&cfg, 0, sizeof(cfg));
	clm_cfg_apply_tuning(lcfg, NULL, "plain", &cfg);
	CHECK(cfg.context_size == 0 && cfg.autocompact_pct == 0,
	    "tuning: no provider leaves the config untouched");

	clm_lua_cfg_free(lcfg);
	free(err);
}

/* Host for the process tests: the uv host for timers and children, and an
 * http_post that records each request body and answers 400. */
struct proc_host {
	struct clm_host host;
	struct clm_host *uv_host;
	char bodies[65536];
	size_t len;
};

static int
proc_http_post(void *ctx, const struct clm_http_req *req,
    clm_http_success_cb success, clm_http_error_cb error, clm_http_data_cb data,
    void *user, struct clm_http_call **out)
{
	struct proc_host *ph = ctx;
	struct clm_http_response resp = {.status_code = 400};
	size_t n = req->body != NULL ? strlen(req->body) : 0;

	(void)error;
	(void)data;
	*out = NULL;
	if (n > sizeof(ph->bodies) - ph->len - 1)
		n = sizeof(ph->bodies) - ph->len - 1;
	if (n > 0)
		memcpy(ph->bodies + ph->len, req->body, n);
	ph->len += n;
	ph->bodies[ph->len] = '\0';
	resp.body = strdup("{}");
	success(&resp, user);
	return 0;
}

static int
proc_timer_set(
    void *ctx, uint64_t ms, clm_timer_cb cb, void *arg, struct clm_timer **out)
{
	struct proc_host *ph = ctx;

	return ph->uv_host->timer_set(ph->uv_host->ctx, ms, cb, arg, out);
}

static int
proc_spawn(void *ctx, const struct clm_proc_req *req, clm_proc_data_cb data,
    clm_proc_exit_cb exit, void *user, struct clm_proc **out)
{
	struct proc_host *ph = ctx;

	return ph->uv_host->proc_spawn(
	    ph->uv_host->ctx, req, data, exit, user, out);
}

static void
proc_guard(uv_timer_t *t)
{
	(void)t;
}

static bool
proc_seen_all(struct proc_host *ph)
{
	static const char *const want[] = {
	    "spawn:a,b,c:3:0:err\\n",
	    "killed:nil:9",
	    "after:false",
	    "env:yes missing:true",
	};

	for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		if (strstr(ph->bodies, want[i]) == NULL)
			return false;
	return true;
}

static int
test_proc_plugin(void)
{
	uv_loop_t loop;
	uv_timer_t guard;
	struct proc_host ph = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://proc.invalid/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	};
	uint64_t start;

	(void)setenv("CLM_TEST_ENV", "yes", 1);
	CHECK(uv_loop_init(&loop) == 0, "proc loop init");
	CHECK(clm_host_uv_new(&loop, &ph.uv_host) == 0, "proc uv host");
	ph.host.http_post = proc_http_post;
	ph.host.http_cancel = ph.uv_host->http_cancel;
	ph.host.timer_set = proc_timer_set;
	ph.host.timer_cancel = ph.uv_host->timer_cancel;
	ph.host.proc_spawn = proc_spawn;
	ph.host.proc_kill = ph.uv_host->proc_kill;
	ph.host.proc_detach = ph.uv_host->proc_detach;
	ph.host.ctx = &ph;

	CHECK(clm_agent_new(&cfg, &ph.host, NULL, NULL, &agent) == 0,
	    "proc agent creation");
	CHECK(clm_lua_env_new(agent, &env) == 0, "proc lua env");
	CHECK(clm_lua_load_plugins(env, "test/plugins_proc") == 0,
	    "proc plugin loading");

	uv_timer_init(&loop, &guard);
	uv_timer_start(&guard, proc_guard, 100, 100);
	start = uv_now(&loop);
	while (!proc_seen_all(&ph) && uv_now(&loop) - start < 10000)
		uv_run(&loop, UV_RUN_ONCE);
	CHECK(strstr(ph.bodies, "spawn:a,b,c:3:0:err\\n") != NULL,
	    "spawn delivers lines, exit code and stderr");
	CHECK(strstr(ph.bodies, "killed:nil:9") != NULL,
	    "kill reports the signal");
	CHECK(strstr(ph.bodies, "after:false") != NULL, "after fires");
	CHECK(strstr(ph.bodies, "env:yes missing:true") != NULL,
	    "getenv and spawn failure");
	CHECK(strstr(ph.bodies, "cancelled timer fired") == NULL,
	    "cancelled timer stays quiet");

	uv_close((uv_handle_t *)&guard, NULL);
	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(ph.uv_host);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "proc loop close");
	return 0;
}

/* A plugin that holds a child when the env is freed must stop it. */
static int
test_proc_teardown(void)
{
	uv_loop_t loop;
	struct clm_host *uv_host = NULL;
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://proc.invalid/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	};

	CHECK(uv_loop_init(&loop) == 0, "teardown loop init");
	CHECK(clm_host_uv_new(&loop, &uv_host) == 0, "teardown uv host");
	CHECK(clm_agent_new(&cfg, uv_host, NULL, NULL, &agent) == 0,
	    "teardown agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "teardown lua env");
	CHECK(clm_lua_load_plugins(env, "test/plugins_proc") == 0,
	    "teardown plugin loading");
	/* Free with the sleep and the timers still pending. */
	clm_lua_env_free(env);
	clm_agent_free(agent);
	uv_run(&loop, UV_RUN_DEFAULT);
	clm_host_uv_free(uv_host);
	CHECK(uv_loop_close(&loop) == 0, "teardown leaves no handles");
	return 0;
}

/* A plugin that fails at load after it registered a tool and started a
 * process and a timer: none of them may outlive it. */
static int
test_load_failure_teardown(void)
{
	uv_loop_t loop;
	struct clm_host *uv_host = NULL;
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .base_url = "http://proc.invalid/v1/chat/completions",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 1,
	};

	CHECK(uv_loop_init(&loop) == 0, "loadfail loop init");
	CHECK(clm_host_uv_new(&loop, &uv_host) == 0, "loadfail uv host");
	CHECK(clm_agent_new(&cfg, uv_host, NULL, NULL, &agent) == 0,
	    "loadfail agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "loadfail lua env");
	(void)clm_lua_load_plugins(env, "test/plugins_loadfail");
	CHECK(clm_tool_remove(agent, "loadfail_tool") == -ENOENT,
	    "loadfail: the failed plugin's tool is gone");
	/* The process output and the timer would reach the freed plugin. */
	for (int i = 0; i < 20; i++)
		uv_run(&loop, UV_RUN_NOWAIT), usleep(10000);
	clm_lua_env_free(env);
	clm_agent_free(agent);
	uv_run(&loop, UV_RUN_DEFAULT);
	clm_host_uv_free(uv_host);
	CHECK(uv_loop_close(&loop) == 0, "loadfail leaves no handles");
	return 0;
}

struct exec_state {
	int done;
	char content[256];
};

static void
exec_on_tool_result(const char *name, const char *content,
    enum clm_tool_outcome outcome, void *user)
{
	struct exec_state *st = user;

	(void)name;
	(void)outcome;
	(void)snprintf(st->content, sizeof(st->content), "%s",
	    content != NULL ? content : "");
}

static void
exec_on_turn_done(int status, void *user)
{
	struct exec_state *st = user;

	(void)status;
	st->done = 1;
}

static int
test_exec_and_opt_plugins(void)
{
	uv_loop_t loop;
	struct canned_server *srv;
	struct clm_host *uv_host = NULL;
	struct exec_state st = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_callbacks callbacks = {
	    .on_tool_result = exec_on_tool_result,
	    .on_turn_done = exec_on_turn_done,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 2,
	};
	char url[128];

	CHECK(uv_loop_init(&loop) == 0, "exec loop init");
	srv = canned_start(&loop);
	CHECK(srv != NULL, "exec canned server");
	if (srv == NULL)
		return 1;
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;
	CHECK(clm_host_uv_new(&loop, &uv_host) == 0, "exec uv host");
	CHECK(clm_agent_new(&cfg, uv_host, &callbacks, &st, &agent) == 0,
	    "exec agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "exec lua env");
	CHECK(clm_lua_env_set_config(
	          env, "{\"extra\":{\"greeting\":\"hi\"}}") == 0,
	    "exec plugin config");
	CHECK(clm_lua_load_plugins(env, "test/plugins_exec") == 0,
	    "exec plugin loading");

	CHECK(!tool_registered(agent, "opt_extra"),
	    "opt plugin skipped by the directory load");
	CHECK(tool_registered(agent, "remove_ok"),
	    "tool_remove plugin loaded and its asserts passed");
	CHECK(!tool_registered(agent, "gone"), "tool_remove removes own tool");
	CHECK(tool_registered(agent, "exec_tool"),
	    "tool_remove leaves another plugin's tool");
	CHECK(
	    clm_lua_load_plugin(env, "test/plugins_exec", "../exec") == -EINVAL,
	    "opt plugin name must not be a path");
	CHECK(
	    clm_lua_load_plugin(env, "test/plugins_exec", "missing") == -ENOENT,
	    "missing opt plugin");
	CHECK(clm_lua_load_plugin(env, "test/plugins_exec", "extra") == 0,
	    "opt plugin loads by name");
	CHECK(tool_registered(agent, "opt_extra"), "opt plugin tool");
	CHECK(clm_lua_load_plugin(env, "test/plugins_exec", "extra") == -EEXIST,
	    "opt plugin loads once");
	{
		int seen = 0;

		clm_lua_plugins(env, count_extra, &seen);
		CHECK(seen == 1, "clm_lua_plugins lists the opt plugin once");
	}

	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"exec_tool\","
	    "\"arguments\":\"{}\"}}]}}]}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}");
	CHECK(clm_agent_submit(agent, "run exec") == 0, "exec submit");
	while (!st.done)
		uv_run(&loop, UV_RUN_ONCE);
	CHECK(strcmp(st.content, "5|in\nout2\n|e\n") == 0,
	    "exec returns code, stdout and stderr");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(uv_host);
	canned_stop(srv);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "exec loop close");
	return 0;
}

/* Read a small file into buf, or an empty string. */
static void
slurp(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "r");
	size_t n = 0;

	if (f != NULL) {
		n = fread(buf, 1, len - 1, f);
		fclose(f);
	}
	buf[n] = '\0';
}

/* One turn that calls hook_echo with cmd, through the plugin's hooks. */
static void
hook_turn(uv_loop_t *loop, struct canned_server *srv, struct clm_agent *agent,
    struct exec_state *st, const char *cmd, const char *verdict)
{
	char call[512];

	(void)snprintf(call, sizeof(call),
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"hook_echo\","
	    "\"arguments\":\"{\\\"cmd\\\":\\\"%s\\\"}\"}}]}}]}",
	    cmd);
	canned_reply(srv, call);
	canned_reply(srv, verdict);
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}");
	st->done = 0;
	CHECK(clm_agent_submit(agent, cmd) == 0, "hook submit");
	while (!st->done)
		uv_run(loop, UV_RUN_ONCE);
}

static void
test_hook_plugin(void)
{
	uv_loop_t loop;
	struct canned_server *srv;
	struct clm_host *uv_host = NULL;
	struct exec_state st = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_callbacks callbacks = {
	    .on_tool_result = exec_on_tool_result,
	    .on_turn_done = exec_on_turn_done,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 2,
	};
	char url[128], tcfg[512], log[4096];
	char logpath[TEST_TMPL_MAX];
	test_tmpl(logpath, sizeof(logpath), "clm-hook-log-XXXXXX");
	int fd = mkstemp(logpath);

	CHECK(fd >= 0, "hook log file");
	if (fd >= 0)
		close(fd);
	CHECK(uv_loop_init(&loop) == 0, "hook loop init");
	srv = canned_start(&loop);
	CHECK(srv != NULL, "hook canned server");
	if (srv == NULL)
		return;
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;
	(void)snprintf(tcfg, sizeof(tcfg),
	    "{\"hook\":{\"url\":\"http://127.0.0.1:%d/judge\","
	    "\"log\":\"%s\"}}",
	    canned_port(srv), logpath);
	CHECK(clm_host_uv_new(&loop, &uv_host) == 0, "hook uv host");
	CHECK(clm_agent_new(&cfg, uv_host, &callbacks, &st, &agent) == 0,
	    "hook agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "hook lua env");
	CHECK(clm_lua_env_set_config(env, tcfg) == 0, "hook plugin config");
	CHECK(clm_lua_load_plugins(env, "test/plugins_hook") == 0,
	    "hook plugin loading");

	hook_turn(&loop, srv, agent, &st, "ls", "{\"say\":\"allow\"}");
	CHECK(strcmp(st.content, "ls!") == 0,
	    "pre_tool hook rewrites the arguments after an http call");
	CHECK(agent->n_prompt_parts == 1 &&
	        strcmp(agent->prompt_parts[0].text, "HOOK PART") == 0,
	    "clm.prompt_set sets a part, and nil removes one");
	slurp(logpath, log, sizeof(log));
	CHECK(strcmp(log, "start:ls\nend:0:done\n") == 0,
	    "turn hooks see the prompt and the final text");

	hook_turn(&loop, srv, agent, &st, "rm", "{\"say\":\"deny\"}");
	CHECK(strstr(st.content, "server said no to rm") != NULL,
	    "pre_tool hook denies with its reason");

	/* Unload the plugins while the hook waits on its server. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"hook_echo\","
	    "\"arguments\":\"{\\\"cmd\\\":\\\"cat\\\"}\"}}]}}]}");
	canned_reply(srv, "{\"say\":\"allow\"}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}");
	st.done = 0;
	CHECK(clm_agent_submit(agent, "cat") == 0, "hook submit");
	{
		size_t base = canned_request_count(srv);

		while (canned_request_count(srv) < base + 1)
			uv_run(&loop, UV_RUN_ONCE);
		canned_pause_next(srv);
		while (canned_request_count(srv) < base + 2)
			uv_run(&loop, UV_RUN_ONCE);
	}
	clm_lua_env_free(env);
	env = NULL;
	while (!st.done)
		uv_run(&loop, UV_RUN_ONCE);
	CHECK(agent->n_prompt_parts == 0,
	    "a plugin's prompt parts go when it unloads");
	CHECK(strstr(st.content, "hook plugin unloaded") != NULL,
	    "unloading a waiting hook denies the call");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(uv_host);
	canned_stop(srv);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "hook loop close");
	unlink(logpath);
}

/* One turn that calls guard_echo, with the guard's server reply queued. */
static void
guard_turn(uv_loop_t *loop, struct canned_server *srv, struct clm_agent *agent,
    struct exec_state *st, const char *prompt, int status, const char *verdict)
{
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"guard_echo\","
	    "\"arguments\":\"{\\\"cmd\\\":\\\"x\\\"}\"}}]}}]}");
	if (verdict != NULL)
		canned_reply_status(srv, status, verdict);
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}");
	st->done = 0;
	CHECK(clm_agent_submit(agent, prompt) == 0, "guard submit");
	while (!st->done)
		uv_run(loop, UV_RUN_ONCE);
}

static void
test_jev_guard(void)
{
	uv_loop_t loop;
	struct canned_server *srv;
	struct clm_host *uv_host = NULL;
	struct exec_state st = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_callbacks callbacks = {
	    .on_tool_result = exec_on_tool_result,
	    .on_turn_done = exec_on_turn_done,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 2,
	};
	char url[128], tcfg[256];
	size_t n;

	CHECK(uv_loop_init(&loop) == 0, "guard loop init");
	srv = canned_start(&loop);
	CHECK(srv != NULL, "guard canned server");
	if (srv == NULL)
		return;
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;
	(void)snprintf(tcfg, sizeof(tcfg),
	    "{\"jev_guard\":{\"url\":\"http://127.0.0.1:%d/v1/systemone\"}}",
	    canned_port(srv));
	CHECK(clm_host_uv_new(&loop, &uv_host) == 0, "guard uv host");
	CHECK(clm_agent_new(&cfg, uv_host, &callbacks, &st, &agent) == 0,
	    "guard agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "guard lua env");
	CHECK(clm_lua_env_set_config(env, tcfg) == 0, "guard config");
	CHECK(clm_lua_load_plugins(env, "test/plugins_guard") == 0,
	    "guard test tool");
	CHECK(clm_lua_load_plugin(env, "plugins", "jev_guard") == 0,
	    "jev_guard loads");

	guard_turn(&loop, srv, agent, &st, "do x", 200,
	    "{\"answers\":{\"action\":{\"type\":\"choice\",\"choice\":"
	    "\"deny\",\"probabilities\":{\"ask\":0.1,\"deny\":0.9,"
	    "\"run\":0.0}}}}");
	CHECK(strstr(st.content, "guard: deny (0.90)") != NULL,
	    "jev_guard denies what the server rates deny");

	n = canned_request_count(srv);
	guard_turn(&loop, srv, agent, &st, "do x", 200, NULL);
	CHECK(strstr(st.content, "guard: deny") != NULL &&
	        canned_request_count(srv) == n + 2,
	    "jev_guard answers the same call from its cache");

	/* A server error asks; with no one to ask, the call is denied. */
	guard_turn(&loop, srv, agent, &st, "do y", 500, "{}");
	CHECK(strstr(st.content, "no permission policy") != NULL,
	    "jev_guard asks when the server fails");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(uv_host);
	canned_stop(srv);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "guard loop close");
}

/*
 * A plugin's http.get and http.post wait on a real server: each sends its
 * method, path, headers and body, and the reply comes back to the tool. A
 * request that cannot connect returns an error.
 */
static void
test_http_plugin(void)
{
	uv_loop_t loop;
	struct canned_server *srv;
	struct clm_host *uv_host = NULL;
	struct exec_state st = {0};
	struct clm_agent *agent = NULL;
	struct clm_lua_env *env = NULL;
	struct clm_callbacks callbacks = {
	    .on_tool_result = exec_on_tool_result,
	    .on_turn_done = exec_on_turn_done,
	};
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .max_iterations = 2,
	};
	char url[128], call[512];
	const char *req;
	size_t len;

	CHECK(uv_loop_init(&loop) == 0, "http loop init");
	srv = canned_start(&loop);
	CHECK(srv != NULL, "http canned server");
	if (srv == NULL)
		return;
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;
	CHECK(clm_host_uv_new(&loop, &uv_host) == 0, "http uv host");
	CHECK(clm_agent_new(&cfg, uv_host, &callbacks, &st, &agent) == 0,
	    "http agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "http lua env");
	CHECK(clm_lua_load_plugins(env, "test/plugins_http") == 0,
	    "http plugin loads");

	(void)snprintf(call, sizeof(call),
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"fetch_all\",\"arguments\":"
	    "\"{\\\"base\\\":\\\"http://127.0.0.1:%d\\\"}\"}}]}}]}",
	    canned_port(srv));
	canned_reply(srv, call);
	canned_reply(srv, "PAGE");
	canned_reply_status(srv, 201, "POSTED");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}");
	CHECK(clm_agent_submit(agent, "fetch") == 0, "http submit");
	while (!st.done)
		uv_run(&loop, UV_RUN_ONCE);

	CHECK(strcmp(st.content, "200:PAGE|201:POSTED|refused|slept") == 0,
	    "http: get, post, a refused connection and a sleep");
	req = canned_request(srv, 1, &len);
	CHECK(req != NULL && strncmp(req, "GET /page ", 10) == 0 &&
	        strstr(req, "X-Test: 1\r\n") != NULL,
	    "http.get sends its path and headers");
	req = canned_request(srv, 2, &len);
	CHECK(req != NULL && strncmp(req, "POST /post ", 11) == 0 &&
	        strstr(req, "Content-Type: text/plain\r\n") != NULL &&
	        strstr(req, "\r\n\r\nhello") != NULL,
	    "http.post sends its body and replaces the default type");

	clm_lua_env_free(env);
	clm_agent_free(agent);
	clm_host_uv_free(uv_host);
	canned_stop(srv);
	uv_run(&loop, UV_RUN_DEFAULT);
	CHECK(uv_loop_close(&loop) == 0, "http loop close");
}

/* An agent's tools entry replaces the top-level entry of the same name. */
static void
test_tools_config_merge(void)
{
	char path[TEST_TMPL_MAX];
	test_tmpl(path, sizeof(path), "clm-tools-XXXXXX.lua");
	const char *src =
	    "return { tools = { a = { x = 1 }, b = { y = 2 } },\n"
	    "  agents = { t = { tools = { b = { z = 3 } } } } }\n";
	struct clm_lua_cfg *lcfg;
	cJSON *obj;
	char *json;
	int fd;

	fd = mkstemps(path, 4);
	CHECK(fd >= 0, "merge temp config");
	if (fd < 0)
		return;
	CHECK(write(fd, src, strlen(src)) == (ssize_t)strlen(src),
	    "merge write config");
	close(fd);
	lcfg = clm_lua_cfg_load(path, NULL);
	CHECK(lcfg != NULL, "merge config load");
	CHECK(clm_lua_cfg_load_agent(lcfg, NULL, "t") == 0, "merge agent");
	json = clm_lua_cfg_tools_json(lcfg);
	obj = json != NULL ? cJSON_Parse(json) : NULL;
	CHECK(obj != NULL, "merge tools json");
	CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(obj, "a"), "x") != NULL,
	    "merge keeps top-level entry");
	CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(obj, "b"), "z") != NULL &&
	        cJSON_GetObjectItem(cJSON_GetObjectItem(obj, "b"), "y") == NULL,
	    "merge agent entry replaces top-level");
	cJSON_Delete(obj);
	free(json);
	clm_lua_cfg_free(lcfg);
	unlink(path);
}

static int
str_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Join a NULL-terminated list, sorted, with commas. */
static void
join_sorted(char **list, char *out, size_t size)
{
	size_t n = 0, i, off = 0;

	out[0] = '\0';
	if (list == NULL)
		return;
	while (list[n] != NULL)
		n++;
	qsort((void *)list, n, sizeof(*list), str_cmp);
	for (i = 0; i < n && off < size; i++) {
		int w = snprintf(
		    out + off, size - off, "%s%s", i > 0 ? "," : "", list[i]);
		if (w < 0)
			break;
		off += (size_t)w;
	}
}

/*
 * The config lists its providers, and its models as provider/model specs.
 * The legacy loader returns the tools table as JSON.
 */
static void
test_cfg_list_names(void)
{
	char path[TEST_TMPL_MAX];
	test_tmpl(path, sizeof(path), "clm-names-XXXXXX.lua");
	const char *src = "return { providers = {\n"
	                  "  p1 = { url = 'http://a', models = { ['m-a'] = {}, "
	                  "['m-b'] = {} } },\n"
	                  "  p2 = { url = 'http://b', port = 8080 } },\n"
	                  "  model = 42,\n"
	                  "  tools = { t = { x = 1 } } }\n";
	struct clm_lua_cfg *lcfg;
	char **list;
	char joined[128];
	char *json;
	int fd;

	fd = mkstemps(path, 4);
	CHECK(fd >= 0, "names temp config");
	if (fd < 0)
		return;
	CHECK(write(fd, src, strlen(src)) == (ssize_t)strlen(src),
	    "names write config");
	close(fd);
	lcfg = clm_lua_cfg_load(path, NULL);
	CHECK(lcfg != NULL, "names config load");

	list = clm_lua_cfg_list_names(lcfg, "providers");
	join_sorted(list, joined, sizeof(joined));
	CHECK(strcmp(joined, "p1,p2") == 0, "names: the providers");
	clm_lua_cfg_free_str_list(list);

	list = clm_lua_cfg_list_names(lcfg, "models");
	join_sorted(list, joined, sizeof(joined));
	CHECK(strcmp(joined, "p1/m-a,p1/m-b") == 0,
	    "names: models as provider/model");
	clm_lua_cfg_free_str_list(list);

	CHECK(clm_lua_cfg_list_names(lcfg, "agents") == NULL,
	    "names: a table that is not there lists nothing");
	/* A number is not a string: no pointer to a converted copy. */
	CHECK(clm_lua_cfg_get_str(lcfg, "model") == NULL,
	    "get_str: a number reads as NULL");
	CHECK(clm_lua_cfg_provider_str(lcfg, "p2", "port") == NULL,
	    "provider_str: a number reads as NULL");
	CHECK(clm_lua_cfg_provider_str(lcfg, "p2", "url") != NULL &&
	        strcmp(clm_lua_cfg_provider_str(lcfg, "p2", "url"),
	            "http://b") == 0,
	    "provider_str: a string reads back");
	clm_lua_cfg_free(lcfg);

	json = clm_lua_load_config(path);
	CHECK(json != NULL && strstr(json, "\"t\"") != NULL,
	    "the legacy loader returns the tools table");
	free(json);
	unlink(path);
}

/* clm_lua_commands collects "name|args|help|plugin;" for each command. */
static void
collect_command(const char *name, const char *args, const char *help,
    const char *plugin, void *user)
{
	char *buf = user;
	size_t off = strlen(buf);

	(void)snprintf(
	    buf + off, 1024 - off, "%s|%s|%s|%s;", name, args, help, plugin);
}

struct cmd_result {
	int calls;
	int status;
	char text[256];
};

static void
cmd_result_cb(int status, const char *text, void *user)
{
	struct cmd_result *r = user;

	r->calls++;
	r->status = status;
	(void)snprintf(r->text, sizeof(r->text), "%s", text ? text : "(null)");
}

/* Run the loop until r has an answer or ms pass. */
static int
cmd_wait_more(struct cmd_result *r, uint64_t ms)
{
	uint64_t end;

	uv_update_time(uv_default_loop());
	end = uv_now(uv_default_loop()) + ms;
	while (r->calls == 0 && uv_now(uv_default_loop()) < end) {
		uv_run(uv_default_loop(), UV_RUN_NOWAIT);
		usleep(2000);
		uv_update_time(uv_default_loop());
	}
	return r->calls;
}

/* Start a command, then run the loop until it answers or ms pass. */
static int
cmd_wait(struct clm_lua_env *env, const char *name, const char *arg,
    struct cmd_result *r, uint64_t ms)
{
	int rc;

	memset(r, 0, sizeof(*r));
	rc = clm_lua_command_run(env, name, arg, cmd_result_cb, r);
	if (rc < 0)
		return rc;
	if (r->calls != 0)
		return -EINVAL; /* answered before returning */
	return cmd_wait_more(r, ms) == 1 ? 0 : -ETIMEDOUT;
}

static void
test_commands(void)
{
	struct clm_cfg cfg = {
	    .api_key = "test",
	    .provider = CLM_PROVIDER_OPENAI,
	    .model = "test",
	    .base_url = "http://127.0.0.1:1/v1/chat/completions",
	};
	struct clm_agent *agent = NULL;
	struct clm_host *host = NULL;
	struct clm_lua_env *env = NULL;
	struct canned_server *srv;
	struct cmd_result r, late;
	char list[1024] = "";
	char tcfg[128];

	srv = canned_start(uv_default_loop());
	CHECK(srv != NULL, "command canned server");
	if (srv == NULL)
		return;
	(void)snprintf(tcfg, sizeof(tcfg),
	    "{\"a\":{\"url\":\"http://127.0.0.1:%d/page\"}}", canned_port(srv));
	CHECK(clm_host_uv_new(uv_default_loop(), &host) == 0, "command host");
	CHECK(clm_agent_new(&cfg, host, NULL, NULL, &agent) == 0,
	    "command agent");
	CHECK(clm_lua_env_new(agent, &env) == 0, "command lua env");
	CHECK(clm_lua_env_set_config(env, tcfg) == 0, "command config");
	CHECK(clm_lua_load_plugins(env, "test/plugins_cmd") == 0,
	    "command plugins load");

	clm_lua_commands(env, collect_command, list);
	CHECK(strcmp(list,
	          "hello|[name]|say hello|a;boom||always fails|a;quiet|||a;"
	          "dup||from a|a;fetch||get a page|a;slow|||a;"
	          "badname||bad name refused|b;") == 0,
	    "commands list in load order; a taken name and a removed one "
	    "are left out");

	CHECK(cmd_wait(env, "hello", "you", &r, 2000) == 0 && r.status == 0 &&
	        strcmp(r.text, "hello you") == 0,
	    "a command gets its argument and returns text, after the call");
	CHECK(cmd_wait(env, "quiet", "", &r, 2000) == 0 && r.status == 0 &&
	        strcmp(r.text, "(null)") == 0,
	    "a command may return nothing");
	CHECK(cmd_wait(env, "boom", "", &r, 2000) == 0 && r.status == -EIO &&
	        strstr(r.text, "kaboom") != NULL,
	    "an error in a command comes back with its message");
	CHECK(cmd_wait(env, "dup", "", &r, 2000) == 0 &&
	        strcmp(r.text, "dup from a") == 0,
	    "the plugin loaded first owns a name");
	CHECK(
	    clm_lua_command_run(env, "gone", "", cmd_result_cb, &r) == -ENOENT,
	    "a removed command is gone");
	CHECK(clm_lua_command_run(NULL, "hello", "", cmd_result_cb, &r) ==
	        -ENOENT,
	    "no plugin env means no plugin commands");

	/* A request the server holds past the callback limit, set low here
	 * so the wait is short. */
	CHECK(setenv("CLM_LUA_CALLBACK_TIMEOUT_MS", "200", 1) == 0,
	    "set callback limit");
	canned_pause_next(srv);
	canned_reply(srv, "PAGE BODY");
	memset(&r, 0, sizeof(r));
	CHECK(clm_lua_command_run(env, "fetch", "", cmd_result_cb, &r) == 0,
	    "fetch starts");
	(void)cmd_wait_more(&r, 400);
	CHECK(r.calls == 0, "fetch is still waiting on the server");
	canned_resume(srv);
	(void)cmd_wait_more(&r, 2000);
	CHECK(r.calls == 1 && r.status == 0 && strcmp(r.text, "PAGE BODY") == 0,
	    "a command may wait on http longer than the callback limit");
	unsetenv("CLM_LUA_CALLBACK_TIMEOUT_MS");

	/* timeout_ms answers early; the late reply must not touch the run. */
	canned_pause_next(srv);
	canned_reply(srv, "LATE");
	CHECK(
	    cmd_wait(env, "slow", "", &r, 2000) == 0 && r.status == -ETIMEDOUT,
	    "a command past its timeout_ms answers -ETIMEDOUT");
	canned_resume(srv);
	(void)cmd_wait_more(&r, 500);
	CHECK(r.calls == 1, "the late reply is not a second answer");

	/* Unloading the plugin answers a waiting command. */
	canned_pause_next(srv);
	canned_reply(srv, "NEVER");
	memset(&late, 0, sizeof(late));
	CHECK(clm_lua_command_run(env, "fetch", "", cmd_result_cb, &late) == 0,
	    "fetch starts again");
	(void)cmd_wait_more(&late, 200);
	clm_lua_env_free(env);
	CHECK(late.calls == 1 && late.status == -ECANCELED,
	    "unloading the plugin answers -ECANCELED");
	canned_resume(srv);

	clm_agent_free(agent);
	clm_host_uv_free(host);
	canned_stop(srv);
	uv_run(uv_default_loop(), UV_RUN_NOWAIT);
}

static int
test_lua_plugin_suite(void *arg)
{
	(void)arg;
	/* TAP output is parsed by Meson; diagnostics must be comments. */
	printf("# test_lua_plugin: running...\n");
	test_plugin_loads();
	test_nonexistent_dir();
	test_sandbox_and_load_failures();
	test_pending_http_teardown();
	test_pending_sleep_teardown();
	test_inline_http_completion();
	test_deadline_rearmed_after_yield();
	test_oom_does_not_abort();
	test_cfg_tuning();
	test_cfg_libs();
	test_proc_plugin();
	test_proc_teardown();
	test_load_failure_teardown();
	test_exec_and_opt_plugins();
	test_hook_plugin();
	test_jev_guard();
	test_http_plugin();
	test_tools_config_merge();
	test_cfg_list_names();
	test_commands();

	return 0;
}

int
main(void)
{
	TAP_ADD("lua plugin", test_lua_plugin_suite, NULL);
	return tap_run();
}
