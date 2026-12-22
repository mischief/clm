// SPDX-License-Identifier: ISC
#ifndef CLM_H
#define CLM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "clm/clm_export.h"
#include "clm/compress.h"
#include "clm/host.h"

struct clm_agent;
struct clm_cfg;
struct clm_history;
struct clm_message;

/*
 * LLM provider types.
 *
 * clm's request building (clm_agent_start_turn) and response parsing work
 * in one canonical, OpenAI chat-completions-shaped representation
 * throughout (choices[0].message, {id, function: {name, arguments}} tool
 * calls, an SSE stream of choices[0].delta chunks, ...). CLM_PROVIDER_OPENAI
 * and CLM_PROVIDER_OLLAMA speak that shape directly. CLM_PROVIDER_ANTHROPIC
 * does not (the Messages API has a structurally different request/response/
 * stream-event shape), and neither does CLM_PROVIDER_OPENAI_RESPONSES (the
 * OpenAI Responses API -- required by some newer OpenAI models, e.g.
 * gpt-5.6-luna/sol, which reject function tools on chat/completions); see
 * clm/provider.h for the per-provider ops vtable that translates at that one
 * seam, keeping every other file (tools.c, history.c, the bulk of agent.c)
 * unaware more than one wire format exists.
 */
enum clm_provider {
	CLM_PROVIDER_OPENAI,
	CLM_PROVIDER_OLLAMA,
	CLM_PROVIDER_ANTHROPIC,
	CLM_PROVIDER_OPENAI_RESPONSES,
};

/*
 * Parse a provider "kind" string (as used in config.lua's providers[*].kind;
 * see clm-config(5)) into the enum. Recognizes "openai", "ollama",
 * "anthropic", and "openai-responses"; anything else, including NULL,
 * yields CLM_PROVIDER_OPENAI (the OpenAI-compatible dialect almost every
 * local server also speaks).
 */
CLM_API enum clm_provider clm_provider_from_str(const char *kind);

/*
 * Build the full request URL for `provider` into `buf` (size `bufsz`):
 * `base_url`, with any trailing slash(es) stripped, followed by '/' and
 * that provider's wire-format request endpoint (see clm/provider.h's
 * endpoint_path -- library-internal, but this wrapper is the public way
 * to get the same answer without depending on that header directly).
 * Truncates (per snprintf) rather than overflowing if `buf` is too
 * small. This is the one place the base-url + endpoint-path logic
 * lives; every call site (CLI startup in main.c, runtime /model switch
 * in tui.c, ...) should go through it rather than reimplementing it --
 * see the commit that introduced this function for the bug that
 * happened when two call sites had their own copies and one was fixed
 * without the other.
 */
CLM_API void clm_provider_build_url(
    char *buf, size_t bufsz, const char *base_url, enum clm_provider provider);

/*
 * The server implementation behind the API, orthogonal to clm_provider (which
 * is the wire dialect). This gates implementation-specific behaviour: e.g.
 * llama.cpp exposes GET /props with n_ctx and slot counts. GENERIC assumes
 * nothing beyond the dialect. Auto-detected at connect when possible.
 *
 * As backend-specific quirks accumulate, this enum is the seam to grow into a
 * per-backend ops vtable; keep new quirks gated on it rather than scattered.
 */
enum clm_backend {
	CLM_BACKEND_GENERIC = 0,
	CLM_BACKEND_LLAMACPP,
};

/* Outcome of a tool call, reported to on_tool_result. */
enum clm_tool_outcome {
	CLM_TOOL_OK,
	CLM_TOOL_FAILED,
	CLM_TOOL_TIMEDOUT,
};

/*
 * A frontend's answer to a permission request. The _ALWAYS variants are
 * remembered for the rest of the session (per tool), so that tool is not
 * prompted again; the _ONCE variants apply only to this invocation.
 */
enum clm_permission_decision {
	CLM_PERM_ALLOW_ONCE,
	CLM_PERM_ALLOW_ALWAYS,
	CLM_PERM_DENY_ONCE,
	CLM_PERM_DENY_ALWAYS,
};

/*
 * An opaque authorization request handed to the on_permission callback. It
 * references a parked tool invocation and is valid only until answered with
 * clm_tool_permission_respond. Read its fields with the accessors below.
 */
struct clm_permission_req;

/* The tool name being authorized. */
CLM_API const char *clm_permission_req_name(
    const struct clm_permission_req *req);
/* The raw JSON arguments of the call (for the frontend to display). */
CLM_API const char *clm_permission_req_args(
    const struct clm_permission_req *req);
/*
 * The tool's declared JSON "parameters" object, or NULL if it declared
 * none. A frontend can read the parameter order the tool author chose
 * from it, which the arguments themselves do not carry.
 */
CLM_API const char *clm_permission_req_schema(
    const struct clm_permission_req *req);
/*
 * Why a pre_tool hook sent this call to the permission gate (see
 * CLM_GATE_ASK), or NULL for an ordinary request. A frontend that answers
 * without a person (an allow-all mode, a daemon) must not allow a request
 * with a reason.
 */
CLM_API const char *clm_permission_req_reason(
    const struct clm_permission_req *req);

