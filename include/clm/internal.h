// SPDX-License-Identifier: ISC
/* Internal definitions -- not installed. */
#ifndef CLM_INTERNAL_H
#define CLM_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "clm/clm.h"
#include "clm/history.h"
#include "clm/llm.h"
#include "clm/tools.h"
#include "clm/ratelimit.h"
#include "clm/cleanup.h"
#include "useful.h"

struct clm_async_turn;

/*
 * How long to wait before resending a rate-limited request, given the
 * server's error body and how many times this turn has already retried.
 */
CLM_API uint64_t clm_rl_retry_delay_ms(const char *body, int attempt);

/* Default maximum agent loop iterations when cfg->max_iterations is 0. */
#define CLM_DEFAULT_MAX_ITERATIONS 25

/* Fallback llm_rl rate when a provider entry doesn't set
 * rate_tokens_per_sec/rate_burst (see struct clm_agent's llm_rl comment
 * below for why this needs to be high enough to never bind in normal
 * use -- it's a backstop against runaway tool-loop request storms, not
 * a throttle). 1M tok/s * 5M burst: no real single request comes close,
 * but a genuinely runaway loop still gets capped rather than firing
 * unbounded requests. */
#define CLM_DEFAULT_LLM_RL_TOKENS_PER_SEC 1000000
#define CLM_DEFAULT_LLM_RL_BURST 5000000

/* struct clm_host, clm_http_call, clm_timer come from clm/host.h (via clm.h).
 */

struct clm_agent {
	struct clm_llm *llm;
	struct clm_host *host;
	enum clm_agent_state state;
	char *last_error;
	struct clm_history history;
	/* Base system prompt as given at clm_agent_new() time
	 * (cfg->system_prompt), or NULL meaning "use the built-in
	 * default_system_prompt". Retained (owned, strdup'd) purely so
	 * clm_agent_clear_history() can rebuild the same system message a fresh
	 * clm_agent_new() would produce without the caller having to supply it
	 * again. */
	char *system_prompt_base;
	/* cfg->system_prompt_suffix, owned. Host facts, sent with the next
	 * time context update while facts_pending is set. */
	char *system_prompt_suffix;
	bool facts_pending;

	/*
	 * Responses API chain: the last response's id and how many history
	 * messages the server holds. A rewrite (compaction, supersede,
	 * clear, restore) makes the server's copy wrong, so both reset and
	 * the next request resends everything.
	 */
	char *resp_chain_id;
	size_t resp_chain_sent;

	/* Metadata probes in flight (props, model document, health). */
	LIST_HEAD(, agent_probe) probes;

	/* Hooks, in the order they were added. */
	struct clm_pre_tool_entry {
		clm_pre_tool_hook fn;
		void *user;
	} *pre_tool_hooks;
	size_t n_pre_tool_hooks;
	struct clm_turn_hook_entry {
		clm_turn_hook fn;
		void *user;
	} *turn_hooks;
	size_t n_turn_hooks;
	unsigned gate_denials; /* hook denials this turn */

	/* Parts appended to the system prompt, sorted by key. */
	struct clm_prompt_part {
		char *key;
		char *text;
	} *prompt_parts;
	size_t n_prompt_parts;
	bool prompt_parts_changed; /* since the chain was last started */
	struct clm_tool_list tools;
	size_t tool_count; /* live (non-removed) tools; diagnostics only */
	size_t max_iterations;
	size_t iteration;
	bool stream;
	enum clm_backend
	    backend;      /* server impl, for gating quirks like /props */
	int64_t ctx_max;  /* per-conversation context tokens, 0 = unknown */
	int64_t ctx_used; /* last known prompt+completion tokens, 0 = unknown;
	                   * updated in emit_usage(), read by
	                   * clm_agent_over_autocompact_threshold() */
	int autocompact_pct;        /* 0 = use default CLM_AUTOCOMPACT_PCT */
	int64_t autocompact_tokens; /* absolute cap, 0 = percentage only */
	const char *const *volatile_tools; /* borrowed from cfg; see clm_cfg */
	char *props_url;                   /* llama.cpp GET /props, or NULL */
	char *compact_body;     /* POST body for an in-flight /compact, freed on
	                           done */
	int compact_rl_retries; /* rate-limit waits this compaction
	                           has already served */
	struct clm_timer *compact_rl_timer; /* non-NULL while one is parked */
	char *compact_effort; /* clm_agent_set_compact_effort, NULL = session */
	int64_t max_tokens;   /* clm_agent_set_max_tokens, 0 = default */
	struct cJSON *request_extra;  /* clm_agent_set_request_extra, or NULL */
	bool compact_effort_changed;  /* this compaction overrode the effort */
	bool compact_effort_fallback; /* already resent with the session effort
	                               */
	bool compact_cap_off;         /* the server refused the output cap */
	time_t
	    last_time_stamp; /* wall clock of the last injected time context */
	struct clm_tool_batch *active_batch;
	/* Reasoning of the reply whose tool calls are being dispatched, for
	 * clm_tools_dispatch to put on the assistant message. */
	char *batch_reasoning;
	size_t batch_reasoning_len;
	bool batch_reasoning_key;
	char *batch_reasoning_items; /* Responses items, a JSON array */

