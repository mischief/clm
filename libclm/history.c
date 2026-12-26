// SPDX-License-Identifier: ISC
#include "clm/history.h"
#include "clm/cleanup.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clm/internal.h"
#include "useful.h"
#include "banned.h"
#include "useful.h"

void
clm_tool_result_free(struct clm_tool_result *r)
{
	if (r == NULL)
		return;
	free(r->tool_call_id);
	free(r->content);
	free(r);
}

void
clm_history_init(struct clm_history *h)
{
	TAILQ_INIT(h);
}

static void
clm_tool_call_free(struct clm_tool_call *tc)
{
	if (tc) {
		free(tc->id);
		free(tc->name);
		free(tc->args);
		free(tc);
	}
}

static void
drop_attachments(struct clm_message *m)
{
	for (size_t i = 0; i < m->n_attachments; i++) {
		free(m->attachments[i].media_type);
		free(m->attachments[i].data);
	}
	free(m->attachments);
	m->attachments = NULL;
	m->n_attachments = 0;
}

static void
clm_message_free(struct clm_message *m)
{
	if (m) {
		free(m->content);
		free(m->tool_call_id);
		free(m->tool_name);
		free(m->reasoning);
		free(m->reasoning_items);
		free(m->reasoning_model);
		free(m->reasoning_url);
		drop_attachments(m);
		struct clm_tool_call *tc, *tc_next;
		for (tc = TAILQ_FIRST(&m->tool_calls); tc != NULL;
		    tc = tc_next) {
			tc_next = TAILQ_NEXT(tc, entries);
			TAILQ_REMOVE(&m->tool_calls, tc, entries);
			clm_tool_call_free(tc);
		}
		free(m);
	}
}

void
clm_history_free(struct clm_history *h)
{
	struct clm_message *m, *m_next;
	for (m = TAILQ_FIRST(h); m != NULL; m = m_next) {
		m_next = TAILQ_NEXT(m, entries);
		TAILQ_REMOVE(h, m, entries);
		clm_message_free(m);
	}
}

int
clm_message_add_attachment(struct clm_message *m, const char *media_type,
    const uint8_t *data, size_t len)
{
	struct clm_attachment *na, *a;

	ASSERT_RETURN(m != NULL && media_type != NULL, -EINVAL);
	ASSERT_RETURN(data != NULL || len == 0, -EINVAL);
	na = realloc(m->attachments, (m->n_attachments + 1) * sizeof(*na));
	if (na == NULL)
		return -ENOMEM;
	m->attachments = na;
	a = &na[m->n_attachments];
	a->media_type = strdup(media_type);
	a->data = malloc(len > 0 ? len : 1);
	if (a->media_type == NULL || a->data == NULL) {
		free(a->media_type);
		free(a->data);
		return -ENOMEM;
	}
	if (len > 0)
		memcpy(a->data, data, len);
	a->len = len;
	m->n_attachments++;
	return 0;
}

/* {"type":"input_audio","input_audio":{"data":"<base64>","format":"wav"}} */
static cJSON *
audio_part(const struct clm_attachment *a, const char *format)
{
	cJSON *part = cJSON_CreateObject();
	cJSON *ia = cJSON_CreateObject();
	char *b64 = malloc(clm_base64_len(a->len) + 1);

	if (part == NULL || ia == NULL || b64 == NULL)
		goto fail;
	clm_base64_encode(a->data, a->len, b64);
	if (cJSON_AddStringToObject(ia, "data", b64) == NULL ||
	    cJSON_AddStringToObject(ia, "format", format) == NULL)
		goto fail;
	free(b64);
	b64 = NULL;
	if (cJSON_AddStringToObject(part, "type", "input_audio") == NULL)
		goto fail;
	cJSON_AddItemToObject(part, "input_audio", ia);
	return part;
fail:
	free(b64);
	cJSON_Delete(ia);
	cJSON_Delete(part);
	return NULL;
}

/* {"type":"image_url","image_url":{"url":"data:<type>;base64,<data>"}},
 * or an input_audio part for audio. */
static cJSON *
attachment_part(const struct clm_attachment *a)
{
	const char *format = clm_audio_format(a->media_type);
	cJSON *part, *iu;
	size_t pre;
	char *url;

	if (format != NULL)
		return audio_part(a, format);
	part = cJSON_CreateObject();
	iu = cJSON_CreateObject();
	pre = strlen("data:;base64,") + strlen(a->media_type);
	url = malloc(pre + clm_base64_len(a->len) + 1);
	if (part == NULL || iu == NULL || url == NULL)
		goto fail;
	(void)snprintf(url, pre + 1, "data:%s;base64,", a->media_type);
	clm_base64_encode(a->data, a->len, url + pre);
	if (cJSON_AddStringToObject(iu, "url", url) == NULL)
		goto fail;
	free(url);
	url = NULL;
	if (cJSON_AddStringToObject(part, "type", "image_url") == NULL)
		goto fail;
	cJSON_AddItemToObject(part, "image_url", iu);
	return part;
fail:
	free(url);
	cJSON_Delete(iu);
	cJSON_Delete(part);
	return NULL;
}

/* Turn msg's string content into a parts array: the text, then one
 * image_url or input_audio part per attachment. */
static int
content_to_parts(cJSON *msg, const struct clm_message *m)
{
	cJSON *parts = cJSON_CreateArray();
	const char *text = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(msg, "content"));

	if (parts == NULL)
		return -ENOMEM;
	if (text != NULL && text[0] != '\0') {
		cJSON *tp = cJSON_CreateObject();

		if (tp == NULL ||
		    cJSON_AddStringToObject(tp, "type", "text") == NULL ||
		    cJSON_AddStringToObject(tp, "text", text) == NULL) {
			cJSON_Delete(tp);
			cJSON_Delete(parts);
			return -ENOMEM;
		}
		cJSON_AddItemToArray(parts, tp);
	}
	for (size_t i = 0; i < m->n_attachments; i++) {
		cJSON *ip = attachment_part(&m->attachments[i]);

		if (ip == NULL) {
			cJSON_Delete(parts);
			return -ENOMEM;
		}
		cJSON_AddItemToArray(parts, ip);
	}
	cJSON_DeleteItemFromObjectCaseSensitive(msg, "content");
	cJSON_AddItemToObject(msg, "content", parts);
	return 0;
}

