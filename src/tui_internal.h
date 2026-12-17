// SPDX-License-Identifier: ISC
/*
 * Shared internal state between tui.c and complete.c (not installed, not a
 * public API -- just splitting one translation unit's private struct across
 * two files that both need it, the same way the rest of this codebase uses
 * opaque handles + accessors for real module boundaries, except here the
 * "module" is this one binary's TUI and there's no ABI to keep stable).
 */
#ifndef CLM_TUI_INTERNAL_H
#define CLM_TUI_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <curses.h>
#include <uv.h>

#include "clm/clm.h"
#include "clm/session.h"
#include "bringup.h"

struct clm_proc; /* libclmproc, used by the "! <cmd>" shell escape */

struct clm_host;
struct clm_lua_cfg;

/* Style buckets, mapped to curses attributes in seg_attr() (tui.c). */
/* Tally slots: commands, files read, files written, other tools, events. */
#define CLM_TALLY_N 5

enum ui_style {
	ST_NORMAL,
	ST_USER,     /* the user's prompt echo */
	ST_ASSIST,   /* assistant answer text */
	ST_PERM,     /* tool-permission prompt (orange) */
	ST_REASON,   /* dim "thinking" channel */
	ST_TOOL,     /* tool invocation summary line */
	ST_TOOL_OUT, /* tool output body (collapsible) */
	ST_EVENT,    /* background event body (collapsible) */
	ST_ERROR,    /* failures */
	ST_TIMEOUT,  /* timed-out tool */
	ST_META,     /* dim meta notes */
	ST_BATCH,    /* per-tool-call tally line ("-- ran 1 command"); a
	              * distinct style from ST_META purely so rebuild_render
	              * (tui.c) can find tool-call cluster boundaries without
	              * guessing from other ST_META text */
};

/* One styled run of transcript source text (queued by a callback). */
struct seg {
	enum ui_style style;
	char *text;
	/* Valid only when style == ST_BATCH: the {cmd, read, write, other}
	 * tally this segment's line was formatted from -- kept as numbers
	 * (not just the rendered text) so several older ST_BATCH segments
	 * can be summed into one combined aggregate line at render time (see
	 * rebuild_render/push_collapsed_summary in tui.c). */
	int cnt[CLM_TALLY_N];
};

struct ui;

/* One slash command. aliases is space-separated, or NULL. */
struct ui_command {
	const char *name;
	const char *aliases;
	const char *args;
	const char *help;
	void (*fn)(struct ui *u, const char *arg);
};

extern const struct ui_command ui_commands[];
extern const size_t ui_ncommands;

/* The built-in command a word of length len names, by name or alias. */
const struct ui_command *ui_command_find(const char *word, size_t len);

/* One run of rendered text with a resolved curses attribute, ready to draw. */
struct rseg {
	int attr;
	char *text;
	/* False when text points into the source span it was built from,
	 * which is the common case for anything rendered verbatim. */
	bool owned;
};

/* A queued steering prompt. prefix, when set, is sent to the model ahead of
 * text but not echoed in the transcript. A "! <cmd>" result is a prefix with
 * empty text: the transcript showed it when the command ran. */
struct steering_item {
	char *text;
	char *prefix;
};

struct ui {
	uv_loop_t *loop;
	struct clm_host *host;
	/* The agent and what hangs off it: plugins, MCP clients, the peer
	 * socket. Started and stopped together, see bringup.h. */
	struct clm_front_agent fa;
	struct clm_lua_cfg *lcfg;       /* kept alive for /agent switching */
	const char *plugin_dir;         /* NULL = use XDG default */
	const char *const *opt_plugins; /* -P names, NULL-terminated */
	char **opt_owned;     /* opt_plugins after /plugin load, or NULL */
	char *plugin_confirm; /* /plugin load awaiting y/n, or NULL */
	struct clm_session *session; /* NULL = session logging disabled */
	/* The agent's system prompt suffix: host facts, the scratch dir and
	 * the session id. It follows the session. */
	char *host_block;

	uv_poll_t stdin_poll;
	uv_timer_t repaint;
	uv_timer_t health;
	uv_signal_t winch;
	uv_signal_t term; /* SIGTERM: exit the way /quit does */
	uv_signal_t hup;  /* SIGHUP: the same */

