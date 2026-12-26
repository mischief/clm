// SPDX-License-Identifier: ISC
#include <errno.h>
#include <fnmatch.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include "clm/tools.h"
#include "clm/internal.h"
#include "clm/log.h"
#include "clm/cleanup.h"
#include "fileio.h"
#include "useful.h"
#include "banned.h"

#define CLM_TOOL_OUTPUT_CAP_DEFAULT (16 * 1024) /* bytes returned to model */
#define CLM_TOOL_OUTPUT_CAP_MAX (60 * 1024) /* below the 64 KiB message cap */
#define CLM_TOOL_TIMEOUT_MAX_MS 600000u     /* 10 minutes */
#define CLM_READ_DEFAULT_LIMIT 200          /* lines */
/* Larger images are refused, not scaled: clm has no image decoder. The
 * Anthropic API takes about 5 MB per image. */
#define CLM_IMAGE_MAX_BYTES ((size_t)5 * 1024 * 1024)
/* Audio goes inline as base64, a third larger. 20 MiB is about two minutes
 * of CD-quality WAV. Use MP3 or FLAC for longer clips. */
#define CLM_AUDIO_MAX_BYTES ((size_t)20 * 1024 * 1024)

/*
 * One in-flight tool call. Owned by its batch. Completed exactly once via
 * clm_tool_complete/clm_tool_fail (or the timeout path), which records a tool
 * result into history and decrements the batch's pending count.
 */
struct clm_tool_invocation;

/* Opaque to the frontend; references the parked invocation it authorizes. */
struct clm_permission_req {
	struct clm_tool_invocation *inv;
};

/* A call waiting on one pre_tool hook. inv is NULL once the call is gone. */
struct clm_tool_gate {
	struct clm_tool_invocation *inv;
};

static void run_invoke(struct clm_tool_invocation *inv);
static void gate_run(struct clm_tool_invocation *inv);

struct clm_tool_invocation {
	struct clm_tool_batch *batch;
	const struct clm_tool *def; /* resolved tool, or NULL if unknown */
	char *id;
	char *name;
	char *args; /* raw JSON args string */

	size_t output_cap;   /* effective for this call */
	uint64_t timeout_ms; /* effective for this call */

	struct clm_timer *timer; /* per-call timeout, via host; NULL if none */
	bool timed_out;
	bool completed;

	void (*cancel)(struct clm_tool_invocation *, void *);
	void *cancel_user;

	/* Permission gate: while awaiting a decision the invocation is parked
	 *	 * (on_permission fired, invoke deferred). perm_req is the
	 * opaque handle
	 *	 * that the frontend answers against; it points back to this
	 * invocation. */
	bool awaiting_perm;
	struct clm_permission_req perm_req;

	/* pre_tool hooks: the one waiting now, the next to run, and whether
	 * one asked for the permission gate, and why. */
	struct clm_tool_gate *gate;
	size_t gate_next;
	bool force_ask;
	char *ask_reason;

	/* Rate-limit deferral: when the token bucket is empty, the invocation
	 *	 * is parked on rl_timer and dispatched when tokens refill. */
	struct clm_timer *rl_timer;
};

/* A batch of tool calls dispatched together for one assistant message. */
struct clm_tool_batch {
	struct clm_agent *agent;
	struct clm_tool_invocation *inv;
	size_t n;
	size_t pending; /* outstanding completions + a dispatch hold */
	size_t done;    /* completed calls, for progress reporting */
	int status;     /* first hard error encountered, else 0 */

	/* Set by clm_tools_detach() when the owning agent is torn down while
	 * this batch still has invocations genuinely in flight. Once set,
	 * `agent` is a dead pointer: nothing on the completion path may read
	 * through it. See inv_finalize(). */
	bool detached;
};

/* ------------------------------------------------------------------ */
/* Argument helpers                                                    */
/* ------------------------------------------------------------------ */

static char *
arg_string(cJSON *args, const char *key)
{
	cJSON *v = NULL;
	if (!(v = cJSON_GetObjectItemCaseSensitive(args, key)))
		return NULL;
	if (!cJSON_IsString(v))
		return NULL;
	return strdup(v->valuestring);
}

/*
 * Expand a leading "~/" to "$HOME/". Always returns a new allocation
 * (caller frees). Returns strdup(path) if no expansion needed.
 */
static char *
expand_tilde(const char *path)
{
	const char *home;
	size_t hlen, plen;
	char *out;

	if (path == NULL)
		return NULL;
	if (path[0] != '~' || path[1] != '/')
		return strdup(path);
	home = getenv("HOME");
	if (home == NULL || home[0] == '\0')
		return strdup(path);
	hlen = strlen(home);
	plen = strlen(path + 1); /* includes the '/' */
	out = malloc(hlen + plen + 1);
	if (out == NULL)
		return strdup(path);
	memcpy(out, home, hlen);
	memcpy(out + hlen, path + 1, plen + 1); /* copy '/' + rest + NUL */
	return out;
}

static int
arg_int(cJSON *args, const char *key, int dflt)
{
	cJSON *v = NULL;
	if (!(v = cJSON_GetObjectItemCaseSensitive(args, key)))
		return dflt;
	if (!cJSON_IsNumber(v))
		return dflt;
	return (int)v->valuedouble;
}

/* ------------------------------------------------------------------ */
/* Registration                                                        */
/* ------------------------------------------------------------------ */

/*
 * A "removed" node is a zombie kept alive only until its last invocation
 * finishes (see the struct clm_tool comment in clm/tools.h); it must never be
 * resolved again, so lookups skip it.
 */
static const struct clm_tool *
find_tool(const struct clm_agent *agent, const char *name)
{
	const struct clm_tool *t;
	TAILQ_FOREACH(t, &agent->tools, entries)
	{
		if (!t->removed && strcmp(t->name, name) == 0)
			return t;
	}
	return NULL;
}

int
clm_tool_add(struct clm_agent *agent, const struct clm_tool_def *def)
{
	struct clm_tool *t;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(def != NULL, -EINVAL);
	ASSERT_RETURN(def->name != NULL, -EINVAL);
	ASSERT_RETURN(def->invoke != NULL, -EINVAL);

	if (find_tool(agent, def->name) != NULL)
		return -EEXIST;

	t = calloc(1, sizeof(*t));
	if (t == NULL)
		return -ENOMEM;

	t->name = strdup(def->name);
	t->description = def->description ? strdup(def->description) : NULL;
	t->params_schema =
	    def->params_schema ? strdup(def->params_schema) : NULL;
	if (t->name == NULL ||
	    (def->description != NULL && t->description == NULL) ||
	    (def->params_schema != NULL && t->params_schema == NULL)) {
		free(t->name);
		free(t->description);
		free(t->params_schema);
		free(t);
		return -ENOMEM;
	}
	t->invoke = def->invoke;
	t->detach = def->detach;
	t->user = def->user;
	t->output_cap = def->output_cap;
	t->timeout_ms = def->timeout_ms;
	t->flags = def->flags;

	TAILQ_INSERT_TAIL(&agent->tools, t, entries);
	agent->tool_count++;
	return 0;
}

static void
tool_detach(struct clm_tool *t)
{
	if (t->detach == NULL)
		return;
	t->detach(t->user);
	t->detach = NULL;
}

/* Free a node's owned strings and itself. Does not unlink or touch pending
 * invocations; callers must already know it is safe (unlinked + inflight==0,
 * or agent teardown). */
static void
tool_node_free(struct clm_tool *t)
{
	tool_detach(t);
	free(t->name);
	free(t->description);
	free(t->params_schema);
	free(t);
}

int
clm_tool_remove(struct clm_agent *agent, const char *name)
{
	struct clm_tool *t;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(name != NULL, -EINVAL);

	TAILQ_FOREACH(t, &agent->tools, entries)
	{
		if (t->removed || strcmp(t->name, name) != 0)
			continue;
		tool_detach(t);
		TAILQ_REMOVE(&agent->tools, t, entries);
		agent->tool_count--;
		if (t->inflight == 0)
			tool_node_free(t);
		else
			t->removed =
			    true; /* freed once the last invocation finalizes */
		return 0;
	}
	return -ENOENT;
}

void
clm_tools_free_registry(struct clm_tool_list *tools)
{
	struct clm_tool *t, *tmp;
	if (tools == NULL)
		return;
	t = TAILQ_FIRST(tools);
	while (t != NULL) {
		tmp = TAILQ_NEXT(t, entries);
		TAILQ_REMOVE(tools, t, entries);
		tool_node_free(t);
		t = tmp;
	}
}

/* ------------------------------------------------------------------ */
/* Schema construction                                                 */
/* ------------------------------------------------------------------ */

static cJSON *
int_prop(const char *desc)
{
	cJSON *obj = cJSON_CreateObject();
	if (obj == NULL)
		return NULL;
	cJSON_AddItemToObject(obj, "type", cJSON_CreateString("integer"));
	cJSON_AddItemToObject(obj, "description", cJSON_CreateString(desc));
	return obj;
}

static void
inject_prop(cJSON *props, const char *name, const char *desc)
{
	cJSON *exist = cJSON_GetObjectItemCaseSensitive(props, name);
	if (exist != NULL) {
		clm_debug(
		    "schema: skip reserved param '%s' (tool defines it)", name);
		return;
	}
	cJSON *p = int_prop(desc);
	if (p != NULL)
		cJSON_AddItemToObject(props, name, p);
}