static struct clm_message *
clm_message_create(enum clm_role role)
{
	struct clm_message *m = calloc(1, sizeof(struct clm_message));
	if (m == NULL)
		return NULL;

	m->role = role;
	TAILQ_INIT(&m->tool_calls);
	return m;
}

/*
 * Duplicate content (exactly len bytes -- embedded NULs are not special, this
 * never calls strlen) into m->content and set m->content_len to len, capped
 * at UINT16_MAX (a single message cannot exceed 64 KiB - 1; content longer
 * than that is truncated to fit). Every insertion path routes through here
 * (via this function or the message_set_content text wrapper below) so
 * content_len is never stale or left unset. A NULL content is a no-op:
 * m->content stays NULL, m->content_len stays 0.
 *
 * If cz is non-NULL and content is at least cz->min_len bytes, content is
 * compressed via cz->write before storing; m->content_compressed is set and
 * m->content_len becomes the compressed length. Falls back to plain storage
 * (content_compressed = false) if cz is NULL, content is too short,
 * compression fails, or the compressed result is not actually smaller.
 */
/* Length of the valid UTF-8 sequence at s[0..len), or 0 if invalid. */
static size_t
utf8_seq(const uint8_t *s, size_t len)
{
	size_t need;

	if (s[0] < 0x80)
		return 1;
	if ((s[0] & 0xE0) == 0xC0 && s[0] >= 0xC2)
		need = 1;
	else if ((s[0] & 0xF0) == 0xE0)
		need = 2;
	else if ((s[0] & 0xF8) == 0xF0 && s[0] <= 0xF4)
		need = 3;
	else
		return 0;
	if (need >= len)
		return 0;
	for (size_t k = 1; k <= need; k++)
		if ((s[k] & 0xC0) != 0x80)
			return 0;
	/* Overlong forms, surrogates, and code points past U+10FFFF. */
	if ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] > 0x9F) ||
	    (s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] > 0x8F))
		return 0;
	return need + 1;
}

/*
 * A copy of s with each byte that is not valid UTF-8 replaced by U+FFFD,
 * or NULL when s is valid as it is. A request with invalid UTF-8 fails at
 * the server on every later turn, so history never holds any.
 */
static char *
utf8_repair(const char *s, size_t len, size_t *out_len)
{
	const uint8_t *u = (const uint8_t *)s;
	size_t i = 0, bad = 0, n;
	char *out, *p;

	while (i < len) {
		n = utf8_seq(u + i, len - i);
		bad += n == 0;
		i += n == 0 ? 1 : n;
	}
	if (bad == 0)
		return NULL;
	out = malloc(len + bad * 2 + 1);
	if (out == NULL)
		return NULL;
	for (i = 0, p = out; i < len;) {
		n = utf8_seq(u + i, len - i);
		if (n == 0) {
			memcpy(p, "\xEF\xBF\xBD", 3);
			p += 3;
			i++;
		} else {
			memcpy(p, s + i, n);
			p += n;
			i += n;
		}
	}
	*p = '\0';
	*out_len = (size_t)(p - out);
	return out;
}

static int
message_set_content_len(struct clm_message *m, const char *content, size_t len,
    const struct clm_compressor *cz)
{
	autofree char *repaired = NULL;
	size_t rlen = 0;

	if (content == NULL) {
		free(m->content);
		m->content = NULL;
		m->content_len = 0;
		m->content_compressed = false;
		return 0;
	}

	if ((repaired = utf8_repair(content, len, &rlen)) != NULL) {
		content = repaired;
		len = rlen;
	}
	if (len > UINT16_MAX) {
		/* Cut on a character boundary, not inside one. */
		len = UINT16_MAX;
		while (len > 0 && ((uint8_t)content[len] & 0xC0) == 0x80)
			len--;
	}

	if (cz != NULL && cz->write != NULL && len >= cz->min_len) {
		char *packed = NULL;
		size_t packed_len = 0;
		if (cz->write(cz->ctx, content, len, &packed, &packed_len) ==
		        0 &&
		    packed_len < len && packed_len <= UINT16_MAX) {
			free(m->content);
			m->content = packed;
			m->content_len = (uint16_t)packed_len;
			m->content_compressed = true;
			return 0;
		}
		free(
		    packed); /* NULL-safe: discard a failed/unhelpful attempt */
	}

	char *copy = malloc(len + 1);
	if (copy == NULL)
		return -ENOMEM;
	if (len > 0)
		memcpy(copy, content, len);
	copy[len] = '\0';

	free(m->content);
	m->content = copy;
	m->content_len = (uint16_t)len;
	m->content_compressed = false;
	return 0;
}

/* Text-content convenience wrapper: content is a NUL-terminated C string,
 * length taken via strlen. Callers whose content may hold embedded NUL bytes
 * (e.g. binary tool output) must call message_set_content_len directly with
 * the real byte count instead. */
static int
message_set_content(
    struct clm_message *m, const char *content, const struct clm_compressor *cz)
{
	return message_set_content_len(
	    m, content, content ? strlen(content) : 0, cz);
}

int
clm_message_set_reasoning(
    struct clm_message *m, const char *text, size_t len, bool key_reasoning)
{
	autofree char *repaired = NULL;
	size_t rlen = 0;
	char *copy;