	SCREEN *screen; /* newterm's screen, so exit can delscreen it */
	WINDOW *txt;    /* scrolling transcript */
	WINDOW *stat;   /* status bar */
	WINDOW *in;     /* input box (grows upward as text wraps) */
	int in_h;       /* current input box height in rows */

	/* Transcript source: an accumulating list of styled spans (text may
	 * contain newlines; ST_ASSIST spans hold raw markdown). */
	struct seg *segs;
	size_t nsegs, cap_segs;
	unsigned gen; /* bumped whenever the source list changes */

	/* Render cache: source resolved to (curses-attr, text) runs -- markdown
	 * expanded, styles flattened. Rebuilt when gen or width changes, then
	 * wrapped into the viewport. */
	struct rseg *rsegs;
	size_t nrsegs, cap_rsegs;
	unsigned built_gen;
	int built_width;

	/* Wrap-position cache: wrap_row[i]/wrap_col[i] hold the cursor
	 * position (row, col) immediately before rsegs[i] is walked, for
	 * width wrap_width; index nrsegs (i.e. one past the last real rseg)
	 * holds the position where the transient steering-queue tail begins
	 * (see draw_transcript). Filled by wrap_walk (tui.c) the first time
	 * it does a full pass after rebuild_render invalidates it; reused
	 * as-is by every repaint tick until the next rebuild, since rsegs
	 * never change shape without one (rebuild_render always frees and
	 * repushes from scratch) -- this is what lets an idle repaint tick
	 * (fires every 80ms while dirty/busy, whether or not new content
	 * arrived) skip re-walking the whole transcript with mbrtowc/wcwidth.
	 */
	int *wrap_row, *wrap_col;
	size_t cap_wrap;
	int wrap_width;
	bool wrap_valid;

	size_t
	    scroll; /* wrapped rows scrolled up from the bottom; 0 = follow */
	int last_total; /* wrapped row count as of the last draw_transcript
	                 * call, so a growing transcript can adjust scroll
	                 * to hold the viewport's absolute position steady
	                 * (see draw_transcript) instead of scroll's
	                 * bottom-relative distance silently letting new
	                 * rows drag the view along with them. -1 = not
	                 * yet painted. */

	/*
	 * Input line editor (byte buffer, UTF-8; cursor is a byte offset).
	 * Grown on demand through ui_input_reserve: a pasted build log runs
	 * to tens of kilobytes, and silently dropping the tail of one is
	 * worse than any allocation it costs.
	 */
	char *input;
	size_t input_cap;
	size_t input_len;
	size_t input_pos;
	char *kill;
	size_t kill_cap;
	size_t kill_len;

	/* Bumped on every key handled in handle_keys() (tui.c), including the
	 * TAB that starts a completion pass. An async completion source
	 * (complete.c, e.g. a live /v1/models fetch) snapshots this at
	 * request time and compares it when its result arrives; a mismatch
	 * means the user has since typed something else, pressed TAB again,
	 * or submitted the line, so the result is stale and is dropped
	 * rather than reaching back into an input line that's moved on. */
	uint64_t complete_generation;

	/* Status model. */
	char *model;         /* displayed in status bar (owned) */
	char *agent_name;    /* displayed in status bar (owned) */
	char *provider_name; /* config.lua providers[] entry name, displayed in
	                      * status bar (owned); NULL if unknown/literal */
	enum clm_agent_state state;
	enum clm_conn_status conn;
	char conn_detail[64];
	char usage[96];
	/* /effort override for this session, "" when config decides. Survives
	 * the agent rebuild a /model or /agent switch does. */
	char effort_override[16];
	/* Tail of the session id, shown in the status bar so it can be read
	 * out without digging through the transcript. Empty when logging is
	 * off. */
	char session_short[16];
	/* Run every tool call without asking (--allow-all-tools). For an
	 * agent nobody is watching; the status bar says so. */
	bool allow_all;
	/* Run tool calls without asking, but a pre_tool hook may still block
	 * a call or ask (--auto, /auto). Needs a hook to be on. */
	bool auto_mode;
	/* A compaction is in flight (auto or /compact): its completion has to
	 * rewrite the session log, which on_message cannot see. */
	bool compacting;
	int64_t ctx_used;    /* tokens carried forward, for the context gauge */
	bool autocompacting; /* true while cb_turn_done re-enters for a compact
	                        attempt */
	char batch[64];
	int spinner;
	bool busy;           /* a turn is in flight */
	bool started_assist; /* assistant text seen this turn */
	/* Peer messages that came while a reply streamed: head, text pairs,
	 * shown once the reply ends. See cb_peer_message. */
	char **peer_held;
	size_t npeer_held;
	enum clm_agent_state
	    prev_state; /* track transitions for steering injection */