	/* Token-bucket rate limiter for tool dispatch (NULL = unlimited). */
	struct clm_ratelimit *tool_rl;

	/* Token-bucket rate limiter for outgoing LLM requests (NULL =
	 * unlimited). Separate from tool_rl: a single logical turn can chain
	 * several LLM round-trips (tool call -> result -> another LLM call
	 * -> ...) with no tool-dispatch rate limiting in between them at
	 * all, so a fast tool-calling agent can burst well past a backend's
	 * requests-per-minute limit even though tool_rl is perfectly happy.
	 * Added after a real 429 incident against OpenAI during exactly
	 * this pattern.
	 *
	 * The bucket exists purely as a backstop against that pathological
	 * request-storm case, not as a everyday-usage throttle -- so the
	 * fallback rate below (used whenever a provider entry in config.lua
	 * doesn't set rate_tokens_per_sec/rate_burst) is set high enough
	 * that no realistic single request should ever hit it. It used to
	 * default to 2000 tok/s * burst 30000, which sounds generous until
	 * you notice llm_dispatch()'s cost estimate is the *entire*
	 * serialized request body (strlen(turn->body) / 4) -- i.e. the
	 * whole conversation history resent every turn, not just the new
	 * message -- so on any long-running conversation that "safe"
	 * default started silently throttling every single turn. */
	struct clm_ratelimit *llm_rl;
	struct clm_timer
	    *llm_rl_timer; /* non-NULL while a start_turn retry is parked */
	/* The turn that timer will resend, so a cancel can retire it: nothing
	 * else holds it while it waits. */
	struct clm_async_turn *rl_parked_turn;

	/* Texts queued by clm_agent_notify() while a turn was in flight, in
	 * order. Each goes into history as its own user message at the next
	 * LLM call (agent_flush_pending_notify()). If the turn lands first,
	 * agent_turn_done() submits the first; the next call flushes the rest
	 * into that same turn. */
	char **pending_notify;
	size_t npending_notify;

	/* Optional history-content compressor (NULL = store/serialize plain,
	 * the default). See clm_agent_set_compressor. */
	const struct clm_compressor *compressor;
	clm_spool_fn
	    spool; /* stores a tool result that gets cut; NULL if none */
	void *spool_user;

	/* The turn's in-flight HTTP request (for cancellation), else NULL. */
	struct clm_http_call *inflight;
	bool cancelling; /* a cancel is unwinding the current turn */
	/* A reply arrived and agent_finish has not acted on it yet. A cancel
	 * from the callbacks in between ends the turn there. */
	bool finishing;
	/* The last reply was empty, so the history holds a placeholder that
	 * the model did not write. */
	bool empty_reply;
	/* True while a clm_agent_compact() call was triggered internally
	 * from clm_agent_tools_done() (mid-chain, between a tool batch
	 * finishing and the next LLM call) rather than by an explicit
	 * caller. Lets compact_success_cb/compact_error_cb tell the two
	 * cases apart: an explicit caller (e.g. tui.c's own end-of-turn
	 * check) expects the normal cb_on_turn_done to fire on completion,
	 * but a mid-chain trigger is NOT a real turn ending -- the tool
	 * chain that was interrupted to make room still needs to continue,
	 * so completion should resume it via clm_agent_start_turn() instead
	 * of reporting done (which would make a --forever caller think the
	 * conversational turn finished and incorrectly submit a fresh
	 * prompt on top of an unfinished tool chain). */
	bool compact_resume_chain;

	/* Set when a mid-chain autocompact fires (tools_done triggers it)
	 * so the UI can print a "compacting..." message; polled/cleared
	 * via clm_agent_take_mid_chain_compact_started(). */
	bool mid_chain_compact_started;

	/* Set when a mid-chain autocompact completes successfully (the
	 * interrupted chain is about to resume); polled/cleared via
	 * clm_agent_take_mid_chain_compact_succeeded(). */
	bool mid_chain_compact_succeeded;
	/* History changed in place (refused media dropped); a session log
	 * has to be rewritten. See clm_agent_take_history_edited. */
	bool history_edited;