static cJSON *
tool_schema(const struct clm_tool *t)
{
	cJSON *tool = cJSON_CreateObject();
	cJSON *func, *params, *props;

	if (tool == NULL)
		return NULL;

	cJSON_AddItemToObject(tool, "type", cJSON_CreateString("function"));

	func = cJSON_CreateObject();
	if (func == NULL) {
		cJSON_Delete(tool);
		return NULL;
	}
	cJSON_AddItemToObject(tool, "function", func);

	cJSON_AddItemToObject(func, "name", cJSON_CreateString(t->name));
	cJSON_AddItemToObject(func, "description",
	    cJSON_CreateString(t->description ? t->description : ""));

	/* Parse the tool's parameters schema, or synthesize an empty object. */
	params = t->params_schema ? cJSON_Parse(t->params_schema) : NULL;
	if (params == NULL || cJSON_GetObjectItem(params, "type") == NULL) {
		if (params != NULL)
			cJSON_Delete(params);
		params = cJSON_CreateObject();
		if (params == NULL) {
			cJSON_Delete(tool);
			return NULL;
		}
	}
	cJSON_AddItemToObject(func, "parameters", params);

	if (cJSON_GetObjectItemCaseSensitive(params, "type") == NULL)
		cJSON_AddItemToObject(
		    params, "type", cJSON_CreateString("object"));

	props = cJSON_GetObjectItemCaseSensitive(params, "properties");
	if (props == NULL) {
		props = cJSON_CreateObject();
		if (props == NULL) {
			cJSON_Delete(tool);
			return NULL;
		}
		cJSON_AddItemToObject(params, "properties", props);
	}

	if (t->flags & CLM_TOOL_TIMEOUT_OVERRIDABLE)
		inject_prop(props, "timeout_ms",
		    "optional: max milliseconds before this call is aborted");
	if (t->flags & CLM_TOOL_OUTPUT_CAP_OVERRIDABLE)
		inject_prop(props, "output_cap",
		    "optional: max bytes of output to return");

	return tool;
}

cJSON *
clm_tools_build_schema(const struct clm_agent *agent)
{
	cJSON *arr = cJSON_CreateArray();
	const struct clm_tool *t;
	int vision, audio;

	if (agent == NULL)
		return NULL;

	if (arr == NULL)
		return NULL;
	/* The capabilities fixed at the model's first request, so the list
	 * stays the same while the probes learn more. */
	vision = agent->caps_frozen ? agent->schema_vision : agent->vision;
	audio = agent->caps_frozen ? agent->schema_audio : agent->audio;

	TAILQ_FOREACH(t, &agent->tools, entries)
	{
		if (t->removed || (t->flags & CLM_TOOL_HIDDEN))
			continue;
		if ((t->flags & CLM_TOOL_VISION) && vision <= 0)
			continue;
		if ((t->flags & CLM_TOOL_AUDIO) && audio <= 0)
			continue;
		cJSON *sch = tool_schema(t);
		if (sch != NULL)
			cJSON_AddItemToArray(arr, sch); /* steals reference */
	}

	return arr;
}

/* ------------------------------------------------------------------ */
/* Invocation accessors                                                */
/* ------------------------------------------------------------------ */

const char *
clm_tool_invocation_name(const struct clm_tool_invocation *inv)
{
	return inv ? inv->name : NULL;
}

const char *
clm_tool_invocation_args(const struct clm_tool_invocation *inv)
{
	return inv ? inv->args : NULL;
}

void *
clm_tool_invocation_loop(const struct clm_tool_invocation *inv)
{
	struct clm_host *host = inv ? inv->batch->agent->host : NULL;
	return host ? host->native_loop : NULL;
}

const char *
clm_permission_req_name(const struct clm_permission_req *req)
{
	return (req && req->inv) ? req->inv->name : NULL;
}

const char *
clm_permission_req_args(const struct clm_permission_req *req)
{
	return (req && req->inv) ? req->inv->args : NULL;
}

const char *
clm_permission_req_reason(const struct clm_permission_req *req)
{
	if (req == NULL || req->inv == NULL || !req->inv->force_ask)
		return NULL;
	return req->inv->ask_reason != NULL ? req->inv->ask_reason
	                                    : "a hook asked for approval";
}

const char *
clm_tool_gate_name(const struct clm_tool_gate *gate)
{
	return gate != NULL && gate->inv != NULL ? gate->inv->name : NULL;
}

const char *
clm_tool_gate_args(const struct clm_tool_gate *gate)
{
	return gate != NULL && gate->inv != NULL ? gate->inv->args : NULL;
}

int
clm_tool_gate_respond(struct clm_tool_gate *gate, enum clm_gate_verdict verdict,
    const char *reason, const char *args)
{
	struct clm_tool_invocation *inv;

	ASSERT_RETURN(gate != NULL, -EINVAL);
	inv = gate->inv;
	free(gate);
	if (inv == NULL)
		return 0; /* the call was cancelled or its agent freed */
	inv->gate = NULL;

	if (args != NULL) {
		char *copy = strdup(args);

		if (copy == NULL) {
			clm_tool_fail(inv, "out of memory");
			return -ENOMEM;
		}
		free(inv->args);
		inv->args = copy;
	}

	switch (verdict) {
	case CLM_GATE_DENY: {
		char msg[512];

		(void)snprintf(msg, sizeof(msg), "denied by hook: %s",
		    reason != NULL ? reason : "no reason given");
		inv->batch->agent->gate_denials++;
		clm_tool_fail(inv, msg);
		return 0;
	}
	case CLM_GATE_ASK:
		inv->force_ask = true;
		if (reason != NULL && inv->ask_reason == NULL)
			inv->ask_reason = strdup(reason);
		break;
	case CLM_GATE_PASS: {
		struct clm_agent *agent = inv->batch->agent;
		char msg[512];

		if (reason == NULL || agent->cb_on_notice == NULL)
			break;
		(void)snprintf(msg, sizeof(msg), "allowed by hook: %s", reason);
		agent->cb_on_notice(msg, agent->cb_user);
		break;
	}
	}
	gate_run(inv);
	return 0;
}

const char *
clm_permission_req_schema(const struct clm_permission_req *req)
{
	if (req == NULL || req->inv == NULL || req->inv->def == NULL)
		return NULL;
	return req->inv->def->params_schema;
}

/* Mutable lookup of a registered tool by name (for recording decisions). */
static struct clm_tool *
find_tool_mut(struct clm_agent *agent, const char *name)
{
	struct clm_tool *t;
	TAILQ_FOREACH(t, &agent->tools, entries)
	{
		if (!t->removed && strcmp(t->name, name) == 0)
			return t;
	}
	return NULL;
}

int
clm_tool_permission_respond(struct clm_agent *agent,
    const struct clm_permission_req *req, enum clm_permission_decision decision)
{
	struct clm_tool_invocation *inv;
	bool allow;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(req != NULL && req->inv != NULL, -EINVAL);

	inv = req->inv;
	if (!inv->awaiting_perm)
		return -EINVAL; /* already answered, or not parked */
	inv->awaiting_perm = false;

	allow = (decision == CLM_PERM_ALLOW_ONCE ||
	    decision == CLM_PERM_ALLOW_ALWAYS);

	/* Remember _ALWAYS decisions for the rest of the session, per tool. */
	if (decision == CLM_PERM_ALLOW_ALWAYS ||
	    decision == CLM_PERM_DENY_ALWAYS) {
		struct clm_tool *t = find_tool_mut(agent, inv->name);
		if (t != NULL) {
			t->remembered = true;
			t->remember_allow = allow;
		}
	}

	if (allow)
		run_invoke(inv);
	else
		clm_tool_fail(inv, "denied by user");
	return 0;
}

size_t
clm_tool_invocation_output_cap(const struct clm_tool_invocation *inv)
{
	return inv ? inv->output_cap : 0;
}

uint64_t
clm_tool_invocation_timeout_ms(const struct clm_tool_invocation *inv)
{
	return inv ? inv->timeout_ms : 0;
}

void
clm_tool_invocation_set_cancel(struct clm_tool_invocation *inv,
    void (*cancel)(struct clm_tool_invocation *, void *), void *user)
{
	if (inv == NULL)
		return;
	inv->cancel = cancel;
	inv->cancel_user = user;
}

/* ------------------------------------------------------------------ */
/* Batch teardown                                                      */
/* ------------------------------------------------------------------ */

static void
batch_really_free(struct clm_tool_batch *batch)
{
	size_t i;
	for (i = 0; i < batch->n; i++) {
		free(batch->inv[i].id);
		free(batch->inv[i].name);
		free(batch->inv[i].args);
		free(batch->inv[i].ask_reason);
	}
	free(batch->inv);
	free(batch);
}

