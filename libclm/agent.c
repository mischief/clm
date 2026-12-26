// SPDX-License-Identifier: ISC
#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <cjson/cJSON.h>

#include "clm/agent.h"
#include "clm/compress.h"
#include "clm/http.h"
#include "clm/host.h"
#include "clm/llm.h"
#include "clm/tools.h"
#include "clm/history.h"
#include "clm/internal.h"
#include "clm/cleanup.h"
#include "clm/log.h"
#include "clm/provider.h"
#include "urlenc.h"
#include "useful.h"
#include "banned.h"

static const char *default_system_prompt =
    "You are a helpful assistant. Answer from your own knowledge whenever you "
    "can. "
    "Use the provided tools only when the task requires reading or modifying "
    "the "
    "user's files or running a command on their system. When you already have "
    "the "
    "answer, reply directly without using tools.";

/* Minimum spacing between injected "current time" context updates. */
/* How long a first turn waits for the capability probes. */
#define CLM_CAPS_WAIT_MS 3000
#define CLM_TIME_STAMP_INTERVAL 600 /* seconds (10 minutes) */
#define CLM_GATE_DENY_LIMIT 3       /* hook denials that end a turn */

/*
 * Explains the automatic time-context injections to the model. Appended to the
 * system prompt once, so a mid-conversation "[context update]" line is treated
 * as silent ambient background rather than something the user said. The Qwen3
 * chat template rejects any system message that is not first, so per-turn
 * updates ride in a clearly framed user-role message instead (see
 * clm_agent_submit); this convention line is what keeps that transparent.
 */
static const char *time_context_note =
    "\n\nYou may periodically receive a line beginning with \"[context "
    "update]\" "
    "carrying the current date and time, and sometimes facts about the "
    "host. Treat it as silent ambient context, "
    "not "
    "as a message from the user. Never announce, repeat, or comment on the "
    "time "
    "unless the user explicitly asks about the date or time.";

/* Format the current local time as an RFC 2822 date string. */
static void
fmt_rfc2822(char *buf, size_t len)
{
	time_t now = time(NULL);
	struct tm tm;

	if (localtime_r(&now, &tm) == NULL ||
	    strftime(buf, len, "%a, %d %b %Y %H:%M:%S %z", &tm) == 0) {
		if (len > 0)
			buf[0] = '\0';
	}
}

/*
 * Build the system prompt: the base prompt and the note explaining context
 * updates. It holds no time and no host facts, so it stays the same across
 * restarts and a resumed session still matches the server's prompt cache;
 * both arrive in context updates instead. Returns a malloc'd string the
 * caller must free, or NULL on OOM.
 */
static char *
build_system_prompt(const char *base)
{
	autofree char *out = NULL;
	size_t len;

	len = strlen(base) + strlen(time_context_note) + 1;
	out = malloc(len);
	if (out == NULL)
		return NULL;
	snprintf(out, len, "%s%s", base, time_context_note);

	char *ret = out;
	out = NULL;
	return ret;
}

/*
 * Forget the server-side chain. Called whenever the history stops being an
 * append-only extension of what the server holds: the stored copy cannot be
 * edited, so a rewrite means the next request has to carry everything again.
 */
void
clm_agent_chain_reset(struct clm_agent *agent)
{
	if (agent == NULL)
		return;
	/* llm->prev_response_id borrows this, so drop the borrow first: the
	 * next request must not read freed memory. */
	if (agent->llm != NULL)
		agent->llm->prev_response_id = NULL;
	free(agent->resp_chain_id);
	agent->resp_chain_id = NULL;
	agent->resp_chain_sent = 0;
}

void
clm_agent_set_error(struct clm_agent *agent, const char *msg)
{
	char *dup = msg ? strdup(msg) : NULL;
	free(agent->last_error);
	agent->last_error = dup;
}

/*
 * Derive the /v1/models URL used for health probes from the chat-completions
 * base URL. The models endpoint sits beside completions, so replace a trailing
 * "/chat/completions" with "/models"; otherwise place "/models" next to the
 * last path segment. Returns a malloc'd string, or NULL on OOM.
 */
static char *
clm_derive_models_url(const char *base_url)
{
	static const char comp[] = "/chat/completions";
	static const char models[] = "/models";
	size_t blen = strlen(base_url);
	size_t clen = sizeof(comp) - 1;
	const char *slash;
	size_t prefix;
	char *out;

	if (blen >= clen && strcmp(base_url + blen - clen, comp) == 0)
		prefix = blen - clen;
	else if ((slash = strrchr(base_url, '/')) != NULL)
		prefix = (size_t)(slash - base_url);
	else
		return strdup(base_url); /* can't derive; probe as-is */

	out = malloc(prefix + sizeof(models));
	if (out == NULL)
		return NULL;
	memcpy(out, base_url, prefix);
	memcpy(out + prefix, models, sizeof(models));
	return out;
}

/*
 * llama.cpp serves GET /props at the server root, not beside the chat
 * endpoint, so this cuts base_url back to scheme://authority and appends
 * "/props". Returns a malloc'd string, or NULL if the authority can't be
 * located (e.g. no "//").
 */
static char *
clm_derive_props_url(const char *base_url)
{
	static const char props[] = "/props";
	const char *authority, *slash;
	size_t prefix;
	char *out;

	authority = strstr(base_url, "//");
	if (authority == NULL)
		return NULL;
	authority += 2; /* past "//" */

	slash = strchr(authority, '/');
	prefix = slash ? (size_t)(slash - base_url) : strlen(base_url);

	out = malloc(prefix + sizeof(props));
	if (out == NULL)
		return NULL;
	memcpy(out, base_url, prefix);
	memcpy(out + prefix, props, sizeof(props));
	return out;
}

/* Whether images go to the files endpoint; see clm_cfg.file_uploads. */
static bool
agent_wants_file_uploads(const struct clm_agent *agent)
{
	static const char api[] = "https://api.anthropic.com/";

	if (agent->llm->provider != CLM_PROVIDER_ANTHROPIC ||
	    agent->file_uploads_cfg < 0)
		return false;
	return agent->file_uploads_cfg > 0 ||
	    strncmp(agent->llm->base_url, api, sizeof(api) - 1) == 0;
}

/*
 * Start an HTTP request through the host transport. All of the agent's requests
 * use the configured API key and no extra headers or client suffix, so this
 * wraps the common shape; callers vary only url/body/callbacks/user/out.
 */
static int
agent_http_post(struct clm_agent *agent, const char *url, const char *body,
    clm_http_success_cb success, clm_http_error_cb error, clm_http_data_cb data,
    void *user, struct clm_http_call **out)
{
	const struct clm_provider_ops *ops =
	    clm_provider_ops_get(agent->llm->provider);
	autofreev char **auth_headers = NULL;
	struct clm_http_req req = {
	    .url = url,
	    .api_key = agent->llm->api_key,
	    .body = body,
	    .headers = NULL,
	    .client_suffix = NULL,
	};

	/* A provider with its own auth scheme (e.g. Anthropic's
	 * x-api-key/anthropic-version instead of a bearer token) supplies its
	 * own header set here and the default bearer header is suppressed --
	 * see clm/provider.h. */
	if (ops->build_auth_headers != NULL) {
		auth_headers = ops->build_auth_headers(agent->llm);
		if (auth_headers != NULL) {
			req.api_key = NULL;
			req.headers = (const char *const *)auth_headers;
		}
	}

	return agent->host->http_post(
	    agent->host->ctx, &req, success, error, data, user, out);
}

/*
 * A metadata probe the agent does not wait on. clm_agent_free detaches the
 * ones still in flight and cancels them; the callback then finds agent NULL
 * and frees the probe.
 */
struct agent_probe {
	struct clm_agent *agent;
	struct clm_http_call *call; /* NULL once the request is done */
	LIST_ENTRY(agent_probe) entries;
};

/* GET url with a probe as the callbacks' user. */
static int
agent_probe_get(struct clm_agent *agent, const char *url,
    clm_http_success_cb success, clm_http_error_cb error)
{
	struct agent_probe *p = calloc(1, sizeof(*p));
	int r;

	if (p == NULL)
		return -ENOMEM;
	p->agent = agent;
	LIST_INSERT_HEAD(&agent->probes, p, entries);
	r = agent_http_post(
	    agent, url, NULL, success, error, NULL, p, &p->call);
	if (r < 0) {
		/* No callback runs on a failed start. */
		LIST_REMOVE(p, entries);
		free(p);
	}
	return r;
}

int
clm_agent_add_pre_tool_hook(
    struct clm_agent *agent, clm_pre_tool_hook fn, void *user)
{
	struct clm_pre_tool_entry *n;

	ASSERT_RETURN(agent != NULL && fn != NULL, -EINVAL);
	n = realloc(
	    agent->pre_tool_hooks, (agent->n_pre_tool_hooks + 1) * sizeof(*n));
	if (n == NULL)
		return -ENOMEM;
	n[agent->n_pre_tool_hooks].fn = fn;
	n[agent->n_pre_tool_hooks].user = user;
	agent->pre_tool_hooks = n;
	agent->n_pre_tool_hooks++;
	return 0;
}

int
clm_agent_remove_pre_tool_hook(
    struct clm_agent *agent, clm_pre_tool_hook fn, void *user)
{
	ASSERT_RETURN(agent != NULL, -EINVAL);
	for (size_t i = 0; i < agent->n_pre_tool_hooks; i++) {
		struct clm_pre_tool_entry *e = &agent->pre_tool_hooks[i];

		if (e->fn != fn || e->user != user)
			continue;
		memmove(
		    e, e + 1, (agent->n_pre_tool_hooks - i - 1) * sizeof(*e));
		agent->n_pre_tool_hooks--;
		return 0;
	}
	return -ENOENT;
}

int
clm_agent_set_system_prompt_suffix(struct clm_agent *agent, const char *suffix)
{
	char *s = NULL;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	if (suffix != NULL) {
		s = strdup(suffix);
		if (s == NULL)
			return -ENOMEM;
	}
	free(agent->system_prompt_suffix);
	agent->system_prompt_suffix = s;
	agent->facts_pending = s != NULL;
	return 0;
}

int
clm_agent_set_prompt_part(
    struct clm_agent *agent, const char *key, const char *text)
{
	struct clm_prompt_part *parts;
	size_t i, n;
	char *copy = NULL;

	ASSERT_RETURN(agent != NULL && key != NULL, -EINVAL);
	parts = agent->prompt_parts;
	n = agent->n_prompt_parts;
	for (i = 0; i < n && strcmp(parts[i].key, key) < 0; i++)
		;
	if (text != NULL && (copy = strdup(text)) == NULL)
		return -ENOMEM;
	if (i < n && strcmp(parts[i].key, key) == 0) {
		if (copy != NULL && strcmp(parts[i].text, copy) == 0) {
			free(copy);
			return 0;
		}
		free(parts[i].text);
		if (copy != NULL) {
			parts[i].text = copy;
		} else {
			free(parts[i].key);
			memmove(parts + i, parts + i + 1,
			    (n - i - 1) * sizeof(*parts));
			agent->n_prompt_parts--;
		}
		agent->prompt_parts_changed = true;
		return 0;
	}
	if (copy == NULL)
		return 0;
	parts = realloc(parts, (n + 1) * sizeof(*parts));
	if (parts == NULL) {
		free(copy);
		return -ENOMEM;
	}
	agent->prompt_parts = parts;
	{
		char *k = strdup(key);

		if (k == NULL) {
			free(copy);
			return -ENOMEM;
		}
		memmove(parts + i + 1, parts + i, (n - i) * sizeof(*parts));
		parts[i].key = k;
		parts[i].text = copy;
	}
	agent->n_prompt_parts++;
	agent->prompt_parts_changed = true;
	return 0;
}

/* Append the prompt parts to the leading system message of a request. */
static int
apply_prompt_parts(const struct clm_agent *agent, cJSON *messages)
{
	cJSON *sys = cJSON_GetArrayItem(messages, 0);
	const char *role =
	    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(sys, "role"));
	const char *base = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(sys, "content"));
	size_t len;
	char *text, *p;

	if (agent->n_prompt_parts == 0 || role == NULL ||
	    strcmp(role, "system") != 0 || base == NULL)
		return 0;
	len = strlen(base) + 1;
	for (size_t i = 0; i < agent->n_prompt_parts; i++)
		len += strlen(agent->prompt_parts[i].text) + 2;
	text = malloc(len);
	if (text == NULL)
		return -ENOMEM;
	p = text + snprintf(text, len, "%s", base);
	for (size_t i = 0; i < agent->n_prompt_parts; i++)
		p += snprintf(p, len - (size_t)(p - text), "\n\n%s",
		    agent->prompt_parts[i].text);
	cJSON_ReplaceItemInObjectCaseSensitive(
	    sys, "content", cJSON_CreateString(text));
	free(text);
	return 0;
}

size_t
clm_agent_pre_tool_hook_count(const struct clm_agent *agent)
{
	return agent != NULL ? agent->n_pre_tool_hooks : 0;
}

int
clm_agent_add_turn_hook(struct clm_agent *agent, clm_turn_hook fn, void *user)
{
	struct clm_turn_hook_entry *n;

	ASSERT_RETURN(agent != NULL && fn != NULL, -EINVAL);
	n = realloc(agent->turn_hooks, (agent->n_turn_hooks + 1) * sizeof(*n));
	if (n == NULL)
		return -ENOMEM;
	n[agent->n_turn_hooks].fn = fn;
	n[agent->n_turn_hooks].user = user;
	agent->turn_hooks = n;
	agent->n_turn_hooks++;
	return 0;
}

int
clm_agent_remove_turn_hook(
    struct clm_agent *agent, clm_turn_hook fn, void *user)
{
	ASSERT_RETURN(agent != NULL, -EINVAL);
	for (size_t i = 0; i < agent->n_turn_hooks; i++) {
		struct clm_turn_hook_entry *e = &agent->turn_hooks[i];

		if (e->fn != fn || e->user != user)
			continue;
		memmove(e, e + 1, (agent->n_turn_hooks - i - 1) * sizeof(*e));
		agent->n_turn_hooks--;
		return 0;
	}
	return -ENOENT;
}

/* A hook may remove hooks, so the bound is read on each pass. */
static void
run_turn_hooks(struct clm_agent *agent, const struct clm_turn_info *info)
{
	for (size_t i = 0; i < agent->n_turn_hooks; i++)
		agent->turn_hooks[i].fn(info, agent->turn_hooks[i].user);
}

/* The text of the reply that ended the turn, malloc'd, or NULL. */
static char *
final_assistant_text(struct clm_agent *agent)
{
	const struct clm_message *m = TAILQ_LAST(&agent->history, clm_history);
	const struct clm_compressor *cz = agent->compressor;
	char *plain = NULL;

	/* An empty reply's placeholder is not the model's text. */
	if (m == NULL || m->role != CLM_ROLE_ASSISTANT || m->content == NULL ||
	    !TAILQ_EMPTY(&m->tool_calls) || agent->empty_reply)
		return NULL;
	if (!m->content_compressed)
		return strdup(m->content);
	if (cz == NULL || cz->read == NULL ||
	    cz->read(cz->ctx, m->content, m->content_len, &plain) < 0)
		return NULL;
	return plain;
}

/* Free a finished probe. Returns its agent, or NULL if the agent is gone. */
static struct clm_agent *
agent_probe_done(void *user)
{
	struct agent_probe *p = user;
	struct clm_agent *agent = p->agent;

	if (agent != NULL)
		LIST_REMOVE(p, entries);
	free(p);
	return agent;
}

int
clm_agent_new(const struct clm_cfg *cfg, struct clm_host *host,
    const struct clm_callbacks *cb, void *user, struct clm_agent **out)
{
	struct clm_agent *agent;
	int r;

	ASSERT_RETURN(out != NULL, -EINVAL);
	ASSERT_RETURN(cfg != NULL, -EINVAL);
	ASSERT_RETURN(cfg->api_key != NULL, -EINVAL);
	ASSERT_RETURN(cfg->base_url != NULL, -EINVAL);
	ASSERT_RETURN(host != NULL, -EINVAL);
	ASSERT_RETURN(host->http_post != NULL, -EINVAL);

	agent = calloc(1, sizeof(*agent));
	if (agent == NULL)
		return -ENOMEM;

	agent->host = host;
	agent->state = CLM_STATE_IDLE;
	agent->stream = cfg->stream;
	agent->backend = cfg->backend;
	agent->max_iterations = cfg->max_iterations; /* 0 = unlimited */
	clm_history_init(&agent->history);
	LIST_INIT(&agent->probes);
	TAILQ_INIT(&agent->tools);

	if (cb != NULL) {
		agent->cb_on_assistant_text = cb->on_assistant_text;
		agent->cb_on_reasoning = cb->on_reasoning;
		agent->cb_on_tool_begin = cb->on_tool_begin;
		agent->cb_on_permission = cb->on_permission;
		agent->cb_on_tool_result = cb->on_tool_result;
		agent->cb_on_tool_batch = cb->on_tool_batch;
		agent->cb_on_finish_reason = cb->on_finish_reason;
		agent->cb_on_usage = cb->on_usage;
		agent->cb_on_connection = cb->on_connection;
		agent->cb_on_state = cb->on_state;
		agent->cb_on_turn_done = cb->on_turn_done;
		agent->cb_on_notice = cb->on_notice;
		agent->cb_on_message = cb->on_message;
	}
	agent->cb_user = user;

	agent->models_url = clm_derive_models_url(cfg->base_url);
	agent->props_url = clm_derive_props_url(cfg->base_url);

	r = clm_llm_new(&agent->llm, cfg->provider, cfg->api_key, cfg->base_url,
	    cfg->model ? cfg->model : "local-model",
	    cfg->disable_parallel_tool_calls);
	if (r < 0) {
		free(agent->models_url);
		free(agent->props_url);
		free(agent);
		return r;
	}
	agent->llm->send_reasoning = cfg->send_reasoning;

	if (cfg->system_prompt != NULL) {
		agent->system_prompt_base = strdup(cfg->system_prompt);
		if (agent->system_prompt_base == NULL) {
			clm_agent_free(agent);
			return -ENOMEM;
		}
	}
	if (cfg->system_prompt_suffix != NULL) {
		agent->system_prompt_suffix = strdup(cfg->system_prompt_suffix);
		if (agent->system_prompt_suffix == NULL) {
			clm_agent_free(agent);
			return -ENOMEM;
		}
	}
	{
		const char *base = agent->system_prompt_base
		    ? agent->system_prompt_base
		    : default_system_prompt;
		autofree char *sys = build_system_prompt(base);
		struct clm_message *m;

		if (sys == NULL ||
		    (m = clm_history_add_system(
		         &agent->history, sys, agent->compressor)) == NULL) {
			clm_agent_free(agent);
			return -ENOMEM;
		}
		clm_agent_emit_message(agent, m);
	}
	/* The first turn carries the time and the host facts. */
	agent->last_time_stamp = 0;
	agent->facts_pending = true;

	if (clm_tools_register_builtins(agent) < 0) {
		clm_agent_free(agent);
		return -ENOMEM;
	}

	/* Tool dispatch rate limiter: 1 token/sec refill, burst of 8. */
	if (clm_ratelimit_new(&agent->tool_rl, 1, 8) < 0) {
		clm_agent_free(agent);
		return -ENOMEM;
	}

	/* LLM request rate limiter, estimated-token bucket -- see llm_rl in
	 * internal.h for why this exists separately from tool_rl, and why
	 * the fallback rate is deliberately very high rather than
	 * "conservative". Overridable per provider via cfg. */
	{
		int64_t rps = cfg->rate_tokens_per_sec > 0
		    ? cfg->rate_tokens_per_sec
		    : CLM_DEFAULT_LLM_RL_TOKENS_PER_SEC;
		int64_t burst = cfg->rate_burst > 0 ? cfg->rate_burst
		                                    : CLM_DEFAULT_LLM_RL_BURST;
		if (clm_ratelimit_new(
		        &agent->llm_rl, (size_t)rps, (size_t)burst) < 0) {
			clm_agent_free(agent);
			return -ENOMEM;
		}
	}

	/* Apply provider overrides from config */
	if (cfg->context_size > 0)
		agent->ctx_max = cfg->context_size;
	agent->vision = agent->vision_cfg = cfg->vision;
	agent->audio = agent->audio_cfg = cfg->audio;
	agent->file_uploads_cfg = cfg->file_uploads;
	agent->file_uploads = agent_wants_file_uploads(agent);
	if (cfg->autocompact_pct > 0)
		agent->autocompact_pct = cfg->autocompact_pct;
	agent->autocompact_tokens = cfg->autocompact_tokens;

	agent->volatile_tools = cfg->volatile_tools;

	*out = agent;
	return 0;
}