/*
 * A pre_tool hook's answer. PASS lets the call go on to the next hook and
 * then to the permission gate; a reason goes to on_notice. DENY fails the call
 * with the reason, and the model sees it. ASK sends the call to the permission
 * gate even when the tool or an earlier answer would skip it.
 */
enum clm_gate_verdict {
	CLM_GATE_PASS,
	CLM_GATE_DENY,
	CLM_GATE_ASK,
};

/*
 * A tool call waiting on a pre_tool hook. The hook must answer it exactly
 * once with clm_tool_gate_respond, now or later; the answer frees it.
 */
struct clm_tool_gate;

CLM_API const char *clm_tool_gate_name(const struct clm_tool_gate *gate);
CLM_API const char *clm_tool_gate_args(const struct clm_tool_gate *gate);

/*
 * Answer a gate. reason may be NULL. args, when
 * not NULL, replaces the call's JSON arguments. After the agent is freed
 * or the turn is cancelled, the answer only frees the gate. Returns 0, or
 * negative errno.
 */
CLM_API int clm_tool_gate_respond(struct clm_tool_gate *gate,
    enum clm_gate_verdict verdict, const char *reason, const char *args);

/*
 * Runs before the permission gate for each tool call, in the order the
 * hooks were added.
 */
typedef void (*clm_pre_tool_hook)(struct clm_tool_gate *gate, void *user);

enum clm_turn_event {
	CLM_TURN_START, /* a prompt was submitted */
	CLM_TURN_END,   /* the turn is over, just before on_turn_done */
};

struct clm_turn_info {
	enum clm_turn_event event;
	const char *prompt; /* START: the submitted text */
	int status;         /* END: as on_turn_done */
	const char *text;   /* END: the final assistant text, or NULL */
};

typedef void (*clm_turn_hook)(const struct clm_turn_info *info, void *user);

/* Result of a server connectivity probe (see clm_agent_check_connection). */
enum clm_conn_status {
	CLM_CONN_CHECKING, /* a probe is in flight */
	CLM_CONN_ONLINE,   /* endpoint reachable (HTTP 2xx) */
	CLM_CONN_OFFLINE,  /* unreachable, or a non-2xx/auth error */
};

/* Why a model response ended (choices[0].finish_reason). */
enum clm_finish_reason {
	CLM_FINISH_STOP,           /* natural end */
	CLM_FINISH_LENGTH,         /* hit the token limit (truncated) */
	CLM_FINISH_TOOL_CALLS,     /* stopped to call tools */
	CLM_FINISH_CONTENT_FILTER, /* filtered */
	CLM_FINISH_OTHER,
	CLM_FINISH_EMPTY, /* no text and no tool calls */
};

/* Token accounting for a model response, when the server reports it.
 * prompt_tokens counts the whole prompt, cached parts included, so it stays
 * comparable across turns whether or not a prompt cache hit. cache_read and
 * cache_write break out how much of that came from a provider-side prompt
 * cache; both are 0 when the provider reports no cache activity. */
struct clm_usage {
	int prompt_tokens;
	int completion_tokens;
	int total_tokens;
	int cache_read_tokens;  /* prompt tokens served from cache */
	int cache_write_tokens; /* prompt tokens written to cache */
	double tokens_per_sec;  /* generation rate, 0 if unknown */
};

/* Per-tool behaviour flags (clm_tool_def.flags). */
enum clm_tool_flags {
	/* Advertise timeout_ms / output_cap as call parameters the model may
	 * set per invocation, overriding the tool's defaults. */
	CLM_TOOL_TIMEOUT_OVERRIDABLE = 1 << 0,
	CLM_TOOL_OUTPUT_CAP_OVERRIDABLE = 1 << 1,

	/* Skip the permission gate: the tool is safe enough to run unprompted
	 * (e.g. read-only). Without this, a tool is gated (default-deny). */
	CLM_TOOL_NO_PROMPT = 1 << 2,

	/* Do not advertise this tool to the model. It stays in the registry and
	 * is invocable internally (e.g. by plugins), but is filtered out of the
	 * schema sent to the model. */
	CLM_TOOL_HIDDEN = 1 << 3,

	/* The tool returns images. It is advertised only to a model known to
	 * take them (see clm_cfg.vision). */
	CLM_TOOL_VISION = 1 << 4,

	/* The tool returns audio. It is advertised only to a model known to
	 * take audio (see clm_cfg.audio). */
	CLM_TOOL_AUDIO = 1 << 5,
};

/*
 * A byte-length-aware view of tool output: an explicit length paired with the
 * pointer, instead of relying on a NUL terminator. Lets a tool report binary
 * output (embedded NUL bytes included) through clm_tool_complete_buf without
 * silent truncation at the first zero byte. data is not owned by the callee;
 * clm_tool_complete_buf copies it before returning.
 */
struct clm_buffer {
	const uint8_t *data; /* may be NULL iff len == 0 */
	size_t len;
};

/*
 * Opaque handle for one in-flight tool call, passed to a tool's invoke fn.
 * The tool reads its args/limits from it and reports completion through it.
 */
struct clm_tool_invocation;