static void
batch_finalize(struct clm_tool_batch *batch)
{
	struct clm_agent *agent = batch->agent;
	int status = batch->status;
	size_t i;

	if (agent->active_batch == batch)
		agent->active_batch = NULL;

	/* Advance the turn (or end it on error). This may start a new,
	 * independent batch asynchronously; this one is torn down below. */
	clm_agent_tools_done(agent, status);

	/* Release any live timers. The host owns the timer memory (freed on its
	 * own schedule), so the batch itself can be freed synchronously -- no
	 * embedded handles to close first. */
	for (i = 0; i < batch->n; i++) {
		if (batch->inv[i].timer != NULL) {
			agent->host->timer_cancel(batch->inv[i].timer);
			batch->inv[i].timer = NULL;
		}
		if (batch->inv[i].rl_timer != NULL) {
			agent->host->timer_cancel(batch->inv[i].rl_timer);
			batch->inv[i].rl_timer = NULL;
		}
	}
	batch_really_free(batch);
}

/* ------------------------------------------------------------------ */
/* Completion                                                          */
/* ------------------------------------------------------------------ */

/*
 * Scan data[0..len) for the first byte that can't be part of well-formed
 * UTF-8 text -- an embedded NUL, a stray continuation byte, a truncated
 * multi-byte sequence, or 0xF8-0xFF. Returns that byte's offset, or len if
 * the whole buffer is clean text. No dependency (e.g. libutf8proc) needed:
 * this is a deliberately narrow validity check, not full Unicode handling --
 * it never decodes code points or checks for overlong encodings, it only
 * asks "is this plausibly text a chat API can carry as a JSON string."
 */
static size_t
find_binary_offset(const uint8_t *data, size_t len)
{
	size_t i = 0;

	while (i < len) {
		uint8_t b = data[i];
		size_t need;

		if (b == 0)
			return i;
		if (b < 0x80) {
			i++;
			continue;
		} else if ((b & 0xE0) == 0xC0) {
			need = 1;
		} else if ((b & 0xF0) == 0xE0) {
			need = 2;
		} else if ((b & 0xF8) == 0xF0) {
			need = 3;
		} else {
			return i; /* stray continuation byte or 0xF8-0xFF */
		}

		if (i + need >= len)
			return i; /* truncated sequence at end of buffer */
		for (size_t k = 1; k <= need; k++) {
			if ((data[i + k] & 0xC0) != 0x80)
				return i;
		}
		i += need + 1;
	}
	return len;
}

/*
 * Token estimates without a tokenizer, in twelfths of a token. A word is a
 * run of bytes between spaces. Digits cost about a token each, a long run
 * with no spaces (base64, hex, minified JSON) about 1.5 bytes a token, and
 * prose and code about 4 bytes a token.
 */
static bool
is_space(uint8_t b)
{
	return b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\v' ||
	    b == '\f';
}

static size_t
byte_cost(uint8_t b, size_t wordlen)
{
	if (b >= '0' && b <= '9')
		return 12;
	if (wordlen >= 32)
		return 8;
	if (b >= 0x80)
		return 5;
	if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z'))
		return 3;
	return 6;
}

static size_t
word_cost(const uint8_t *w, size_t n)
{
	size_t c = 3;

	for (size_t i = 0; i < n; i++)
		c += byte_cost(w[i], n);
	return c;
}

static size_t
est_tokens(const uint8_t *d, size_t len)
{
	size_t i = 0, c = 0;

	while (i < len) {
		size_t j;

		while (i < len && is_space(d[i]))
			i++;
		j = i;
		while (j < len && !is_space(d[j]))
			j++;
		if (j > i)
			c += word_cost(d + i, j - i);
		i = j;
	}
	return (c + 11) / 12;
}

/* Back up off to the first byte of a UTF-8 sequence. */
static size_t
utf8_floor(const uint8_t *d, size_t len, size_t off)
{
	while (off > 0 && off < len && (d[off] & 0xC0) == 0x80)
		off--;
	return off;
}

/*
 * Length of the longest head of d within budget (twelfths) and maxbytes.
 * It ends after a newline when one lies in its second half. A word longer
 * than the budget is cut inside, at a character boundary.
 */
static size_t
fit_head(const uint8_t *d, size_t len, size_t budget, size_t maxbytes)
{
	size_t i = 0, cost = 0, end;

	while (i < len) {
		size_t j = i, k, c;

		while (j < len && is_space(d[j]))
			j++;
		k = j;
		while (k < len && !is_space(d[k]))
			k++;
		c = word_cost(d + j, k - j);
		if (k > maxbytes || cost + c > budget) {
			if (i == 0) { /* one word fills the budget */
				size_t wl = k - j;

				end = j;
				cost += 3;
				while (end < k && end < maxbytes &&
				    cost + byte_cost(d[end], wl) <= budget)
					cost += byte_cost(d[end++], wl);
				return utf8_floor(d, len, end);
			}
			break;
		}
		cost += c;
		i = k;
	}
	end = i;
	for (size_t p = end; p > end / 2; p--) {
		if (d[p - 1] == '\n')
			return p;
	}
	return end;
}

/* Start of the longest tail of d within budget and maxbytes: the mirror of
 * fit_head. It starts after a newline when one lies in its first half. */
static size_t
fit_tail(const uint8_t *d, size_t len, size_t budget, size_t maxbytes)
{
	size_t i = len, cost = 0, start;

	while (i > 0) {
		size_t j = i, k, c;

		while (j > 0 && is_space(d[j - 1]))
			j--;
		k = j;
		while (k > 0 && !is_space(d[k - 1]))
			k--;
		c = word_cost(d + k, j - k);
		if (len - k > maxbytes || cost + c > budget) {
			if (i == len) { /* one word fills the budget */
				size_t wl = j - k;

				start = j;
				cost += 3;
				while (start > k && len - start < maxbytes &&
				    cost + byte_cost(d[start - 1], wl) <=
				        budget)
					cost += byte_cost(d[--start], wl);
				while (start > k && (d[start] & 0xC0) == 0x80)
					start--; /* keep the whole character */
				return start;
			}
			break;
		}
		cost += c;
		i = k;
	}
	start = i;
	for (size_t p = start; p < start + (len - start) / 2; p++) {
		if (d[p] == '\n')
			return p + 1;
	}
	return start;
}

static size_t
count_nl(const uint8_t *d, size_t len)
{
	size_t n = 0;

	for (size_t i = 0; i < len; i++)
		n += d[i] == '\n';
	return n;
}

static size_t
count_lines(const uint8_t *d, size_t len)
{
	return count_nl(d, len) + (len > 0 && d[len - 1] != '\n');
}

/* Copy data for the model. Output over cap bytes or its token budget keeps
 * a head and a tail with a marker line between; the spool gets all of it
 * first. NUL bytes survive. The copy is NUL-terminated one byte past
 * *out_len. NULL on OOM. */
static uint8_t *
cut_output(struct clm_agent *agent, const struct clm_tool_invocation *inv,
    const uint8_t *data, size_t len, size_t *out_len)
{
	size_t cap = inv->output_cap;
	size_t tok_cap, total, budget, head, tail;
	size_t first, last, lines, left;
	char where[64];
	char path[512] = "";
	char marker[1024];
	uint8_t *out;
	int m;

	if (data == NULL)
		len = 0;
	/* cap bytes of prose is about cap / 4 tokens; digits cost more. */
	tok_cap = cap / 4 > 0 ? cap / 4 : 1;
	total = est_tokens(data, len);
	if (len <= cap && total <= tok_cap) {
		out = malloc(len + 1);
		if (out == NULL)
			return NULL;
		if (len > 0)
			memcpy(out, data, len);
		out[len] = '\0';
		*out_len = len;
		return out;
	}

	if (agent->spool == NULL ||
	    agent->spool(inv->id, inv->name, data, len, path, sizeof(path),
	        agent->spool_user) != 0)
		path[0] = '\0';

	/* Leave room for the marker; two thirds to the head. */
	budget = (tok_cap > 128 ? tok_cap - 128 : tok_cap / 2) * 12;
	cap = cap > sizeof(marker) ? cap - sizeof(marker) : cap / 2;
	head = fit_head(data, len, budget * 2 / 3, cap * 2 / 3);
	tail = fit_tail(data + head, len - head, budget - budget * 2 / 3,
	    cap - cap * 2 / 3);
	tail += head;
	/* The left-out bytes run from line first to line last. */
	lines = count_lines(data, len);
	first = count_nl(data, head) + 1;
	last = tail > head ? count_nl(data, tail - 1) + 1 : first;
	if (first == last)
		(void)snprintf(where, sizeof(where), "inside line %zu", first);
	else
		(void)snprintf(
		    where, sizeof(where), "lines %zu-%zu", first, last);
	left = est_tokens(data + head, tail - head);
	m = snprintf(marker, sizeof(marker),
	    "%s[output cut: about %zu of %zu tokens left out, %s of %zu, "
	    "%zu bytes in all. %s%s%s]\n",
	    head > 0 && data[head - 1] != '\n' ? "\n" : "", left, total, where,
	    lines, len,
	    path[0] ? "Full output: " : "The full output was not saved.", path,
	    path[0] ? "; read parts of it with read_file offset and limit, "
	              "or grep it."
	            : "");
	if (m < 0)
		m = 0;
	if ((size_t)m >= sizeof(marker))
		m = sizeof(marker) - 1;
	out = malloc(head + (size_t)m + (len - tail) + 1);
	if (out == NULL)
		return NULL;
	if (head > 0)
		memcpy(out, data, head);
	memcpy(out + head, marker, (size_t)m);
	if (len > tail)
		memcpy(out + head + m, data + tail, len - tail);
	*out_len = head + (size_t)m + (len - tail);
	out[*out_len] = '\0';
	return out;
}