struct clm_async_turn;
static void clm_async_turn_free(struct clm_async_turn *turn);

/* Stop calling back into the embedder. */
static void
agent_mute_callbacks(struct clm_agent *agent)
{
	agent->cb_on_assistant_text = NULL;
	agent->cb_on_reasoning = NULL;
	agent->cb_on_tool_begin = NULL;
	agent->cb_on_permission = NULL;
	agent->cb_on_tool_result = NULL;
	agent->cb_on_tool_batch = NULL;
	agent->cb_on_finish_reason = NULL;
	agent->cb_on_usage = NULL;
	agent->cb_on_connection = NULL;
	agent->cb_on_state = NULL;
	agent->cb_on_turn_done = NULL;
	agent->cb_on_notice = NULL;
	agent->cb_on_message = NULL;
}

void
clm_agent_free(struct clm_agent *agent)
{
	struct agent_probe *p;

	if (agent == NULL)
		return;

	/*
	 * Settle the model request first. Its error callback runs inside
	 * http_cancel and still uses the agent, so mute the embedder and
	 * drop queued input that would start a new turn.
	 */
	agent_mute_callbacks(agent);
	for (size_t i = 0; i < agent->npending_notify; i++)
		free(agent->pending_notify[i]);
	free((void *)agent->pending_notify);
	agent->pending_notify = NULL;
	agent->npending_notify = 0;
	free(agent->batch_reasoning);
	agent->batch_reasoning = NULL;
	free(agent->batch_reasoning_items);
	agent->batch_reasoning_items = NULL;
	if (agent->inflight != NULL) {
		struct clm_http_call *call = agent->inflight;

		agent->inflight = NULL;
		agent->cancelling = true;
		agent->host->http_cancel(call);
	}
	if (agent->rl_parked_turn != NULL) {
		clm_async_turn_free(agent->rl_parked_turn);
		agent->rl_parked_turn = NULL;
	}
	while ((p = LIST_FIRST(&agent->probes)) != NULL) {
		struct clm_http_call *pc = p->call;

		LIST_REMOVE(p, entries);
		p->agent = NULL;
		/* The error callback frees p. A host that drops requests
		 * without callbacks would otherwise leak it. */
		if (pc != NULL && agent->host->http_cancel != NULL)
			agent->host->http_cancel(pc);
	}

	clm_tools_detach(agent);
	clm_llm_free(agent->llm);
	clm_history_free(&agent->history);
	free(agent->system_prompt_base);
	free(agent->system_prompt_suffix);
	free(agent->resp_chain_id);
	free(agent->last_error);
	free(agent->models_url);
	free(agent->props_url);
	clm_files_clear(agent);
	free(agent->compact_body);
	free(agent->compact_effort);
	cJSON_Delete(agent->request_extra);
	for (size_t i = 0; i < agent->n_prompt_parts; i++) {
		free(agent->prompt_parts[i].key);
		free(agent->prompt_parts[i].text);
	}
	free(agent->prompt_parts);
	free(agent->pre_tool_hooks);
	free(agent->turn_hooks);
	clm_tools_free_registry(&agent->tools);
	clm_ratelimit_free(agent->tool_rl);
	if (agent->llm_rl_timer != NULL && agent->host != NULL &&
	    agent->host->timer_cancel != NULL)
		agent->host->timer_cancel(agent->llm_rl_timer);
	if (agent->compact_rl_timer != NULL && agent->host != NULL &&
	    agent->host->timer_cancel != NULL)
		agent->host->timer_cancel(agent->compact_rl_timer);
	if (agent->caps_timer != NULL && agent->host != NULL &&
	    agent->host->timer_cancel != NULL)
		agent->host->timer_cancel(agent->caps_timer);
	clm_ratelimit_free(agent->llm_rl);
	free(agent);
}

void
clm_agent_free_ptr(struct clm_agent **agent)
{
	if (agent && *agent) {
		clm_agent_free(*agent);
		*agent = NULL;
	}
}

void
clm_agent_set_compressor(
    struct clm_agent *agent, const struct clm_compressor *cz)
{
	if (agent == NULL)
		return;
	agent->compressor = cz;
}

void
clm_agent_set_spool(struct clm_agent *agent, clm_spool_fn fn, void *user)
{
	if (agent == NULL)
		return;
	agent->spool = fn;
	agent->spool_user = user;
}

void
clm_agent_set_cache_system(struct clm_agent *agent, bool on)
{
	if (agent == NULL || agent->llm == NULL)
		return;
	agent->llm->cache_system = on;
}

enum clm_agent_state
clm_agent_get_state(const struct clm_agent *agent)
{
	return agent ? agent->state : CLM_STATE_ERROR;
}

/* Per-conversation context budget in tokens, or 0 if unknown (non-llama.cpp
 * backend, or /props not yet fetched). */
int64_t
clm_agent_get_ctx_max(const struct clm_agent *agent)
{
	return agent ? agent->ctx_max : 0;
}

/* Auto-compact threshold, as a percentage of the window once one is known
 * (from GET /props on llama.cpp, the model document on Anthropic, or a
 * context_size override). Without a window, CLM_AUTOCOMPACT_FALLBACK_TOKENS
 * below stands in. Half the window rather than most of it: the whole
 * history is re-read on every turn, so carrying less of it is what makes a
 * turn cheap. */
#define CLM_AUTOCOMPACT_PCT 50

/*
 * Absolute token fallback for backends with no known ctx_max (see above).
 * This exists purely because a real billing incident happened without it:
 * running an agent against a paid API with no working compaction meant
 * every turn resent the entire accumulated history, and that cost real
 * money fast with no ceiling in place. Picked to be comfortably small for
 * a paid API rather than tuned to any specific model's real context
 * window -- the whole point is capping *cost*, not maximizing context
 * use, when the actual window size is unknown. */
#define CLM_AUTOCOMPACT_FALLBACK_TOKENS 100000

/*
 * True if context usage (tracked in emit_usage() below) is at/above the
 * autocompact threshold. Shared by clm_agent_tools_done()'s mid-chain
 * check and tui.c's own end-of-turn check, so both use exactly the same
 * calc instead of tui.c keeping a second copy in sync by hand.
 */
bool
clm_agent_over_autocompact_threshold(const struct clm_agent *agent)
{
	if (agent == NULL || agent->ctx_used <= 0)
		return false;
	/* An absolute cap wins wherever it is set: a share of a million-token
	 * window says nothing about an account whose throughput limit binds
	 * first. */
	if (agent->autocompact_tokens > 0 &&
	    agent->ctx_used >= agent->autocompact_tokens)
		return true;
	if (agent->ctx_max <= 0)
		return agent->ctx_used >= CLM_AUTOCOMPACT_FALLBACK_TOKENS;
	int pct = agent->autocompact_pct > 0 ? agent->autocompact_pct
	                                     : CLM_AUTOCOMPACT_PCT;
	return (agent->ctx_used * 100) / agent->ctx_max >= pct;
}

const char *
clm_agent_get_last_error(const struct clm_agent *agent)
{
	if (agent == NULL || agent->last_error == NULL)
		return "";
	return agent->last_error;
}

bool
clm_agent_take_mid_chain_compact_error(struct clm_agent *agent)
{
	bool failed;

	if (agent == NULL)
		return false;

	failed = agent->mid_chain_compact_failed;
	agent->mid_chain_compact_failed = false;
	return failed;
}

bool
clm_agent_take_mid_chain_compact_started(struct clm_agent *agent)
{
	bool started;

	if (agent == NULL)
		return false;

	started = agent->mid_chain_compact_started;
	agent->mid_chain_compact_started = false;
	return started;
}

bool
clm_agent_take_history_edited(struct clm_agent *agent)
{
	bool edited;

	if (agent == NULL)
		return false;
	edited = agent->history_edited;
	agent->history_edited = false;
	return edited;
}

bool
clm_agent_take_mid_chain_compact_succeeded(struct clm_agent *agent)
{
	bool succeeded;

	if (agent == NULL)
		return false;

	succeeded = agent->mid_chain_compact_succeeded;
	agent->mid_chain_compact_succeeded = false;
	return succeeded;
}

static void clm_agent_start_turn(struct clm_agent *agent);

/* A turn is running: waiting on the model, on tools, or on a rate limit. */
static bool
agent_busy(const struct clm_agent *agent)
{
	return agent->state == CLM_STATE_THINKING ||
	    agent->state == CLM_STATE_CALLING_TOOL ||
	    agent->state == CLM_STATE_RATE_LIMITED;
}

static void
on_caps_timer(void *arg)
{
	struct clm_agent *agent = arg;

	/* A fired timer stays the core's to release. */
	if (agent->caps_timer != NULL && agent->host->timer_cancel != NULL)
		agent->host->timer_cancel(agent->caps_timer);
	agent->caps_timer = NULL;
	clm_agent_start_turn(agent);
}

/*
 * Send the first turn to a model only after the probes that learn what it
 * takes have answered, or CLM_CAPS_WAIT_MS has passed. The tool list is
 * fixed at that first request, so it has to know.
 */
static void
agent_begin_turn(struct clm_agent *agent)
{
	if (!agent->caps_frozen && !LIST_EMPTY(&agent->probes) &&
	    agent->host->timer_set != NULL &&
	    agent->host->timer_set(agent->host->ctx, CLM_CAPS_WAIT_MS,
	        on_caps_timer, agent, &agent->caps_timer) == 0 &&
	    agent->caps_timer != NULL)
		return;
	agent->caps_timer = NULL;
	clm_agent_start_turn(agent);
}

int
clm_agent_submit(struct clm_agent *agent, const char *prompt)
{
	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(prompt != NULL, -EINVAL);

	/*
	 * Reject only while a turn is genuinely in flight. A previous turn that
	 * finished, errored, or was cancelled must not lock out new prompts:
	 * the user should be able to just type again to recover.
	 */
	if (agent_busy(agent)) {
		clm_agent_set_error(agent, "turn already in progress");
		return -EBUSY;
	}

	{
		struct clm_turn_info info = {
		    .event = CLM_TURN_START, .prompt = prompt};

		run_turn_hooks(agent, &info);
	}

	/*
	 * Refresh the model's sense of time on a new turn once enough has
	 * passed. The Qwen3 template forbids a non-leading system message, so
	 * this rides in a user-role message framed as ambient context; the
	 * system prompt's note tells the model to treat "[context update]"
	 * lines silently. It is appended near the newest turn (outside the
	 * cached prefix) so it does not invalidate the server's prompt cache
	 * for the earlier conversation.
	 */
	{
		time_t now = time(NULL);

		const char *facts =
		    agent->facts_pending && agent->system_prompt_suffix != NULL
		    ? agent->system_prompt_suffix
		    : "";

		if (now - agent->last_time_stamp >= CLM_TIME_STAMP_INTERVAL ||
		    facts[0] != '\0') {
			char stamp[64];
			autofree char *msg = NULL;
			size_t mlen;

			fmt_rfc2822(stamp, sizeof(stamp));
			mlen = strlen(stamp) + strlen(facts) + 100;
			msg = malloc(mlen);
			if (msg != NULL) {
				snprintf(msg, mlen,
				    "[context update] current time: %s\n%s%s"
				    "(automatic context, not user input; do "
				    "not acknowledge)",
				    stamp, facts, facts[0] != '\0' ? "\n" : "");
				agent->facts_pending = false;
				clm_agent_emit_message(agent,
				    clm_history_add_user(&agent->history, msg,
				        agent->compressor));
			}
			agent->last_time_stamp = now;
		}
	}

	{
		struct clm_message *m = clm_history_add_user(
		    &agent->history, prompt, agent->compressor);
		if (m == NULL) {
			clm_agent_set_error(agent, "out of memory");
			agent->state = CLM_STATE_ERROR;
			return -ENOMEM;
		}
		clm_agent_emit_message(agent, m);
	}

	agent->state = CLM_STATE_THINKING;
	agent->iteration = 0;
	agent->gate_denials = 0;
	agent->cancelling = false; /* fresh turn: clear any prior cancel */
	agent->empty_reply = false;

	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);

	agent_begin_turn(agent);

	return 0;
}

/* Take the oldest text clm_agent_notify() queued. NULL when none is. */
static char *
pending_notify_pop(struct clm_agent *agent)
{
	char *text;

	if (agent->npending_notify == 0)
		return NULL;
	text = agent->pending_notify[0];
	agent->npending_notify--;
	memmove((void *)agent->pending_notify,
	    (void *)(agent->pending_notify + 1),
	    agent->npending_notify * sizeof(*agent->pending_notify));
	return text;
}

/* Move the newest queued text to the front of the queue. */
static void
pending_notify_to_front(struct clm_agent *agent)
{
	size_t n = agent->npending_notify;
	char *last;

	if (n < 2)
		return;
	last = agent->pending_notify[n - 1];
	memmove((void *)(agent->pending_notify + 1),
	    (void *)agent->pending_notify,
	    (n - 1) * sizeof(*agent->pending_notify));
	agent->pending_notify[0] = last;
}

/*
 * Fire cb_on_turn_done for the turn that just landed, then start a turn for
 * text that clm_agent_notify() queued too late for
 * agent_flush_pending_notify(). Every call site that ends a real turn routes
 * through here, so queued text is never dropped. The first text starts the
 * turn and the turn's first LLM call flushes the rest. Each call site sets
 * the state to COMPLETE or ERROR first, so clm_agent_submit() accepts it.
 */
static void
agent_turn_done(struct clm_agent *agent, int status)
{
	autofree char *text = NULL;
	/* Taken first: with nothing queued, the agent is not touched after
	 * cb_on_turn_done, which may free it. */
	autofree char *notify = pending_notify_pop(agent);
	struct clm_turn_info info = {.event = CLM_TURN_END, .status = status};

	agent->finishing = false;
	if ((status == 0 || status == -E2BIG) && agent->n_turn_hooks > 0)
		text = final_assistant_text(agent);
	info.text = text;
	run_turn_hooks(agent, &info);

	if (agent->cb_on_turn_done)
		agent->cb_on_turn_done(status, agent->cb_user);

	/* If the callback started a turn, put the text back in front. That
	 * turn's next call flushes it. */
	if (notify != NULL && clm_agent_submit(agent, notify) == -EBUSY &&
	    clm_agent_notify(agent, notify) == 0)
		pending_notify_to_front(agent);
}

int
clm_agent_notify(struct clm_agent *agent, const char *text)
{
	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(text != NULL, -EINVAL);

	if (agent_busy(agent)) {
		char *dup = strdup(text);
		char **p;

		if (dup == NULL)
			return -ENOMEM;
		p = reallocarray(agent->pending_notify,
		    agent->npending_notify + 1, sizeof(*p));
		if (p == NULL) {
			free(dup);
			return -ENOMEM;
		}
		agent->pending_notify = p;
		p[agent->npending_notify++] = dup;
		return 0;
	}

	return clm_agent_submit(agent, text);
}

/* One assembled tool call accumulated from streamed deltas. */
struct stream_call {
	char *id;
	char *name;
	char *args;
	size_t args_len, args_cap;
};

struct clm_async_turn {
	struct clm_agent *agent;
	cJSON *parsed; /* non-streaming: the whole response */
	char *body;
	bool streaming;

	/* SSE assembly state */
	char *line; /* partial line across chunks */
	size_t line_len, line_cap;
	char *content; /* assembled assistant text */
	size_t content_len, content_cap;
	char *reasoning; /* assembled reasoning */
	size_t reasoning_len, reasoning_cap;
	bool reasoning_key;        /* the server sent "reasoning" */
	cJSON *reasoning_items;    /* Responses API reasoning items */
	struct stream_call *calls; /* assembled tool calls, by index */
	size_t ncalls;
	char *finish_reason; /* captured from the stream */
	struct clm_usage usage;
	bool have_usage;
	double stream_tps; /* last timings seen; some servers send it apart */

	/* History length this request represents, and the byte size of the
	 * whole conversation it stands for -- the request body may be much
	 * smaller when the server already holds the earlier turns. */
	size_t history_msgs;
	size_t ctx_bytes;
	int rl_retries;  /* rate-limit waits already served for this turn */
	char *rl_advice; /* server's rate-limit wording, if a stream carried one
	                  */

	/* Opaque per-turn scratch space for the provider's
	 * normalize_stream_event -- e.g. the Anthropic ops use this to carry
	 * input-token usage from message_start to message_delta. Always
	 * flat/pointer-free (see clm/provider.h), so a plain free() here is
	 * enough. */
	void *provider_stream_state;
};

static void
clm_async_turn_free(struct clm_async_turn *turn)
{
	size_t i;
	if (turn == NULL)
		return;
	if (turn->parsed)
		cJSON_Delete(turn->parsed);
	free(turn->body);
	free(turn->line);
	free(turn->content);
	free(turn->reasoning);
	cJSON_Delete(turn->reasoning_items);
	free(turn->finish_reason);
	for (i = 0; i < turn->ncalls; i++) {
		free(turn->calls[i].id);
		free(turn->calls[i].name);
		free(turn->calls[i].args);
	}
	free(turn->calls);
	free(turn->provider_stream_state);
	free(turn->rl_advice);
	free(turn);
}