	/* Permission prompt queue: requests arrive in bursts (batched tool
	 * calls) and we present them one at a time. */
	const struct clm_permission_req **perm_queue;
	size_t perm_count;
	size_t perm_cap;
	bool perm_showing; /* true when a prompt is displayed awaiting input */

	/* Plugin commands in flight: count, the last name, and a generation
	 * that Escape bumps to drop their results. */
	int cmd_live;
	char cmd_name[48];
	unsigned cmd_gen;

	/* Help popup (^G, /help): drawn over the transcript while open. */
	WINDOW *help;
	bool help_shown;
	int help_top; /* first line shown */

	/* Tool-batch tally, for the aggregate summary line. */
	int n_cmd, n_read, n_write, n_other;

	bool
	    expand_output; /* show full tool output vs. an ellipsized preview */
	bool built_expand; /* expand_output value the cache was built with */
	bool show_reasoning; /* render the dim "thinking" channel */
	bool
	    built_reasoning; /* show_reasoning value the cache was built with */

	/* Mid-turn steering: input typed while a turn is in flight injects at
	 * the next decision point (tool batch done, thinking done), instead of
	 * waiting for turn completion. Drained ASAP when agent reaches a pause
	 * point. */
	struct steering_item *steering_queue;
	size_t steering_nqueue, steering_cap;

	/* The "! <cmd>" shell escape: one command may be in flight. shell_cmd
	 * keeps the command text for the done callback. */
	struct clm_proc *shell_proc;

	/* One-shot subscription-OAuth login (/oauth <provider> login + finish):
	 * `login` generates PKCE and prints the authorize URL, storing the
	 * verifier + provider here; `finish <token>` exchanges the pasted
	 * code using it. In-memory, so login and finish must happen in the
	 * same session. */
	bool oauth_pending;
	char oauth_provider[64];
	char oauth_verifier[128];
	char oauth_state[128]; /* OAuth state for the pending login (CSRF check)
	                        */
	char *shell_cmd;

	/* Prompts the transcript already shows as the user's, so cb_message
	 * does not show them again as events. */
	char *echoed[8];
	size_t n_echoed;

	/* --forever: NULL normally; when set, this fixed prompt is
	 * auto-resubmitted every time a turn completes and nothing else is
	 * queued, so the agent keeps going without a human re-prompting it. */
	const char *forever_prompt;

	/*
	 * Submitted-prompt history for Up/Down recall. hist_pos == nhist means
	 * "the live line"; browsing up saves the live line in hist_saved so
	 * Down past the newest entry restores it (readline-style).
	 */
	char **hist;
	size_t nhist, cap_hist;
	size_t hist_bytes; /* live text held for recall, see HIST_MAX_BYTES */
	size_t hist_pos;
	char *hist_saved; /* live line parked while browsing history */

	bool color;       /* print text in color, otherwise just attributes */
	bool dirty;       /* repaint requested */
	bool full_redraw; /* force an artifact-free repaint (resize / ^L) */
	bool quit;
};

/* Append styled text to the transcript source (tui.c). Used by complete.c
 * to show candidate lists / errors the same way any other UI message is
 * shown. */
void ui_push(struct ui *u, enum ui_style style, const char *text);

/* Make room for `need` bytes plus a terminator in u->input. False on OOM,
 * leaving the buffer as it was. */
bool ui_input_reserve(struct ui *u, size_t need);

/* The plugin directory: -p, or the XDG default. Free the result. */
char *tui_plugin_dir(const struct ui *u);

/* If input[input_pos - 1] is a ':' that closes a ":shortcode:" run right
 * behind the cursor, replace that whole span with the looked-up emoji
 * glyph. No-op if there's no match. Shared between live typing
 * (input_char, tui.c) and tab completion (complete.c). */
void tui_expand_emoji_at_cursor(struct ui *u);

#endif /* CLM_TUI_INTERNAL_H */