static char *
fail_wrap(const char *msg)
{
	const char *m = msg ? msg : "";
	size_t n = strlen(m) + sizeof("[tool failed: ]");
	char *s = malloc(n);
	if (s != NULL)
		(void)snprintf(s, n, "[tool failed: %s]", m);
	return s;
}

/*
 * Agent policy check for clm_history_supersede_tool(): does this tool's
 * output go stale the moment a newer one exists? Driven by the config's
 * volatile_tools fnmatch(3) patterns (see clm_cfg), not by the tool definition
 * -- volatility is a property of how an agent uses a tool (a map snapshot in a
 * game loop) rather than of the tool itself.
 */
static bool
tool_is_volatile(const struct clm_agent *agent, const char *name)
{
	const char *const *pat;

	if (agent->volatile_tools == NULL || name == NULL)
		return false;
	for (pat = agent->volatile_tools; *pat != NULL; pat++) {
		if (fnmatch(*pat, name, 0) == 0)
			return true;
	}
	return false;
}

static void
inv_finalize(struct clm_tool_invocation *inv, const uint8_t *content,
    size_t content_len, enum clm_tool_outcome outcome,
    const struct clm_attachment *att)
{
	struct clm_tool_batch *batch = inv->batch;
	struct clm_agent *agent = batch->agent;
	autofree uint8_t *clamped = NULL;
	const uint8_t *out;
	size_t out_len;

	inv->completed = true;

	if (batch->detached) {
		/* The owning agent was freed while this invocation (a shell/bg
		 * child process, most likely) was still running -- see
		 * clm_tools_detach(). Its tool registry, history, and
		 * callbacks are all gone with it, so there is nothing left to
		 * record; just retire this invocation and, once the whole
		 * batch has drained, free it. */
		if (batch->pending > 0)
			batch->pending--;
		if (batch->pending == 0)
			batch_really_free(batch);
		return;
	}

	if (inv->timer != NULL) {
		agent->host->timer_cancel(inv->timer);
		inv->timer = NULL;
	}

	/* Release this invocation's pin on its tool node; if clm_tool_remove
	 *	 * already unlinked it (removed) and we were the last one
	 * holding it
	 *	 * alive, free it now. See struct clm_tool in clm/tools.h. */
	if (inv->def != NULL) {
		struct clm_tool *t = (struct clm_tool *)inv->def;
		t->inflight--;
		if (t->removed && t->inflight == 0)
			tool_node_free(t);
	}

	char binary_warning[96];
	const uint8_t *effective = content;
	size_t effective_len = content_len;
	size_t bin_off = find_binary_offset(content, content_len);
	if (bin_off < content_len) {
		int n = snprintf(binary_warning, sizeof(binary_warning),
		    "[tool output contained binary data at byte offset %zu "
		    "of %zu; not displayed]",
		    bin_off, content_len);
		effective = (const uint8_t *)binary_warning;
		effective_len = n > 0 ? (size_t)n : 0;
		if (effective_len > sizeof(binary_warning))
			effective_len =
			    sizeof(binary_warning); /* snprintf truncated */
	}

	clamped = cut_output(agent, inv, effective, effective_len, &out_len);
	if (clamped != NULL) {
		/* A tool captures bytes, not a rendered screen, so escape
		 * sequences and overstrike arrive literally (nroff bolds with
		 * "c\bc"). Neither means anything to a model, and a frontend
		 * that echoes them hands the terminal control of itself. */
		out_len = clm_clean_text(clamped, out_len);
		clamped[out_len] = '\0';
		out = clamped;
	} else {
		out = effective ? effective : (const uint8_t *)"";
		out_len = effective ? effective_len : 0;
	}

	if (agent->cb_on_tool_result)
		agent->cb_on_tool_result(
		    inv->name, (const char *)out, outcome, agent->cb_user);

	/*
	 * Stub prior results of a volatile tool before recording the fresh
	 * one, so the serialized history carries exactly one live snapshot
	 * per such tool. The stub text must be deterministic: identical
	 * bytes across turns keep the already-stubbed prefix stable for
	 * backend prompt caching.
	 */
	if (tool_is_volatile(agent, inv->name)) {
		char stub[128];
		(void)snprintf(
		    stub, sizeof(stub), "[superseded by newer %s]", inv->name);
		if (clm_history_supersede_tool(
		        &agent->history, inv->name, stub) > 0)
			clm_agent_chain_reset(agent);
	}

	{
		struct clm_message *m = clm_history_add_tool_result(
		    &agent->history, inv->id, inv->name, (const char *)out,
		    out_len, agent->compressor);
		if (m != NULL && att != NULL &&
		    clm_message_add_attachment(
		        m, att->media_type, att->data, att->len) < 0)
			m = NULL;
		if (m == NULL)
			batch->status = -ENOMEM;
		else
			clm_agent_emit_message(agent, m);
	}

	batch->done++;
	if (agent->cb_on_tool_batch)
		agent->cb_on_tool_batch(batch->done, batch->n, agent->cb_user);

	if (batch->pending > 0)
		batch->pending--;
	if (batch->pending == 0)
		batch_finalize(batch);
}

static void
finalize_timeout(struct clm_tool_invocation *inv)
{
	char buf[80];
	(void)snprintf(buf, sizeof(buf),
	    "[tool failed: timed out after %llu ms]",
	    (unsigned long long)inv->timeout_ms);
	inv_finalize(
	    inv, (const uint8_t *)buf, strlen(buf), CLM_TOOL_TIMEDOUT, NULL);
}

void
clm_tool_complete_buf(struct clm_tool_invocation *inv, struct clm_buffer buf)
{
	if (inv == NULL || inv->completed)
		return;
	clm_debug("[result] %s -> %.*s", inv->name,
	    (int)(buf.len > 150 ? 150 : buf.len),
	    buf.data ? (const char *)buf.data : "");
	if (inv->timed_out) {
		finalize_timeout(inv);
		return;
	}
	inv_finalize(inv, buf.data, buf.len, CLM_TOOL_OK, NULL);
}

void
clm_tool_complete_image(struct clm_tool_invocation *inv, const char *text,
    const char *media_type, const uint8_t *data, size_t len)
{
	struct clm_attachment att;

	if (inv == NULL || inv->completed)
		return;
	if (media_type == NULL || data == NULL || len == 0) {
		clm_tool_fail(inv, "no image");
		return;
	}
	if (text == NULL)
		text = "";
	clm_debug("[result] %s -> %s (+%s, %zu bytes)", inv->name, text,
	    media_type, len);
	if (inv->timed_out) {
		finalize_timeout(inv);
		return;
	}
	/* Hand an image only to a model known to take one. The note keeps
	 * it from describing an image it never got. A detached batch has no
	 * agent left; inv_finalize only retires it. */
	if (!inv->batch->detached && inv->batch->agent->vision <= 0) {
		autofree char *note = NULL;

		if (asprintf(&note,
		        "%s\n[image omitted: the model is not known to take "
		        "images]",
		        text) < 0)
			note = NULL;
		inv_finalize(inv, (const uint8_t *)(note != NULL ? note : text),
		    strlen(note != NULL ? note : text), CLM_TOOL_OK, NULL);
		return;
	}
	att.media_type = (char *)media_type;
	att.data = (uint8_t *)data;
	att.len = len;
	inv_finalize(
	    inv, (const uint8_t *)text, strlen(text), CLM_TOOL_OK, &att);
}

void
clm_tool_complete_image_base64(struct clm_tool_invocation *inv,
    const char *text, const char *b64, size_t b64len)
{
	autofree uint8_t *img = NULL;
	autofree char *note = NULL;
	const char *mt = NULL, *why = NULL;
	size_t n = 0, cap = b64len / 4 * 3;

	if (inv == NULL || inv->completed)
		return;
	if (text == NULL)
		text = "";
	if (b64 == NULL || b64len == 0)
		why = "no data";
	else if (cap > CLM_IMAGE_MAX_BYTES)
		why = "too large";
	if (why == NULL) {
		img = malloc(cap);
		if (img == NULL)
			why = "out of memory";
	}
	if (why == NULL && clm_base64_decode(b64, b64len, img, &n) != 0)
		why = "bad base64";
	if (why == NULL && clm_image_sniff(img, n, &mt, NULL, NULL) != 0)
		why = "not a PNG, JPEG, GIF or WebP image";
	if (why == NULL) {
		clm_tool_complete_image(inv, text, mt, img, n);
		return;
	}
	if (asprintf(&note, "%s%s[image omitted: %s]", text,
	        *text != '\0' ? "\n" : "", why) < 0)
		note = NULL;
	clm_tool_complete(inv, note != NULL ? note : text);
}