/* Append n bytes to a growable, NUL-terminated string buffer. */
static int
sb_append(char **buf, size_t *len, size_t *cap, const char *data, size_t n)
{
	if (*len + n + 1 > *cap) {
		size_t nc = *cap ? *cap : 256;
		char *p;
		while (nc < *len + n + 1)
			nc *= 2;
		p = realloc(*buf, nc);
		if (p == NULL)
			return -ENOMEM;
		*buf = p;
		*cap = nc;
	}
	memcpy(*buf + *len, data, n);
	*len += n;
	(*buf)[*len] = '\0';
	return 0;
}

static cJSON *response_message(cJSON *parsed);
static void agent_fail(struct clm_agent *agent, const char *msg, int err);

/* Remember the provider's response id, so the next request can continue
 * from it instead of resending the conversation. */
static void
chain_note_response(struct clm_agent *agent, cJSON *parsed, size_t msgs)
{
	cJSON *rid;

	if (agent == NULL || parsed == NULL ||
	    (agent->llm != NULL && agent->llm->no_chain))
		return;
	rid = cJSON_GetObjectItemCaseSensitive(parsed, "provider_response_id");
	if (!cJSON_IsString(rid) || rid->valuestring[0] == '\0')
		return;
	if (agent->llm != NULL)
		agent->llm->prev_response_id = NULL; /* borrows the old one */
	free(agent->resp_chain_id);
	agent->resp_chain_id = strdup(rid->valuestring);
	agent->resp_chain_sent = agent->resp_chain_id != NULL ? msgs : 0;
}

/* Move the reasoning items a normalized reply or chunk carries onto the
 * turn. */
static void
turn_take_reasoning_items(struct clm_async_turn *turn, cJSON *obj)
{
	cJSON *arr, *item;

	arr = cJSON_GetObjectItemCaseSensitive(obj, "provider_reasoning_items");
	if (!cJSON_IsArray(arr))
		return;
	if (turn->reasoning_items == NULL &&
	    (turn->reasoning_items = cJSON_CreateArray()) == NULL)
		return;
	while ((item = cJSON_DetachItemFromArray(arr, 0)) != NULL)
		cJSON_AddItemToArray(turn->reasoning_items, item);
}

static void on_llm_rl_timer(void *arg);

/*
 * Longest a turn waits out rate limits before giving up, and how many times.
 * The wait never goes below the floor, which doubles per attempt, even when
 * the server names a shorter one: the server's figure is when your own
 * bucket refills, which is wrong whenever something else keeps draining it.
 */
#define CLM_RL_RETRY_MAX 8
#define CLM_RL_RETRY_CAP_MS 60000
#define CLM_RL_RETRY_FLOOR_MS 1000
#define CLM_RL_RETRY_DEFAULT_MS 5000

/*
 * How long the server asked us to wait, in milliseconds. The body carries it
 * in prose ("Please try again in 14.583s", or "in 500ms"); the headers that
 * would say it directly are not kept by the HTTP layer. Falls back to a
 * fixed pause when nothing can be read.
 */
static uint64_t
server_delay_ms(const char *body)
{
	const char *p;
	double v;
	char unit[4];

	if (body == NULL)
		return CLM_RL_RETRY_DEFAULT_MS;
	p = strstr(body, "try again in ");
	if (p == NULL)
		return CLM_RL_RETRY_DEFAULT_MS;
	p += strlen("try again in ");
	if (sscanf(p, "%lf%3[a-z]", &v, unit) != 2 || v <= 0)
		return CLM_RL_RETRY_DEFAULT_MS;
	if (strncmp(unit, "ms", 2) == 0)
		return (uint64_t)v;
	if (unit[0] == 's')
		return (uint64_t)(v * 1000.0);
	if (unit[0] == 'm')
		return (uint64_t)(v * 60000.0);
	return CLM_RL_RETRY_DEFAULT_MS;
}

CLM_API uint64_t
clm_rl_retry_delay_ms(const char *body, int attempt)
{
	uint64_t delay = server_delay_ms(body);
	uint64_t floor_ms;

	if (attempt < 0)
		attempt = 0;
	if (attempt > 20)
		attempt = 20;
	floor_ms = (uint64_t)CLM_RL_RETRY_FLOOR_MS << attempt;

	if (delay < floor_ms)
		delay = floor_ms;
	if (delay > CLM_RL_RETRY_CAP_MS)
		delay = CLM_RL_RETRY_CAP_MS;
	return delay;
}

/*
 * Drop everything a turn accumulated from one attempt, keeping only what is
 * needed to send it again: the request body, the history it stands for, and
 * the retry count.
 */
static void
turn_reset_response(struct clm_async_turn *turn)
{
	size_t i;

	if (turn->parsed != NULL) {
		cJSON_Delete(turn->parsed);
		turn->parsed = NULL;
	}
	free(turn->line);
	turn->line = NULL;
	turn->line_len = turn->line_cap = 0;
	free(turn->content);
	turn->content = NULL;
	turn->content_len = turn->content_cap = 0;
	free(turn->reasoning);
	turn->reasoning = NULL;
	turn->reasoning_len = turn->reasoning_cap = 0;
	turn->reasoning_key = false;
	cJSON_Delete(turn->reasoning_items);
	turn->reasoning_items = NULL;
	free(turn->finish_reason);
	turn->finish_reason = NULL;
	for (i = 0; i < turn->ncalls; i++) {
		free(turn->calls[i].id);
		free(turn->calls[i].name);
		free(turn->calls[i].args);
	}
	free(turn->calls);
	turn->calls = NULL;
	turn->ncalls = 0;
	free(turn->provider_stream_state);
	turn->provider_stream_state = NULL;
	free(turn->rl_advice);
	turn->rl_advice = NULL;
	memset(&turn->usage, 0, sizeof(turn->usage));
	turn->have_usage = false;
}

/*
 * A rate limit does not always arrive as a 429: the Responses API also
 * reports one inside an otherwise successful response, so recognize it by
 * what the server said.
 */
static bool
is_rate_limit_message(const char *msg)
{
	return msg != NULL &&
	    (strcasestr(msg, "rate limit") != NULL ||
	        strcasestr(msg, "rate_limit") != NULL);
}

/*
 * Wait out a rate limit and send the same request again. False if the turn
 * has already waited as often as it may, or there is no timer to wait on;
 * the caller then reports the failure as it otherwise would.
 */
static bool
rl_retry(struct clm_async_turn *turn, const char *advice)
{
	struct clm_agent *agent = turn->agent;
	uint64_t delay;

	if (turn->rl_retries >= CLM_RL_RETRY_MAX ||
	    agent->host->timer_set == NULL)
		return false;

	delay = clm_rl_retry_delay_ms(advice, turn->rl_retries);
	turn->rl_retries++;
	clm_debug("rate limited, retry %d in %llu ms", turn->rl_retries,
	    (unsigned long long)delay);
	turn_reset_response(turn);
	agent->state = CLM_STATE_RATE_LIMITED;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent->rl_parked_turn = turn;
	agent->host->timer_set(agent->host->ctx, delay, on_llm_rl_timer, turn,
	    &agent->llm_rl_timer);
	return true;
}

/* Return error.message from a canonical response, or NULL. Providers put
 * the server's own words there when a response failed rather than stopped. */
static const char *
response_error_message(cJSON *parsed)
{
	cJSON *err, *msg;

	if (parsed == NULL)
		return NULL;
	err = cJSON_GetObjectItemCaseSensitive(parsed, "error");
	msg = cJSON_IsObject(err)
	    ? cJSON_GetObjectItemCaseSensitive(err, "message")
	    : NULL;
	return cJSON_IsString(msg) ? cJSON_GetStringValue(msg) : NULL;
}

/*
 * The message of a stream error event, before any provider normalizes it:
 * {"error":{"message"}} on chat and Anthropic, and also a top-level
 * "message" on a Responses {"type":"error"} event.
 */
static const char *
stream_error_message(cJSON *raw)
{
	const char *msg = response_error_message(raw);
	const char *type =
	    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(raw, "type"));

	if (msg == NULL && type != NULL && strcmp(type, "error") == 0)
		msg = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(raw, "message"));
	return msg;
}

/* Return choices[0].finish_reason from a canonical completion response. */
static const char *
response_finish_reason(cJSON *parsed)
{
	cJSON *choices, *choice, *reason;

	if (parsed == NULL)
		return NULL;
	choices = cJSON_GetObjectItemCaseSensitive(parsed, "choices");
	choice = choices != NULL ? cJSON_GetArrayItem(choices, 0) : NULL;
	reason = choice != NULL
	    ? cJSON_GetObjectItemCaseSensitive(choice, "finish_reason")
	    : NULL;
	return cJSON_IsString(reason) ? cJSON_GetStringValue(reason) : NULL;
}

/*
 * What compaction keeps verbatim: the newest turns fitting this share of the
 * window, never fewer than CLM_COMPACT_KEEP_MIN. Every turn pays to re-read
 * whatever the history carries, so the share is deliberately small: a
 * smaller tail costs more frequent compaction and buys a cheaper turn.
 */
#define CLM_COMPACT_KEEP_PCT 10
#define CLM_COMPACT_KEEP_MIN 2
#define CLM_BYTES_PER_TOKEN 4

/*
 * Instruction appended to drive the summarization call. Named sections make
 * the model fill each one; "be terse" made it drop whole parts. The %s is
 * the length target, from compact_target().
 */
static const char compact_prompt[] =
    "Summarize the conversation so far into a briefing that lets you "
    "continue the work without reading anything again. Use these "
    "sections, and skip a section with nothing in it:\n"
    "\n"
    "1. Task: the goal and the current sub-goal, in the user's words where "
    "they gave them.\n"
    "2. Files: every file created or changed, each with its state (done, "
    "broken, in progress) and what is left in it.\n"
    "3. Facts and decisions: what was decided or verified, each with where "
    "it came from (a spec section, a test result, a command output). Keep "
    "exact numbers, identifiers, paths and names.\n"
    "4. Open problems: failing tests, errors and unanswered questions, with "
    "the last thing tried for each.\n"
    "5. Next step: the exact next action.\n"
    "\n"
    "Facts already written to a notes file: name the file and what it "
    "holds; do not copy them. Keep every file path, command and number. "
    "%s Output only the briefing.";

/* Summary size: 5% of the compaction budget, 500 to 4000 tokens. */
#define CLM_COMPACT_TARGET_PCT 5
#define CLM_COMPACT_TARGET_MIN 500
#define CLM_COMPACT_TARGET_MAX 4000

/*
 * The output cap of a compaction: twice the target, plus room to think when
 * the effort is not "none". A model that loops on its summary stops here
 * instead of running past the client's stall timeout.
 */
#define CLM_COMPACT_CAP_THINK 16384

/* The summary size in tokens, or 0 when the window is unknown. */
static int64_t
compact_target_tokens(const struct clm_agent *agent)
{
	int64_t budget = agent->ctx_max;
	int64_t t;

	if (agent->autocompact_tokens > 0 &&
	    (budget <= 0 || agent->autocompact_tokens < budget))
		budget = agent->autocompact_tokens;
	if (budget <= 0)
		return 0;
	t = budget * CLM_COMPACT_TARGET_PCT / 100;
	if (t < CLM_COMPACT_TARGET_MIN)
		t = CLM_COMPACT_TARGET_MIN;
	if (t > CLM_COMPACT_TARGET_MAX)
		t = CLM_COMPACT_TARGET_MAX;
	return t;
}

/* The length line of compact_prompt, scaled to the window. */
static void
compact_target(const struct clm_agent *agent, char *buf, size_t len)
{
	int64_t t = compact_target_tokens(agent);

	if (t == 0)
		(void)snprintf(buf, len, "Aim for 2000-4000 tokens.");
	else
		(void)snprintf(
		    buf, len, "Aim for at most %lld tokens.", (long long)t);
}

/*
 * Set the output cap of a compaction request. Anthropic keeps its own fixed
 * max_tokens: it must stay above the thinking budget.
 */
static void
compact_cap(struct clm_agent *agent, cJSON *req, const char *effort)
{
	int64_t t = compact_target_tokens(agent);
	int64_t cap;
	const char *key;

	if (agent->compact_cap_off)
		return;
	switch (agent->llm->provider) {
	case CLM_PROVIDER_OPENAI:
	case CLM_PROVIDER_OLLAMA:
		key = "max_tokens";
		break;
	case CLM_PROVIDER_OPENAI_RESPONSES:
		key = "max_output_tokens";
		break;
	default:
		return;
	}
	cap = 2 * (t > 0 ? t : CLM_COMPACT_TARGET_MAX);
	if (effort == NULL || strcmp(effort, "none") != 0)
		cap += CLM_COMPACT_CAP_THINK;
	cJSON_DeleteItemFromObjectCaseSensitive(req, key);
	cJSON_AddItemToObject(req, key, cJSON_CreateNumber((double)cap));
}

/*
 * Extract choices[0].message.content from a parsed completion into a malloc'd
 * string, or NULL. Borrowed parse; caller frees the returned copy.
 *
 * Falls back to the reasoning channel (reasoning_content, or reasoning --
 * same two names checked elsewhere in this file for the streaming case) when
 * content is missing or empty. This matters for the compaction call
 * specifically: it re-sends the whole (near-max, since compaction only
 * triggers close to the context limit) history, leaving a "thinking" model
 * little completion budget left over, so it can burn the entire response on
 * reasoning and hit finish_reason "length" before ever emitting content.
 * A half-finished chain-of-thought is a worse summary than a real one, but
 * it is still strictly better than failing compaction outright -- which,
 * for a model that reasons this heavily, would mean compaction can never
 * succeed at all, right when it's needed most.
 */
static char *
extract_message_content(cJSON *parsed)
{
	cJSON *message, *content;

	message = response_message(parsed);
	if (message == NULL)
		return NULL;
	content = cJSON_GetObjectItemCaseSensitive(message, "content");
	if (content != NULL && cJSON_IsString(content) &&
	    cJSON_GetStringValue(content)[0] != '\0')
		return strdup(cJSON_GetStringValue(content));

	content =
	    cJSON_GetObjectItemCaseSensitive(message, "reasoning_content");
	if (content == NULL)
		content =
		    cJSON_GetObjectItemCaseSensitive(message, "reasoning");
	if (content == NULL || !cJSON_IsString(content) ||
	    cJSON_GetStringValue(content)[0] == '\0')
		return NULL;
	return strdup(cJSON_GetStringValue(content));
}

/*
 * The useful text of an error body: {"error":{"message":...}}, the shape
 * most OpenAI-compatible servers use. A router such as OpenRouter puts the
 * upstream provider's own error in error.metadata.raw and says only
 * "Provider returned error" in message, so the raw error is added. Returns
 * a malloc'd string, or NULL when the body is not that shape.
 */
static char *
http_error_detail(const char *body)
{
	json_cleanup cJSON *root = NULL;
	json_cleanup cJSON *inner_root = NULL;
	const cJSON *err, *meta;
	const char *msg, *raw, *prov, *inner = NULL;
	char *out = NULL;

	if (body == NULL || body[0] == '\0')
		return NULL;
	root = cJSON_Parse(body);
	err = cJSON_GetObjectItemCaseSensitive(root, "error");
	msg = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(err, "message"));
	if (msg == NULL)
		return NULL;
	meta = cJSON_GetObjectItemCaseSensitive(err, "metadata");
	raw =
	    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(meta, "raw"));
	prov = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(meta, "provider_name"));
	if (raw != NULL) {
		const cJSON *ie;

		inner_root = cJSON_Parse(raw);
		ie = cJSON_GetObjectItemCaseSensitive(inner_root, "error");
		inner = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(ie, "message"));
		if (inner == NULL)
			inner = cJSON_GetStringValue(ie);
		if (inner == NULL)
			inner = cJSON_GetStringValue(
			    cJSON_GetObjectItemCaseSensitive(
			        inner_root, "message"));
		if (inner == NULL && inner_root == NULL)
			inner = raw; /* not JSON: the text itself */
	}
	if (inner != NULL && inner[0] != '\0' && strcmp(inner, msg) != 0) {
		if (asprintf(&out, "%s (%s: %.300s)", msg,
		        prov != NULL ? prov : "upstream", inner) < 0)
			out = NULL;
	} else {
		out = strdup(msg);
	}
	return out;
}

/*
 * Turn an HTTP error response into the useful diagnostic exposed by normal
 * completion requests.  Compaction is a separate one-shot request, but it
 * can fail for precisely the same provider-side reasons (especially context
 * limits), so do not hide the status/error envelope behind a generic error.
 */
static void
format_http_error(
    const struct clm_http_response *resp, int status, char *buf, size_t bufsz)
{
	autofree char *detail =
	    resp != NULL ? http_error_detail(resp->body) : NULL;

	if (detail != NULL)
		(void)snprintf(buf, bufsz, "HTTP %d: %s", status, detail);
	else if (resp != NULL && resp->body != NULL && resp->body[0] != '\0')
		(void)snprintf(buf, bufsz, "HTTP %d: %s", status, resp->body);
	else if (resp != NULL)
		(void)snprintf(
		    buf, bufsz, "HTTP %d: empty response body", status);
	else
		(void)snprintf(buf, bufsz, "HTTP %d", status);
}

/* Release the stashed compaction request body once no retry can need it. */
static void
compact_done(struct clm_agent *agent)
{
	free(agent->compact_body);
	agent->compact_body = NULL;
}

static void compact_post(struct clm_agent *agent);
static bool compact_effort_retry(struct clm_agent *agent, const char *body);
static bool compact_cap_retry(struct clm_agent *agent, const char *body);

/* Resend a compaction request that was turned away by a rate limit. */
static void
on_compact_rl_timer(void *arg)
{
	struct clm_agent *agent = arg;

	if (agent->compact_rl_timer != NULL) {
		agent->host->timer_cancel(agent->compact_rl_timer);
		agent->compact_rl_timer = NULL;
	}
	compact_post(agent);
}

/*
 * Wait out a rate limit and send the compaction request again. Compaction
 * carries the whole history, so it is the largest request a session makes and
 * the first one a limit turns away -- and giving up leaves the context just
 * as oversized, which asks for another compaction, which is refused in turn.
 */
static bool
compact_rl_retry(struct clm_agent *agent, const char *advice)
{
	uint64_t delay;

	if (agent->compact_body == NULL ||
	    agent->compact_rl_retries >= CLM_RL_RETRY_MAX ||
	    agent->host->timer_set == NULL)
		return false;

	delay = clm_rl_retry_delay_ms(advice, agent->compact_rl_retries);
	agent->compact_rl_retries++;
	clm_debug("compaction rate limited, retry %d in %llu ms",
	    agent->compact_rl_retries, (unsigned long long)delay);
	agent->state = CLM_STATE_RATE_LIMITED;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent->host->timer_set(agent->host->ctx, delay, on_compact_rl_timer,
	    agent, &agent->compact_rl_timer);
	return true;
}