	ASSERT_RETURN(m != NULL, -EINVAL);
	ASSERT_RETURN(m->role == CLM_ROLE_ASSISTANT, -EINVAL);
	if (text == NULL || len == 0) {
		free(m->reasoning);
		m->reasoning = NULL;
		m->reasoning_key = false;
		return 0;
	}
	if ((repaired = utf8_repair(text, len, &rlen)) != NULL) {
		text = repaired;
		len = rlen;
	}
	copy = strndup(text, len);
	if (copy == NULL)
		return -ENOMEM;
	free(m->reasoning);
	m->reasoning = copy;
	m->reasoning_key = key_reasoning;
	return 0;
}

int
clm_message_set_reasoning_items(struct clm_message *m, const char *items,
    const char *model, const char *url)
{
	char *icopy = NULL, *mcopy = NULL, *ucopy = NULL;

	ASSERT_RETURN(m != NULL, -EINVAL);
	ASSERT_RETURN(m->role == CLM_ROLE_ASSISTANT, -EINVAL);
	if (items != NULL && model != NULL && url != NULL) {
		icopy = strdup(items);
		mcopy = strdup(model);
		ucopy = strdup(url);
		if (icopy == NULL || mcopy == NULL || ucopy == NULL) {
			free(icopy);
			free(mcopy);
			free(ucopy);
			return -ENOMEM;
		}
	}
	free(m->reasoning_items);
	free(m->reasoning_model);
	free(m->reasoning_url);
	m->reasoning_items = icopy;
	m->reasoning_model = mcopy;
	m->reasoning_url = ucopy;
	return 0;
}

/* Add the parsed reasoning items, their model and URL to obj. A string
 * that does not parse as an array is left out. */
static int
add_reasoning_items(cJSON *obj, const struct clm_message *m)
{
	cJSON *items;

	if (m->reasoning_items == NULL || m->reasoning_model == NULL ||
	    m->reasoning_url == NULL)
		return 0;
	items = cJSON_Parse(m->reasoning_items);
	if (!cJSON_IsArray(items)) {
		cJSON_Delete(items);
		return 0;
	}
	if (!cJSON_AddItemToObject(obj, "reasoning_items", items)) {
		cJSON_Delete(items);
		return -ENOMEM;
	}
	if (cJSON_AddStringToObject(
	        obj, "reasoning_model", m->reasoning_model) == NULL ||
	    cJSON_AddStringToObject(obj, "reasoning_url", m->reasoning_url) ==
	        NULL)
		return -ENOMEM;
	return 0;
}

/*
 * Replace old conversation turns with a single summary message, keeping the
 * leading system message(s) and the most recent whole user turns verbatim.
 *
 * The cut always lands on a user-message boundary walked back from the tail:
 * a tool exchange (assistant tool_calls -> tool results) lives entirely within
 * one user turn, so cutting only at user messages never orphans a tool result
 * from its call. keep_recent is the number of trailing user turns to preserve;
 * the summary is injected as a framed user message right after the system
 * prologue (the chat template forbids a non-leading system message).
 *
 * Fallback for agentic histories: a headless/forever-mode run has ONE user
 * message ever (the initial mission prompt) followed by an arbitrarily long
 * autonomous chain of tool exchanges inside that single turn. The user-boundary
 * walk above then finds no cut, and compaction is a permanent no-op -- which is
 * how a live agent got stuck re-summarizing its entire history after every tool
 * round-trip, discarding the summary each time (the "compact forever" loop:
 * over threshold -> summarize full history -> fold nothing -> still over
 * threshold). So when no user cut exists, we cut at tool-exchange boundaries
 * instead: keep the last keep_recent assistant-with-tool_calls messages (each
 * heads one exchange; its results follow it), fold everything older. This is
 * equally split-safe -- a result can never precede its own call, so removing a
 * prefix that ends just before an exchange head never orphans a result. The
 * mission user message is treated as part of the prologue and kept verbatim:
 * it is the only statement of what the agent is supposed to be doing, and
 * trusting a lossy LLM summary to re-state the mission is how agents wander
 * off-task after compaction.
 *
 * Returns the number of messages folded into the summary (0 = nothing old
 * enough to compact; the history is unchanged and no summary was inserted),
 * or a negative errno. Callers should treat 0 as "no progress", not success:
 * re-triggering compaction on an unchanged history will no-op forever.
 */
/* Rough wire size of one stored message: content plus its JSON scaffolding
 * and any tool calls hanging off it. */
static size_t
message_bytes(const struct clm_message *m)
{
	const struct clm_tool_call *tc;
	size_t n = (size_t)m->content_len + 32;

	TAILQ_FOREACH(tc, &m->tool_calls, entries)
	n += (tc->name != NULL ? strlen(tc->name) : 0) +
	    (tc->args != NULL ? strlen(tc->args) : 0) + 48;
	return n;
}

/*
 * Replace [start, cut) with one summary message. Returns how many messages
 * were folded, or a negative errno; nothing is touched on failure.
 */
static int
fold_range(struct clm_history *h, struct clm_message *start,
    struct clm_message *cut, const char *summary,
    const struct clm_compressor *cz)
{
	struct clm_message *m, *summ;
	int folded = 0;

	summ = clm_message_create(CLM_ROLE_USER);
	if (summ == NULL)
		return -ENOMEM;
	if (message_set_content(summ, summary, cz) < 0) {
		clm_message_free(summ);
		return -ENOMEM;
	}

	m = start;
	while (m != NULL && m != cut) {
		struct clm_message *next = TAILQ_NEXT(m, entries);

		TAILQ_REMOVE(h, m, entries);
		clm_message_free(m);
		folded++;
		m = next;
	}
	TAILQ_INSERT_BEFORE(cut, summ, entries);
	return folded;
}

/*
 * A message the history can be cut at without orphaning anything: the start
 * of a user turn, or the assistant message that opens a tool exchange (its
 * results follow it, so they stay together).
 */