/*
 * A tool implementation. Invoked once per tool call. MUST NOT block: start
 * the work and return. Report completion exactly once via clm_tool_complete()
 * (success) or clm_tool_fail() (error); completing synchronously inside this
 * call is allowed. tool_user is the def's user pointer.
 */
typedef void (*clm_tool_fn)(struct clm_tool_invocation *inv, void *tool_user);

/*
 * called when a tool is unregistered or its agent is freed. tools with work
 * that outlives an invocation must use this to sever references to the agent.
 * the callback does not own tool_user and must not free it.
 */
typedef void (*clm_tool_detach_fn)(void *tool_user);

/*
 * A tool definition. Registered with clm_tool_add; the agent copies it (and
 * the strings it points to), so it need not outlive the call.
 */
struct clm_tool_def {
	const char *name; /* unique; matches the model's function name */
	const char *description;
	const char *params_schema; /* JSON "parameters" object, or NULL */
	clm_tool_fn invoke;
	void *user;

	size_t output_cap;   /* result clamp in bytes; 0 => library default */
	uint64_t timeout_ms; /* per-call deadline; 0 => no timeout */
	unsigned flags;      /* enum clm_tool_flags */
	clm_tool_detach_fn detach;
};

/* Agent state. */
enum clm_agent_state {
	CLM_STATE_IDLE,
	CLM_STATE_THINKING,
	CLM_STATE_CALLING_TOOL,
	CLM_STATE_RATE_LIMITED,
	CLM_STATE_COMPLETE,
	CLM_STATE_ERROR,
};

/* Values of clm_cfg send_reasoning. 0 means CLM_REASONING_ALL. */
enum clm_reasoning_scope {
	CLM_REASONING_NONE = -1,
	CLM_REASONING_ALL = 1,
	CLM_REASONING_TASK = 2,
};

/*
 * Agent configuration. All string fields are borrowed: the caller retains
 * ownership and must keep them valid for the lifetime of the agent.
 */
struct clm_cfg {
	const char *api_key;
	const char *base_url;
	enum clm_provider provider;
	enum clm_backend backend; /* server impl; GENERIC (0) auto-detects */
	const char *model;
	/* config.lua providers[] entry name this connection was resolved from
	 * (e.g. "anthropic-work"), or NULL for a literal -u/--provider-less
	 * connection with no config backing it. Display-only: borrowed like
	 * the other string fields above, never consulted by request-building
	 * or wire logic -- purely so a frontend (the TUI status bar) can show
	 * which provider is active without re-deriving it from lcfg itself. */
	const char *provider_name;
	size_t max_iterations;     /* model requests per turn; 0 = no limit */
	bool stream;               /* request streamed (SSE) responses */
	const char *system_prompt; /* system message; NULL uses a default */
	/* Host facts the model cannot see (OS, userland, hardware). Sent in
	 * the first turn's context update, and again after a compaction or
	 * clear, not in the system message, so that message stays the same
	 * across restarts and a resumed session keeps the server's cache. */
	const char *system_prompt_suffix;

	/* Provider-specific overrides (0 = use defaults) */
	int64_t context_size; /* override ctx_max (tokens) */
	/* Whether the model takes images: 1 yes, -1 no, 0 unknown (clm asks
	 * the server). Tool images go only to a model known to take them. */
	int vision;
	int autocompact_pct;
	/* Compact once the conversation reaches this many tokens, whatever
	 * the window allows. For an account whose throughput limit bites
	 * long before the context window does. 0 leaves it to the
	 * percentage. */
	int64_t autocompact_tokens;  /* override CLM_AUTOCOMPACT_PCT (1-99) */
	int64_t rate_tokens_per_sec; /* token-bucket refill rate */
	int64_t rate_burst;          /* token-bucket burst size */

	/*
	 * Agent policy: NULL-terminated list of fnmatch(3) patterns naming
	 * tools whose results go stale as soon as a newer one exists (state
	 * snapshots like a map read). When a tool matching a pattern
	 * completes, every prior result from that same tool is stubbed in
	 * place ("[superseded by newer <tool>]") before the new result is
	 * recorded -- see clm_history_supersede_tool(). NULL disables.
	 * Borrowed like the string fields above.
	 */
	const char *const *volatile_tools;

	/*
	 * Ask the model to make at most one tool call per turn instead of
	 * however many it likes at once. clm dispatches a multi-call batch
	 * concurrently (see clm_tools_dispatch), so two calls of one tool in
	 * the same batch race each other, and a tool host that can only
	 * advance one action at a time (e.g. a game bridge advancing one
	 * action per game turn) deadlocks. clm(1) asks for serial dispatch
	 * unless a provider's disable_parallel_tool_calls is 0; libclm's own
	 * zero-value default is false.
	 */
	bool disable_parallel_tool_calls;

	/*
	 * Upload images to the provider's files endpoint and send each one by
	 * file id: 1 yes, -1 no, 0 only for an Anthropic provider at
	 * api.anthropic.com. An image whose upload fails goes inline.
	 */
	int file_uploads;

	/*
	 * Whether the model takes audio: 1 yes, -1 no, 0 unknown. Few models
	 * do, so clm sends audio only on 1, from here or from the server.
	 */
	int audio;