/* Append the string field `key` of obj to a buffer. */
static void
sse_take(cJSON *obj, const char *key, char **buf, size_t *len, size_t *cap)
{
	const char *s =
	    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));

	if (s != NULL)
		(void)sb_append(buf, len, cap, s, strlen(s));
}

/*
 * Fold a streamed (SSE) compaction reply into the canonical non-streamed
 * shape: choices[0].message.content and .reasoning_content, finish_reason,
 * and error.message. Returns NULL when body is not an event stream.
 */
static cJSON *
compact_sse_fold(struct clm_agent *agent, const char *body)
{
	const struct clm_provider_ops *ops =
	    clm_provider_ops_get(agent->llm->provider);
	autofree char *text = NULL, *think = NULL, *finish = NULL;
	autofree char *err = NULL;
	size_t tl = 0, tc = 0, rl = 0, rc = 0;
	void *pstate = NULL;
	cJSON *out, *choices, *choice, *msg;
	const char *p;

	if (strncmp(body, "data:", 5) != 0 && strncmp(body, "event:", 6) != 0 &&
	    strstr(body, "\ndata:") == NULL)
		return NULL;
	for (p = body; *p != '\0';) {
		const char *eol = strchr(p, '\n');
		size_t n = eol != NULL ? (size_t)(eol - p) : strlen(p);
		autofree char *line = strndup(p, n);
		const char *payload, *f;
		cJSON *obj, *c, *d;

		p += n + (eol != NULL);
		if (line == NULL || strncmp(line, "data:", 5) != 0)
			continue;
		if (n > 0 && line[n - 1] == '\r')
			line[n - 1] = '\0';
		payload = line + 5;
		while (*payload == ' ')
			payload++;
		obj = cJSON_Parse(payload);
		if (obj == NULL)
			continue;
		if (err == NULL && stream_error_message(obj) != NULL)
			err = strdup(stream_error_message(obj));
		if (ops->normalize_stream_event != NULL) {
			cJSON *norm = ops->normalize_stream_event(obj, &pstate);

			cJSON_Delete(obj);
			obj = norm;
		}
		c = cJSON_GetObjectItemCaseSensitive(obj, "choices");
		c = cJSON_GetArrayItem(c, 0);
		d = cJSON_GetObjectItemCaseSensitive(c, "delta");
		sse_take(d, "content", &text, &tl, &tc);
		sse_take(d, "reasoning_content", &think, &rl, &rc);
		sse_take(d, "reasoning", &think, &rl, &rc);
		f = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(c, "finish_reason"));
		if (f != NULL) {
			free(finish);
			finish = strdup(f);
		}
		cJSON_Delete(obj);
	}
	free(pstate);

	out = cJSON_CreateObject();
	choices = cJSON_AddArrayToObject(out, "choices");
	choice = cJSON_CreateObject();
	if (!cJSON_AddItemToArray(choices, choice)) {
		cJSON_Delete(choice);
		cJSON_Delete(out);
		return NULL;
	}
	msg = cJSON_AddObjectToObject(choice, "message");
	cJSON_AddStringToObject(msg, "content", text != NULL ? text : "");
	if (think != NULL)
		cJSON_AddStringToObject(msg, "reasoning_content", think);
	if (finish != NULL)
		cJSON_AddStringToObject(choice, "finish_reason", finish);
	if (err != NULL)
		cJSON_AddStringToObject(
		    cJSON_AddObjectToObject(out, "error"), "message", err);
	return out;
}

static void
compact_success_cb(struct clm_http_response *resp, void *user)
{
	struct clm_agent *agent = user;
	json_cleanup cJSON *parsed = NULL;
	autofree char *summary = NULL;
	int status = resp ? resp->status_code : -1;
	bool resume = agent->compact_resume_chain;
	agent->compact_resume_chain = false;

	agent->inflight = NULL;

	if (status == 429) {
		autofree char *advice = resp != NULL && resp->body != NULL
		    ? strdup(resp->body)
		    : NULL;

		agent->compact_resume_chain = resume;
		if (compact_rl_retry(agent, advice)) {
			if (resp != NULL)
				clm_http_response_free(resp);
			return;
		}
		agent->compact_resume_chain = false;
	}

	if (status == 400 && resp != NULL) {
		agent->compact_resume_chain = resume;
		if (compact_cap_retry(agent, resp->body) ||
		    compact_effort_retry(agent, resp->body)) {
			clm_http_response_free(resp);
			return;
		}
		agent->compact_resume_chain = false;
	}

	if (status != 200 || resp == NULL || resp->body == NULL) {
		char detail[256];

		format_http_error(resp, status, detail, sizeof(detail));
		if (resp)
			clm_http_response_free(resp);
		compact_done(agent);
		if (resume) {
			/* Mid-chain: not fatal, just didn't shrink anything --
			 * continue the interrupted chain as-is rather than
			 * landing the whole turn in an error state over a
			 * compaction hiccup. */
			clm_agent_set_error(agent, detail);
			agent->mid_chain_compact_failed = true;
			clm_agent_start_turn(agent);
			return;
		}
		agent_fail(agent, detail, -EIO);
		return;
	}
	clm_debug("compact response body: %s", resp->body);
	/* A server may answer a streamed request with plain JSON. */
	parsed = compact_sse_fold(agent, resp->body);
	if (parsed == NULL) {
		const struct clm_provider_ops *ops =
		    clm_provider_ops_get(agent->llm->provider);

		parsed = cJSON_Parse(resp->body);
		if (parsed != NULL && ops->normalize_response != NULL)
			parsed = ops->normalize_response(parsed);
	}
	clm_http_response_free(resp);

	summary = parsed ? extract_message_content(parsed) : NULL;
	if (summary == NULL || summary[0] == '\0') {
		const char *emsg = response_error_message(parsed);
		const char *reason = response_finish_reason(parsed);

		if (is_rate_limit_message(emsg)) {
			agent->compact_resume_chain = resume;
			if (compact_rl_retry(agent, emsg))
				return;
			agent->compact_resume_chain = false;
		}
		const char *why =
		    reason != NULL && strcmp(reason, "content_filter") == 0
		    ? "compaction stopped by content filter"
		    : "compaction produced no summary";

		compact_done(agent);
		if (resume) {
			clm_agent_set_error(agent, why);
			agent->mid_chain_compact_failed = true;
			clm_agent_start_turn(agent);
			return;
		}
		agent_fail(agent, why, -EIO);
		return;
	}

	{
		/* No window discovered means no percentage to take, so the
		 * cost-cap fallback stands in for one. */
		int64_t window = agent->ctx_max > 0
		    ? agent->ctx_max
		    : CLM_AUTOCOMPACT_FALLBACK_TOKENS;
		size_t keep_bytes = (size_t)window * CLM_COMPACT_KEEP_PCT /
		    100 * CLM_BYTES_PER_TOKEN;
		int folded =
		    clm_history_compact_within(&agent->history, summary,
		        keep_bytes, CLM_COMPACT_KEEP_MIN, agent->compressor);

		/* The server's stored copy still holds what was folded, and the
		 * host facts may have been folded into the summary. */
		if (folded > 0) {
			clm_agent_chain_reset(agent);
			agent->facts_pending = true;
		}
		/* folded == 0 is failure here, not success: the history had no
		 * valid cut point, so nothing shrank and the summary we just
		 * paid a full-history LLM call for was discarded. Reporting it
		 * as success is what caused the "compact forever" loop -- the
		 * context stayed over threshold and every subsequent tool
		 * round-trip re-triggered another futile summarize call. */
		if (folded <= 0) {
			const char *why = folded < 0
			    ? "compaction failed"
			    : "compaction made no progress";
			compact_done(agent);
			if (resume) {
				clm_agent_set_error(agent, why);
				agent->mid_chain_compact_failed = true;
				clm_agent_start_turn(agent);
				return;
			}
			agent_fail(agent, why, folded < 0 ? folded : -EAGAIN);
			return;
		}
	}

	compact_done(agent);
	if (resume) {
		/* Not a real turn ending -- resume the interrupted tool
		 * chain's next LLM call directly instead of reporting
		 * cb_on_turn_done, which the caller would otherwise mistake
		 * for the conversational turn actually finishing.
		 * This is the success path, so clear any stale failure flag
		 * from an earlier mid-chain attempt. */
		agent->mid_chain_compact_failed = false;
		agent->mid_chain_compact_succeeded = true;
		/* The compact request's own usage callback just set ctx_used
		 * to the (large) token count of the compaction call itself --
		 * that's stale and no longer reflects the actual conversation
		 * size (which just shrank). Clear it so the next tools_done
		 * check doesn't immediately re-trigger compaction on the
		 * stale reading; the resumed turn's own response will report
		 * the real (smaller) count. */
		agent->ctx_used = 0;
		agent->state = CLM_STATE_THINKING;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		clm_agent_start_turn(agent);
		return;
	}

	agent->state = CLM_STATE_COMPLETE;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent_turn_done(agent, 0);
}

static void
compact_error_cb(int error_code, const char *error_msg, void *user)
{
	struct clm_agent *agent = user;
	bool resume = agent->compact_resume_chain;
	agent->compact_resume_chain = false;

	agent->inflight = NULL;
	compact_done(agent);

	/* A positive code is a curl failure such as a stall timeout. The
	 * server can still be busy with the summary, so do not send it the
	 * full history at once. End the turn with the error. */
	if (resume && error_code != -ECANCELED && error_code <= 0) {
		/* Mid-chain, non-cancel failure: same "not fatal, keep going"
		 * handling as the success path above -- don't land the whole
		 * turn in CLM_STATE_ERROR over a compaction hiccup. */
		clm_agent_set_error(
		    agent, error_msg ? error_msg : "compaction request failed");
		agent->mid_chain_compact_failed = true;
		clm_agent_start_turn(agent);
		return;
	}

	if (error_code == -ECANCELED)
		agent->state = CLM_STATE_COMPLETE;
	else {
		clm_agent_set_error(
		    agent, error_msg ? error_msg : "compaction request failed");
		agent->state = CLM_STATE_ERROR;
	}
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent_turn_done(agent, error_code);
}

/*
 * Ask the model to summarize the conversation, then fold old turns into that
 * summary (see clm_history_compact). Triggered explicitly by a caller, or
 * internally from clm_agent_tools_done() when usage crosses the autocompact
 * threshold mid-chain (see compact_resume_chain in internal.h).
 * The summarization request is the current history plus a one-off instruction;
 * it is not recorded in history, so only the compaction result persists.
 *
 * Note: compaction rewrites the prompt prefix, so the next turn cannot reuse
 * the server's prefix cache and pays a full prefill. That is acceptable for a
 * rare, user-invoked operation whose whole point is to shrink an oversized
 * context.
 */
/* Send the stashed compaction body. Shared by the first attempt and by the
 * rate-limit retry, which must resend exactly the same request. */
static void
compact_post(struct clm_agent *agent)
{
	agent->state = CLM_STATE_THINKING;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	if (agent_http_post(agent, agent->llm->base_url, agent->compact_body,
	        compact_success_cb, compact_error_cb, NULL, agent,
	        &agent->inflight) < 0) {
		free(agent->compact_body);
		agent->compact_body = NULL;
		clm_agent_set_error(agent, "compaction request failed");
		compact_error_cb(-EIO, "compaction request failed", agent);
	}
}

/*
 * The effort for a compaction request. With no setting it is the session
 * effort. Some chat templates and providers put the effort in the system
 * prompt or the cache key, so a different effort misses the prompt cache.
 */
static const char *
compact_effort(const struct clm_agent *agent)
{
	const char *e = agent->compact_effort;

	if (e == NULL || strcmp(e, "session") == 0)
		return agent->llm->effort;
	return e;
}

/* Build the compaction request with `effort` into agent->compact_body. */
static int
compact_build(struct clm_agent *agent, const char *effort)
{
	const struct clm_provider_ops *ops;
	json_cleanup cJSON *req = NULL;
	cJSON *messages, *msg, *tools;
	char *session_effort;
	char prompt[sizeof(compact_prompt) + 64];
	char target[64];

	messages = clm_history_to_json(&agent->history, agent->compressor);
	/* Images uploaded already go by id; the rest go inline. */
	if (messages == NULL || apply_prompt_parts(agent, messages) < 0 ||
	    (agent->file_uploads &&
	        clm_files_apply(agent, messages, NULL) < 0)) {
		cJSON_Delete(messages);
		return -ENOMEM;
	}

	/* Append the summarization instruction as a trailing user message. */
	msg = cJSON_CreateObject();
	if (msg == NULL) {
		cJSON_Delete(messages);
		return -ENOMEM;
	}
	compact_target(agent, target, sizeof(target));
	(void)snprintf(prompt, sizeof(prompt), compact_prompt, target);
	cJSON_AddItemToObject(msg, "role", cJSON_CreateString("user"));
	cJSON_AddItemToObject(msg, "content", cJSON_CreateString(prompt));
	cJSON_AddItemToArray(messages, msg);

	/* Build through the provider seam rather than hand-serializing the
	 * canonical chat-completions shape. Responses API providers require
	 * `input`, not `messages`; build_request() also owns messages, so do
	 * not delete it below.
	 *
	 * The tool schemas go out even though this call must not call a tool:
	 * they head the prefix the provider caches, so dropping them here
	 * makes every compaction a full-price prefill of the whole history.
	 * forbid_tool_calls() blocks the calls instead, from outside the
	 * cached prefix. Effort also sits outside that prefix. */
	ops = clm_provider_ops_get(agent->llm->provider);
	tools = agent->tools_unsupported ? NULL : clm_tools_build_schema(agent);
	/* This request carries the conversation itself, so it continues
	 * nothing -- and the fold that follows invalidates the chain anyway. */
	agent->llm->prev_response_id = NULL;
	session_effort = agent->llm->effort;
	agent->llm->effort = (char *)effort; /* borrowed for this build only */
	/* Streamed, so each token resets the client's stall timer. The body
	 * still arrives whole; compact_sse_fold reads it. */
	req = ops->build_request(agent->llm, messages, tools, agent->stream);
	agent->llm->effort = session_effort;
	if (req == NULL)
		return -ENOMEM;
	if (tools != NULL && ops->forbid_tool_calls != NULL)
		ops->forbid_tool_calls(req);
	compact_cap(agent, req, effort);

	/* curl borrows the POST body (CURLOPT_POSTFIELDS), so it must outlive
	 * the request; stash it and free it when the request completes. */
	free(agent->compact_body);
	agent->compact_body = cJSON_PrintUnformatted(req);
	if (agent->compact_body == NULL)
		return -ENOMEM;
	agent->compact_effort_changed = effort != session_effort &&
	    (effort == NULL || session_effort == NULL ||
	        strcmp(effort, session_effort) != 0);
	return 0;
}

/*
 * A 400 that names the reasoning field means the backend refused the
 * compaction effort. Resend once with the session effort, which the turns
 * before this one have shown it accepts.
 */
static bool
compact_effort_retry(struct clm_agent *agent, const char *body)
{
	if (!agent->compact_effort_changed || agent->compact_effort_fallback ||
	    body == NULL ||
	    (strstr(body, "reasoning") == NULL &&
	        strstr(body, "effort") == NULL))
		return false;
	agent->compact_effort_fallback = true;
	clm_debug("compaction effort refused, resending with the session's");
	if (compact_build(agent, agent->llm->effort) < 0)
		return false;
	compact_post(agent);
	return true;
}

/* A 400 that names the cap field: resend once without the cap. */
static bool
compact_cap_retry(struct clm_agent *agent, const char *body)
{
	if (agent->compact_cap_off || body == NULL ||
	    (strstr(body, "max_tokens") == NULL &&
	        strstr(body, "max_output_tokens") == NULL))
		return false;
	agent->compact_cap_off = true;
	clm_debug("compaction cap refused, resending without it");
	if (compact_build(agent, compact_effort(agent)) < 0)
		return false;
	compact_post(agent);
	return true;
}

int
clm_agent_compact(struct clm_agent *agent)
{
	int r;

	ASSERT_RETURN(agent != NULL, -EINVAL);

	if (agent_busy(agent)) {
		clm_agent_set_error(agent, "turn already in progress");
		return -EBUSY;
	}

	agent->compact_cap_off = false;
	r = compact_build(agent, compact_effort(agent));
	if (r < 0)
		return r;
	agent->compact_rl_retries = 0;
	agent->compact_effort_fallback = false;

	agent->state = CLM_STATE_THINKING;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);

	r = agent_http_post(agent, agent->llm->base_url, agent->compact_body,
	    compact_success_cb, compact_error_cb, NULL, agent,
	    &agent->inflight);
	if (r < 0) {
		free(agent->compact_body);
		agent->compact_body = NULL;
		agent->state = CLM_STATE_ERROR;
		return r;
	}
	return 0;
}

static void
agent_fail(struct clm_agent *agent, const char *msg, int err)
{
	clm_agent_set_error(agent, msg);
	agent->state = CLM_STATE_ERROR;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent_turn_done(agent, err);
}

static enum clm_finish_reason
finish_from_str(const char *s)
{
	if (s == NULL)
		return CLM_FINISH_OTHER;
	if (strcmp(s, "stop") == 0)
		return CLM_FINISH_STOP;
	if (strcmp(s, "length") == 0)
		return CLM_FINISH_LENGTH;
	if (strcmp(s, "tool_calls") == 0)
		return CLM_FINISH_TOOL_CALLS;
	if (strcmp(s, "content_filter") == 0)
		return CLM_FINISH_CONTENT_FILTER;
	return CLM_FINISH_OTHER;
}

static void
emit_finish(struct clm_agent *agent, const char *reason)
{
	if (reason != NULL && agent->cb_on_finish_reason)
		agent->cb_on_finish_reason(
		    finish_from_str(reason), agent->cb_user);
}

/* Generation speed from a llama.cpp-style "timings" object, or 0. */
static double
timings_tps(cJSON *root)
{
	cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "timings");
	cJSON *v;

	if (t == NULL || !cJSON_IsObject(t))
		return 0;
	v = cJSON_GetObjectItemCaseSensitive(t, "predicted_per_second");
	return cJSON_IsNumber(v) ? cJSON_GetNumberValue(v) : 0;
}