static bool
is_cut_point(const struct clm_message *m)
{
	if (m->role == CLM_ROLE_USER)
		return true;
	return m->role == CLM_ROLE_ASSISTANT && !TAILQ_EMPTY(&m->tool_calls);
}

int
clm_history_compact_within(struct clm_history *h, const char *summary,
    size_t keep_bytes, size_t keep_min_turns, const struct clm_compressor *cz)
{
	struct clm_message *m, *sys_last = NULL, *first_nonsys;
	struct clm_message *cut = NULL, *newest_cut = NULL;
	size_t bytes = 0, removed = 0, turns = 0;

	if (h == NULL || summary == NULL)
		return -EINVAL;

	TAILQ_FOREACH(m, h, entries)
	{
		if (m->role != CLM_ROLE_SYSTEM)
			break;
		sys_last = m;
	}
	first_nonsys = m;
	if (first_nonsys == NULL)
		return 0;

	/*
	 * Never keep more than half of what is there. Asking to fold a
	 * history that already fits the budget is a request to shrink it --
	 * stepping one boundary forward would remove less than the summary
	 * adds, which is reported as no progress at all.
	 */
	{
		size_t total = 0;

		for (m = first_nonsys; m != NULL; m = TAILQ_NEXT(m, entries))
			total += message_bytes(m);
		if (keep_bytes > total / 2)
			keep_bytes = total / 2;
	}

	/*
	 * Walk back keeping cut points while they fit. A turn's tool chain can
	 * exceed the budget alone, so an exchange head counts as a cut point:
	 * a whole-turn floor leaves the history above the threshold that
	 * triggered the fold, and the caller folds again forever.
	 */
	for (m = TAILQ_LAST(h, clm_history); m != NULL && m != sys_last;
	    m = TAILQ_PREV(m, clm_history, entries)) {
		bytes += message_bytes(m);
		if (!is_cut_point(m))
			continue;
		if (newest_cut == NULL)
			newest_cut = m;
		if (bytes > keep_bytes)
			break;
		cut = m;
		if (m->role == CLM_ROLE_USER && ++turns >= keep_min_turns &&
		    bytes > keep_bytes)
			break;
	}

	/*
	 * Cutting at the first message folds nothing, so step forward to the
	 * next boundary: the whole history fitting the budget still means a
	 * caller who asked for a fold gets one.
	 */
	if (cut == first_nonsys) {
		for (m = TAILQ_NEXT(first_nonsys, entries); m != NULL;
		    m = TAILQ_NEXT(m, entries))
			if (is_cut_point(m))
				break;
		cut = m;
	}
	/* Not even the newest exchange fits the budget: keep it anyway, so
	 * the agent has something to continue from. */
	if (cut == NULL)
		cut = newest_cut;
	if (cut == NULL || cut == first_nonsys)
		return 0;

	for (m = first_nonsys; m != NULL && m != cut;
	    m = TAILQ_NEXT(m, entries))
		removed += message_bytes(m);

	/* Folding one summary into another of the same size is not progress,
	 * however many messages it moves: a positive return tells the caller
	 * the history shrank. */
	if (removed <= strlen(summary) + 32)
		return 0;

	return fold_range(h, first_nonsys, cut, summary, cz);
}

int
clm_history_compact(struct clm_history *h, const char *summary,
    size_t keep_recent, const struct clm_compressor *cz)
{
	struct clm_message *m, *cut = NULL, *sys_last = NULL, *summ;
	struct clm_message *first_nonsys, *start;
	size_t users_seen = 0;
	int folded = 0;

	if (h == NULL || summary == NULL)
		return -EINVAL;
	if (keep_recent == 0)
		return -EINVAL;

	/* Find the end of the leading system prologue (kept as-is). */
	TAILQ_FOREACH(m, h, entries)
	{
		if (m->role != CLM_ROLE_SYSTEM)
			break;
		sys_last = m;
	}
	first_nonsys = m; /* first message we might summarize, or NULL */
	if (first_nonsys == NULL)
		return 0;     /* nothing but system messages */
	start = first_nonsys; /* first message actually folded */

	/*
	 * Walk backward from the tail, counting user messages. The cut is the
	 * keep_recent-th user message from the end -- the oldest turn we keep.
	 * Everything strictly before it (and after the system prologue) is
	 * summarized. Cutting at a user message keeps whole turns, so tool
	 * pairs stay intact.
	 */
	for (m = TAILQ_LAST(h, clm_history); m != NULL;
	    m = TAILQ_PREV(m, clm_history, entries)) {
		if (m == sys_last)
			break;
		if (m->role == CLM_ROLE_USER) {
			users_seen++;
			if (users_seen == keep_recent) {
				cut = m;
				break;
			}
		}
	}

	/*
	 * No user-boundary cut: single-user-turn agentic history (see the
	 * function comment). Extend the prologue through the first user
	 * message (the mission), then cut at the keep_recent-th exchange head
	 * (assistant message carrying tool_calls) walked back from the tail.
	 */
	if (cut == NULL || cut == first_nonsys) {
		struct clm_message *mission = NULL;
		size_t heads_seen = 0;

		for (m = first_nonsys; m != NULL; m = TAILQ_NEXT(m, entries)) {
			if (m->role == CLM_ROLE_USER) {
				mission = m;
				break;
			}
		}
		start = mission != NULL ? TAILQ_NEXT(mission, entries)
		                        : first_nonsys;
		if (start == NULL)
			return 0; /* mission is the whole tail */

		cut = NULL;
		for (m = TAILQ_LAST(h, clm_history); m != NULL && m != mission;
		    m = TAILQ_PREV(m, clm_history, entries)) {
			if (m == sys_last)
				break;
			if (m->role == CLM_ROLE_ASSISTANT &&
			    !TAILQ_EMPTY(&m->tool_calls)) {
				heads_seen++;
				if (heads_seen == keep_recent) {
					cut = m;
					break;
				}
			}
		}
		if (cut == NULL || cut == start)
			return 0; /* <= keep_recent exchanges: nothing to fold
			           */
	}

	/* Build the summary message before mutating, so a failure is a no-op.
	 */
	summ = clm_message_create(CLM_ROLE_USER);
	if (summ == NULL)
		return -ENOMEM;
	if (message_set_content(summ, summary, cz) < 0) {
		clm_message_free(summ);
		return -ENOMEM;
	}

	/* Remove [start .. cut) and free them. */
	m = start;
	while (m != NULL && m != cut) {
		struct clm_message *next = TAILQ_NEXT(m, entries);
		TAILQ_REMOVE(h, m, entries);
		clm_message_free(m);
		folded++;
		m = next;
	}

	/* Insert the summary where the old turns were: before the kept tail. */
	TAILQ_INSERT_BEFORE(cut, summ, entries);
	return folded;
}