	/* Chat completions only: which assistant replies send their reasoning
	 * back. CLM_REASONING_NONE, CLM_REASONING_ALL (or 0), or
	 * CLM_REASONING_TASK: only replies after the last user message. */
	int send_reasoning;
};

/*
 * ============================================================================
 * Event callbacks: how libclm talks to the outside world.
 * ============================================================================
 *
 * The library is frontend-agnostic. It emits typed events through this vtable;
 * the frontend (cli, curses ui, test harness) renders them however it likes.
 *
 * CONTRACT -- read before implementing callbacks:
 *
 *   - Every callback is OPTIONAL. Leave any field NULL; the library checks
 *     before calling. A test harness might only set on_turn_done.
 *
 *   - Callbacks fire from WITHIN uv_run(), on the loop thread. They MUST NOT
 *     block (no synchronous network, no blocking reads, no sleeping). Do your
 *     work and return promptly so the loop stays responsive. For a ui, mutate
 *     state here and repaint from a uv_timer -- never draw from inside a
 *     callback that could be mid-turn.
 *
 *   - All string arguments are BORROWED and only valid for the duration of the
 *     callback. strdup anything you need to keep.
 *
 *   - The opaque `user` pointer (set in clm_agent_new) is passed to every
 *     callback. Use it to reach your frontend state; do not use globals.
 *
 *   - The callbacks struct itself is copied by value at clm_agent_new, so it
 *     need not outlive the call.
 */
struct clm_callbacks {
	/* A chunk of assistant text (streaming) or the full final answer. */
	void (*on_assistant_text)(const char *text, void *user);

	/* A chunk of model reasoning, for models that emit a think channel. */
	void (*on_reasoning)(const char *text, void *user);

	/* The agent is about to execute a tool. args is the raw JSON arguments.
	 */
	void (*on_tool_begin)(const char *name, const char *args, void *user);

	/*
	 * A gated tool needs authorization before it runs. The frontend renders
	 * a prompt however it likes and MUST eventually call
	 * clm_tool_permission_respond(agent, req, decision) -- possibly much
	 * later. Until then the invocation is parked and the turn waits. If
	 * this callback is NULL, gated tools are DENIED (secure default: a
	 * frontend that wires no policy runs no gated tools). req is valid only
	 * until it is responded to.
	 */
	void (*on_permission)(const struct clm_permission_req *req, void *user);

	/* A tool finished; content is its (possibly truncated) output, outcome
	 * tells the frontend whether it succeeded, failed, or timed out. */
	void (*on_tool_result)(const char *name, const char *content,
	    enum clm_tool_outcome outcome, void *user);

	/* Tool-batch progress, for a ui to render activity. Fired once when a
	 * batch of tool calls starts (completed == 0) and again after each call
	 * finishes, until completed == total. */
	void (*on_tool_batch)(size_t completed, size_t total, void *user);

	/* Why the most recent model response ended. Fired once per response
	 * (a tool turn reports CLM_FINISH_TOOL_CALLS; the final answer reports
	 * CLM_FINISH_STOP, or CLM_FINISH_LENGTH if truncated). A response with
	 * no text and no tool calls then also reports CLM_FINISH_EMPTY. */
	void (*on_finish_reason)(enum clm_finish_reason reason, void *user);

	/* Token usage for a model response, when the server reports it. */
	void (*on_usage)(const struct clm_usage *usage, void *user);

	/* Result of a connectivity probe (clm_agent_check_connection). Fires
	 * with CLM_CONN_CHECKING when a probe starts, then ONLINE or OFFLINE;
	 * detail is a short human string (NULL when ONLINE/CHECKING). */
	void (*on_connection)(
	    enum clm_conn_status status, const char *detail, void *user);

	/* Agent state changed (e.g. for a ui spinner/status line). */
	void (*on_state)(enum clm_agent_state state, void *user);

	/* The turn finished. status is 0 on success, negative errno on failure.
	 */
	void (*on_turn_done)(int status, void *user);

	/* An informational notice worth showing the user, distinct from an
	 * error: the turn is still proceeding (or already succeeded), this
	 * is just a heads-up about something the agent adapted to on its
	 * own. E.g. "this model doesn't support tool calls; continuing
	 * without them for this session." Optional -- NULL is fine, the
	 * underlying behavior happens either way. */
	void (*on_notice)(const char *text, void *user);

	/*
	 * A message was appended to the agent's conversation history (any
	 * role, including the initial system message and internal context
	 * updates). Fires after the message is fully built -- an assistant
	 * tool-call message already carries all of its tool_calls. msg is
	 * BORROWED and valid only for the duration of the callback; its
	 * content may be stored compressed (msg->content_compressed), so
	 * persist it via clm_message_to_json_full() rather than reading
	 * content directly. Does not fire for history rewrites (compaction,
	 * clm_agent_clear_history's discard) or for replays via
	 * clm_agent_restore_history(). Intended for session logging.
	 */
	void (*on_message)(const struct clm_message *msg, void *user);
};