void
clm_tool_complete_audio(struct clm_tool_invocation *inv, const char *text,
    const char *media_type, const uint8_t *data, size_t len)
{
	struct clm_attachment att;

	if (inv == NULL || inv->completed)
		return;
	if (clm_audio_format(media_type) == NULL || data == NULL || len == 0) {
		clm_tool_fail(inv, "no audio");
		return;
	}
	if (text == NULL)
		text = "";
	clm_debug("[result] %s -> %s (+%s, %zu bytes)", inv->name, text,
	    media_type, len);
	if (inv->timed_out) {
		finalize_timeout(inv);
		return;
	}
	/* Few models take audio, so it goes only to a model known to. */
	if (!inv->batch->detached && inv->batch->agent->audio <= 0) {
		autofree char *note = NULL;

		if (asprintf(&note,
		        "%s%s[audio omitted: the model is not known to take "
		        "audio]",
		        text, *text != '\0' ? "\n" : "") < 0)
			note = NULL;
		inv_finalize(inv, (const uint8_t *)(note != NULL ? note : text),
		    strlen(note != NULL ? note : text), CLM_TOOL_OK, NULL);
		return;
	}
	att.media_type = (char *)media_type;
	att.data = (uint8_t *)data;
	att.len = len;
	inv_finalize(
	    inv, (const uint8_t *)text, strlen(text), CLM_TOOL_OK, &att);
}

void
clm_tool_complete_audio_base64(struct clm_tool_invocation *inv,
    const char *text, const char *b64, size_t b64len)
{
	autofree uint8_t *buf = NULL;
	autofree char *note = NULL;
	const char *mt = NULL, *why = NULL;
	size_t n = 0, cap = b64len / 4 * 3;

	if (inv == NULL || inv->completed)
		return;
	if (text == NULL)
		text = "";
	if (b64 == NULL || b64len == 0)
		why = "no data";
	else if (cap > CLM_AUDIO_MAX_BYTES)
		why = "too large";
	if (why == NULL) {
		buf = malloc(cap);
		if (buf == NULL)
			why = "out of memory";
	}
	if (why == NULL && clm_base64_decode(b64, b64len, buf, &n) != 0)
		why = "bad base64";
	if (why == NULL && clm_audio_sniff(buf, n, &mt) != 0)
		why = "not WAV, MP3, FLAC, Ogg or AIFF audio";
	if (why == NULL) {
		clm_tool_complete_audio(inv, text, mt, buf, n);
		return;
	}
	if (asprintf(&note, "%s%s[audio omitted: %s]", text,
	        *text != '\0' ? "\n" : "", why) < 0)
		note = NULL;
	clm_tool_complete(inv, note != NULL ? note : text);
}

void
clm_tool_complete(struct clm_tool_invocation *inv, const char *content)
{
	struct clm_buffer buf;

	buf.data = (const uint8_t *)(content ? content : "");
	buf.len = content ? strlen(content) : 0;
	clm_tool_complete_buf(inv, buf);
}

void
clm_tool_fail(struct clm_tool_invocation *inv, const char *msg)
{
	autofree char *wrapped = NULL;

	if (inv == NULL || inv->completed)
		return;
	if (inv->timed_out) {
		finalize_timeout(inv);
		return;
	}
	wrapped = fail_wrap(msg);
	if (wrapped != NULL)
		inv_finalize(inv, (const uint8_t *)wrapped, strlen(wrapped),
		    CLM_TOOL_FAILED, NULL);
	else
		inv_finalize(inv, (const uint8_t *)"[tool failed]",
		    strlen("[tool failed]"), CLM_TOOL_FAILED, NULL);
}

static void
on_timeout(void *arg)
{
	struct clm_tool_invocation *inv = arg;

	if (inv->completed)
		return;
	inv->timed_out = true;

	if (inv->cancel != NULL) {
		/* Tool can abort its work; it will report completion, which the
		 * timed_out flag reroutes to a timeout result. */
		inv->cancel(inv, inv->cancel_user);
		return;
	}
	/* No way to cancel: abandon and report the timeout now. A later
	 * completion from the tool is ignored (completed flag). */
	finalize_timeout(inv);
}

/* ------------------------------------------------------------------ */
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

static void
inv_compute_limits(struct clm_tool_invocation *inv)
{
	const struct clm_tool *t = inv->def;
	size_t cap = (t != NULL && t->output_cap) ? t->output_cap
	                                          : CLM_TOOL_OUTPUT_CAP_DEFAULT;
	uint64_t to = t != NULL ? t->timeout_ms : 0;

	if (t != NULL && inv->args != NULL) {
		cJSON *a = cJSON_Parse(inv->args);
		cJSON *v;
		if (a != NULL && cJSON_IsObject(a)) {
			if ((t->flags & CLM_TOOL_OUTPUT_CAP_OVERRIDABLE) &&
			    (v = cJSON_GetObjectItemCaseSensitive(
			         a, "output_cap")) &&
			    cJSON_IsNumber(v)) {
				int64_t x = (int64_t)v->valuedouble;
				if (x > 0)
					cap = (size_t)x;
			}
			if ((t->flags & CLM_TOOL_TIMEOUT_OVERRIDABLE) &&
			    (v = cJSON_GetObjectItemCaseSensitive(
			         a, "timeout_ms")) &&
			    cJSON_IsNumber(v)) {
				int64_t x = (int64_t)v->valuedouble;
				if (x > 0)
					to = (uint64_t)x;
			}
		}
		cJSON_Delete(a);
	}

	if (cap > CLM_TOOL_OUTPUT_CAP_MAX)
		cap = CLM_TOOL_OUTPUT_CAP_MAX;
	if (to > CLM_TOOL_TIMEOUT_MAX_MS)
		to = CLM_TOOL_TIMEOUT_MAX_MS;
	inv->output_cap = cap;
	inv->timeout_ms = to;
}

/*
 * Actually invoke the resolved tool (past the permission gate). The timeout
 * clock starts here, not at dispatch: it bounds the tool's execution, not the
 * time a user spends deciding at the permission prompt.
 */
static void
run_invoke(struct clm_tool_invocation *inv)
{
	struct clm_tool_batch *batch = inv->batch;
	struct clm_agent *agent = batch->agent;

	/* Arm the per-call timeout if the host provides timers; otherwise the
	 *	 * tool simply runs without one (a blocking transport enforces
	 * its own). */
	if (inv->timeout_ms > 0 && inv->timer == NULL &&
	    agent->host->timer_set != NULL) {
		agent->host->timer_set(agent->host->ctx, inv->timeout_ms,
		    on_timeout, inv, &inv->timer);
	}

	/* Hold the batch open: a tool may complete inside invoke and still
	 * read inv afterwards. Dispatch holds it too, but an answer from a
	 * hook or a permission prompt can come later. */
	batch->pending++;
	inv->def->invoke(inv, inv->def->user);
	if (batch->pending > 0)
		batch->pending--;
	if (batch->pending == 0)
		batch_finalize(batch);
}

/* Rate-limit timer: fires when enough tokens have refilled. */
static void dispatch_one(struct clm_tool_invocation *inv);

static void
on_rl_timer(void *arg)
{
	struct clm_tool_invocation *inv = arg;
	struct clm_agent *agent = inv->batch->agent;

	/* Release the fired timer before dispatching. */
	if (inv->rl_timer != NULL) {
		agent->host->timer_cancel(inv->rl_timer);
		inv->rl_timer = NULL;
	}

	/* Consume the token now (should succeed after the delay). */
	clm_ratelimit_consume(agent->tool_rl, 1);
	dispatch_one(inv);
}

static void
dispatch_one(struct clm_tool_invocation *inv)
{
	struct clm_agent *agent = inv->batch->agent;
	const struct clm_tool *t = inv->def;

	if (agent->cb_on_tool_begin)
		agent->cb_on_tool_begin(inv->name, inv->args, agent->cb_user);

	if (t == NULL) {
		clm_tool_fail(inv, "unknown tool");
		return;
	}
	gate_run(inv);
}

/*
 * Permission gate (default-deny). NO_PROMPT tools run unconditionally, and a
 * remembered _ALWAYS decision short-circuits, unless a hook asked. Otherwise,
 * if a handler is registered, park the invocation and ask; with no handler,
 * deny: a frontend that wires no policy runs no gated tools.
 */
static void
permission_gate(struct clm_tool_invocation *inv)
{
	struct clm_agent *agent = inv->batch->agent;
	const struct clm_tool *t = inv->def;

	if ((t->flags & CLM_TOOL_NO_PROMPT) && !inv->force_ask) {
		run_invoke(inv);
		return;
	}
	if (t->remembered && (!t->remember_allow || !inv->force_ask)) {
		if (t->remember_allow)
			run_invoke(inv);
		else
			clm_tool_fail(inv, "denied by user (remembered)");
		return;
	}
	if (agent->cb_on_permission == NULL) {
		clm_tool_fail(inv, "denied: no permission policy");
		return;
	}
	inv->awaiting_perm = true;
	inv->perm_req.inv = inv;
	agent->cb_on_permission(&inv->perm_req, agent->cb_user);
}

/* Run the next pre_tool hook, or the permission gate after the last one. */
static void
gate_run(struct clm_tool_invocation *inv)
{
	struct clm_agent *agent = inv->batch->agent;
	struct clm_pre_tool_entry e;

	if (inv->gate_next >= agent->n_pre_tool_hooks) {
		permission_gate(inv);
		return;
	}
	e = agent->pre_tool_hooks[inv->gate_next++];
	inv->gate = calloc(1, sizeof(*inv->gate));
	if (inv->gate == NULL) {
		clm_tool_fail(inv, "out of memory");
		return;
	}
	inv->gate->inv = inv;
	e.fn(inv->gate, e.user);
}