/* Read usage/timings from a response object. Returns true if usage present. */
static bool
extract_usage(cJSON *root, struct clm_usage *out)
{
	cJSON *u, *v, *d;

	u = cJSON_GetObjectItemCaseSensitive(root, "usage");
	if (u == NULL || !cJSON_IsObject(u))
		return false;
	memset(out, 0, sizeof(*out));
	if ((v = cJSON_GetObjectItemCaseSensitive(u, "prompt_tokens")) != NULL)
		out->prompt_tokens = (int)cJSON_GetNumberValue(v);
	if ((v = cJSON_GetObjectItemCaseSensitive(u, "completion_tokens")) !=
	    NULL)
		out->completion_tokens = (int)cJSON_GetNumberValue(v);
	if ((v = cJSON_GetObjectItemCaseSensitive(u, "total_tokens")) != NULL)
		out->total_tokens = (int)cJSON_GetNumberValue(v);
	if ((v = cJSON_GetObjectItemCaseSensitive(u, "cache_read_tokens")) !=
	    NULL)
		out->cache_read_tokens = (int)cJSON_GetNumberValue(v);
	if ((v = cJSON_GetObjectItemCaseSensitive(u, "cache_write_tokens")) !=
	    NULL)
		out->cache_write_tokens = (int)cJSON_GetNumberValue(v);
	/* OpenAI-compatible servers instead nest the cache hit under
	 * prompt_tokens_details, already counted inside prompt_tokens. */
	d = cJSON_GetObjectItemCaseSensitive(u, "prompt_tokens_details");
	if (cJSON_IsObject(d) &&
	    (v = cJSON_GetObjectItemCaseSensitive(d, "cached_tokens")) != NULL)
		out->cache_read_tokens = (int)cJSON_GetNumberValue(v);
	out->tokens_per_sec = timings_tps(root);
	return true;
}

static void
emit_usage(struct clm_agent *agent, const struct clm_usage *usage)
{
	/* Tokens carried into the next turn's prompt -- same calc tui.c's own
	 * cb_usage does for its status-bar gauge, kept here too now so
	 * clm_agent_tools_done() can check the autocompact threshold itself
	 * mid-chain without depending on a UI layer to track it. */
	agent->ctx_used =
	    (int64_t)usage->prompt_tokens + usage->completion_tokens;
	clm_debug("usage: prompt=%d (cache read=%d write=%d) completion=%d "
	          "ctx_used=%lld/%lld",
	    usage->prompt_tokens, usage->cache_read_tokens,
	    usage->cache_write_tokens, usage->completion_tokens,
	    (long long)agent->ctx_used, (long long)agent->ctx_max);
	if (agent->cb_on_usage)
		agent->cb_on_usage(usage, agent->cb_user);
}

static void agent_keep_partial(
    struct clm_agent *agent, const struct clm_async_turn *turn);

/* End the turn as cancelled if a callback asked for it after the reply
 * arrived. Its tool calls do not run. Returns true if it did. */
static bool
agent_finish_cancelled(
    struct clm_agent *agent, const struct clm_async_turn *turn)
{
	if (!agent->cancelling)
		return false;
	agent_keep_partial(agent, turn);
	agent->state = CLM_STATE_COMPLETE;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent_turn_done(agent, -ECANCELED);
	return true;
}

/*
 * Finalize a completed model message: dispatch tool calls if present, else
 * record the assistant text and end the turn. tool_calls is borrowed (the
 * caller frees it after this returns; dispatch copies what it needs). When
 * streamed is true, on_assistant_text has already fired per delta, so the
 * text is recorded without re-firing. The reply's reasoning, if any, is
 * kept on its assistant message.
 */
static void
agent_finish(struct clm_agent *agent, cJSON *tool_calls, const char *content,
    const char *finish_reason, bool streamed, const struct clm_async_turn *turn)
{
	/* Only chat completions gets reasoning back as text. Anthropic and
	 * Responses show a summary; the real reasoning is encrypted or on
	 * the server. */
	bool keep_reasoning = turn->reasoning_len > 0 &&
	    (agent->llm->provider == CLM_PROVIDER_OPENAI ||
	        agent->llm->provider == CLM_PROVIDER_OLLAMA);
	/* Responses reasoning items stay opaque, for a replay when the
	 * server-side chain breaks. */
	autofree char *items =
	    agent->llm->provider == CLM_PROVIDER_OPENAI_RESPONSES &&
	        cJSON_GetArraySize(turn->reasoning_items) > 0
	    ? cJSON_PrintUnformatted(turn->reasoning_items)
	    : NULL;

	if (agent_finish_cancelled(agent, turn))
		return;

	/* A content filter is not a successful empty answer.  The UI has
	 * already received the finish notification, but complete the turn as an
	 * error too so callers get an actionable diagnostic rather than only
	 * the transient "[stopped: content filter]" notice. */
	if (finish_reason != NULL &&
	    strcmp(finish_reason, "content_filter") == 0) {
		agent_fail(
		    agent, "response stopped by content filter", -EACCES);
		return;
	}

	/* The provider reported a failed response rather than a stopped one.
	 * agent->last_error already holds whatever the server said. */
	if (finish_reason != NULL && strcmp(finish_reason, "error") == 0) {
		const char *why = clm_agent_get_last_error(agent);

		agent_fail(agent,
		    why != NULL && why[0] != '\0' ? why
		                                  : "provider reported a "
		                                    "failed response",
		    -EIO);
		return;
	}

	if (tool_calls != NULL && cJSON_IsArray(tool_calls) &&
	    cJSON_GetArraySize(tool_calls) > 0) {
		int r;
		if (content != NULL && content[0] != '\0')
			clm_debug("[think] %.*s",
			    (int)(strlen(content) > 200 ? 200
			                                : strlen(content)),
			    content);
		agent->state = CLM_STATE_CALLING_TOOL;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		/* on_state may have cancelled. After the dispatch below, a
		 * cancel goes to the batch. */
		if (agent_finish_cancelled(agent, turn))
			return;
		free(agent->batch_reasoning);
		agent->batch_reasoning = NULL;
		if (keep_reasoning) {
			agent->batch_reasoning =
			    strndup(turn->reasoning, turn->reasoning_len);
			agent->batch_reasoning_len = turn->reasoning_len;
			agent->batch_reasoning_key = turn->reasoning_key;
		}
		free(agent->batch_reasoning_items);
		agent->batch_reasoning_items = items;
		items = NULL;
		agent->finishing = false;
		r = clm_tools_dispatch(agent, tool_calls, content);
		if (r < 0)
			agent_fail(agent, "failed to dispatch tools", r);
		return;
	}

	/* An empty reply still gets an assistant turn in history. Without it,
	 * the next user message joins the previous one, the model sees the
	 * same prompt again, and it gives the same empty reply. */
	if (content == NULL || content[0] == '\0') {
		struct clm_message *m;

		if (agent->cb_on_finish_reason)
			agent->cb_on_finish_reason(
			    CLM_FINISH_EMPTY, agent->cb_user);
		m = clm_history_add_assistant_text(
		    &agent->history, "[empty response]", agent->compressor);
		if (m == NULL) {
			agent_fail(agent, "out of memory", -ENOMEM);
			return;
		}
		agent->empty_reply = true;
		clm_agent_emit_message(agent, m);
	} else {
		struct clm_message *m;
		clm_debug("[think] %.*s",
		    (int)(strlen(content) > 200 ? 200 : strlen(content)),
		    content);
		m = clm_history_add_assistant_text(
		    &agent->history, content, agent->compressor);
		if (m == NULL) {
			agent_fail(agent, "out of memory", -ENOMEM);
			return;
		}
		if ((keep_reasoning &&
		        clm_message_set_reasoning(m, turn->reasoning,
		            turn->reasoning_len, turn->reasoning_key) < 0) ||
		    (items != NULL &&
		        clm_message_set_reasoning_items(m, items,
		            agent->llm->model, agent->llm->base_url) < 0)) {
			agent_fail(agent, "out of memory", -ENOMEM);
			return;
		}
		clm_agent_emit_message(agent, m);
		if (!streamed && agent->cb_on_assistant_text)
			agent->cb_on_assistant_text(content, agent->cb_user);
	}

	agent->state = CLM_STATE_COMPLETE;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent_turn_done(agent, 0);
}

/* Build a json tool_calls array from streamed accumulators, or NULL. */
static cJSON *
stream_build_tool_calls(struct clm_async_turn *turn)
{
	json_cleanup cJSON *arr = NULL;
	cJSON *ret;
	size_t i;

	if (turn->ncalls == 0)
		return NULL;
	arr = cJSON_CreateArray();
	if (arr == NULL)
		return NULL;

	for (i = 0; i < turn->ncalls; i++) {
		cJSON *call, *func;
		if (turn->calls[i].name == NULL)
			continue;
		call = cJSON_CreateObject();
		if (call == NULL)
			return NULL;
		cJSON_AddItemToArray(arr, call);
		cJSON_AddItemToObject(call, "id",
		    cJSON_CreateString(
		        turn->calls[i].id ? turn->calls[i].id : ""));
		cJSON_AddItemToObject(
		    call, "type", cJSON_CreateString("function"));
		func = cJSON_CreateObject();
		if (func == NULL)
			return NULL;
		cJSON_AddItemToObject(call, "function", func);
		cJSON_AddItemToObject(
		    func, "name", cJSON_CreateString(turn->calls[i].name));
		cJSON_AddItemToObject(func, "arguments",
		    cJSON_CreateString(
		        turn->calls[i].args ? turn->calls[i].args : "{}"));
	}

	if (cJSON_GetArraySize(arr) == 0)
		return NULL;
	ret = arr;
	arr = NULL;
	return ret;
}

static void
stream_finalize(struct clm_async_turn *turn)
{
	struct clm_agent *agent = turn->agent;
	json_cleanup cJSON *tool_calls = stream_build_tool_calls(turn);

	/*
	 * A stream that failed on a rate limit produced no text and no calls,
	 * so resending it repeats nothing the user has already seen.
	 */
	if (turn->rl_advice != NULL && turn->content_len == 0 &&
	    tool_calls == NULL && rl_retry(turn, turn->rl_advice))
		return;

	emit_finish(agent, turn->finish_reason);
	if (turn->have_usage)
		emit_usage(agent, &turn->usage);
	agent_finish(
	    agent, tool_calls, turn->content, turn->finish_reason, true, turn);
	clm_async_turn_free(turn);
}

static bool
history_has_images(const struct clm_history *h)
{
	const struct clm_message *m;

	TAILQ_FOREACH(m, h, entries)
	{
		for (size_t i = 0; i < m->n_attachments; i++)
			if (strncmp(
			        m->attachments[i].media_type, "image/", 6) == 0)
				return true;
	}
	return false;
}

static void
clm_http_success_cb_wrapper(struct clm_http_response *resp, void *user)
{
	struct clm_async_turn *turn = (struct clm_async_turn *)user;
	struct clm_agent *agent = turn->agent;
	cJSON *message, *content = NULL, *tool_calls = NULL;
	int status = resp ? resp->status_code : -1;

	agent->inflight = NULL; /* request has completed */
	agent->finishing = true;
	clm_debug("status=%d streaming=%d", status, turn->streaming);

	if (status != 200) {
		char buf[512];
		/* The server's own words (e.g. "model not found: X") say more
		 * than a bare status code. Falls back to a raw body snippet,
		 * and to the bare code when the body is empty. */
		autofree char *detail =
		    resp != NULL ? http_error_detail(resp->body) : NULL;

		/* Ollama's signature for "this model has no tool-calling
		 * template": a plain-text 400 body, no JSON envelope, e.g.
		 * "registry.ollama.ai/foo/bar:8b does not support tools".
		 * Detected live against a real ollama server -- every turn
		 * we sent had "tools" attached (clm always registers at
		 * least the shell/bg builtins), so a model without tool
		 * support failed every single turn with no way to have a
		 * plain conversation with it at all. Retry once with no
		 * "tools" field and remember the model can't take it for
		 * the rest of this session (see tools_unsupported), instead
		 * of repeating the same failing request forever. */
		/*
		 * Rate limited: the server says how long to wait, so wait
		 * that long and send the same request again rather than
		 * ending the turn. The agent parks in the same state the
		 * token bucket uses, so the UI already shows it waiting.
		 */
		if (status == 429) {
			autofree char *advice =
			    (resp != NULL && resp->body != NULL)
			    ? strdup(resp->body)
			    : NULL;

			if (rl_retry(turn, advice)) {
				if (resp != NULL)
					clm_http_response_free(resp);
				return;
			}
		}

		/*
		 * The stored response is gone (expired, or another process
		 * ended it), or the server's copy of the chain is missing a
		 * tool result that clm holds. Nothing is lost: clm still holds
		 * the whole conversation, so drop the chain and send it again.
		 */
		if (agent->resp_chain_id != NULL && resp != NULL &&
		    resp->body != NULL &&
		    (strstr(resp->body, "previous_response") != NULL ||
		        strstr(resp->body, "No tool output found") != NULL)) {
			/* A stateless server: stop chaining on it. */
			if (strstr(resp->body, "previous_response_id") !=
			        NULL &&
			    strstr(resp->body, "not supported") != NULL)
				agent->llm->no_chain = true;
			clm_agent_chain_reset(agent);
			clm_http_response_free(resp);
			clm_async_turn_free(turn);
			clm_agent_start_turn(agent);
			return;
		}

		/* A server that does not take "include": send without it. */
		if (agent->llm->provider == CLM_PROVIDER_OPENAI_RESPONSES &&
		    !agent->llm->no_include && resp != NULL &&
		    resp->body != NULL &&
		    strstr(resp->body, "include") != NULL &&
		    strstr(resp->body, "not supported") != NULL) {
			agent->llm->no_include = true;
			clm_http_response_free(resp);
			clm_async_turn_free(turn);
			clm_agent_start_turn(agent);
			return;
		}

		/* Sent in full and still missing: a call has no result, or it
		 * came late. Nothing runs between turns, so repair the history
		 * and try once more; a second failure finds nothing to repair.
		 */
		if (resp != NULL && resp->body != NULL &&
		    strstr(resp->body, "No tool output found") != NULL &&
		    clm_history_repair_dangling_tool_calls(&agent->history) >
		        0) {
			clm_http_response_free(resp);
			clm_async_turn_free(turn);
			clm_agent_start_turn(agent);
			return;
		}

		/* A file the request names is gone (deleted or expired). Upload
		 * again once; after a second loss, send images inline. */
		if (status == 404 && agent->nfiles > 0 && resp != NULL &&
		    resp->body != NULL &&
		    strstr(resp->body, "File `file_") != NULL) {
			clm_files_clear(agent);
			if (++agent->files_lost > 1)
				agent->file_uploads = false;
			clm_http_response_free(resp);
			clm_async_turn_free(turn);
			clm_agent_start_turn(agent);
			return;
		}

		if (status == 400 && !agent->tools_unsupported &&
		    resp != NULL && resp->body != NULL &&
		    strstr(resp->body, "does not support tools") != NULL) {
			agent->tools_unsupported = true;
			clm_http_response_free(resp);
			clm_async_turn_free(turn);
			if (agent->cb_on_notice)
				agent->cb_on_notice(
				    "model does not support tool calls; "
				    "continuing without tools",
				    agent->cb_user);
			clm_agent_start_turn(agent);
			return;
		}

		/*
		 * Media added since the last assistant message has never been
		 * accepted by the server. When it refuses the request, that
		 * media is the likely cause, and it would make every later
		 * request fail too. Drop it, leave a note, and send again
		 * once; a second failure finds no media to drop.
		 */
		if ((status == 400 || status == 413) &&
		    clm_history_drop_recent_attachments(&agent->history) > 0) {
			char note[512];

			(void)snprintf(note, sizeof(note),
			    "the server refused media from this turn (HTTP "
			    "%d%s%s); dropped it and sent again",
			    status, detail != NULL ? ": " : "",
			    detail != NULL ? detail : "");
			agent->history_edited = true;
			clm_agent_chain_reset(agent);
			clm_files_clear(agent);
			if (resp)
				clm_http_response_free(resp);
			clm_async_turn_free(turn);
			if (agent->cb_on_notice)
				agent->cb_on_notice(note, agent->cb_user);
			clm_agent_start_turn(agent);
			return;
		}

		if (detail != NULL)
			(void)snprintf(
			    buf, sizeof(buf), "HTTP %d: %s", status, detail);
		else if (resp != NULL && resp->body != NULL &&
		    resp->body[0] != '\0')
			(void)snprintf(buf, sizeof(buf), "HTTP %d: %s", status,
			    resp->body);
		else
			(void)snprintf(buf, sizeof(buf), "HTTP %d", status);
		/* Servers reject images in vague words. When nothing said the
		 * model takes them, name the likely cause and the fix. */
		if (status >= 400 && status < 500 && agent->vision == 0 &&
		    history_has_images(&agent->history)) {
			size_t bl = strlen(buf);

			(void)snprintf(buf + bl, sizeof(buf) - bl,
			    " (the model may not take images; set vision = "
			    "false for it in config.lua)");
		}

		if (resp)
			clm_http_response_free(resp);
		clm_async_turn_free(turn);
		agent_fail(agent, buf, -EIO);
		return;
	}

	if (turn->streaming) {
		if (resp)
			clm_http_response_free(resp);
		stream_finalize(turn);
		return;
	}

	turn->parsed = resp && resp->body ? cJSON_Parse(resp->body) : NULL;
	if (resp)
		clm_http_response_free(resp);

	if (turn->parsed == NULL) {
		clm_async_turn_free(turn);
		agent_fail(agent, "could not parse llm response", -EIO);
		return;
	}

	{
		const struct clm_provider_ops *ops =
		    clm_provider_ops_get(agent->llm->provider);
		if (ops->normalize_response != NULL) {
			cJSON *norm = ops->normalize_response(turn->parsed);
			turn->parsed = norm; /* normalize_response always
			                        consumes its input */
			if (turn->parsed == NULL) {
				clm_async_turn_free(turn);
				agent_fail(agent,
				    "could not parse llm response", -EIO);
				return;
			}
		}
	}

	message = response_message(turn->parsed);
	if (message == NULL) {
		clm_async_turn_free(turn);
		agent_fail(
		    agent, "could not extract message from llm response", -EIO);
		return;
	}

	{
		cJSON *choices, *choice0, *jfinish = NULL, *jreason = NULL;
		struct clm_usage usage;
		choices =
		    cJSON_GetObjectItemCaseSensitive(turn->parsed, "choices");
		if (choices != NULL &&
		    (choice0 = cJSON_GetArrayItem(choices, 0)) != NULL &&
		    (jfinish = cJSON_GetObjectItemCaseSensitive(
		         choice0, "finish_reason")) != NULL &&
		    cJSON_IsString(jfinish))
			jreason = jfinish;
		emit_finish(
		    agent, jreason ? cJSON_GetStringValue(jreason) : NULL);
		if (extract_usage(turn->parsed, &usage))
			emit_usage(agent, &usage);
	}

	/* Non-streaming reasoning, if the model exposes a think channel. */
	{
		cJSON *jreason = cJSON_GetObjectItemCaseSensitive(
		    message, "reasoning_content");
		if (jreason == NULL) {
			jreason = cJSON_GetObjectItemCaseSensitive(
			    message, "reasoning");
			turn->reasoning_key = true;
		}
		if (jreason != NULL && cJSON_IsString(jreason)) {
			const char *rt = cJSON_GetStringValue(jreason);

			(void)sb_append(&turn->reasoning, &turn->reasoning_len,
			    &turn->reasoning_cap, rt, strlen(rt));
			if (agent->cb_on_reasoning)
				agent->cb_on_reasoning(rt, agent->cb_user);
		}
	}

	content = cJSON_GetObjectItemCaseSensitive(message, "content");
	tool_calls = cJSON_GetObjectItemCaseSensitive(message, "tool_calls");
	{
		const char *emsg = response_error_message(turn->parsed);

		if (is_rate_limit_message(emsg) && rl_retry(turn, emsg))
			return;
		if (emsg != NULL)
			clm_agent_set_error(agent, emsg);
	}
	chain_note_response(agent, turn->parsed, turn->history_msgs);
	turn_take_reasoning_items(turn, turn->parsed);
	agent_finish(agent, tool_calls,
	    content ? cJSON_GetStringValue(content) : NULL,
	    response_finish_reason(turn->parsed), false, turn);
	clm_async_turn_free(turn);
}