	/* Set instead of firing any callback when a mid-chain autocompact
	 * (see compact_resume_chain above) fails -- there's no "turn done"
	 * event to piggyback an error message on for that path, since the
	 * whole point is that the interrupted tool chain resumes silently.
	 * A UI polls/checks this via clm_agent_take_mid_chain_compact_error()
	 * on the next state-change callback instead. Cleared on a successful
	 * mid-chain compaction too, so a stale failure from an earlier
	 * attempt never lingers past a later success. */
	bool mid_chain_compact_failed;

	/* Set once a turn's LLM call comes back with a "this model doesn't
	 * support tools" style 400 (see clm_http_success_cb_wrapper). From
	 * then on, until the model/provider is switched (cleared in
	 * clm_agent_set_provider), turns are sent with no "tools" field at
	 * all instead of repeating the same failing request every time. */
	bool tools_unsupported;
	int vision;     /* 1 takes images, -1 does not, 0 unknown */
	int vision_cfg; /* the configured value; nonzero wins over servers */
	int audio;      /* 1 takes audio, -1 does not, 0 unknown */
	int audio_cfg;  /* the configured value; nonzero wins over servers */
	/* What the tool list offers, fixed at the first request to a model
	 * so the list stays the same for the prompt cache. */
	bool caps_frozen;
	int schema_vision, schema_audio;
	/* Holds the first turn after a model change while the capability
	 * probes run. See agent_begin_turn. */
	struct clm_timer *caps_timer;

	/* Images uploaded through the provider's files endpoint, so a
	 * request names each one by id instead of carrying its bytes. The
	 * cache lives only in memory: a resumed session uploads again. */
	int file_uploads_cfg; /* 1 on, -1 off, 0 decided by the URL */
	bool file_uploads;
	unsigned files_lost; /* times the server lost a file clm named */
	struct clm_file_ent *files;
	size_t nfiles, cap_files;

	/* Event callbacks */
	void (*cb_on_assistant_text)(const char *, void *);
	void (*cb_on_reasoning)(const char *, void *);
	void (*cb_on_tool_begin)(const char *, const char *, void *);
	void (*cb_on_permission)(const struct clm_permission_req *, void *);
	void (*cb_on_tool_result)(
	    const char *, const char *, enum clm_tool_outcome, void *);
	void (*cb_on_tool_batch)(size_t, size_t, void *);
	void (*cb_on_finish_reason)(enum clm_finish_reason, void *);
	void (*cb_on_usage)(const struct clm_usage *, void *);
	void (*cb_on_connection)(enum clm_conn_status, const char *, void *);
	void (*cb_on_state)(enum clm_agent_state, void *);
	void (*cb_on_turn_done)(int, void *);
	void (*cb_on_notice)(const char *, void *);
	void (*cb_on_message)(const struct clm_message *, void *);
	void *cb_user;

	/* Derived from base_url: the /v1/models URL used for health probes. */
	char *models_url;
};

/* Set agent->last_error to a copy of msg (replacing any previous error). */
void clm_agent_set_error(struct clm_agent *agent, const char *msg);

/* Fire cb_on_message for a message just appended to agent->history. NULL
 * agent/m or an uninstalled callback is a no-op. */
void clm_agent_emit_message(
    struct clm_agent *agent, const struct clm_message *m);

/*
 * Called by the tool framework when a dispatched batch finishes. status 0
 * advances the turn (next model call); negative errno ends the turn in error.
 */
void clm_agent_tools_done(struct clm_agent *agent, int status);

/*
 * Parse a llama.cpp GET /props body. Sets *ctx_out to the per-conversation
 * context budget and returns 0; returns -1 for a non-llama.cpp or malformed
 * body. Declared here so it is unit-testable without a live server.
 */
/* Forget the Responses API chain: the history is no longer an append-only
 * extension of what the server holds. */
void clm_agent_chain_reset(struct clm_agent *agent);

/* Set the Responses reasoning items (a JSON array string) of an assistant
 * message and the model and URL that made them; NULL clears them. Returns 0,
 * -EINVAL or -ENOMEM. */
int clm_message_set_reasoning_items(struct clm_message *m, const char *items,
    const char *model, const char *url);

/*
 * Reduce captured terminal output to plain text in place: overstrike is
 * collapsed as col(1) does it, and escape sequences and control bytes other
 * than tab and newline are dropped. Returns the new length.
 */
size_t clm_clean_text(uint8_t *data, size_t len);

/* Base64 (RFC 4648, padded). out needs clm_base64_len(n) + 1 bytes; the
 * result is NUL-terminated. */
size_t clm_base64_len(size_t n);
void clm_base64_encode(const uint8_t *in, size_t n, char *out);