/*
 * Create an agent bound to a host (transport + optional timers; see
 * clm/host.h).
 *
 * The caller OWNS `host` and whatever it wraps (e.g. an event loop): the
 * library uses it but never tears it down. cb may be NULL (no events). user is
 * passed back to every callback. cfg and cb are copied/consumed at the call;
 * host and user must outlive the agent.
 */
CLM_API int clm_agent_new(const struct clm_cfg *cfg, struct clm_host *host,
    const struct clm_callbacks *cb, void *user, struct clm_agent **out);

CLM_API void clm_agent_free(struct clm_agent *agent);

/*
 * Install an optional compressor for history content (see clm/compress.h).
 * NULL (the default after clm_agent_new) stores/serializes history content
 * plain, exactly as before this existed. Intended for RAM-constrained
 * embedders (e.g. ESP32); desktop embedders have no reason to call this.
 * cz is not copied: it must outlive the agent, or until replaced/cleared by
 * another call. Call before submitting any turns -- switching compressors
 * mid-history is unsupported (content already stored under the old
 * compressor could not be read back).
 */
CLM_API void clm_agent_set_compressor(
    struct clm_agent *agent, const struct clm_compressor *cz);

/* A tool result over the cap (estimated tokens or bytes) keeps its head and
 * tail at line boundaries, with a marker line between. The spool function
 * gets the whole output first, stores it where the model's file tools can
 * read it, writes that path into path, and returns 0. Without a spool, or
 * when it fails, the marker gives only the sizes. */
#define CLM_TOOL_SPOOL_MAX (1024 * 1024) /* bytes of output a tool keeps */

typedef int (*clm_spool_fn)(const char *call_id, const char *tool,
    const void *data, size_t len, char *path, size_t pathsz, void *user);

CLM_API void clm_agent_set_spool(
    struct clm_agent *agent, clm_spool_fn fn, void *user);

/* Responses API: put an explicit cache breakpoint after the system prompt,
 * so fresh conversations that share it read it from the cache instead of
 * writing it again. Off by default; other providers ignore it. */
CLM_API void clm_agent_set_cache_system(struct clm_agent *agent, bool on);

/*
 * Submit a user turn. Returns immediately (0 on accepted, negative errno on
 * failure to enqueue). The turn runs as the loop is driven, emitting events
 * via the callbacks and ending with on_turn_done. Do not submit a new turn
 * until on_turn_done for the previous one has fired.
 */
CLM_API int clm_agent_submit(struct clm_agent *agent, const char *prompt);

/*
 * Deliver text from outside the normal turn flow -- e.g. a background job
 * (see clm_tools_register_bg in clm/host_uv.h) reporting its result well
 * after the tool call that started it already completed and returned. If the
 * agent is idle, this behaves exactly like clm_agent_submit(): text is added
 * as a user turn and a new turn starts immediately. If a turn is already in
 * flight (CLM_STATE_THINKING/CLM_STATE_CALLING_TOOL), text is queued and
 * goes into history as a user message at the next LLM call of that same
 * turn -- so a tool chain sees it on its next round trip, not after the
 * whole turn ends. Each queued text becomes its own user message. Text still
 * queued when the turn lands starts one follow-up turn that holds all of it,
 * so a burst of background completions does not cascade into a burst of
 * turns.
 * Returns 0 on success (submitted or queued), negative errno on failure
 * (e.g. -ENOMEM; the notification is dropped in that case).
 */
CLM_API int clm_agent_notify(struct clm_agent *agent, const char *text);

CLM_API enum clm_agent_state clm_agent_get_state(const struct clm_agent *agent);
CLM_API int64_t clm_agent_get_ctx_max(const struct clm_agent *agent);
CLM_API const char *clm_agent_get_last_error(const struct clm_agent *agent);

/*
 * True and clears the flag if a mid-chain autocompact (triggered internally
 * by clm_agent_tools_done() between tool batches, not by an explicit
 * clm_agent_compact() call) failed since the last time this was called.
 * There is no on_turn_done/on_state event dedicated to this -- the whole
 * point of a mid-chain compaction is that the tool chain it interrupted
 * resumes silently rather than ending the turn -- so a UI that wants to
 * surface "autocompact just failed, continuing anyway" (e.g. on the next
 * cb_on_state callback) should poll this rather than expecting a callback.
 * clm_agent_get_last_error() holds the actual error message when this
 * returns true.
 */
CLM_API bool clm_agent_take_mid_chain_compact_error(struct clm_agent *agent);

/*
 * True (once) when a mid-chain autocompact has just started. The UI should
 * print a "compacting..." message so the user knows the pause is intentional.
 * Consuming (clears on read, same pattern as _error above).
 */
CLM_API bool clm_agent_take_mid_chain_compact_started(struct clm_agent *agent);

/*
 * True (once) when a mid-chain autocompact has just completed successfully
 * and the interrupted chain is about to resume. Lets the UI print a
 * completion message. Consuming (clears on read).
 */
CLM_API bool clm_agent_take_mid_chain_compact_succeeded(
    struct clm_agent *agent);

/*
 * True (once) when the agent changed earlier messages in place: the server
 * refused a request, so it dropped the media added since the last assistant
 * message and sent it again. on_message does not report this; rewrite a
 * session log from clm_agent_get_history(). Consuming (clears on read).
 */