int
clm_tools_dispatch(
    struct clm_agent *agent, cJSON *tool_calls, const char *content)
{
	struct clm_tool_batch *batch;
	struct clm_message *amsg;
	size_t n, i;

	ASSERT_RETURN(agent != NULL, -EINVAL);
	ASSERT_RETURN(tool_calls != NULL, -EINVAL);

	{
		int arr_size = cJSON_GetArraySize(tool_calls);
		if (arr_size <= 0)
			return -EINVAL;
		n = (size_t)arr_size;
	}

	amsg = clm_history_add_assistant_tool_calls(
	    &agent->history, content, agent->compressor);
	if (amsg == NULL)
		return -ENOMEM;

	batch = calloc(1, sizeof(*batch));
	if (batch == NULL)
		return -ENOMEM;
	batch->agent = agent;
	batch->n = n;
	batch->pending = n + 1; /* +1 hold until all dispatched */
	batch->inv = calloc(n, sizeof(*batch->inv));
	if (batch->inv == NULL) {
		free(batch);
		return -ENOMEM;
	}

	agent->active_batch = batch;

	if (agent->cb_on_tool_batch)
		agent->cb_on_tool_batch(0, n, agent->cb_user);

	/* Build invocations and mirror the calls into history. */
	for (i = 0; i < n; i++) {
		struct clm_tool_invocation *inv = &batch->inv[i];
		cJSON *tc = cJSON_GetArrayItem(tool_calls, i);
		cJSON *id = NULL, *func = NULL, *name = NULL, *args = NULL;
		autofree char *printed_args = NULL;
		const char *args_str = "{}";

		inv->batch = batch;

		if (tc != NULL) {
			id = cJSON_GetObjectItemCaseSensitive(tc, "id");
			func = cJSON_GetObjectItemCaseSensitive(tc, "function");
		}
		if (func != NULL) {
			name = cJSON_GetObjectItemCaseSensitive(func, "name");
			args =
			    cJSON_GetObjectItemCaseSensitive(func, "arguments");
		}
		if (args != NULL && cJSON_IsString(args)) {
			args_str = args->valuestring;
		} else if (args != NULL) {
			printed_args = cJSON_PrintUnformatted(args);
			if (printed_args != NULL)
				args_str = printed_args;
		}

		/* A server can send any JSON type here; a non-string is "". */
		{
			const char *ids = cJSON_GetStringValue(id);
			const char *names = cJSON_GetStringValue(name);

			inv->id = strdup(ids != NULL ? ids : "");
			inv->name = strdup(names != NULL ? names : "");
		}
		inv->args = strdup(args_str);
		clm_debug("[tool] %s(%.*s)", inv->name,
		    (int)(strlen(args_str) > 120 ? 120 : strlen(args_str)),
		    args_str);
		if (inv->id == NULL || inv->name == NULL || inv->args == NULL)
			batch->status = -ENOMEM;

		if (inv->id != NULL && inv->name != NULL && inv->args != NULL)
			clm_message_add_tool_call(
			    amsg, inv->id, inv->name, inv->args);

		inv->def = find_tool(agent, inv->name ? inv->name : "");
		if (inv->def != NULL)
			((struct clm_tool *)inv->def)->inflight++;
		inv_compute_limits(inv);
	}

	if (agent->batch_reasoning != NULL &&
	    clm_message_set_reasoning(amsg, agent->batch_reasoning,
	        agent->batch_reasoning_len, agent->batch_reasoning_key) < 0)
		batch->status = -ENOMEM;
	free(agent->batch_reasoning);
	agent->batch_reasoning = NULL;
	if (agent->batch_reasoning_items != NULL &&
	    clm_message_set_reasoning_items(amsg, agent->batch_reasoning_items,
	        agent->llm->model, agent->llm->base_url) < 0)
		batch->status = -ENOMEM;
	free(agent->batch_reasoning_items);
	agent->batch_reasoning_items = NULL;

	/* After the loop so the emitted message carries all its tool_calls. */
	clm_agent_emit_message(agent, amsg);

	/* Dispatch.
	 *	 * Synchronous completers (e.g. file tools) finalize inline
	 *	 * but cannot drop pending to zero thanks to the hold. */
	for (i = 0; i < n; i++) {
		struct clm_tool_invocation *inv = &batch->inv[i];
		if (clm_ratelimit_allow(agent->tool_rl, 1) ||
		    agent->host->timer_set == NULL) {
			/* Allowed, or no timer to defer with: dispatch now. */
			dispatch_one(inv);
		} else {
			/* Park until tokens refill. A host that cannot give us
			 * a timer would leave the call parked forever, so run
			 * it now instead and let the limit slip. */
			uint64_t delay_us =
			    clm_ratelimit_delay(agent->tool_rl, 1);
			uint64_t delay_ms = delay_us / 1000;
			if (delay_ms == 0)
				delay_ms = 1;
			if (agent->host->timer_set(agent->host->ctx, delay_ms,
			        on_rl_timer, inv, &inv->rl_timer) < 0 ||
			    inv->rl_timer == NULL) {
				inv->rl_timer = NULL;
				clm_ratelimit_consume(agent->tool_rl, 1);
				dispatch_one(inv);
			}
		}
	}

	/* Release the hold. */
	if (batch->pending > 0)
		batch->pending--;
	if (batch->pending == 0)
		batch_finalize(batch);

	return 0;
}

void
clm_tools_cancel(struct clm_agent *agent)
{
	struct clm_tool_batch *batch;
	size_t i;

	if (agent == NULL || agent->active_batch == NULL)
		return;

	batch = agent->active_batch;

	/* Hold the batch open across the loop: retiring the parked calls
	 * below can drain pending to zero and free the batch mid-iteration. */
	batch->pending++;

	for (i = 0; i < batch->n; i++) {
		struct clm_tool_invocation *inv = &batch->inv[i];
		static const char msg[] = "[tool failed: cancelled]";

		if (inv->completed)
			continue;
		if (inv->rl_timer != NULL) {
			/* Parked waiting for rate-limit tokens: it never
			 * started, so there is nothing to signal, and its
			 * timer would otherwise dispatch the call after the
			 * cancel. Drop the timer and retire it here. */
			agent->host->timer_cancel(inv->rl_timer);
			inv->rl_timer = NULL;
			inv_finalize(inv, (const uint8_t *)msg, sizeof(msg) - 1,
			    CLM_TOOL_FAILED, NULL);
			continue;
		}
		/* A call parked on a permission decision stays parked: the
		 * frontend that asked still owes it an answer, and answering
		 * is what retires it. */
		if (inv->awaiting_perm)
			continue;
		/* A hook may take a long time; its late answer finds the gate
		 * empty and only frees it. */
		if (inv->gate != NULL) {
			inv->gate->inv = NULL;
			inv->gate = NULL;
			inv_finalize(inv, (const uint8_t *)msg, sizeof(msg) - 1,
			    CLM_TOOL_FAILED, NULL);
			continue;
		}
		if (inv->cancel != NULL)
			inv->cancel(inv, inv->cancel_user);
	}

	if (batch->pending > 0)
		batch->pending--;
	if (batch->pending == 0)
		batch_finalize(batch);
	clm_debug("clm_tools_cancel: batch abandoned during teardown");
}

void
clm_tools_detach(struct clm_agent *agent)
{
	struct clm_tool_batch *batch;
	struct clm_tool *tool;
	size_t i;

	if (agent == NULL)
		return;

	TAILQ_FOREACH(tool, &agent->tools, entries)
	tool_detach(tool);

	batch = agent->active_batch;
	if (batch == NULL)
		return;
	batch->detached = true;
	agent->active_batch = NULL;

	for (i = 0; i < batch->n; i++) {
		struct clm_tool_invocation *inv = &batch->inv[i];

		if (inv->completed)
			continue;

		if (inv->rl_timer != NULL) {
			/* Still parked waiting for tokens: it never actually
			 * started, so it will never complete on its own.
			 * Cancel the timer (agent->host outlives the agent)
			 * and retire the invocation now. */
			agent->host->timer_cancel(inv->rl_timer);
			inv->rl_timer = NULL;
			inv->completed = true;
			if (batch->pending > 0)
				batch->pending--;
			continue;
		}

		if (inv->gate != NULL) {
			/* Waiting on a hook. Its late answer frees the gate. */
			inv->gate->inv = NULL;
			inv->gate = NULL;
			inv->completed = true;
			if (batch->pending > 0)
				batch->pending--;
			continue;
		}

		if (inv->awaiting_perm) {
			/* Parked on a permission decision nobody can answer
			 * anymore (the UI's reference to this agent is going
			 * away too). Drop it rather than leak the batch
			 * forever waiting on a decision that will never
			 * arrive. */
			inv->awaiting_perm = false;
			inv->completed = true;
			if (batch->pending > 0)
				batch->pending--;
			continue;
		}

		if (inv->timer != NULL) {
			agent->host->timer_cancel(inv->timer);
			inv->timer = NULL;
		}

		/* Genuinely running (e.g. a shell/bg child process): ask it
		 * to stop. Its real completion arrives later, asynchronously,
		 * on the same event loop -- inv_finalize() sees batch->detached
		 * and retires it there without touching the (by-then-freed)
		 * agent. */
		if (inv->cancel != NULL)
			inv->cancel(inv, inv->cancel_user);
	}

	clm_debug("clm_tools_detach: batch detached from agent going away");

	if (batch->pending == 0)
		batch_really_free(batch);
}