/* Decode n bytes of padded base64. out needs n / 4 * 3 bytes. Returns 0 and
 * sets *outlen, or -EINVAL for bad length, bad characters, misplaced
 * padding or nonzero padding bits. Whitespace is bad input. */
int clm_base64_decode(const char *in, size_t n, uint8_t *out, size_t *outlen);

/*
 * Recognize a PNG, JPEG, GIF or WebP image by its first bytes and read its
 * width and height from the header. Returns 0 and sets the out values
 * (each may be NULL), or -EINVAL for anything else. *media_type is static.
 */
int clm_image_sniff(const uint8_t *data, size_t len, const char **media_type,
    uint32_t *width, uint32_t *height);

/*
 * Recognize a WAV, MP3, FLAC, Ogg or AIFF file by its first bytes. Returns 0
 * and sets *media_type (may be NULL; static), or -EINVAL for anything else.
 */
int clm_audio_sniff(const uint8_t *data, size_t len, const char **media_type);

/* The input_audio "format" of an audio media type ("audio/wav" -> "wav"),
 * or NULL when the type is not audio clm knows. */
const char *clm_audio_format(const char *media_type);

/*
 * One image data URL sent to the provider's files endpoint. file_id is NULL
 * when the upload failed: that image goes inline from then on. The key is a
 * 64-bit FNV-1a hash of the URL plus its length.
 */
struct clm_file_ent {
	uint64_t hash;
	size_t len;
	char *file_id;
	time_t when;
};

/* Seconds an uploaded file lives on the server, and how long clm uses one. */
#define CLM_FILE_EXPIRES_SECS (30 * 24 * 60 * 60)
#define CLM_FILE_REUSE_SECS (29 * 24 * 60 * 60)
/* Most uploads one agent remembers. Images past this go inline. */
#define CLM_FILES_MAX 1024
#define CLM_FILE_BOUNDARY_LEN 40

/*
 * Record an upload result for url, replacing an older one. file_id may be
 * NULL. Returns 0, -ENOSPC when the cache is full, or -ENOMEM.
 */
int clm_files_add(
    struct clm_agent *agent, const char *url, const char *file_id);
void clm_files_clear(struct clm_agent *agent);

/*
 * Add "file_id" to each image_url object in messages whose data URL has a
 * live upload. If ret_missing is not NULL, set it to the first data URL that
 * needs an upload (borrowed from messages), or NULL. 0 or -ENOMEM.
 */
int clm_files_apply(
    struct clm_agent *agent, struct cJSON *messages, const char **ret_missing);

/*
 * A multipart/form-data body that uploads the image in data_url as "file",
 * with an expires_in_seconds field. Returns a malloc'd body, and sets
 * ret_boundary and ret_len. NULL for a bad URL or no memory.
 */
char *clm_files_multipart(const char *data_url,
    char ret_boundary[CLM_FILE_BOUNDARY_LEN], size_t *ret_len);

/* The "id" of an upload response, malloc'd, or NULL. */
char *clm_files_parse_id(const char *body);

/* base_url with its final "/messages" replaced by "/files", or NULL. */
char *clm_files_url(const char *base_url);

int clm_parse_props(const char *body, int64_t *ctx_out);
int clm_parse_model_ctx(const char *body, int64_t *ctx_out);

/*
 * Whether a model takes images, from what the server says: 1 yes, -1 no,
 * 0 unknown. clm_parse_props_vision reads llama.cpp's /props
 * modalities.vision; the other two read a "capabilities" list ("multimodal"
 * or "vision"), from a /v1/models catalogue entry or a model document.
 */
int clm_parse_props_vision(const char *body);
int clm_parse_props_audio(const char *body); /* modalities.audio, the same */
int clm_parse_models_vision_for(const char *body, const char *model);
int clm_parse_model_vision(const char *body);
/* The same for audio: an "audio" capability, or "audio" in
 * architecture.input_modalities. */
int clm_parse_models_audio_for(const char *body, const char *model);
int clm_parse_model_audio(const char *body);

/*
 * Parse an OpenAI-compatible GET /v1/models body ({"data":[{"id":...}]})
 * into a malloc'd NULL-terminated list of model ids, in response order.
 * Free with clm_free_models_list(). Returns NULL on malformed body, wrong
 * shape, or zero usable entries. Declared here so it is unit-testable
 * without a live server.
 */
char **clm_parse_models_list(const char *body);

/* Free a list from clm_parse_models_list(). Safe to call with NULL. */
void clm_free_models_list(char **ids);

/*
 * Context window of one model in a GET /v1/models listing. Sets *ctx_out and
 * returns 0; returns -1 when the listing has no such id or no window for it.
 */
int clm_parse_models_ctx_for(
    const char *body, const char *model, int64_t *ctx_out);

#endif /* CLM_INTERNAL_H */