CLM_API bool clm_agent_take_history_edited(struct clm_agent *agent);

/*
 * True if the agent's last known context usage is at/above the autocompact
 * threshold (a fixed percentage of ctx_max when known, else a fixed
 * absolute token count -- see the definition in agent.c for the exact calc
 * and rationale). clm_agent_tools_done() already checks this itself
 * in-between tool batches to trigger compaction mid-chain; exposed here too
 * so a frontend (e.g. tui.c's status bar) can reflect the same threshold
 * without keeping its own separate copy of the calc.
 */
CLM_API bool clm_agent_over_autocompact_threshold(
    const struct clm_agent *agent);

/*
 * Probe the API endpoint for reachability (an async GET to its /v1/models).
 * Returns 0 once the probe is enqueued, negative errno on failure to start.
 * The result arrives via the on_connection callback. Safe to call anytime,
 * including while a turn is in flight.
 */
CLM_API int clm_agent_check_connection(struct clm_agent *agent);

/*
 * Query the currently active provider's GET /v1/models catalog (an async
 * GET, same models_url as clm_agent_check_connection's health probe, but
 * this one actually parses the body instead of discarding it). Returns 0
 * once the request is enqueued, negative errno on failure to start.
 *
 * Exactly one of on_models/on_error fires, exactly once, from the same
 * event-loop thread as every other agent callback (see the contract at
 * the top of this header): on_models with a NULL-terminated array of
 * model id strings (valid only for the duration of the call -- copy
 * anything you need to keep), or on_error with a human-readable reason
 * (unreachable, non-2xx, or a response that isn't the expected
 * {"data":[{"id":...}]} shape).
 */
CLM_API int clm_agent_list_models(struct clm_agent *agent,
    void (*on_models)(char **ids, void *user),
    void (*on_error)(const char *msg, void *user), void *user);

/*
 * Like clm_agent_list_models(), but probes an arbitrary provider/endpoint
 * instead of the agent's currently active connection -- e.g. TUI /model
 * completion, which needs a live catalog for whatever provider the user
 * just typed, not necessarily the one the agent is connected to right now.
 * base_url/api_key are used only for the duration of this call (copied or
 * consumed synchronously; no need to keep them alive past it). The agent
 * is used solely for its host transport -- this does not touch or depend
 * on the agent's own connection state.
 */
CLM_API int clm_agent_probe_models(struct clm_agent *agent,
    const char *base_url, enum clm_provider provider, const char *api_key,
    void (*on_models)(char **ids, void *user),
    void (*on_error)(const char *msg, void *user), void *user);

/*
 * Read-only accessors for the connection currently active on a live agent
 * (whatever clm_agent_new/clm_agent_set_provider last set). A frontend
 * needing to change just the model -- keeping the same endpoint/key/
 * dialect -- without a config.lua entry to resolve them from (e.g. an ad
 * hoc model id discovered via clm_agent_list_models) can read these and
 * pass them straight back through clm_agent_set_provider with only
 * cfg.model changed. Pointers are borrowed (owned by the agent) and valid
 * until the next clm_agent_set_provider call or clm_agent_free.
 */
CLM_API const char *clm_agent_get_base_url(struct clm_agent *agent);
CLM_API const char *clm_agent_get_api_key(struct clm_agent *agent);
CLM_API enum clm_provider clm_agent_get_provider(struct clm_agent *agent);

/*
 * Cancel the turn in flight: aborts the model request (or running tools) and
 * ends the turn via on_turn_done with status -ECANCELED. Returns 0 if a turn
 * was cancelled, -EALREADY if a cancel is already unwinding (safe to ignore --
 * the earlier call's on_turn_done still fires exactly once), or another
 * negative errno if nothing was in flight. Safe to call from a callback
 * (e.g. a key handler) -- in particular, safe to call repeatedly (e.g. a user
 * mashing Escape while a killed subprocess takes a moment to actually exit)
 * without re-triggering teardown or duplicating the eventual cancellation.
 */
CLM_API int clm_agent_cancel(struct clm_agent *agent);

/*
 * Reconfigure the LLM provider/model on a live agent: swaps the endpoint,
 * API key, wire dialect, model, and per-model context/rate-limit overrides,
 * without tearing down history, tools, or MCP clients (contrast a full
 * clm_agent_free + clm_agent_new, needed only when the system prompt or
 * tool set also changes -- see clm-config(5)'s agents vs. models split).
 * Safe to call between turns; returns -EBUSY if one is in flight.
 * Returns -EOPNOTSUPP, with the reason in clm_agent_get_last_error(), when
 * the history holds audio and the new model is not known to take audio
 * (cfg->audio), or holds images and the new model takes none (cfg->vision).
 *
 * Only cfg->base_url, api_key, provider, model, context_size, vision,
 * audio, autocompact_pct, rate_tokens_per_sec, and rate_burst are read; the
 * rest of *cfg (system_prompt, tools, max_iterations, ...) is ignored, since
 * this only ever changes the connection, not the agent's behaviour.
 * cfg->base_url is the full chat completions URL (e.g.
 * "http://host/v1/chat/completions"). cfg->api_key may be NULL for
 * no-auth servers. context_size/autocompact_pct/rate_tokens_per_sec/
 * rate_burst of 0 leave the library default in place, same as at
 * clm_agent_new time.
 */