/* ------------------------------------------------------------------ */
/* Built-in tools                                                      */
/* ------------------------------------------------------------------ */

static cJSON *
inv_args(const struct clm_tool_invocation *inv)
{
	return inv->args ? cJSON_Parse(inv->args) : NULL;
}

static void
tool_file_read(struct clm_tool_invocation *inv, void *user)
{
	json_cleanup cJSON *args = inv_args(inv);
	autofree char *path = NULL;
	autofree char *data = NULL;
	autofree char *out = NULL;
	size_t dlen = 0, out_len = 0, out_cap = 0, cap, pos;
	int offset, limit, cur = 0, shown = 0, total = 0, rc;
	char footer[160];

	(void)user;
	if (args == NULL || !cJSON_IsObject(args)) {
		clm_tool_fail(inv, "invalid arguments");
		return;
	}
	path = arg_string(args, "path");
	if (path == NULL) {
		clm_tool_fail(inv, "missing required string argument 'path'");
		return;
	}
	{
		char *ep = expand_tilde(path);
		if (ep != NULL) {
			free(path);
			path = ep;
		}
	}

	offset = arg_int(args, "offset", 1);
	limit = arg_int(args, "limit", CLM_READ_DEFAULT_LIMIT);
	if (offset < 1)
		offset = 1;
	if (limit < 1)
		limit = CLM_READ_DEFAULT_LIMIT;
	cap = inv->output_cap;

	rc = clm_read_file(path, &data, &dlen);
	if (rc != 0) {
		char buf[256];
		(void)snprintf(buf, sizeof(buf), "cannot open '%s': %s", path,
		    strerror(-rc));
		clm_tool_fail(inv, buf);
		return;
	}

	for (pos = 0; pos < dlen;) {
		const char *cur_line = data + pos;
		const char *nl = memchr(cur_line, '\n', dlen - pos);
		size_t n =
		    nl != NULL ? (size_t)(nl - cur_line) + 1 : dlen - pos;
		pos += n;
		cur++;
		total = cur;
		if (cur < offset || shown >= limit)
			continue;

		if (out_len + n + 1 > out_cap) {
			size_t ncap = out_cap ? out_cap * 2 : 4096;
			char *p;
			while (ncap < out_len + n + 1)
				ncap *= 2;
			if (ncap > cap)
				ncap = cap;
			p = realloc(out, ncap);
			if (p == NULL) {
				clm_tool_fail(inv, "out of memory");
				return;
			}
			out = p;
			out_cap = ncap;
		}
		if (out_len + n + 1 > cap)
			break;
		memcpy(out + out_len, cur_line, n);
		out_len += n;
		out[out_len] = '\0';
		shown++;
	}

	if (shown == 0) {
		char buf[128];
		(void)snprintf(buf, sizeof(buf),
		    "(file has %d lines; offset %d is past end)", total,
		    offset);
		clm_tool_complete(inv, buf);
		return;
	}

	(void)snprintf(footer, sizeof(footer), "\n[lines %d-%d of %d%s]",
	    offset, offset + shown - 1, total,
	    (offset + shown - 1 < total) ? "; raise offset to continue" : "");
	{
		size_t flen = strlen(footer);
		char *p = realloc(out, out_len + flen + 1);
		if (p == NULL) {
			clm_tool_fail(inv, "out of memory");
			return;
		}
		out = p;
		memcpy(out + out_len, footer, flen + 1);
	}

	clm_tool_complete(inv, out);
}

static void
tool_file_write(struct clm_tool_invocation *inv, void *user)
{
	json_cleanup cJSON *args = inv_args(inv);
	autofree char *path = NULL;
	autofree char *content = NULL;
	const char *p;
	size_t left;
	int fd;

	(void)user;
	if (args == NULL || !cJSON_IsObject(args)) {
		clm_tool_fail(inv, "invalid arguments");
		return;
	}
	path = arg_string(args, "path");
	content = arg_string(args, "content");
	if (path == NULL || content == NULL) {
		clm_tool_fail(
		    inv, "write_file requires 'path' and 'content' strings");
		return;
	}
	{
		char *ep = expand_tilde(path);
		if (ep != NULL) {
			free(path);
			path = ep;
		}
	}

	/* Raw write()/close(), not stdio: buffered fputs reports success for a
	 * small write that is still in the buffer, so ENOSPC/quota/NFS errors
	 * would surface only at a close the caller must then check. */
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (fd < 0) {
		char buf[256];
		(void)snprintf(buf, sizeof(buf), "cannot write '%s': %s", path,
		    strerror(errno));
		clm_tool_fail(inv, buf);
		return;
	}
	p = content;
	left = strlen(content);
	while (left > 0) {
		ssize_t n = write(fd, p, left);
		if (n < 0) {
			char buf[256];
			if (errno == EINTR)
				continue;
			(void)snprintf(buf, sizeof(buf),
			    "cannot write '%s': %s", path, strerror(errno));
			(void)close(fd);
			clm_tool_fail(inv, buf);
			return;
		}
		p += n;
		left -= (size_t)n;
	}
	if (close(fd) != 0) {
		char buf[256];
		(void)snprintf(buf, sizeof(buf), "cannot write '%s': %s", path,
		    strerror(errno));
		clm_tool_fail(inv, buf);
		return;
	}
	clm_tool_complete(inv, "ok: file written");
}

static int
namep_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/*
 * opendir/readdir/closedir are plain POSIX -- unlike shell_exec (uv_spawn,
 * libclmuv-only), this works unmodified under ESP-IDF's VFS (SPIFFS/
 * LittleFS implement the same dirent interface), so it lives in the core
 * rather than the desktop uv layer. The only way to enumerate a directory
 * on an embedded build otherwise: nothing, since there's no shell there.
 */
static void
tool_list_dir(struct clm_tool_invocation *inv, void *user)
{
	json_cleanup cJSON *args = inv_args(inv);
	autofree char *path = NULL;
	autoclosedir DIR *d = NULL;
	struct dirent *ent;
	char **names = NULL;
	size_t nnames = 0, ncap = 0;
	autofree char *out = NULL;
	size_t out_len = 0, out_cap = 0, cap;

	(void)user;
	if (args != NULL && !cJSON_IsObject(args)) {
		clm_tool_fail(inv, "invalid arguments");
		return;
	}
	path = args ? arg_string(args, "path") : NULL;
	if (path == NULL)
		path = strdup(".");
	if (path == NULL) {
		clm_tool_fail(inv, "out of memory");
		return;
	}
	{
		char *ep = expand_tilde(path);
		if (ep != NULL) {
			free(path);
			path = ep;
		}
	}
	cap = inv->output_cap;

	d = opendir(path);
	if (d == NULL) {
		char buf[256];
		(void)snprintf(buf, sizeof(buf), "cannot open '%s': %s", path,
		    strerror(errno));
		clm_tool_fail(inv, buf);
		return;
	}

	while ((ent = readdir(d)) != NULL) {
		struct stat st;
		bool is_dir = false;
		size_t nlen;
		char *nm;

		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;

#ifdef DT_DIR
		if (ent->d_type == DT_DIR)
			is_dir = true;
		else if (ent->d_type != DT_UNKNOWN)
			is_dir = false;
		else
#endif
		{
			/* Heap, not a stack char[PATH_MAX]: that tripped
			 * -Wframe-larger-than (this runs per readdir() entry,
			 * and PATH_MAX can be 4096). */
			size_t flen =
			    strlen(path) + 1 + strlen(ent->d_name) + 1;
			autofree char *full = malloc(flen);
			if (full != NULL) {
				(void)snprintf(
				    full, flen, "%s/%s", path, ent->d_name);
				if (stat(full, &st) == 0)
					is_dir = S_ISDIR(st.st_mode);
			}
		}

		if (nnames == ncap) {
			size_t newcap = ncap ? ncap * 2 : 32;
			char **p = realloc(names, newcap * sizeof(*names));
			if (p == NULL)
				break; /* best effort: list what fit */
			names = p;
			ncap = newcap;
		}

		nlen = strlen(ent->d_name);
		nm = malloc(nlen + 2); /* +1 trailing '/', +1 NUL */
		if (nm == NULL)
			break;
		memcpy(nm, ent->d_name, nlen);
		nm[nlen] = is_dir ? '/' : '\0';
		if (is_dir)
			nm[nlen + 1] = '\0';
		names[nnames++] = nm;
	}

	if (nnames > 0)
		qsort((void *)names, nnames, sizeof(*names), namep_cmp);

	for (size_t i = 0; i < nnames; i++) {
		size_t nlen = strlen(names[i]);
		if (out_len + nlen + 1 + 1 > out_cap) {
			size_t newcap = out_cap ? out_cap * 2 : 4096;
			char *p;
			while (newcap < out_len + nlen + 2)
				newcap *= 2;
			if (newcap > cap)
				newcap = cap;
			p = realloc(out, newcap);
			if (p == NULL)
				break;
			out = p;
			out_cap = newcap;
		}
		if (out_len + nlen + 1 + 1 > cap)
			break;
		memcpy(out + out_len, names[i], nlen);
		out_len += nlen;
		out[out_len++] = '\n';
		out[out_len] = '\0';
	}

	for (size_t i = 0; i < nnames; i++)
		free(names[i]);
	free(names);

	if (out == NULL) {
		clm_tool_complete(inv, "(empty)");
		return;
	}
	clm_tool_complete(inv, out);
}