struct clm_message *
clm_history_add_system(
    struct clm_history *h, const char *content, const struct clm_compressor *cz)
{
	struct clm_message *m = clm_message_create(CLM_ROLE_SYSTEM);
	if (m == NULL)
		return NULL;

	if (message_set_content(m, content, cz) < 0) {
		clm_message_free(m);
		return NULL;
	}

	TAILQ_INSERT_TAIL(h, m, entries);
	return m;
}

struct clm_message *
clm_history_add_user(
    struct clm_history *h, const char *content, const struct clm_compressor *cz)
{
	struct clm_message *m = clm_message_create(CLM_ROLE_USER);
	if (m == NULL)
		return NULL;

	if (message_set_content(m, content, cz) < 0) {
		clm_message_free(m);
		return NULL;
	}

	TAILQ_INSERT_TAIL(h, m, entries);
	return m;
}

struct clm_message *
clm_history_add_assistant_text(
    struct clm_history *h, const char *content, const struct clm_compressor *cz)
{
	struct clm_message *m = clm_message_create(CLM_ROLE_ASSISTANT);
	if (m == NULL)
		return NULL;

	if (message_set_content(m, content, cz) < 0) {
		clm_message_free(m);
		return NULL;
	}

	TAILQ_INSERT_TAIL(h, m, entries);
	return m;
}

struct clm_message *
clm_history_add_assistant_tool_calls(
    struct clm_history *h, const char *content, const struct clm_compressor *cz)
{
	struct clm_message *m = clm_message_create(CLM_ROLE_ASSISTANT);
	if (m == NULL)
		return NULL;

	/* comment text beside the calls is kept on the same message, like
	 * reasoning. content/content_len default NULL/0 from calloc when the
	 * reply carried no text. */
	if (content != NULL && message_set_content(m, content, cz) < 0) {
		clm_message_free(m);
		return NULL;
	}

	TAILQ_INSERT_TAIL(h, m, entries);
	return m;
}

struct clm_message *
clm_history_add_tool_result(struct clm_history *h, const char *tool_call_id,
    const char *tool_name, const char *content, size_t content_len,
    const struct clm_compressor *cz)
{
	struct clm_message *m = clm_message_create(CLM_ROLE_TOOL);
	if (m == NULL)
		return NULL;

	if (tool_call_id) {
		m->tool_call_id = strdup(tool_call_id);
		if (m->tool_call_id == NULL) {
			clm_message_free(m);
			return NULL;
		}
	}

	if (tool_name) {
		m->tool_name = strdup(tool_name);
		if (m->tool_name == NULL) {
			clm_message_free(m);
			return NULL;
		}
	}

	if (message_set_content_len(m, content, content_len, cz) < 0) {
		clm_message_free(m);
		return NULL;
	}

	TAILQ_INSERT_TAIL(h, m, entries);
	return m;
}

int
clm_history_drop_recent_attachments(struct clm_history *h)
{
	struct clm_message *m;
	int dropped = 0;

	if (h == NULL)
		return -EINVAL;
	for (m = TAILQ_LAST(h, clm_history);
	    m != NULL && m->role != CLM_ROLE_ASSISTANT;
	    m = TAILQ_PREV(m, clm_history, entries)) {
		size_t na = m->n_attachments, audio = 0;

		if (na == 0)
			continue;
		for (size_t i = 0; i < na; i++)
			if (strncmp(
			        m->attachments[i].media_type, "audio/", 6) == 0)
				audio++;
		/* Compressed content cannot take a note without the
		 * decompressor; the media goes all the same. */
		if (!m->content_compressed) {
			autofree char *note = NULL;
			const char *what = audio == na ? "audio"
			    : audio == 0               ? "image"
			                               : "image and audio";

			if (asprintf(&note,
			        "%s%s[%s dropped: the server refused the "
			        "request that carried it]",
			        m->content != NULL ? m->content : "",
			        m->content != NULL && m->content[0] != '\0'
			            ? "\n"
			            : "",
			        what) < 0 ||
			    message_set_content(m, note, NULL) < 0)
				return -ENOMEM;
		}
		drop_attachments(m);
		dropped += (int)na;
	}
	return dropped;
}

int
clm_history_supersede_tool(
    struct clm_history *h, const char *tool_name, const char *stub)
{
	struct clm_message *m, *batch_head = NULL;
	int stubbed = 0;

	if (h == NULL || tool_name == NULL || stub == NULL)
		return -EINVAL;

	/*
	 * Find the assistant message that opened the current batch: results
	 * recorded after it belong to in-flight sibling invocations and must
	 * survive (two calls to the same tool in one batch would otherwise
	 * stub each other's fresh output).
	 */
	for (m = TAILQ_LAST(h, clm_history); m != NULL;
	    m = TAILQ_PREV(m, clm_history, entries)) {
		if (m->role == CLM_ROLE_ASSISTANT &&
		    !TAILQ_EMPTY(&m->tool_calls)) {
			batch_head = m;
			break;
		}
	}