CLM_API int clm_agent_set_provider(
    struct clm_agent *agent, const struct clm_cfg *cfg);

/*
 * Reset conversation history to a fresh single-system-message state --
 * what a new clm_agent_new() with the same system_prompt would start
 * with (current-time stamp re-derived). Tools, MCP clients, and the
 * provider connection are untouched. Safe to call between turns; returns
 * -EBUSY if one is in flight.
 */
CLM_API int clm_agent_clear_history(struct clm_agent *agent);

/*
 * Set the reasoning effort sent with every later request, NULL to take the
 * backend's default. Passed through to the provider ("low" ... "max" on
 * current Anthropic and OpenAI models); the server decides what its model
 * accepts. Returns 0, -EINVAL, or -ENOMEM.
 */
CLM_API int clm_agent_set_effort(struct clm_agent *agent, const char *effort);

/* The effort last set, or NULL if none is in force. Borrowed. */
CLM_API const char *clm_agent_get_effort(const struct clm_agent *agent);

/*
 * Constrain replies to a JSON Schema (structured output). `schema` is the
 * schema object as a JSON string, or NULL to clear it, and applies to every
 * turn until changed. Sent as response_format (OpenAI) or
 * output_config.format (Anthropic). Returns 0, -EINVAL, or -ENOMEM.
 */
CLM_API int clm_agent_set_response_schema(
    struct clm_agent *agent, const char *schema);

/*
 * Limit the output tokens of each reply in a turn; 0 restores the provider
 * default. Sent as max_completion_tokens (OpenAI chat completions),
 * max_tokens (Ollama, Anthropic) or max_output_tokens (Responses). Returns
 * 0 or -EINVAL.
 */
CLM_API int clm_agent_set_max_tokens(
    struct clm_agent *agent, int64_t max_tokens);

/*
 * Add the keys of the JSON object `json` to the body of each turn request,
 * for example {"temperature":0.2,"seed":7}. A key that clm already set in
 * the body keeps clm's value. NULL clears it. Returns 0, -EINVAL (not a
 * JSON object), or -ENOMEM.
 */
CLM_API int clm_agent_set_request_extra(
    struct clm_agent *agent, const char *json);

/*
 * Set the effort of compaction requests. NULL or "session", the default,
 * keeps the session effort. Returns 0, -EINVAL, or -ENOMEM.
 */
CLM_API int clm_agent_set_compact_effort(
    struct clm_agent *agent, const char *effort);

/* The agent's live history, borrowed and valid until the next turn mutates
 * it. For persisting a rewrite (compaction) the on_message callback cannot
 * see; do not hold it across a submit. */
CLM_API const struct clm_history *clm_agent_get_history(
    const struct clm_agent *agent);

/*
 * Append a copy of every non-system message in h to the agent's history,
 * re-applying the agent's compressor on store. Intended for resuming a
 * persisted session: the agent keeps its own freshly built system
 * prologue (a saved system prompt never overrides the current config).
 * Does not fire on_message -- this is a replay, not new conversation.
 * Safe to call between turns; returns -EBUSY if one is in flight,
 * -ENOMEM on allocation failure (history may then hold a partial
 * replay; callers should treat that as fatal for the resume).
 */
CLM_API int clm_agent_restore_history(
    struct clm_agent *agent, const struct clm_history *h);

/*
 * Summarize the conversation and fold old turns into that summary, keeping the
 * system prologue and recent turns. Asynchronous (one model round-trip): fires
 * on_turn_done when finished (unless triggered mid-chain from inside
 * clm_agent_tools_done(), which resumes the interrupted tool chain instead).
 */
CLM_API int clm_agent_compact(struct clm_agent *agent);

/*
 * Answer a permission request from the on_permission callback. Resumes the
 * parked tool invocation: an ALLOW decision runs it, a DENY completes it with
 * a "denied" result the model can see. The _ALWAYS variants also remember the
 * choice for this tool for the rest of the session. May be called from within
 * on_permission (synchronous) or later (async). Returns 0, or negative errno.
 */
CLM_API int clm_tool_permission_respond(struct clm_agent *agent,
    const struct clm_permission_req *req,
    enum clm_permission_decision decision);

/*
 * Add or remove a hook. A pair (fn, user) is one hook: remove takes the same
 * pair add got. Hooks do not outlive the agent. add returns 0 or -ENOMEM;
 * remove returns 0 or -ENOENT.
 */
CLM_API int clm_agent_add_pre_tool_hook(
    struct clm_agent *agent, clm_pre_tool_hook fn, void *user);
CLM_API int clm_agent_remove_pre_tool_hook(
    struct clm_agent *agent, clm_pre_tool_hook fn, void *user);
/*
 * Set the system prompt part named key, or remove it when text is NULL.
 * Parts follow the system prompt in key order in every request, and
 * compaction keeps them. Each change is a new prompt prefix, so use them
 * for state that rarely changes. Returns 0, or negative errno.
 */
CLM_API int clm_agent_set_prompt_part(
    struct clm_agent *agent, const char *key, const char *text);