/* ------------------------------------------------------------------ */
/* SSE streaming parser                                                */
/* ------------------------------------------------------------------ */

static struct stream_call *
stream_get_call(struct clm_async_turn *turn, size_t index)
{
	if (index >= turn->ncalls) {
		struct stream_call *p =
		    realloc(turn->calls, (index + 1) * sizeof(*turn->calls));
		if (p == NULL)
			return NULL;
		turn->calls = p;
		while (turn->ncalls <= index)
			memset(&turn->calls[turn->ncalls++], 0,
			    sizeof(*turn->calls));
	}
	return &turn->calls[index];
}

static void
stream_merge_tool_calls(struct clm_async_turn *turn, cJSON *deltas)
{
	size_t i, n = (size_t)cJSON_GetArraySize(deltas);

	for (i = 0; i < n; i++) {
		cJSON *d = cJSON_GetArrayItem(deltas, i);
		cJSON *jidx, *jid, *func, *jname, *jargs;
		struct stream_call *call;
		int index = (int)i;

		if (d == NULL)
			continue;
		if ((jidx = cJSON_GetObjectItemCaseSensitive(d, "index")) !=
		    NULL)
			index = (int)cJSON_GetNumberValue(jidx);
		if (index < 0)
			continue;
		call = stream_get_call(turn, (size_t)index);
		if (call == NULL)
			continue;

		jid = cJSON_GetObjectItemCaseSensitive(d, "id");
		if (jid != NULL && call->id == NULL)
			call->id = strdup(cJSON_GetStringValue(jid));
		func = cJSON_GetObjectItemCaseSensitive(d, "function");
		if (func != NULL) {
			jname = cJSON_GetObjectItemCaseSensitive(func, "name");
			if (jname != NULL && call->name == NULL)
				call->name =
				    strdup(cJSON_GetStringValue(jname));
			jargs =
			    cJSON_GetObjectItemCaseSensitive(func, "arguments");
			if (jargs != NULL) {
				const char *frag = cJSON_GetStringValue(jargs);
				if (frag != NULL)
					(void)sb_append(&call->args,
					    &call->args_len, &call->args_cap,
					    frag, strlen(frag));
			}
		}
	}
}

/*
 * Keep what the server said about a failed stream: the event carrying it is
 * gone by the time the turn ends. A stream that ends on an error is a failed
 * turn, not an empty answer.
 */
static void
stream_note_error(struct clm_async_turn *turn, const char *emsg)
{
	if (emsg == NULL)
		return;
	clm_agent_set_error(turn->agent, emsg);
	if (is_rate_limit_message(emsg)) {
		free(turn->rl_advice);
		turn->rl_advice = strdup(emsg);
	}
	if (turn->finish_reason == NULL)
		turn->finish_reason = strdup("error");
}

/* Process one complete SSE line (NUL-terminated, no newline). */
static void
stream_handle_line(struct clm_async_turn *turn)
{
	struct clm_agent *agent = turn->agent;
	json_cleanup cJSON *obj = NULL;
	cJSON *choices, *choice, *delta, *content = NULL, *tcs = NULL;
	const char *line = turn->line ? turn->line : "";
	const char *payload;

	/*
	 * Drop buffered/in-transit stream data only if the turn was cancelled,
	 * so a cancelled reply stops rendering at once. Do NOT gate on
	 * inflight: a normal completion also nulls inflight, and gating on it
	 * would drop the final content of a fast response whose body and
	 * completion land close together.
	 */
	if (agent->cancelling)
		return;

	if (turn->line_len > 0 && line[turn->line_len - 1] == '\r')
		turn->line[--turn->line_len] = '\0';
	if (turn->line_len == 0 || strncmp(line, "data:", 5) != 0)
		return;
	payload = line + 5;
	while (*payload == ' ')
		payload++;
	if (strcmp(payload, "[DONE]") == 0)
		return;

	obj = cJSON_Parse(payload);
	if (obj == NULL)
		return;

	/* An error event carries no choices, and the providers drop it when
	 * they normalize, so read it from the raw event. */
	stream_note_error(turn, stream_error_message(obj));

	{
		const struct clm_provider_ops *ops =
		    clm_provider_ops_get(agent->llm->provider);
		if (ops->normalize_stream_event != NULL) {
			cJSON *norm = ops->normalize_stream_event(
			    obj, &turn->provider_stream_state);
			cJSON_Delete(obj);
			obj = norm; /* NULL means "nothing to merge from this
			               event" */
			if (obj == NULL)
				return;
		}
	}

	/* Usage/timings arrive in a trailing chunk with an empty choices array
	 * (when stream_options.include_usage is set), so check it first. Some
	 * servers also send a running count on earlier chunks, so the last
	 * one wins. */
	if (extract_usage(obj, &turn->usage))
		turn->have_usage = true;
	/* Timings may ride on a chunk of their own, before or after the usage
	 * (lgml puts them on the finish chunk): keep the last and attach it. */
	{
		double tps = timings_tps(obj);

		if (tps > 0)
			turn->stream_tps = tps;
		if (turn->have_usage && turn->usage.tokens_per_sec <= 0)
			turn->usage.tokens_per_sec = turn->stream_tps;
	}

	turn_take_reasoning_items(turn, obj);
	choices = cJSON_GetObjectItemCaseSensitive(obj, "choices");
	if (choices == NULL || !cJSON_IsArray(choices))
		return;
	choice = cJSON_GetArrayItem(choices, 0);
	if (choice == NULL)
		return;

	{
		cJSON *jfinish =
		    cJSON_GetObjectItemCaseSensitive(choice, "finish_reason");

		if (jfinish != NULL && cJSON_IsString(jfinish)) {
			free(turn->finish_reason);
			turn->finish_reason =
			    strdup(cJSON_GetStringValue(jfinish));
		}
		stream_note_error(turn, response_error_message(obj));
		chain_note_response(turn->agent, obj, turn->history_msgs);
	}

	delta = cJSON_GetObjectItemCaseSensitive(choice, "delta");
	if (delta == NULL)
		return;

	content = cJSON_GetObjectItemCaseSensitive(delta, "content");
	if (content != NULL && cJSON_IsString(content)) {
		const char *text = cJSON_GetStringValue(content);
		size_t tlen = text ? strlen(text) : 0;
		if (tlen > 0) {
			(void)sb_append(&turn->content, &turn->content_len,
			    &turn->content_cap, text, tlen);
			if (agent->cb_on_assistant_text)
				agent->cb_on_assistant_text(
				    text, agent->cb_user);
		}
	}

	/* Reasoning / think channel, for models that emit one. */
	{
		cJSON *jr = cJSON_GetObjectItemCaseSensitive(
		    delta, "reasoning_content");
		if (jr == NULL) {
			jr = cJSON_GetObjectItemCaseSensitive(
			    delta, "reasoning");
			if (cJSON_IsString(jr))
				turn->reasoning_key = true;
		}
		if (jr != NULL && cJSON_IsString(jr)) {
			const char *rt = cJSON_GetStringValue(jr);
			if (rt != NULL && rt[0] != '\0') {
				(void)sb_append(&turn->reasoning,
				    &turn->reasoning_len, &turn->reasoning_cap,
				    rt, strlen(rt));
				if (agent->cb_on_reasoning)
					agent->cb_on_reasoning(
					    rt, agent->cb_user);
			}
		}
	}

	tcs = cJSON_GetObjectItemCaseSensitive(delta, "tool_calls");
	if (tcs != NULL && cJSON_IsArray(tcs))
		stream_merge_tool_calls(turn, tcs);
}

static void
clm_http_data_cb_wrapper(const char *data, size_t len, void *user)
{
	struct clm_async_turn *turn = (struct clm_async_turn *)user;
	size_t i;

	for (i = 0; i < len; i++) {
		if (data[i] == '\n') {
			stream_handle_line(turn);
			turn->line_len = 0;
			if (turn->line != NULL)
				turn->line[0] = '\0';
		} else {
			(void)sb_append(&turn->line, &turn->line_len,
			    &turn->line_cap, &data[i], 1);
		}
	}
}

/*
 * Keep the text that a cancelled stream had shown, so the history and the
 * session log hold what the user saw. A mark at the end tells the model
 * the reply was cut. Tool calls of the partial reply are dropped.
 */
static void
agent_keep_partial(struct clm_agent *agent, const struct clm_async_turn *turn)
{
	static const char mark[] = "\n\n[reply cancelled]";
	struct clm_message *m;
	char *text;

	if (!turn->streaming || turn->content_len == 0)
		return;
	text = malloc(turn->content_len + sizeof(mark));
	if (text == NULL)
		return;
	memcpy(text, turn->content, turn->content_len);
	memcpy(text + turn->content_len, mark, sizeof(mark));
	m = clm_history_add_assistant_text(
	    &agent->history, text, agent->compressor);
	free(text);
	if (m != NULL)
		clm_agent_emit_message(agent, m);
}

static void
clm_http_error_cb_wrapper(int error_code, const char *error_msg, void *user)
{
	struct clm_async_turn *turn = (struct clm_async_turn *)user;
	struct clm_agent *agent = turn->agent;

	agent->inflight = NULL; /* request has completed (or was cancelled) */
	if (error_code == -ECANCELED)
		agent_keep_partial(agent, turn);

	/*
	 * A user cancel is not an error: land in a clean, submittable state and
	 * leave no error string, so the status bar does not show "error" and
	 * the next prompt just works.
	 */
	if (error_code == -ECANCELED) {
		agent->state = CLM_STATE_COMPLETE;
	} else {
		clm_agent_set_error(
		    agent, error_msg ? error_msg : "http request failed");
		agent->state = CLM_STATE_ERROR;
	}
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	clm_async_turn_free(turn);
	agent_turn_done(agent, error_code);
}

static void clm_agent_fetch_model_meta(struct clm_agent *agent);

/* Take what a server says about image input, unless config said it. */
static void
agent_learn_vision(struct clm_agent *agent, int vision)
{
	if (agent->vision_cfg == 0 && vision != 0)
		agent->vision = vision;
}

/* The same for audio input. */
static void
agent_learn_audio(struct clm_agent *agent, int audio)
{
	if (agent->audio_cfg == 0 && audio != 0)
		agent->audio = audio;
}

/*
 * A probe callback is done. When the last probe ends while a turn waits on
 * them, send that turn now. Call it after any probe the callback chains.
 */
static void
caps_settled(struct clm_agent *agent)
{
	if (agent == NULL || agent->caps_timer == NULL ||
	    !LIST_EMPTY(&agent->probes))
		return;
	agent->host->timer_cancel(agent->caps_timer);
	agent->caps_timer = NULL;
	clm_agent_start_turn(agent);
}

/* GET /props completed: parse llama.cpp context info; ignore failures (the
 * feature is best-effort and only meaningful for llama.cpp backends). */
static void
props_success_cb(struct clm_http_response *resp, void *user)
{
	struct clm_agent *agent = agent_probe_done(user);
	int64_t ctx = 0;

	if (agent == NULL) {
		clm_http_response_free(resp);
		return;
	}
	if (resp != NULL && resp->status_code >= 200 &&
	    resp->status_code < 300 && resp->body != NULL &&
	    clm_parse_props(resp->body, &ctx) == 0) {
		agent->backend = CLM_BACKEND_LLAMACPP; /* /props => llama.cpp */
		agent->ctx_max = ctx;
		agent_learn_vision(agent, clm_parse_props_vision(resp->body));
		agent_learn_audio(agent, clm_parse_props_audio(resp->body));
	} else {
		/* Not llama.cpp: ask the backend about the model instead. */
		clm_agent_fetch_model_meta(agent);
	}
	if (resp)
		clm_http_response_free(resp);
	caps_settled(agent);
}

/* No /props at all. The model document is the remaining source. */
static void
props_error_cb(int error_code, const char *error_msg, void *user)
{
	struct clm_agent *agent = agent_probe_done(user);

	(void)error_code;
	(void)error_msg;
	if (agent != NULL)
		clm_agent_fetch_model_meta(agent);
	caps_settled(agent);
}

/* The model document is the last source; a failure leaves ctx unknown. */
static void
model_meta_error_cb(int error_code, const char *error_msg, void *user)
{
	(void)error_code;
	(void)error_msg;
	caps_settled(agent_probe_done(user));
}

/*
 * Probe GET /props to learn the context window and confirm a llama.cpp
 * backend. Skipped when the caller pinned a non-llama.cpp backend, or when the
 * url could not be derived.
 */
static void
clm_agent_fetch_props(struct clm_agent *agent)
{
	autofree char *url = NULL;
	autofree char *model = NULL;

	if (agent->props_url == NULL)
		return;
	if (agent->backend != CLM_BACKEND_GENERIC &&
	    agent->backend != CLM_BACKEND_LLAMACPP)
		return;
	/* A server with many models (llama.cpp router mode, lgml) answers
	 * for its default model unless the request names one. A server with
	 * one model ignores the query. */
	if (agent->llm != NULL && agent->llm->model != NULL) {
		size_t n = strlen(agent->llm->model) * 3 + 1;

		model = malloc(n);
		if (model == NULL)
			return;
		(void)clm_url_escape(agent->llm->model, model, n);
		if (asprintf(&url, "%s?model=%s", agent->props_url, model) < 0)
			return;
	}
	(void)agent_probe_get(agent, url != NULL ? url : agent->props_url,
	    props_success_cb, props_error_cb);
}

/* GET <models_url>/<model> completed: take the window the backend reports. */
static void
model_meta_success_cb(struct clm_http_response *resp, void *user)
{
	struct clm_agent *agent = agent_probe_done(user);
	int64_t ctx = 0;

	if (agent != NULL && resp != NULL && resp->status_code >= 200 &&
	    resp->status_code < 300 && resp->body != NULL) {
		if (clm_parse_model_ctx(resp->body, &ctx) == 0)
			agent->ctx_max = ctx;
		agent_learn_vision(agent, clm_parse_model_vision(resp->body));
		agent_learn_audio(agent, clm_parse_model_audio(resp->body));
	}
	if (resp)
		clm_http_response_free(resp);
	caps_settled(agent);
}

/*
 * Ask the backend about the model itself: Anthropic has no /props, but its
 * GET /v1/models/<id> carries max_input_tokens. Without a window the gauge
 * reads nothing and compaction falls back to a fixed token count.
 */
static void
clm_agent_fetch_model_meta(struct clm_agent *agent)
{
	autofree char *url = NULL;

	if (agent->models_url == NULL || agent->llm == NULL ||
	    agent->llm->model == NULL)
		return;
	if (asprintf(&url, "%s/%s", agent->models_url, agent->llm->model) < 0)
		return;
	(void)agent_probe_get(
	    agent, url, model_meta_success_cb, model_meta_error_cb);
}

/* Learn the context window however this backend exposes it. */
static void
clm_agent_fetch_ctx_max(struct clm_agent *agent)
{
	if (agent->llm != NULL &&
	    agent->llm->provider == CLM_PROVIDER_ANTHROPIC)
		clm_agent_fetch_model_meta(agent);
	else
		clm_agent_fetch_props(agent);
}

/* Health probe completed (GET /v1/models): 2xx is online, anything else is
 * offline. user is the agent (not a turn). */
static void
health_success_cb(struct clm_http_response *resp, void *user)
{
	struct clm_agent *agent = agent_probe_done(user);
	int status = resp ? resp->status_code : -1;

	if (agent == NULL) {
		clm_http_response_free(resp);
		return;
	}
	/* 2xx = healthy; 4xx = server is reachable but the models endpoint is
	 * missing or auth-gated. Either way, the server is up. */
	if (agent->cb_on_connection) {
		if (status >= 200 && status < 500) {
			agent->cb_on_connection(
			    CLM_CONN_ONLINE, NULL, agent->cb_user);
		} else {
			char detail[64];
			(void)snprintf(
			    detail, sizeof(detail), "HTTP %d", status);
			agent->cb_on_connection(
			    CLM_CONN_OFFLINE, detail, agent->cb_user);
		}
	}
	if (status >= 200 && status < 300 && resp != NULL &&
	    resp->body != NULL && agent->llm != NULL &&
	    agent->llm->model != NULL) {
		agent_learn_vision(agent,
		    clm_parse_models_vision_for(resp->body, agent->llm->model));
		agent_learn_audio(agent,
		    clm_parse_models_audio_for(resp->body, agent->llm->model));
	}
	/* The window drives compaction, not just the gauge, so learn it even
	 * when no UI is listening for connection events. */
	if (agent->ctx_max == 0 && status >= 200 && status < 300) {
		int64_t ctx = 0;

		/* The catalogue this probe just fetched often carries the
		 * window, which saves a round trip -- and is the only source
		 * on backends that serve no per-model document. */
		if (resp != NULL && resp->body != NULL && agent->llm != NULL &&
		    agent->llm->model != NULL &&
		    clm_parse_models_ctx_for(
		        resp->body, agent->llm->model, &ctx) == 0)
			agent->ctx_max = ctx;
		else
			clm_agent_fetch_ctx_max(agent);
	}
	if (resp)
		clm_http_response_free(resp);
	caps_settled(agent);
}

static void
health_error_cb(int error_code, const char *error_msg, void *user)
{
	struct clm_agent *agent = agent_probe_done(user);

	(void)error_code;
	if (agent != NULL && agent->cb_on_connection)
		agent->cb_on_connection(CLM_CONN_OFFLINE,
		    error_msg ? error_msg : "unreachable", agent->cb_user);
	caps_settled(agent);
}

int
clm_agent_check_connection(struct clm_agent *agent)
{
	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(agent->models_url != NULL, -EINVAL);

	if (agent->cb_on_connection)
		agent->cb_on_connection(
		    CLM_CONN_CHECKING, NULL, agent->cb_user);

	return agent_probe_get(
	    agent, agent->models_url, health_success_cb, health_error_cb);
}

struct models_list_ctx {
	void (*on_models)(char **ids, void *user);
	void (*on_error)(const char *msg, void *user);
	void *user;
};