	TAILQ_FOREACH(m, h, entries)
	{
		if (m == batch_head)
			break;
		if (m->role != CLM_ROLE_TOOL || m->tool_name == NULL)
			continue;
		if (strcmp(m->tool_name, tool_name) != 0)
			continue;
		/* Already stubbed on an earlier pass: leave the bytes alone. */
		if (!m->content_compressed && m->content != NULL &&
		    strcmp(m->content, stub) == 0)
			continue;
		/* No compressor here: the stub is always short and plain, never
		 * worth compressing, and re-stubbing must not leave a stale
		 * content_compressed flag from the content it replaces. */
		if (message_set_content(m, stub, NULL) < 0)
			return -ENOMEM;
		/* A superseded screenshot must not be sent again either. */
		drop_attachments(m);
		stubbed++;
	}

	return stubbed;
}

/* True if the run of CLM_ROLE_TOOL messages starting at `first` contains one
 * with tool_call_id == id. Stops at the first non-tool message. */
static bool
tool_result_present(struct clm_message *first, const char *id)
{
	struct clm_message *scan;

	if (id == NULL)
		return false;
	for (scan = first; scan != NULL && scan->role == CLM_ROLE_TOOL;
	    scan = TAILQ_NEXT(scan, entries)) {
		if (scan->tool_call_id != NULL &&
		    strcmp(scan->tool_call_id, id) == 0)
			return true;
	}
	return false;
}

/* The first tool result for id after `from`, anywhere later in history. */
static struct clm_message *
tool_result_later(struct clm_message *from, const char *id)
{
	struct clm_message *scan;

	if (id == NULL)
		return NULL;
	for (scan = TAILQ_NEXT(from, entries); scan != NULL;
	    scan = TAILQ_NEXT(scan, entries))
		if (scan->role == CLM_ROLE_TOOL && scan->tool_call_id != NULL &&
		    strcmp(scan->tool_call_id, id) == 0)
			return scan;
	return NULL;
}

int
clm_history_repair_dangling_tool_calls(struct clm_history *h)
{
	struct clm_message *m, *next;
	int repaired = 0;

	if (h == NULL)
		return -EINVAL;

	for (m = TAILQ_FIRST(h); m != NULL; m = next) {
		struct clm_message *batch_first, *insert_after, *scan;
		struct clm_tool_call *tc;

		next = TAILQ_NEXT(m, entries);

		if (m->role != CLM_ROLE_ASSISTANT ||
		    TAILQ_EMPTY(&m->tool_calls))
			continue;

		/* Insert after any results already there, to preserve order
		 * and not mistake a repair for a real later result. */
		batch_first = next;
		insert_after = m;
		for (scan = batch_first;
		    scan != NULL && scan->role == CLM_ROLE_TOOL;
		    scan = TAILQ_NEXT(scan, entries))
			insert_after = scan;

		TAILQ_FOREACH(tc, &m->tool_calls, entries)
		{
			struct clm_message *synth, *late;

			if (tool_result_present(batch_first, tc->id))
				continue;

			/* A result that arrived after other messages moves up
			 * next to its call: providers want it there. */
			late = tool_result_later(insert_after, tc->id);
			if (late != NULL) {
				TAILQ_REMOVE(h, late, entries);
				TAILQ_INSERT_AFTER(
				    h, insert_after, late, entries);
				insert_after = late;
				repaired++;
				continue;
			}

			synth = clm_message_create(CLM_ROLE_TOOL);
			if (synth == NULL)
				return -ENOMEM;

			if (tc->id != NULL) {
				synth->tool_call_id = strdup(tc->id);
				if (synth->tool_call_id == NULL) {
					clm_message_free(synth);
					return -ENOMEM;
				}
			}
			if (tc->name != NULL) {
				synth->tool_name = strdup(tc->name);
				if (synth->tool_name == NULL) {
					clm_message_free(synth);
					return -ENOMEM;
				}
			}
			if (message_set_content(synth,
			        "[tool result missing: session ended before "
			        "this tool call finished]",
			        NULL) < 0) {
				clm_message_free(synth);
				return -ENOMEM;
			}

			TAILQ_INSERT_AFTER(h, insert_after, synth, entries);
			insert_after = synth;
			repaired++;
		}
	}

	return repaired;
}

struct clm_tool_call *
clm_message_add_tool_call(
    struct clm_message *m, const char *id, const char *name, const char *args)
{
	if (m == NULL || m->role != CLM_ROLE_ASSISTANT)
		return NULL;

	struct clm_tool_call *tc = calloc(1, sizeof(struct clm_tool_call));
	if (tc == NULL)
		return NULL;

	if (id) {
		tc->id = strdup(id);
		if (tc->id == NULL)
			goto fail;
	}

	if (name) {
		tc->name = strdup(name);
		if (tc->name == NULL)
			goto fail;
	}

	if (args) {
		tc->args = strdup(args);
		if (tc->args == NULL)
			goto fail;
	}

	TAILQ_INSERT_TAIL(&m->tool_calls, tc, entries);
	return tc;

fail:
	clm_tool_call_free(tc);
	return NULL;
}

static cJSON *
clm_tool_call_to_json(const struct clm_tool_call *tc)
{
	cJSON *tool_call = cJSON_CreateObject();
	if (tool_call == NULL)
		return NULL;

	if (tc->id) {
		cJSON_AddItemToObject(
		    tool_call, "id", cJSON_CreateString(tc->id));
	}
	cJSON_AddItemToObject(
	    tool_call, "type", cJSON_CreateString("function"));

	cJSON *func = cJSON_CreateObject();
	if (func == NULL) {
		cJSON_Delete(tool_call);
		return NULL;
	}

	if (tc->name) {
		cJSON_AddItemToObject(
		    func, "name", cJSON_CreateString(tc->name));
	}
	if (tc->args) {
		/* Borrowed, not copied: tool arguments can be large and the
		 * tree never outlives the message it came from. */
		cJSON_AddItemToObject(
		    func, "arguments", cJSON_CreateStringReference(tc->args));
	}
	cJSON_AddItemToObject(tool_call, "function", func);

	return tool_call;
}