/*
 * Replace the host facts that clm_cfg.system_prompt_suffix set, or remove
 * them when suffix is NULL. The next turn sends them in a context update.
 * Returns 0, or negative errno.
 */
CLM_API int clm_agent_set_system_prompt_suffix(
    struct clm_agent *agent, const char *suffix);

/* How many pre_tool hooks the agent has. */
CLM_API size_t clm_agent_pre_tool_hook_count(const struct clm_agent *agent);
CLM_API int clm_agent_add_turn_hook(
    struct clm_agent *agent, clm_turn_hook fn, void *user);
CLM_API int clm_agent_remove_turn_hook(
    struct clm_agent *agent, clm_turn_hook fn, void *user);

/*
 * Register a tool. The agent copies def and its strings. The same name may
 * not be registered twice. Returns 0, or negative errno (-EEXIST on a
 * duplicate name, -EINVAL on a malformed def).
 */
CLM_API int clm_tool_add(
    struct clm_agent *agent, const struct clm_tool_def *def);

/*
 * Unregister a tool by name. Safe to call at any time, including with an
 * invocation of that tool still in flight (e.g. awaiting a permission
 * decision, or a slow async call): the tool stops being dispatched to and
 * disappears from the schema advertised to the model immediately, but its
 * bookkeeping is only freed once any in-flight invocation finishes. Returns
 * 0, or -ENOENT if no tool is registered under that name.
 */
CLM_API int clm_tool_remove(struct clm_agent *agent, const char *name);

/* --- accessors usable from inside a tool's invoke fn --- */
CLM_API const char *clm_tool_invocation_name(
    const struct clm_tool_invocation *inv);
CLM_API const char *clm_tool_invocation_args(
    const struct clm_tool_invocation *inv);
/*
 * The host's native loop/context (clm_host.ctx) for tools that need to reach
 * the underlying platform — e.g. a subprocess tool casting it back to its
 * uv_loop_t*. Returns NULL if the host exposes no context. Most tools ignore
 * it.
 */
CLM_API void *clm_tool_invocation_loop(const struct clm_tool_invocation *inv);
CLM_API size_t clm_tool_invocation_output_cap(
    const struct clm_tool_invocation *inv);
CLM_API uint64_t clm_tool_invocation_timeout_ms(
    const struct clm_tool_invocation *inv);

/*
 * Optional: register a cancel callback the framework calls if the invocation
 * times out, so the tool can abort in-flight work (e.g. kill a subprocess).
 * The tool must still report completion afterwards. Call from invoke().
 */
CLM_API void clm_tool_invocation_set_cancel(struct clm_tool_invocation *inv,
    void (*cancel)(struct clm_tool_invocation *inv, void *user), void *user);

/*
 * Report a tool result. Exactly one of these per invocation. content/msg/buf
 * are copied. clm_tool_fail records the result as "[tool failed: <msg>]" so
 * the model sees the error. Output is clamped to the invocation's output cap.
 *
 * clm_tool_complete assumes content is a NUL-terminated C string (its length
 * is taken via strlen); a tool whose output may itself contain embedded NUL
 * bytes (binary data) must use clm_tool_complete_buf instead, which takes an
 * explicit length and never truncates at a zero byte.
 */
CLM_API void clm_tool_complete(
    struct clm_tool_invocation *inv, const char *content);
CLM_API void clm_tool_complete_buf(
    struct clm_tool_invocation *inv, struct clm_buffer buf);

/*
 * Complete with text and one image. The text says what the image is; the
 * image goes to the model with the result, in each provider's shape. data
 * is copied before this returns.
 */
CLM_API void clm_tool_complete_image(struct clm_tool_invocation *inv,
    const char *text, const char *media_type, const uint8_t *data, size_t len);

/*
 * Complete with text and one image given as padded base64. The image type
 * comes from its bytes. Bad data, an unknown type or an image over 5 MB
 * completes with the text and a note in place of the image.
 */
CLM_API void clm_tool_complete_image_base64(struct clm_tool_invocation *inv,
    const char *text, const char *b64, size_t b64len);

/*
 * Complete with text and one audio file: WAV, MP3, FLAC, Ogg or AIFF, by
 * media type ("audio/wav", "audio/mpeg", ...). The audio goes to the model
 * only when it is known to take audio; otherwise the text gets a note in
 * its place. data is copied before this returns.
 */
CLM_API void clm_tool_complete_audio(struct clm_tool_invocation *inv,
    const char *text, const char *media_type, const uint8_t *data, size_t len);

/*
 * Complete with text and one audio file given as padded base64. The type
 * comes from its bytes. Bad data, an unknown type or audio over 20 MiB
 * completes with the text and a note in place of the audio.
 */
CLM_API void clm_tool_complete_audio_base64(struct clm_tool_invocation *inv,
    const char *text, const char *b64, size_t b64len);
CLM_API void clm_tool_fail(struct clm_tool_invocation *inv, const char *msg);

CLM_API void clm_agent_free_ptr(struct clm_agent **agent);
#define _cleanup_clm_ __attribute__((cleanup(clm_agent_free_ptr)))

#endif /* CLM_H */