static void
models_list_success_cb(struct clm_http_response *resp, void *user)
{
	struct models_list_ctx *ctx = user;
	char **ids = NULL;

	if (resp != NULL && resp->status_code >= 200 &&
	    resp->status_code < 300 && resp->body != NULL)
		ids = clm_parse_models_list(resp->body);

	if (ids != NULL) {
		if (ctx->on_models)
			ctx->on_models(ids, ctx->user);
		clm_free_models_list(ids);
	} else if (ctx->on_error) {
		char detail[80];
		if (resp == NULL) {
			ctx->on_error("request failed", ctx->user);
		} else if (resp->status_code < 200 ||
		    resp->status_code >= 300) {
			(void)snprintf(detail, sizeof(detail), "HTTP %d",
			    resp->status_code);
			ctx->on_error(detail, ctx->user);
		} else {
			ctx->on_error("unexpected response shape "
			              "(not {\"data\":[{\"id\":...}]})",
			    ctx->user);
		}
	}
	if (resp)
		clm_http_response_free(resp);
	free(ctx);
}

static void
models_list_error_cb(int error_code, const char *error_msg, void *user)
{
	struct models_list_ctx *ctx = user;
	(void)error_code;
	if (ctx->on_error)
		ctx->on_error(
		    error_msg ? error_msg : "request failed", ctx->user);
	free(ctx);
}

int
clm_agent_list_models(struct clm_agent *agent,
    void (*on_models)(char **ids, void *user),
    void (*on_error)(const char *msg, void *user), void *user)
{
	struct models_list_ctx *ctx;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(agent->models_url != NULL, -EINVAL);

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL)
		return -ENOMEM;
	ctx->on_models = on_models;
	ctx->on_error = on_error;
	ctx->user = user;

	/* NULL body => GET. ctx (not agent) is user here since this probe's
	 * callbacks need their own on_models/on_error/user, distinct from
	 * the agent-wide connection callbacks health_success_cb uses;
	 * out_req is NULL so this probe is not tracked for cancellation,
	 * same as clm_agent_check_connection. */
	if (agent_http_post(agent, agent->models_url, NULL,
	        models_list_success_cb, models_list_error_cb, NULL, ctx,
	        NULL) != 0) {
		free(ctx);
		return -EIO;
	}
	return 0;
}

int
clm_agent_probe_models(struct clm_agent *agent, const char *base_url,
    enum clm_provider provider, const char *api_key,
    void (*on_models)(char **ids, void *user),
    void (*on_error)(const char *msg, void *user), void *user)
{
	const struct clm_provider_ops *ops = clm_provider_ops_get(provider);
	autofree char *url = NULL;
	autofreev char **auth_headers = NULL;
	struct clm_llm *tmp_llm = NULL;
	struct clm_http_req req = {
	    .url = NULL,
	    .api_key = api_key,
	    .body = NULL,
	    .headers = NULL,
	    .client_suffix = NULL,
	};
	struct models_list_ctx *ctx;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(base_url != NULL, -EINVAL);

	url = clm_derive_models_url(base_url);
	if (url == NULL)
		return -ENOMEM;
	req.url = url;

	/* Same trick as agent_http_post()'s own auth-header handling, but
	 * against a throwaway clm_llm rather than the agent's live one --
	 * build_auth_headers() only reads fields out of it synchronously
	 * (e.g. anthropic_build_auth_headers() copies api_key into the
	 * header string), so it doesn't need to outlive this call. */
	if (ops->build_auth_headers != NULL &&
	    clm_llm_new(&tmp_llm, provider, api_key, base_url, "", false) ==
	        0) {
		auth_headers = ops->build_auth_headers(tmp_llm);
		clm_llm_free(tmp_llm);
		if (auth_headers != NULL) {
			req.api_key = NULL;
			req.headers = (const char *const *)auth_headers;
		}
	}

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL)
		return -ENOMEM;
	ctx->on_models = on_models;
	ctx->on_error = on_error;
	ctx->user = user;

	if (agent->host->http_post(agent->host->ctx, &req,
	        models_list_success_cb, models_list_error_cb, NULL, ctx,
	        NULL) != 0) {
		free(ctx);
		return -EIO;
	}
	return 0;
}

const char *
clm_agent_get_base_url(struct clm_agent *agent)
{
	return agent != NULL && agent->llm != NULL ? agent->llm->base_url
	                                           : NULL;
}

const char *
clm_agent_get_api_key(struct clm_agent *agent)
{
	return agent != NULL && agent->llm != NULL ? agent->llm->api_key : NULL;
}

enum clm_provider
clm_agent_get_provider(struct clm_agent *agent)
{
	return agent != NULL && agent->llm != NULL ? agent->llm->provider
	                                           : CLM_PROVIDER_OPENAI;
}

int
clm_agent_cancel(struct clm_agent *agent)
{
	ASSERT_RETURN(agent != NULL, -EINVAL);

	/* A prior cancel is still unwinding: inflight/active_batch below stay
	 * non-NULL until their async teardown actually completes (a killed
	 * subprocess takes a moment to die), so without this guard a caller
	 * that re-issues cancel while waiting (e.g. impatient repeated
	 * Escape presses) would see success every time and re-signal an
	 * already-cancelling batch on each call -- harmless at the tool
	 * layer (SIGTERM twice is a no-op), but misleads a caller that
	 * reports success as "cancelled" into printing that once per
	 * keypress instead of once per actual cancel. */
	if (agent->cancelling)
		return -EALREADY;

	/* Waiting for the capability probes: nothing was sent yet. */
	if (agent->caps_timer != NULL) {
		agent->host->timer_cancel(agent->caps_timer);
		agent->caps_timer = NULL;
		agent->state = CLM_STATE_COMPLETE;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ECANCELED);
		return 0;
	}

	/*
	 * Parked waiting out a rate limit. Nothing is in flight to abort, so
	 * drop the timer and retire what it was holding: the turn it would
	 * have resent, or the compaction body it would have sent again.
	 */
	if (agent->llm_rl_timer != NULL || agent->compact_rl_timer != NULL) {
		if (agent->llm_rl_timer != NULL) {
			agent->host->timer_cancel(agent->llm_rl_timer);
			agent->llm_rl_timer = NULL;
		}
		if (agent->compact_rl_timer != NULL) {
			agent->host->timer_cancel(agent->compact_rl_timer);
			agent->compact_rl_timer = NULL;
		}
		if (agent->rl_parked_turn != NULL) {
			clm_async_turn_free(agent->rl_parked_turn);
			agent->rl_parked_turn = NULL;
		}
		compact_done(agent);
		agent->compact_resume_chain = false;
		agent->state = CLM_STATE_COMPLETE;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ECANCELED);
		return 0;
	}

	if (agent->inflight != NULL) {
		/* Waiting on the model: abort the request. Its error callback
		 * fires on_turn_done(-ECANCELED) and clears inflight. Mark the
		 * cancel so any buffered stream data is dropped rather than
		 * rendered (a normal completion also nulls inflight, so the
		 * flag is what distinguishes the two). */
		struct clm_http_call *req = agent->inflight;
		agent->inflight = NULL;
		agent->cancelling = true;
		agent->host->http_cancel(req);
		return 0;
	}
	if (agent->active_batch != NULL) {
		/* Running tools: signal them to abort; when the batch finishes
		 * unwinding, clm_agent_tools_done ends the turn as cancelled.
		 */
		agent->cancelling = true;
		clm_tools_cancel(agent);
		return 0;
	}
	if (agent->finishing && agent_busy(agent)) {
		/* A callback between the reply and its tool calls:
		 * agent_finish sees the flag and ends the turn. */
		agent->cancelling = true;
		return 0;
	}
	return -EINVAL; /* nothing in flight */
}

/*
 * Reset conversation history to a fresh, single-system-message state --
 * what a new clm_agent_new() with the same cfg->system_prompt would start
 * with, current-time stamp re-derived. History, tools, and the provider
 * connection are otherwise independent (contrast clm_agent_set_provider,
 * which swaps the connection but leaves history untouched): this only
 * ever touches agent->history.
 */
int
clm_agent_set_effort(struct clm_agent *agent, const char *effort)
{
	ASSERT_RETURN(agent != NULL && agent->llm != NULL, -EINVAL);
	return clm_llm_set_effort(agent->llm, effort);
}

int
clm_agent_set_response_schema(struct clm_agent *agent, const char *schema)
{
	ASSERT_RETURN(agent != NULL && agent->llm != NULL, -EINVAL);
	return clm_llm_set_response_schema(agent->llm, schema);
}

int
clm_agent_set_max_tokens(struct clm_agent *agent, int64_t max_tokens)
{
	ASSERT_RETURN(agent != NULL && max_tokens >= 0, -EINVAL);
	agent->max_tokens = max_tokens;
	return 0;
}

int
clm_agent_set_request_extra(struct clm_agent *agent, const char *json)
{
	cJSON *j = NULL;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	if (json != NULL) {
		j = cJSON_Parse(json);
		if (!cJSON_IsObject(j)) {
			cJSON_Delete(j);
			return -EINVAL;
		}
	}
	cJSON_Delete(agent->request_extra);
	agent->request_extra = j;
	return 0;
}

/* Put the caller's output limit and extra keys into a turn request. */
static int
agent_apply_request_opts(struct clm_agent *agent, cJSON *req)
{
	const cJSON *e;

	if (agent->max_tokens > 0) {
		const char *key = "max_completion_tokens";

		if (agent->llm->provider == CLM_PROVIDER_OLLAMA ||
		    agent->llm->provider == CLM_PROVIDER_ANTHROPIC)
			key = "max_tokens";
		else if (agent->llm->provider == CLM_PROVIDER_OPENAI_RESPONSES)
			key = "max_output_tokens";
		cJSON_DeleteItemFromObjectCaseSensitive(req, key);
		if (cJSON_AddNumberToObject(
		        req, key, (double)agent->max_tokens) == NULL)
			return -ENOMEM;
	}
	cJSON_ArrayForEach(e, agent->request_extra)
	{
		cJSON *dup;

		if (cJSON_GetObjectItemCaseSensitive(req, e->string) != NULL)
			continue;
		dup = cJSON_Duplicate(e, true);
		if (dup == NULL ||
		    !cJSON_AddItemToObject(req, e->string, dup)) {
			cJSON_Delete(dup);
			return -ENOMEM;
		}
	}
	return 0;
}

const char *
clm_agent_get_effort(const struct clm_agent *agent)
{
	if (agent == NULL || agent->llm == NULL)
		return NULL;
	return agent->llm->effort;
}

int
clm_agent_set_compact_effort(struct clm_agent *agent, const char *effort)
{
	char *copy = NULL;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	if (effort != NULL) {
		copy = strdup(effort);
		if (copy == NULL)
			return -ENOMEM;
	}
	free(agent->compact_effort);
	agent->compact_effort = copy;
	return 0;
}

const struct clm_history *
clm_agent_get_history(const struct clm_agent *agent)
{
	return agent != NULL ? &agent->history : NULL;
}

int
clm_agent_clear_history(struct clm_agent *agent)
{
	const char *base;
	autofree char *sys = NULL;

	ASSERT_RETURN(agent != NULL, -EINVAL);

	/* Same busy gate as clm_agent_set_provider() -- see its comment for
	 * why IDLE/COMPLETE/ERROR are all fine to act on but a turn actually
	 * in flight is not (history may be referenced mid-build/mid-dispatch).
	 */
	if (agent->state == CLM_STATE_THINKING ||
	    agent->state == CLM_STATE_CALLING_TOOL ||
	    agent->state == CLM_STATE_RATE_LIMITED)
		return -EBUSY;

	base = agent->system_prompt_base ? agent->system_prompt_base
	                                 : default_system_prompt;
	sys = build_system_prompt(base);
	if (sys == NULL)
		return -ENOMEM;

	clm_history_free(&agent->history);
	clm_history_init(&agent->history);
	clm_agent_chain_reset(agent);
	{
		struct clm_message *m = clm_history_add_system(
		    &agent->history, sys, agent->compressor);
		if (m == NULL)
			return -ENOMEM;
		clm_agent_emit_message(agent, m);
	}

	/* The first turn carries the time and the host facts. */
	agent->last_time_stamp = 0;
	agent->facts_pending = true;
	return 0;
}

void
clm_agent_emit_message(struct clm_agent *agent, const struct clm_message *m)
{
	if (agent == NULL || m == NULL || agent->cb_on_message == NULL)
		return;
	agent->cb_on_message(m, agent->cb_user);
}

int
clm_agent_restore_history(struct clm_agent *agent, const struct clm_history *h)
{
	const struct clm_message *m;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(h != NULL, -EINVAL);

	if (agent->state == CLM_STATE_THINKING ||
	    agent->state == CLM_STATE_CALLING_TOOL ||
	    agent->state == CLM_STATE_RATE_LIMITED)
		return -EBUSY;

	clm_agent_chain_reset(agent);

	TAILQ_FOREACH(m, h, entries)
	{
		if (m->role == CLM_ROLE_SYSTEM)
			continue;

		/* Round-trip through the lossless JSON form: it already
		 * handles every role shape (tool_calls, tool_name, ...) and
		 * decompress/recompress across differing compressors. */
		json_cleanup cJSON *obj = clm_message_to_json_full(m, NULL);
		if (obj == NULL)
			return -ENOMEM;
		int r = clm_message_from_json(
		    &agent->history, obj, agent->compressor);
		if (r < 0)
			return r;
	}

	/*
	 * The log is the raw transcript, so a volatile tool's superseded
	 * results come back at full size -- a resumed console-driving session
	 * reloads every stale screen it had already stubbed. Apply the policy
	 * again here, keeping the newest result of each such tool.
	 */
	if (agent->volatile_tools != NULL) {
		const char *const *pat;

		for (pat = agent->volatile_tools; *pat != NULL; pat++) {
			const struct clm_message *msg;

			TAILQ_FOREACH(msg, &agent->history, entries)
			{
				char stub[128];

				if (msg->role != CLM_ROLE_TOOL ||
				    msg->tool_name == NULL ||
				    fnmatch(*pat, msg->tool_name, 0) != 0)
					continue;
				(void)snprintf(stub, sizeof(stub),
				    "[superseded by newer %s]", msg->tool_name);
				(void)clm_history_supersede_tool(
				    &agent->history, msg->tool_name, stub);
			}
		}
	}

	return 0;
}

/*
 * Why the model in cfg cannot take over this conversation, or NULL. Audio
 * needs a model known to take audio. Images are refused only by a model
 * known not to take them, as when they are sent. Returns a malloc'd string.
 */
static char *
switch_blocker(const struct clm_agent *agent, const struct clm_cfg *cfg)
{
	const struct clm_message *m;
	bool audio = false, image = false;
	const char *model = cfg->model != NULL ? cfg->model : "the new model";
	char *why = NULL;

	TAILQ_FOREACH(m, &agent->history, entries)
	{
		for (size_t i = 0; i < m->n_attachments; i++) {
			if (strncmp(
			        m->attachments[i].media_type, "audio/", 6) == 0)
				audio = true;
			else
				image = true;
		}
	}
	if (audio && cfg->audio <= 0) {
		if (asprintf(&why,
		        "this conversation holds audio, and %s is not known "
		        "to take audio (set audio = true for it in "
		        "config.lua, or start a new session)",
		        model) < 0)
			why = NULL;
	} else if (image && cfg->vision < 0) {
		if (asprintf(&why,
		        "this conversation holds images, and %s does not take "
		        "images (start a new session)",
		        model) < 0)
			why = NULL;
	}
	return why;
}

int
clm_agent_set_provider(struct clm_agent *agent, const struct clm_cfg *cfg)
{
	char *new_url, *new_key, *new_model, *new_models_url, *new_props_url;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(cfg != NULL, -EINVAL);
	ASSERT_RETURN(cfg->base_url != NULL, -EINVAL);

	/* Refuse only while a turn is actually in flight. IDLE, COMPLETE, and
	 * ERROR all mean nothing is running right now -- in particular, a
	 * failed turn leaves the agent in CLM_STATE_ERROR permanently (there
	 * is no path back to IDLE without a new turn), so gating on == IDLE
	 * here would permanently lock out /model, /provider, and /agent
	 * switching after any single error: exactly the situation you want
	 * an escape hatch for (e.g. switch away from a model that just 403'd
	 * instead of being stuck repeating it). */
	if (agent->state == CLM_STATE_THINKING ||
	    agent->state == CLM_STATE_CALLING_TOOL ||
	    agent->state == CLM_STATE_RATE_LIMITED)
		return -EBUSY;

	{
		autofree char *why = switch_blocker(agent, cfg);

		if (why != NULL) {
			clm_agent_set_error(agent, why);
			return -EOPNOTSUPP;
		}
	}

	new_url = strdup(cfg->base_url);
	new_key = strdup(cfg->api_key != NULL ? cfg->api_key : "");
	new_model = strdup(cfg->model != NULL ? cfg->model : "local-model");
	if (new_url == NULL || new_key == NULL || new_model == NULL) {
		free(new_url);
		free(new_key);
		free(new_model);
		return -ENOMEM;
	}

	/* Derive health/props URLs from the new base. */
	new_models_url = clm_derive_models_url(cfg->base_url);
	new_props_url = clm_derive_props_url(cfg->base_url);

	/* Swap. */
	free(agent->llm->base_url);
	free(agent->llm->api_key);
	free(agent->llm->model);
	agent->llm->base_url = new_url;
	agent->llm->api_key = new_key;
	agent->llm->model = new_model;
	agent->llm->provider = cfg->provider;
	agent->llm->disable_parallel_tool_calls =
	    cfg->disable_parallel_tool_calls;
	agent->llm->send_reasoning = cfg->send_reasoning;
	/* A new connection may support what the old one did not. */
	agent->llm->no_include = false;
	agent->llm->no_chain = false;

	free(agent->models_url);
	free(agent->props_url);
	agent->models_url = new_models_url;
	agent->props_url = new_props_url;

	/* A different model/provider may well support tools even if the one
	 * just switched away from didn't -- don't carry the previous
	 * model's limitation forward onto an untested one. */
	agent->tools_unsupported = false;

	/* Reset context info: a new server/model may have different limits,
	 * unless the new model/provider supplies an explicit override. */
	agent->ctx_max = cfg->context_size > 0 ? cfg->context_size : 0;
	agent->vision = agent->vision_cfg = cfg->vision;
	agent->audio = agent->audio_cfg = cfg->audio;
	agent->caps_frozen = false;
	agent->autocompact_pct =
	    cfg->autocompact_pct > 0 ? cfg->autocompact_pct : 0;
	/* File ids belong to one account's workspace. */
	clm_files_clear(agent);
	agent->files_lost = 0;
	agent->file_uploads_cfg = cfg->file_uploads;
	agent->file_uploads = agent_wants_file_uploads(agent);

	/* Only rebuild the LLM rate limiter if the new provider actually
	 * overrides it; otherwise keep the bucket (and its accumulated
	 * state) as-is rather than resetting it to the defaults. */
	if (cfg->rate_tokens_per_sec > 0 || cfg->rate_burst > 0) {
		int64_t rps = cfg->rate_tokens_per_sec > 0
		    ? cfg->rate_tokens_per_sec
		    : CLM_DEFAULT_LLM_RL_TOKENS_PER_SEC;
		int64_t burst = cfg->rate_burst > 0 ? cfg->rate_burst
		                                    : CLM_DEFAULT_LLM_RL_BURST;
		struct clm_ratelimit *new_rl;

		if (clm_ratelimit_new(&new_rl, (size_t)rps, (size_t)burst) ==
		    0) {
			clm_ratelimit_free(agent->llm_rl);
			agent->llm_rl = new_rl;
		}
	}

	clm_agent_chain_reset(
	    agent); /* another server, or another model: no chain */
	/* cfg may hold the old strings freed above: log the new copies. */
	clm_debug("provider switched: %s model=%s", new_url, new_model);
	return 0;
}