static cJSON *
clm_message_to_json(
    const struct clm_message *m, const struct clm_compressor *cz)
{
	json_cleanup cJSON *msg = NULL;
	msg = cJSON_CreateObject();
	if (msg == NULL)
		return NULL;

	const char *role_str = NULL;
	switch (m->role) {
	case CLM_ROLE_SYSTEM:
		role_str = "system";
		break;
	case CLM_ROLE_USER:
		role_str = "user";
		break;
	case CLM_ROLE_ASSISTANT:
		role_str = "assistant";
		break;
	case CLM_ROLE_TOOL:
		role_str = "tool";
		break;
	}

	cJSON *jrole = cJSON_CreateString(role_str);
	if (jrole == NULL)
		return NULL;
	cJSON_AddItemToObject(msg, "role", jrole);

	if (m->content) {
		char *plain = m->content;
		bool free_plain = false;

		if (m->content_compressed) {
			/* Content was stored compressed but there is no
			 * decompressor to reverse it -- a caller/config
			 * mismatch, not recoverable here. */
			ASSERT_RETURN(cz != NULL && cz->read != NULL, NULL);
			if (cz->read(cz->ctx, m->content, m->content_len,
			        &plain) < 0)
				return NULL;
			free_plain = true;
		}

		/* Content the message already holds plain is borrowed; a
		 * decompressed copy has to be copied, since it goes away
		 * with this scope. */
		cJSON *jcontent = free_plain
		    ? cJSON_CreateString(plain)
		    : cJSON_CreateStringReference(plain);
		if (free_plain)
			free(plain);
		if (jcontent == NULL)
			return NULL;
		cJSON_AddItemToObject(msg, "content", jcontent);
	} else if (m->role == CLM_ROLE_ASSISTANT) {
		cJSON_AddItemToObject(msg, "content", cJSON_CreateNull());
	}

	if (m->n_attachments > 0 && content_to_parts(msg, m) < 0)
		return NULL;

	if (m->role == CLM_ROLE_TOOL) {
		if (m->tool_call_id) {
			cJSON *jtid = cJSON_CreateString(m->tool_call_id);
			if (jtid == NULL)
				return NULL;
			cJSON_AddItemToObject(msg, "tool_call_id", jtid);
		}
	}

	if (m->role == CLM_ROLE_ASSISTANT && !TAILQ_EMPTY(&m->tool_calls)) {
		cJSON *tool_calls_arr = cJSON_CreateArray();
		if (tool_calls_arr == NULL)
			return NULL;

		struct clm_tool_call *tc;
		TAILQ_FOREACH(tc, &m->tool_calls, entries)
		{
			cJSON *tc_json = clm_tool_call_to_json(tc);
			if (tc_json == NULL) {
				cJSON_Delete(tool_calls_arr);
				return NULL;
			}
			cJSON_AddItemToArray(tool_calls_arr, tc_json);
		}
		cJSON_AddItemToObject(msg, "tool_calls", tool_calls_arr);
	}

	if (m->role == CLM_ROLE_ASSISTANT && m->reasoning != NULL) {
		cJSON *jr = cJSON_CreateStringReference(m->reasoning);

		if (jr == NULL)
			return NULL;
		cJSON_AddItemToObject(msg,
		    m->reasoning_key ? "reasoning" : "reasoning_content", jr);
	}
	if (m->role == CLM_ROLE_ASSISTANT && add_reasoning_items(msg, m) < 0)
		return NULL;

	cJSON *ret = msg;
	msg = NULL;
	return ret;
}

static const char *
role_to_str(enum clm_role role)
{
	switch (role) {
	case CLM_ROLE_SYSTEM:
		return "system";
	case CLM_ROLE_USER:
		return "user";
	case CLM_ROLE_ASSISTANT:
		return "assistant";
	case CLM_ROLE_TOOL:
		return "tool";
	}
	return NULL;
}

static int
role_from_str(const char *s, enum clm_role *out)
{
	if (s == NULL)
		return -EINVAL;
	if (strcmp(s, "system") == 0)
		*out = CLM_ROLE_SYSTEM;
	else if (strcmp(s, "user") == 0)
		*out = CLM_ROLE_USER;
	else if (strcmp(s, "assistant") == 0)
		*out = CLM_ROLE_ASSISTANT;
	else if (strcmp(s, "tool") == 0)
		*out = CLM_ROLE_TOOL;
	else
		return -EINVAL;
	return 0;
}