/* read_image and read_audio need a buffer as large as the file, which a
 * microcontroller does not have, so ESP-IDF builds leave them out. */
#ifndef ESP_PLATFORM

/*
 * Read at most max + 1 bytes of a regular file from one descriptor, so a
 * file that changes between the checks and the read cannot slip past the
 * cap. O_NONBLOCK keeps open() from waiting on a FIFO before fstat can
 * refuse it. Returns the malloc'd bytes, or NULL with *why set.
 */
static uint8_t *
read_media_file(const char *path, size_t max, size_t *len, const char **why)
{
	autoclose int fd =
	    open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
	autofree uint8_t *buf = NULL;
	struct stat st;
	size_t n = 0, cap;
	uint8_t *ret;

	if (fd < 0) {
		*why = strerror(errno);
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		*why = "not a regular file";
		return NULL;
	}
	/* Size the buffer from the file; it grows if the file does. */
	cap = (size_t)st.st_size < max ? (size_t)st.st_size + 1 : max + 1;
	buf = malloc(cap);
	if (buf == NULL) {
		*why = "out of memory";
		return NULL;
	}
	while (n < max + 1) {
		ssize_t r;

		if (n == cap) {
			size_t ncap = cap * 2 < max + 1 ? cap * 2 : max + 1;
			uint8_t *nb = realloc(buf, ncap);

			if (nb == NULL) {
				*why = "out of memory";
				return NULL;
			}
			buf = nb;
			cap = ncap;
		}
		r = read(fd, buf + n, cap - n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			*why = strerror(errno);
			return NULL;
		}
		if (r == 0)
			break;
		n += (size_t)r;
	}
	if (n > max) {
		*why = max == CLM_AUDIO_MAX_BYTES ? "larger than 20 MiB"
		                                  : "larger than 5 MiB";
		return NULL;
	}
	*len = n;
	ret = buf;
	buf = NULL;
	return ret;
}

static void
tool_read_image(struct clm_tool_invocation *inv, void *user)
{
	json_cleanup cJSON *args = inv_args(inv);
	autofree char *path = NULL;
	autofree uint8_t *data = NULL;
	const char *why = NULL, *mt = NULL;
	uint32_t w = 0, h = 0;
	size_t len = 0;
	char msg[512];

	(void)user;
	if (args == NULL || !cJSON_IsObject(args)) {
		clm_tool_fail(inv, "invalid arguments");
		return;
	}
	path = arg_string(args, "path");
	if (path == NULL) {
		clm_tool_fail(inv, "missing required string argument 'path'");
		return;
	}
	{
		char *ep = expand_tilde(path);
		if (ep != NULL) {
			free(path);
			path = ep;
		}
	}

	data = read_media_file(path, CLM_IMAGE_MAX_BYTES, &len, &why);
	if (data == NULL) {
		(void)snprintf(msg, sizeof(msg), "cannot read '%s': %s", path,
		    why != NULL ? why : "unknown error");
		clm_tool_fail(inv, msg);
		return;
	}
	if (clm_image_sniff(data, len, &mt, &w, &h) < 0) {
		(void)snprintf(msg, sizeof(msg),
		    "'%s' is not a PNG, JPEG, GIF or WebP image", path);
		clm_tool_fail(inv, msg);
		return;
	}
	(void)snprintf(msg, sizeof(msg), "image %s: %s %ux%u, %zu KiB", path,
	    mt + strlen("image/"), (unsigned)w, (unsigned)h,
	    (len + 1023) / 1024);
	clm_tool_complete_image(inv, msg, mt, data, len);
}

static void
tool_read_audio(struct clm_tool_invocation *inv, void *user)
{
	json_cleanup cJSON *args = inv_args(inv);
	autofree char *path = NULL;
	autofree uint8_t *data = NULL;
	const char *why = NULL, *mt = NULL;
	size_t len = 0;
	char msg[512];

	(void)user;
	if (args == NULL || !cJSON_IsObject(args)) {
		clm_tool_fail(inv, "invalid arguments");
		return;
	}
	path = arg_string(args, "path");
	if (path == NULL) {
		clm_tool_fail(inv, "missing required string argument 'path'");
		return;
	}
	{
		char *ep = expand_tilde(path);
		if (ep != NULL) {
			free(path);
			path = ep;
		}
	}

	data = read_media_file(path, CLM_AUDIO_MAX_BYTES, &len, &why);
	if (data == NULL) {
		(void)snprintf(msg, sizeof(msg), "cannot read '%s': %s", path,
		    why != NULL ? why : "unknown error");
		clm_tool_fail(inv, msg);
		return;
	}
	if (clm_audio_sniff(data, len, &mt) < 0) {
		(void)snprintf(msg, sizeof(msg),
		    "'%s' is not WAV, MP3, FLAC, Ogg or AIFF audio", path);
		clm_tool_fail(inv, msg);
		return;
	}
	(void)snprintf(msg, sizeof(msg), "audio %s: %s, %zu KiB", path,
	    clm_audio_format(mt), (len + 1023) / 1024);
	clm_tool_complete_audio(inv, msg, mt, data, len);
}
#endif /* ESP_PLATFORM */

int
clm_tools_register_builtins(struct clm_agent *agent)
{
	int r;
	const struct clm_tool_def read_def = {
	    .name = "read_file",
	    .description = "read a window of lines from a text file",
	    .params_schema = "{\"type\":\"object\","
	                     "\"properties\":{"
	                     "\"path\":{\"type\":\"string\",\"description\":"
	                     "\"path to the file\"},"
	                     "\"offset\":{\"type\":\"integer\",\"description\":"
	                     "\"starting line, 1-indexed (default 1)\"},"
	                     "\"limit\":{\"type\":\"integer\",\"description\":"
	                     "\"max lines to return (default 200)\"}},"
	                     "\"required\":[\"path\"]}",
	    .invoke = tool_file_read,
	    .flags = CLM_TOOL_NO_PROMPT, /* read-only: safe to run unprompted */
	};
	const struct clm_tool_def write_def = {
	    .name = "write_file",
	    .description = "write content to a file, overwriting it",
	    .params_schema = "{\"type\":\"object\","
	                     "\"properties\":{"
	                     "\"path\":{\"type\":\"string\",\"description\":"
	                     "\"path to the file\"},"
	                     "\"content\":{\"type\":\"string\",\"description\":"
	                     "\"content to write\"}},"
	                     "\"required\":[\"path\",\"content\"]}",
	    .invoke = tool_file_write,
	};
	const struct clm_tool_def list_def = {
	    .name = "list_dir",
	    .description = "list a directory's entries, one per line, "
	                   "directories suffixed with '/'",
	    .params_schema = "{\"type\":\"object\","
	                     "\"properties\":{"
	                     "\"path\":{\"type\":\"string\",\"description\":"
	                     "\"directory to list (default '.')\"}},"
	                     "\"required\":[]}",
	    .invoke = tool_list_dir,
	    .flags = CLM_TOOL_NO_PROMPT, /* read-only: safe to run unprompted */
	};

	r = clm_tool_add(agent, &read_def);
	if (r < 0)
		return r;
#ifndef ESP_PLATFORM
	const struct clm_tool_def image_def = {
	    .name = "read_image",
	    .description = "look at an image file (PNG, JPEG, GIF or WebP, at "
	                   "most 5 MiB): the image itself comes back with the "
	                   "result. Use it when a path to an image turns up "
	                   "and seeing it would help.",
	    .params_schema = "{\"type\":\"object\","
	                     "\"properties\":{"
	                     "\"path\":{\"type\":\"string\",\"description\":"
	                     "\"path to the image file\"}},"
	                     "\"required\":[\"path\"]}",
	    .invoke = tool_read_image,
	    /* read-only: safe to run unprompted */
	    .flags = CLM_TOOL_NO_PROMPT | CLM_TOOL_VISION,
	};
	const struct clm_tool_def audio_def = {
	    .name = "read_audio",
	    .description = "listen to an audio file (WAV, MP3, FLAC, Ogg or "
	                   "AIFF, at most 20 MiB): the audio itself comes "
	                   "back with the result. Use it when a path to an "
	                   "audio file turns up and hearing it would help.",
	    .params_schema = "{\"type\":\"object\","
	                     "\"properties\":{"
	                     "\"path\":{\"type\":\"string\",\"description\":"
	                     "\"path to the audio file\"}},"
	                     "\"required\":[\"path\"]}",
	    .invoke = tool_read_audio,
	    /* read-only: safe to run unprompted */
	    .flags = CLM_TOOL_NO_PROMPT | CLM_TOOL_AUDIO,
	};
#endif

	r = clm_tool_add(agent, &write_def);
	if (r < 0)
		return r;
	r = clm_tool_add(agent, &list_def);
#ifndef ESP_PLATFORM
	if (r < 0)
		return r;
	r = clm_tool_add(agent, &image_def);
	if (r < 0)
		return r;
	r = clm_tool_add(agent, &audio_def);
#endif
	return r;
}