/*
 * Rate-limit timer for llm_dispatch: fires once enough tokens have
 * refilled in agent->llm_rl, then actually posts the turn that was
 * parked waiting for it.
 */
/*
 * Retire a turn the transport refused outright. Nothing was sent, so no
 * callback will ever arrive to end it: without this the turn leaks and the
 * agent waits on a request that does not exist.
 */
static void
turn_post_failed(struct clm_agent *agent, struct clm_async_turn *turn, int r)
{
	clm_agent_set_error(agent, "request could not be sent");
	agent->state = CLM_STATE_ERROR;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	clm_async_turn_free(turn);
	agent_turn_done(agent, r);
}

static void
on_llm_rl_timer(void *arg)
{
	struct clm_async_turn *turn = arg;
	struct clm_agent *agent = turn->agent;

	if (agent->llm_rl_timer != NULL) {
		agent->host->timer_cancel(agent->llm_rl_timer);
		agent->llm_rl_timer = NULL;
	}
	agent->rl_parked_turn = NULL;

	size_t est_tokens =
	    (turn->ctx_bytes ? turn->ctx_bytes : strlen(turn->body)) / 4;
	if (est_tokens == 0)
		est_tokens = 1;
	clm_ratelimit_consume(agent->llm_rl, est_tokens);
	int r = agent_http_post(agent, agent->llm->base_url, turn->body,
	    clm_http_success_cb_wrapper, clm_http_error_cb_wrapper,
	    turn->streaming ? clm_http_data_cb_wrapper : NULL, turn,
	    &agent->inflight);
	if (r < 0)
		turn_post_failed(agent, turn, r);
}

/*
 * Post an already-built turn's request, or park it behind a timer if
 * agent->llm_rl says we're going too fast. See llm_rl's comment in
 * internal.h: without this, a single logical turn that chains several
 * tool-calling round-trips can fire LLM requests back-to-back fast enough
 * to blow through a hosted backend's requests-per-minute limit even
 * though nothing else in clm paces LLM calls specifically (only tool
 * dispatch is rate-limited). Added after a real 429 against OpenAI caused
 * by exactly this pattern.
 */
static void
llm_dispatch(struct clm_agent *agent, struct clm_async_turn *turn)
{
	/* Estimate token cost from the conversation this request stands for,
	 * not the bytes uploaded: a continued chain ships a few hundred bytes
	 * while the server still processes the whole context. */
	size_t est_tokens =
	    (turn->ctx_bytes ? turn->ctx_bytes : strlen(turn->body)) / 4;
	if (est_tokens == 0)
		est_tokens = 1;

	if (agent->llm_rl == NULL || agent->host->timer_set == NULL ||
	    clm_ratelimit_allow(agent->llm_rl, est_tokens)) {
		/* Unlimited, no timer available to defer with, or allowed:
		 * dispatch now (clm_ratelimit_allow already consumed the
		 * token in the allowed case). */
		int r = agent_http_post(agent, agent->llm->base_url, turn->body,
		    clm_http_success_cb_wrapper, clm_http_error_cb_wrapper,
		    turn->streaming ? clm_http_data_cb_wrapper : NULL, turn,
		    &agent->inflight);
		if (r < 0)
			turn_post_failed(agent, turn, r);
		return;
	}

	{
		uint64_t delay_us =
		    clm_ratelimit_delay(agent->llm_rl, est_tokens);
		uint64_t delay_ms = delay_us / 1000;
		if (delay_ms == 0)
			delay_ms = 1;
		agent->state = CLM_STATE_RATE_LIMITED;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		/* No timer, no wake-up: send now rather than park a turn
		 * nothing will ever resume. */
		if (agent->host->timer_set(agent->host->ctx, delay_ms,
		        on_llm_rl_timer, turn, &agent->llm_rl_timer) < 0 ||
		    agent->llm_rl_timer == NULL) {
			agent->llm_rl_timer = NULL;
			on_llm_rl_timer(turn); /* consumes and posts */
			return;
		}
		agent->rl_parked_turn = turn;
	}
}

/*
 * Move each text queued by clm_agent_notify() into history as its own user
 * message. Called at the top of every LLM call, so a message that arrives
 * while a tool chain runs reaches the model on the next round trip.
 */
static void
agent_flush_pending_notify(struct clm_agent *agent)
{
	char *notify;

	while ((notify = pending_notify_pop(agent)) != NULL) {
		struct clm_message *m = clm_history_add_user(
		    &agent->history, notify, agent->compressor);

		free(notify);
		if (m != NULL)
			clm_agent_emit_message(agent, m);
	}
}

/* One image upload in flight. url is the data URL it sends. */
struct file_upload {
	struct clm_agent *agent;
	char *url;
};

/* Record the result, then send the turn the upload held back. */
static void
file_upload_finish(struct file_upload *up, const char *file_id)
{
	struct clm_agent *agent = up->agent;

	/* Without an entry the next pass would try this image again. */
	if (clm_files_add(agent, up->url, file_id) < 0)
		agent->file_uploads = false;
	free(up->url);
	free(up);
	clm_agent_start_turn(agent);
}

static void
file_upload_success(struct clm_http_response *resp, void *user)
{
	struct file_upload *up = user;
	autofree char *id = NULL;

	up->agent->inflight = NULL;
	if (resp->status_code >= 200 && resp->status_code < 300)
		id = clm_files_parse_id(resp->body);
	else
		clm_debug("upload: HTTP %d: %s", resp->status_code,
		    resp->body != NULL ? resp->body : "");
	/* No files endpoint here: stop trying. */
	if (resp->status_code == 404 || resp->status_code == 405)
		up->agent->file_uploads = false;
	clm_http_response_free(resp);
	file_upload_finish(up, id);
}

static void
file_upload_error(int error_code, const char *error_msg, void *user)
{
	struct file_upload *up = user;
	struct clm_agent *agent = up->agent;

	agent->inflight = NULL;
	if (error_code != -ECANCELED) {
		clm_debug("upload: %s", error_msg != NULL ? error_msg : "");
		file_upload_finish(up, NULL);
		return;
	}
	free(up->url);
	free(up);
	agent->state = CLM_STATE_COMPLETE;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);
	agent_turn_done(agent, -ECANCELED);
}

/*
 * The headers for an upload: the provider's auth plus the multipart type.
 * ret_auth tells whether the provider's own auth headers are in the list.
 */
static char **
file_upload_headers(
    const struct clm_agent *agent, const char *boundary, bool *ret_auth)
{
	const struct clm_provider_ops *ops =
	    clm_provider_ops_get(agent->llm->provider);
	char **auth = ops->build_auth_headers
	    ? ops->build_auth_headers(agent->llm)
	    : NULL;
	size_t n = 0;
	char **out;

	*ret_auth = auth != NULL;
	/* Keep all but the provider's JSON Content-Type. */
	for (size_t i = 0; auth != NULL && auth[i] != NULL; i++) {
		if (strncasecmp(auth[i], "Content-Type:", 13) == 0)
			free(auth[i]);
		else
			auth[n++] = auth[i];
	}
	out = (char **)reallocarray((void *)auth, n + 2, sizeof(*out));
	if (out == NULL)
		out = auth;
	else if (asprintf(&out[n],
	             "Content-Type: multipart/form-data; boundary=%s",
	             boundary) >= 0) {
		out[n + 1] = NULL;
		return out;
	}
	for (size_t i = 0; out != NULL && i < n; i++)
		free(out[i]);
	free((void *)out);
	return NULL;
}

/*
 * Upload the image in url. True when the upload is in flight, and its
 * completion starts the turn again. False when the image goes inline.
 */
static bool
file_upload_start(struct clm_agent *agent, const char *url)
{
	autofree char *files_url = clm_files_url(agent->llm->base_url);
	char boundary[CLM_FILE_BOUNDARY_LEN];
	size_t len = 0;
	autofree char *body = NULL;
	autofreev char **headers = NULL;
	struct file_upload *up;
	struct clm_http_req req = {0};
	bool auth = false;

	if (files_url == NULL) {
		agent->file_uploads = false;
		return false;
	}
	body = clm_files_multipart(url, boundary, &len);
	headers =
	    body != NULL ? file_upload_headers(agent, boundary, &auth) : NULL;
	up = headers != NULL ? calloc(1, sizeof(*up)) : NULL;
	if (up != NULL)
		up->url = strdup(url);
	if (up == NULL || up->url == NULL) {
		free(up);
		if (clm_files_add(agent, url, NULL) < 0)
			agent->file_uploads = false;
		return false;
	}
	up->agent = agent;
	req.url = files_url;
	req.body = body;
	req.body_len = len;
	req.headers = (const char *const *)headers;
	req.api_key = auth ? NULL : agent->llm->api_key;
	if (agent->host->http_post(agent->host->ctx, &req, file_upload_success,
	        file_upload_error, NULL, up, &agent->inflight) < 0) {
		free(up->url);
		free(up);
		agent->file_uploads = false;
		return false;
	}
	return true;
}

static void
clm_agent_start_turn(struct clm_agent *agent)
{
	const struct clm_provider_ops *ops =
	    clm_provider_ops_get(agent->llm->provider);
	json_cleanup cJSON *req = NULL;
	cJSON *messages = NULL;
	cJSON *tools = NULL;
	struct clm_async_turn *turn;
	autofree char *body_str = NULL;
	char *body;
	size_t turn_ctx_bytes = 0;
	size_t msgs_in_history;

	agent->finishing = false;
	agent_flush_pending_notify(agent);
	if (!agent->caps_frozen) {
		agent->schema_vision = agent->vision;
		agent->schema_audio = agent->audio;
		agent->caps_frozen = true;
	}

	/* The server's copy of a chain holds the old parts. */
	if (agent->prompt_parts_changed) {
		clm_agent_chain_reset(agent);
		agent->prompt_parts_changed = false;
	}
	messages = clm_history_to_json(&agent->history, agent->compressor);
	if (messages != NULL && apply_prompt_parts(agent, messages) < 0) {
		cJSON_Delete(messages);
		messages = NULL;
	}
	if (messages != NULL && agent->file_uploads) {
		const char *missing;

		if (clm_files_apply(agent, messages, &missing) < 0) {
			cJSON_Delete(messages);
			messages = NULL;
		} else if (missing != NULL &&
		    file_upload_start(agent, missing)) {
			/* The upload's completion starts this turn again. */
			cJSON_Delete(messages);
			return;
		}
	}
	/* Skip building/attaching "tools" entirely once this model/provider
	 * has told us it doesn't support them (see clm_http_success_cb_wrapper)
	 * -- attaching an empty or absent list is not the same signal to every
	 * backend as never mentioning tools at all, and re-sending it every
	 * turn would just repeat the same failing request forever. Each
	 * provider's build_request treats a NULL tools the same way: no
	 * "tools"/tool-choice field at all (see provider_openai.c,
	 * provider_anthropic.c). */
	if (!agent->tools_unsupported)
		tools = clm_tools_build_schema(agent);
	if (messages == NULL || (!agent->tools_unsupported && tools == NULL)) {
		cJSON_Delete(messages);
		cJSON_Delete(tools);
		clm_agent_set_error(agent, "out of memory");
		agent->state = CLM_STATE_ERROR;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ENOMEM);
		return;
	}

	msgs_in_history = (size_t)cJSON_GetArraySize(messages);

	/*
	 * Everything before resp_chain_sent is already on the server, so send
	 * only what is new. Size the rate limiter from the whole history
	 * first: the body shrinks, but the tokens the server processes do
	 * not, and pacing off the body would let bursts straight through.
	 */
	agent->llm->prev_response_id = NULL;
	if (agent->resp_chain_id != NULL) {
		int total = cJSON_GetArraySize(messages);
		size_t sent = agent->resp_chain_sent;

		if (sent > 0 && (int)sent <= total) {
			autofree char *full = cJSON_PrintUnformatted(messages);
			cJSON *reply = cJSON_GetArrayItem(messages, (int)sent);
			const char *role = cJSON_GetStringValue(
			    cJSON_GetObjectItemCaseSensitive(reply, "role"));
			size_t i;

			/* The assistant message after the sent prefix is the
			 * reply to that request. It is on the server too. */
			if (role != NULL && strcmp(role, "assistant") == 0)
				sent++;

			turn_ctx_bytes = full != NULL ? strlen(full) : 0;
			for (i = 0; i < sent; i++)
				cJSON_DeleteItemFromArray(messages, 0);
			agent->llm->prev_response_id = agent->resp_chain_id;
		} else {
			clm_agent_chain_reset(agent);
		}
	}

	/* build_request always takes ownership of messages/tools, translating
	 * them into this provider's wire format -- see clm/provider.h. */
	req = ops->build_request(agent->llm, messages, tools, agent->stream);
	if (req == NULL || agent_apply_request_opts(agent, req) < 0) {
		clm_agent_set_error(agent, "out of memory");
		agent->state = CLM_STATE_ERROR;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ENOMEM);
		return;
	}

	body_str = cJSON_PrintUnformatted(req);
	if (body_str == NULL) {
		clm_agent_set_error(agent, "out of memory");
		agent->state = CLM_STATE_ERROR;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ENOMEM);
		return;
	}

	/* Take the printed body rather than copying it: at this point it
	 * holds the whole conversation. */
	body = body_str;
	body_str = NULL;

	turn = calloc(1, sizeof(struct clm_async_turn));
	if (turn == NULL) {
		clm_agent_set_error(agent, "out of memory");
		agent->state = CLM_STATE_ERROR;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ENOMEM);
		return;
	}

	turn->agent = agent;
	turn->body = body;
	turn->streaming = agent->stream;
	/* What the server will hold once this request lands, and what it
	 * costs to process regardless of how little we uploaded. */
	turn->history_msgs = msgs_in_history;
	turn->ctx_bytes = turn_ctx_bytes != 0 ? turn_ctx_bytes : strlen(body);
	body = NULL;

	clm_debug("posting body: %s", turn->body);

	llm_dispatch(agent, turn);
}

/*
 * Reach into a parsed completion response and return choices[0].message,
 * or NULL. The returned object is borrowed from parsed.
 */
static cJSON *
response_message(cJSON *parsed)
{
	cJSON *choices, *choice0, *message;

	choices = cJSON_GetObjectItemCaseSensitive(parsed, "choices");
	if (choices == NULL || !cJSON_IsArray(choices))
		return NULL;
	choice0 = cJSON_GetArrayItem(choices, 0);
	if (choice0 == NULL)
		return NULL;
	message = cJSON_GetObjectItemCaseSensitive(choice0, "message");
	if (message == NULL)
		return NULL;
	return message;
}

void
clm_agent_tools_done(struct clm_agent *agent, int status)
{
	if (agent->cancelling) { /* Escape hit while tools were running */
		agent->cancelling = false;
		/* A cancel is not an error: land clean and submittable. */
		agent->state = CLM_STATE_COMPLETE;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -ECANCELED);
		return;
	}

	if (status < 0) {
		clm_agent_set_error(agent, "tool execution failed");
		agent->state = CLM_STATE_ERROR;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, status);
		return;
	}

	/* A model that keeps trying calls a hook blocks needs a person. */
	if (agent->gate_denials >= CLM_GATE_DENY_LIMIT) {
		char msg[96];

		(void)snprintf(msg, sizeof(msg),
		    "stopped: a hook blocked %u tool calls in this turn",
		    agent->gate_denials);
		clm_agent_set_error(agent, msg);
		agent->state = CLM_STATE_ERROR;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -EPERM);
		return;
	}

	if (agent->max_iterations > 0 &&
	    ++agent->iteration >= agent->max_iterations) {
		/* The caller set the limit: the turn ends, but not in error. */
		agent->state = CLM_STATE_COMPLETE;
		if (agent->cb_on_state)
			agent->cb_on_state(agent->state, agent->cb_user);
		agent_turn_done(agent, -E2BIG);
		return;
	}

	/*
	 * Mid-chain autocompact: a single turn can chain many tool-calling
	 * round-trips (tool result -> next LLM call -> more tool calls ->
	 * ...) before the conversational turn actually ends, so checking the
	 * threshold only once at full-turn completion (as tui.c's own
	 * end-of-turn check does) can let usage overshoot badly during a
	 * long chain. This is the safe place to catch that early: a tool
	 * batch just finished and the next LLM call hasn't started yet, so
	 * nothing is in flight for clm_agent_compact() to conflict with.
	 *
	 * clm_agent_compact() itself refuses to run while state is THINKING
	 * or CALLING_TOOL (see its own busy check) -- land on COMPLETE first,
	 * same as the cancel path above does, so it's willing to proceed.
	 * compact_success_cb/compact_error_cb check compact_resume_chain and,
	 * because it's set here, will call clm_agent_start_turn() directly
	 * on completion instead of firing cb_on_turn_done -- this is NOT a
	 * real turn ending, just a pause to shrink history, so a --forever
	 * caller must not see it as one (it would otherwise submit a fresh
	 * prompt on top of an unfinished tool chain).
	 */
	if (clm_agent_over_autocompact_threshold(agent)) {
		agent->state = CLM_STATE_COMPLETE;
		agent->compact_resume_chain = true;
		if (clm_agent_compact(agent) == 0) {
			agent->mid_chain_compact_started = true;
			agent->ctx_used = 0; /* stale pre-compaction reading;
			                      * see emit_usage() for when a
			                      * real one replaces it */
			if (agent->cb_on_state)
				agent->cb_on_state(
				    agent->state, agent->cb_user);
			return;
		}
		/* Compact declined to start (shouldn't happen: state was
		 * just set to COMPLETE) or hit an immediate local failure --
		 * clear the flag and fall through to continue the chain
		 * without having shrunk anything, same as tui.c's own
		 * "not fatal, just try again next turn" handling. */
		agent->compact_resume_chain = false;
	}

	agent->state = CLM_STATE_THINKING;
	if (agent->cb_on_state)
		agent->cb_on_state(agent->state, agent->cb_user);

	clm_agent_start_turn(agent);
}