cJSON *
clm_message_to_json_full(
    const struct clm_message *m, const struct clm_compressor *cz)
{
	json_cleanup cJSON *msg = NULL;

	if (m == NULL)
		return NULL;

	msg = cJSON_CreateObject();
	if (msg == NULL)
		return NULL;

	if (cJSON_AddStringToObject(msg, "role", role_to_str(m->role)) == NULL)
		return NULL;

	if (m->content) {
		char *plain = m->content;
		bool free_plain = false;

		if (m->content_compressed) {
			/* Stored compressed but no decompressor to reverse it:
			 * caller/config mismatch, not recoverable here. */
			ASSERT_RETURN(cz != NULL && cz->read != NULL, NULL);
			if (cz->read(cz->ctx, m->content, m->content_len,
			        &plain) < 0)
				return NULL;
			free_plain = true;
		}

		cJSON *jcontent =
		    cJSON_AddStringToObject(msg, "content", plain);
		if (free_plain)
			free(plain);
		if (jcontent == NULL)
			return NULL;
	}

	if (m->tool_call_id &&
	    cJSON_AddStringToObject(msg, "tool_call_id", m->tool_call_id) ==
	        NULL)
		return NULL;

	if (m->tool_name &&
	    cJSON_AddStringToObject(msg, "tool_name", m->tool_name) == NULL)
		return NULL;

	if (m->reasoning != NULL &&
	    (cJSON_AddStringToObject(msg, "reasoning", m->reasoning) == NULL ||
	        (m->reasoning_key &&
	            cJSON_AddStringToObject(
	                msg, "reasoning_key", "reasoning") == NULL)))
		return NULL;
	if (add_reasoning_items(msg, m) < 0)
		return NULL;

	if (!TAILQ_EMPTY(&m->tool_calls)) {
		cJSON *arr = cJSON_AddArrayToObject(msg, "tool_calls");
		if (arr == NULL)
			return NULL;

		struct clm_tool_call *tc;
		TAILQ_FOREACH(tc, &m->tool_calls, entries)
		{
			cJSON *jtc = cJSON_CreateObject();
			if (jtc == NULL)
				return NULL;
			cJSON_AddItemToArray(arr, jtc);
			if (tc->id &&
			    cJSON_AddStringToObject(jtc, "id", tc->id) == NULL)
				return NULL;
			if (tc->name &&
			    cJSON_AddStringToObject(jtc, "name", tc->name) ==
			        NULL)
				return NULL;
			if (tc->args &&
			    cJSON_AddStringToObject(jtc, "args", tc->args) ==
			        NULL)
				return NULL;
		}
	}

	cJSON *ret = msg;
	msg = NULL;
	return ret;
}

int
clm_message_from_json(
    struct clm_history *h, const cJSON *obj, const struct clm_compressor *cz)
{
	const cJSON *jrole, *jcontent, *jtcs;
	const char *content = NULL;
	enum clm_role role;
	struct clm_message *m;

	if (h == NULL || obj == NULL || !cJSON_IsObject(obj))
		return -EINVAL;

	jrole = cJSON_GetObjectItemCaseSensitive(obj, "role");
	if (role_from_str(cJSON_GetStringValue((cJSON *)jrole), &role) < 0)
		return -EINVAL;

	jcontent = cJSON_GetObjectItemCaseSensitive(obj, "content");
	if (jcontent != NULL) {
		if (!cJSON_IsString(jcontent))
			return -EINVAL;
		content = cJSON_GetStringValue((cJSON *)jcontent);
	}

	switch (role) {
	case CLM_ROLE_SYSTEM:
		m = clm_history_add_system(h, content, cz);
		return m != NULL ? 0 : -ENOMEM;
	case CLM_ROLE_USER:
		m = clm_history_add_user(h, content, cz);
		return m != NULL ? 0 : -ENOMEM;
	case CLM_ROLE_TOOL: {
		const char *tid = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(obj, "tool_call_id"));
		const char *tname = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(obj, "tool_name"));
		m = clm_history_add_tool_result(h, tid, tname, content,
		    content != NULL ? strlen(content) : 0, cz);
		return m != NULL ? 0 : -ENOMEM;
	}
	case CLM_ROLE_ASSISTANT:
		break;
	}

	const char *reasoning = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(obj, "reasoning"));
	const char *rkey = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(obj, "reasoning_key"));
	bool key_reasoning = rkey != NULL && strcmp(rkey, "reasoning") == 0;

	jtcs = cJSON_GetObjectItemCaseSensitive(obj, "tool_calls");
	if (jtcs != NULL && !cJSON_IsArray(jtcs))
		return -EINVAL;
	if (jtcs == NULL) {
		m = clm_history_add_assistant_text(h, content, cz);
		if (m == NULL)
			return -ENOMEM;
	} else {
		m = clm_history_add_assistant_tool_calls(h, content, cz);
		if (m == NULL)
			return -ENOMEM;
	}

	if (reasoning != NULL &&
	    clm_message_set_reasoning(
	        m, reasoning, strlen(reasoning), key_reasoning) < 0)
		goto fail_nomem;
	{
		const cJSON *jitems =
		    cJSON_GetObjectItemCaseSensitive(obj, "reasoning_items");
		const char *rmodel = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(obj, "reasoning_model"));
		const char *rurl = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(obj, "reasoning_url"));

		if (cJSON_IsArray(jitems) && rmodel != NULL && rurl != NULL) {
			autofree char *items = cJSON_PrintUnformatted(jitems);

			if (items == NULL ||
			    clm_message_set_reasoning_items(
			        m, items, rmodel, rurl) < 0)
				goto fail_nomem;
		}
	}
	if (jtcs == NULL)
		return 0;

	const cJSON *jtc;
	cJSON_ArrayForEach(jtc, jtcs)
	{
		if (!cJSON_IsObject(jtc))
			goto fail_inval;
		const char *id = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(jtc, "id"));
		const char *name = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(jtc, "name"));
		const char *args = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(jtc, "args"));
		if (clm_message_add_tool_call(m, id, name, args) == NULL)
			goto fail_nomem;
	}

	return 0;

fail_inval:
	TAILQ_REMOVE(h, m, entries);
	clm_message_free(m);
	return -EINVAL;

fail_nomem:
	TAILQ_REMOVE(h, m, entries);
	clm_message_free(m);
	return -ENOMEM;
}

cJSON *
clm_history_to_json(
    const struct clm_history *h, const struct clm_compressor *cz)
{
	cJSON *messages_arr = cJSON_CreateArray();
	if (messages_arr == NULL)
		return NULL;

	struct clm_message *m;

	TAILQ_FOREACH(m, h, entries)
	{
		cJSON *msg_json = clm_message_to_json(m, cz);

		if (msg_json == NULL) {
			cJSON_Delete(messages_arr);
			return NULL;
		}
		cJSON_AddItemToArray(messages_arr, msg_json);
	}

	return messages_arr;
}
