// SPDX-License-Identifier: ISC
/*
 * OpenAI Responses API provider ops (see clm/provider.h for the seam this
 * fills). Newer OpenAI models (e.g. gpt-5.6-luna, gpt-5.6-sol) reject tool
 * calls on /v1/chat/completions when the backend injects a reasoning_effort
 * parameter incompatible with that endpoint; OpenAI's own guidance is to use
 * /v1/responses for function tools with these models. This translates the
 * canonical chat-completions-shaped request/response/stream (see
 * clm/provider.h) to and from that API's structurally different shape:
 *
 *   - request:            {model, input, stream, tools, ...}
 *   - non-streaming reply: output[] array of typed items (message,
 *                          function_call, reasoning) instead of choices[]
 *   - streaming reply:     response.output_text.delta /
 *                          response.function_call_arguments.delta /
 *                          response.completed events instead of
 *                          choices[].delta chunks
 *
 * Tool definitions are flat ({type:"function", name, description,
 * parameters}, no nested "function" object) and tool results are fed back
 * as {type:"function_call_output", call_id, output} input items rather than
 * a "tool" role message -- both translated at build_request() the same way
 * provider_anthropic.c translates its own structural differences.
 *
 * When llm->prev_response_id is set, the agent has already removed the
 * messages the server holds, and the request continues that response.
 */
#include <stdlib.h>
#include <string.h>

#include <cjson/cJSON.h>

#include "clm/cleanup.h"
#include "clm/provider.h"
#include "banned.h"

#define CLM_RESPONSES_MAX_OUTPUT_TOKENS 64000

/* Convert one canonical tool_calls[] entry ({id, type, function:{name,
 * arguments}}) into a Responses API function_call input item -- the shape
 * this API expects when replaying an assistant turn that made tool calls
 * back into the input array (so the model sees its own prior call). */
static cJSON *
tool_call_to_function_call_item(const cJSON *tc)
{
	cJSON *item, *func, *jid, *jname, *jargs;

	item = cJSON_CreateObject();
	if (item == NULL)
		return NULL;

	cJSON_AddItemToObject(
	    item, "type", cJSON_CreateString("function_call"));

	jid = cJSON_GetObjectItemCaseSensitive(tc, "id");
	cJSON_AddItemToObject(item, "call_id",
	    cJSON_CreateString(
	        jid != NULL && cJSON_IsString(jid) ? jid->valuestring : ""));

	func = cJSON_GetObjectItemCaseSensitive(tc, "function");
	jname = func ? cJSON_GetObjectItemCaseSensitive(func, "name") : NULL;
	cJSON_AddItemToObject(item, "name",
	    cJSON_CreateString(jname != NULL && cJSON_IsString(jname)
	            ? jname->valuestring
	            : ""));

	jargs =
	    func ? cJSON_GetObjectItemCaseSensitive(func, "arguments") : NULL;
	cJSON_AddItemToObject(item, "arguments",
	    cJSON_CreateString(jargs != NULL && cJSON_IsString(jargs)
	            ? jargs->valuestring
	            : "{}"));

	return item;
}

/*
 * Translate the canonical messages[] array into a Responses API input[]
 * array. Takes ownership of `messages` (always deletes it). Returns a new
 * array on success, or NULL on OOM/malformed input.
 *
 * system  -> input item {role:"system", content:text}
 * user    -> input item {role:"user", content:text}
 * assistant, no tool_calls -> {role:"assistant", content:text}
 * assistant, tool_calls    -> one function_call item per call (text, if
 *                             any, is dropped -- Responses API has no slot
 *                             for "text alongside tool calls" on replay;
 *                             the original response already delivered it)
 * tool    -> {type:"function_call_output", call_id, output}
 */
/*
 * A chat-completions parts array in responses spelling: "text" becomes
 * "input_text", an "image_url" part becomes "input_image" with the
 * data URL, and an "input_audio" part becomes a text note. Used both for
 * message content and for a function_call_output output, which the
 * Responses API also takes as a parts list.
 */
static cJSON *
convert_parts(const cJSON *parts)
{
	cJSON *out = cJSON_CreateArray();
	const cJSON *p;

	if (out == NULL)
		return NULL;
	cJSON_ArrayForEach(p, parts)
	{
		const char *type = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(p, "type"));
		cJSON *item = cJSON_CreateObject();
		const char *val = NULL, *key = NULL, *ntype = NULL;

		if (item == NULL) {
			cJSON_Delete(out);
			return NULL;
		}
		if (type != NULL && strcmp(type, "text") == 0) {
			ntype = "input_text";
			key = "text";
			val = cJSON_GetStringValue(
			    cJSON_GetObjectItemCaseSensitive(p, "text"));
		} else if (type != NULL && strcmp(type, "image_url") == 0) {
			ntype = "input_image";
			key = "image_url";
			val = cJSON_GetStringValue(
			    cJSON_GetObjectItemCaseSensitive(
			        cJSON_GetObjectItemCaseSensitive(
			            p, "image_url"),
			        "url"));
		} else if (type != NULL && strcmp(type, "input_audio") == 0) {
			/* Sent as a note: the audio models are on chat
			 * completions only. */
			ntype = "input_text";
			key = "text";
			val = "[audio omitted: this API does not take audio]";
		}
		if (ntype == NULL || val == NULL) {
			cJSON_Delete(item);
			continue;
		}
		if (cJSON_AddStringToObject(item, "type", ntype) == NULL ||
		    cJSON_AddStringToObject(item, key, val) == NULL) {
			cJSON_Delete(item);
			cJSON_Delete(out);
			return NULL;
		}
		cJSON_AddItemToArray(out, item);
	}
	return out;
}

/* content, whether a string or a parts array, in responses spelling. */
static cJSON *
convert_content(const cJSON *content)
{
	if (cJSON_IsArray(content))
		return convert_parts(content);
	return cJSON_CreateString(
	    cJSON_IsString(content) ? content->valuestring : "");
}

static const char *
role_of(const cJSON *m)
{
	const cJSON *r = m ? cJSON_GetObjectItemCaseSensitive(m, "role") : NULL;

	return cJSON_IsString(r) ? r->valuestring : "";
}

/* The system prompt as a developer message whose last part
 * carries an explicit cache breakpoint. OpenAI places its implicit
 * breakpoint after the latest user message, so without this a new
 * conversation writes the shared prompt to the cache again. */
static cJSON *
cached_system_item(const cJSON *jcontent)
{
	cJSON *item = cJSON_CreateObject();
	cJSON *parts = convert_content(jcontent);
	cJSON *last, *bp;

	if (item == NULL || parts == NULL) {
		cJSON_Delete(item);
		cJSON_Delete(parts);
		return NULL;
	}
	if (cJSON_IsString(parts)) {
		cJSON *arr = cJSON_CreateArray();
		cJSON *p = cJSON_CreateObject();

		if (arr == NULL || p == NULL) {
			cJSON_Delete(arr);
			cJSON_Delete(p);
			cJSON_Delete(parts);
			cJSON_Delete(item);
			return NULL;
		}
		cJSON_AddItemToObject(
		    p, "type", cJSON_CreateString("input_text"));
		cJSON_AddItemToObject(
		    p, "text", cJSON_CreateString(parts->valuestring));
		cJSON_AddItemToArray(arr, p);
		cJSON_Delete(parts);
		parts = arr;
	}
	last = cJSON_GetArrayItem(parts, cJSON_GetArraySize(parts) - 1);
	bp = cJSON_CreateObject();
	if (last != NULL && bp != NULL) {
		cJSON_AddItemToObject(
		    bp, "mode", cJSON_CreateString("explicit"));
		cJSON_AddItemToObject(last, "prompt_cache_breakpoint", bp);
	} else {
		cJSON_Delete(bp);
	}
	cJSON_AddItemToObject(item, "role", cJSON_CreateString("developer"));
	cJSON_AddItemToObject(item, "content", parts);
	return item;
}

/*
 * Put an assistant message's stored reasoning items into out, before its
 * own items. Only items from this model at this URL go back: the server
 * encrypts or signs them with its own key, and rejects items from another
 * model. Returns -1 on allocation failure.
 */
static int
replay_reasoning(cJSON *out, const cJSON *m, const char *model, const char *url)
{
	const char *rmodel = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(m, "reasoning_model"));
	const char *rurl = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(m, "reasoning_url"));
	const cJSON *item;

	if (rmodel == NULL || model == NULL || strcmp(rmodel, model) != 0 ||
	    rurl == NULL || url == NULL || strcmp(rurl, url) != 0)
		return 0;
	cJSON_ArrayForEach(
	    item, cJSON_GetObjectItemCaseSensitive(m, "reasoning_items"))
	{
		cJSON *dup;

		if (!cJSON_IsObject(item))
			continue;
		dup = cJSON_Duplicate(item, true);
		if (dup == NULL || !cJSON_AddItemToArray(out, dup)) {
			cJSON_Delete(dup);
			return -1;
		}
	}
	return 0;
}

static cJSON *
convert_messages(
    cJSON *messages, bool cache_system, const char *model, const char *url)
{
	json_cleanup cJSON *in = messages;
	cJSON *out;
	int i, n, sys_end = -1;

	out = cJSON_CreateArray();
	if (out == NULL)
		return NULL;

	n = cJSON_GetArraySize(in);
	/* The breakpoint goes after the leading run of system messages. */
	while (cache_system && sys_end + 1 < n &&
	    strcmp(role_of(cJSON_GetArrayItem(in, sys_end + 1)), "system") == 0)
		sys_end++;
	for (i = 0; i < n; i++) {
		cJSON *m = cJSON_GetArrayItem(in, i);
		cJSON *jrole =
		    m ? cJSON_GetObjectItemCaseSensitive(m, "role") : NULL;
		cJSON *jcontent =
		    m ? cJSON_GetObjectItemCaseSensitive(m, "content") : NULL;
		const char *role =
		    cJSON_IsString(jrole) ? jrole->valuestring : "";

		if (i == sys_end) {
			cJSON *item = cached_system_item(jcontent);

			if (item == NULL) {
				cJSON_Delete(out);
				return NULL;
			}
			cJSON_AddItemToArray(out, item);
			continue;
		}
		if (strcmp(role, "tool") == 0) {
			cJSON *jtid =
			    cJSON_GetObjectItemCaseSensitive(m, "tool_call_id");
			cJSON *item = cJSON_CreateObject();

			if (item == NULL) {
				cJSON_Delete(out);
				return NULL;
			}
			cJSON_AddItemToObject(item, "type",
			    cJSON_CreateString("function_call_output"));
			cJSON_AddItemToObject(item, "call_id",
			    cJSON_CreateString(
			        cJSON_IsString(jtid) ? jtid->valuestring : ""));
			cJSON_AddItemToObject(
			    item, "output", convert_content(jcontent));
			cJSON_AddItemToArray(out, item);
			continue;
		}

		{
			cJSON *tool_calls = m
			    ? cJSON_GetObjectItemCaseSensitive(m, "tool_calls")
			    : NULL;

			if (strcmp(role, "assistant") == 0 &&
			    replay_reasoning(out, m, model, url) < 0) {
				cJSON_Delete(out);
				return NULL;
			}
			if (strcmp(role, "assistant") == 0 &&
			    cJSON_IsArray(tool_calls) &&
			    cJSON_GetArraySize(tool_calls) > 0) {
				int j, m2 = cJSON_GetArraySize(tool_calls);

				for (j = 0; j < m2; j++) {
					cJSON *tc =
					    cJSON_GetArrayItem(tool_calls, j);
					cJSON *item = tc
					    ? tool_call_to_function_call_item(
					          tc)
					    : NULL;

					if (item != NULL)
						cJSON_AddItemToArray(out, item);
				}
				continue;
			}

			{
				cJSON *item = cJSON_CreateObject();

				if (item == NULL) {
					cJSON_Delete(out);
					return NULL;
				}
				cJSON_AddItemToObject(
				    item, "role", cJSON_CreateString(role));
				cJSON_AddItemToObject(
				    item, "content", convert_content(jcontent));
				cJSON_AddItemToArray(out, item);
			}
		}
	}

	return out;
}

/* Convert the canonical OpenAI chat-completions tools[] array ({type:
 * "function", function:{name, description, parameters}}) into the Responses
 * API's flat shape ({type:"function", name, description, parameters}, no
 * nested "function" object). Takes ownership of `tools`. */
static cJSON *
convert_tools(cJSON *tools)
{
	json_cleanup cJSON *in = tools;
	cJSON *out;
	int i, n;

	out = cJSON_CreateArray();
	if (out == NULL)
		return NULL;

	n = cJSON_GetArraySize(in);
	for (i = 0; i < n; i++) {
		cJSON *t = cJSON_GetArrayItem(in, i);
		cJSON *func =
		    t ? cJSON_GetObjectItemCaseSensitive(t, "function") : NULL;
		cJSON *jname, *jdesc, *params, *out_t;

		if (func == NULL)
			continue;
		out_t = cJSON_CreateObject();
		if (out_t == NULL) {
			cJSON_Delete(out);
			return NULL;
		}
		cJSON_AddItemToObject(
		    out_t, "type", cJSON_CreateString("function"));
		jname = cJSON_GetObjectItemCaseSensitive(func, "name");
		jdesc = cJSON_GetObjectItemCaseSensitive(func, "description");
		cJSON_AddItemToObject(out_t, "name",
		    cJSON_CreateString(
		        cJSON_IsString(jname) ? jname->valuestring : ""));
		cJSON_AddItemToObject(out_t, "description",
		    cJSON_CreateString(
		        cJSON_IsString(jdesc) ? jdesc->valuestring : ""));

		/* Detach (not duplicate) -- this function owns `in` outright.
		 */
		params =
		    cJSON_DetachItemFromObjectCaseSensitive(func, "parameters");
		cJSON_AddItemToObject(out_t, "parameters",
		    params != NULL ? params : cJSON_CreateObject());

		cJSON_AddItemToArray(out, out_t);
	}

	return out;
}

static cJSON *
responses_build_request(
    const struct clm_llm *llm, cJSON *messages, cJSON *tools, bool stream)
{
	json_cleanup cJSON *req = NULL;
	cJSON *input, *rtools;

	input = convert_messages(
	    messages, llm->cache_system, llm->model, llm->base_url);
	if (input == NULL) {
		cJSON_Delete(tools);
		return NULL;
	}

	req = cJSON_CreateObject();
	if (req == NULL) {
		cJSON_Delete(input);
		cJSON_Delete(tools);
		return NULL;
	}

	cJSON_AddItemToObject(req, "model", cJSON_CreateString(llm->model));
	cJSON_AddItemToObject(req, "input", input);
	cJSON_AddItemToObject(req, "stream", cJSON_CreateBool(stream));

	/*
	 * A ceiling on one response, to bound what a runaway generation
	 * costs. Not a throughput knob: the declared maximum changes neither
	 * what a request consumes nor whether it is admitted. High enough
	 * that ordinary answers, long files included, finish inside it.
	 */
	cJSON_AddItemToObject(req, "max_output_tokens",
	    cJSON_CreateNumber(CLM_RESPONSES_MAX_OUTPUT_TOKENS));

	/* Reasoning items come back with their encrypted content, so they
	 * can be replayed when the chain below is not available. */
	if (!llm->no_include) {
		cJSON *inc = cJSON_CreateArray();

		if (inc == NULL ||
		    !cJSON_AddItemToArray(inc,
		        cJSON_CreateString("reasoning.encrypted_content")) ||
		    !cJSON_AddItemToObject(req, "include", inc)) {
			cJSON_Delete(inc);
			cJSON_Delete(tools);
			return NULL;
		}
	}

	/* Continue the chain the server already holds instead of resending
	 * it. The agent only sets this when every message before the ones in
	 * this request is already on the server. */
	if (llm->prev_response_id != NULL)
		cJSON_AddItemToObject(req, "previous_response_id",
		    cJSON_CreateString(llm->prev_response_id));

	/* The Responses API nests effort under "reasoning". */
	if (llm->effort != NULL) {
		cJSON *rz = cJSON_CreateObject();

		if (rz != NULL) {
			cJSON_AddItemToObject(
			    rz, "effort", cJSON_CreateString(llm->effort));
			cJSON_AddItemToObject(req, "reasoning", rz);
		}
	}

	/* Some current-generation models (e.g. gpt-5.6-luna/sol) reject
	 * function tools on chat/completions when a reasoning_effort default
	 * gets attached server-side; the same models accept tools cleanly on
	 * /v1/responses with no reasoning_effort of clm's own -- omit that
	 * field entirely and let the model/endpoint pick its own default
	 * rather than clm asserting an opinion it has no config surface for. */

	if (tools != NULL) {
		rtools = convert_tools(tools);
		if (rtools == NULL)
			return NULL;
		if (cJSON_GetArraySize(rtools) > 0) {
			cJSON *tool_choice;

			cJSON_AddItemToObject(req, "tools", rtools);
			/* Mirror the chat-completions ops' handling -- only
			 * serialize tool dispatch when the caller actually
			 * needs it (see clm_cfg.disable_parallel_tool_calls
			 * and provider_openai.c for the full rationale).
			 * Responses API's equivalent knob is top-level
			 * "parallel_tool_calls". */
			if (llm->disable_parallel_tool_calls)
				cJSON_AddItemToObject(req,
				    "parallel_tool_calls", cJSON_CreateBool(0));
			tool_choice = cJSON_CreateString("auto");
			if (tool_choice != NULL)
				cJSON_AddItemToObject(
				    req, "tool_choice", tool_choice);
		} else {
			cJSON_Delete(rtools);
		}
	}

	{
		cJSON *ret = req;
		req = NULL;
		return ret;
	}
}

/*
 * Canonical finish reason for one Responses API status. A failure is not a
 * content filter -- it is how this API reports a rate limit, a server
 * error, or a cancellation -- so it must not hide the message saying which.
 * A real filter arrives as incomplete, named in incomplete_details.
 */
static const char *
map_status(const cJSON *response, const char *status, bool has_tool_calls)
{
	if (has_tool_calls)
		return "tool_calls";
	if (status == NULL)
		return NULL;
	if (strcmp(status, "completed") == 0)
		return "stop";
	if (strcmp(status, "incomplete") == 0) {
		cJSON *det = cJSON_GetObjectItemCaseSensitive(
		    response, "incomplete_details");
		cJSON *why = cJSON_IsObject(det)
		    ? cJSON_GetObjectItemCaseSensitive(det, "reason")
		    : NULL;

		if (cJSON_IsString(why) &&
		    strcmp(why->valuestring, "content_filter") == 0)
			return "content_filter";
		return "length";
	}
	if (strcmp(status, "failed") == 0 || strcmp(status, "cancelled") == 0)
		return "error";
	return status;
}

/* Copy the response's own error message into the canonical object, so the
 * agent can report what the server said instead of a guess. */
static void
carry_error(cJSON *out, const cJSON *response)
{
	cJSON *err = cJSON_GetObjectItemCaseSensitive(response, "error");
	cJSON *msg = cJSON_IsObject(err)
	    ? cJSON_GetObjectItemCaseSensitive(err, "message")
	    : NULL;
	cJSON *copy;

	if (!cJSON_IsString(msg))
		return;
	copy = cJSON_CreateObject();
	if (copy == NULL)
		return;
	cJSON_AddItemToObject(
	    copy, "message", cJSON_CreateString(msg->valuestring));
	cJSON_AddItemToObject(out, "error", copy);
}

/* A field of usage.input_tokens_details: cached_tokens (read from the
 * cache) or cache_write_tokens (written to it). Unlike Anthropic,
 * input_tokens already counts both, so these are reporting only. */
static double
responses_input_detail(const cJSON *usage, const char *field)
{
	cJSON *d =
	    cJSON_GetObjectItemCaseSensitive(usage, "input_tokens_details");
	cJSON *v = cJSON_IsObject(d)
	    ? cJSON_GetObjectItemCaseSensitive(d, field)
	    : NULL;

	return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

/* Append s to the malloc'd string *buf, which may be NULL. */
static int
str_append(char **buf, const char *s)
{
	size_t old = *buf != NULL ? strlen(*buf) : 0, add = strlen(s);
	char *p = realloc(*buf, old + add + 1);

	if (p == NULL)
		return -1;
	memcpy(p + old, s, add + 1);
	*buf = p;
	return 0;
}

/* Append a copy of a reasoning output item to *arr, created on first use.
 * The agent keeps these to replay them when the chain breaks. */
static int
keep_reasoning_item(cJSON **arr, const cJSON *item)
{
	cJSON *dup;

	if (*arr == NULL && (*arr = cJSON_CreateArray()) == NULL)
		return -1;
	dup = cJSON_Duplicate(item, true);
	if (dup == NULL || !cJSON_AddItemToArray(*arr, dup)) {
		cJSON_Delete(dup);
		return -1;
	}
	return 0;
}

static cJSON *
responses_normalize_response(cJSON *raw)
{
	json_cleanup cJSON *in = raw;
	cJSON *output, *jstatus, *jusage;
	autofree char *text_buf = NULL, *reasoning_buf = NULL;
	json_cleanup cJSON *ritems = NULL;
	cJSON *tool_calls = NULL;
	cJSON *out, *choices, *choice0, *message, *usage;
	int i, n;

	output = cJSON_GetObjectItemCaseSensitive(in, "output");
	if (!cJSON_IsArray(output))
		return NULL;

	n = cJSON_GetArraySize(output);
	for (i = 0; i < n; i++) {
		cJSON *item = cJSON_GetArrayItem(output, i);
		cJSON *jtype = item
		    ? cJSON_GetObjectItemCaseSensitive(item, "type")
		    : NULL;
		const char *itype =
		    cJSON_IsString(jtype) ? jtype->valuestring : "";

		if (strcmp(itype, "message") == 0) {
			cJSON *content =
			    cJSON_GetObjectItemCaseSensitive(item, "content");
			int j,
			    cn = cJSON_IsArray(content)
			    ? cJSON_GetArraySize(content)
			    : 0;

			for (j = 0; j < cn; j++) {
				cJSON *c = cJSON_GetArrayItem(content, j);
				cJSON *jctype = c
				    ? cJSON_GetObjectItemCaseSensitive(
				          c, "type")
				    : NULL;
				cJSON *jtext = c
				    ? cJSON_GetObjectItemCaseSensitive(
				          c, "text")
				    : NULL;

				if (cJSON_IsString(jctype) &&
				    strcmp(jctype->valuestring,
				        "output_text") == 0 &&
				    cJSON_IsString(jtext) &&
				    str_append(&text_buf, jtext->valuestring) <
				        0)
					return NULL;
			}
		} else if (strcmp(itype, "reasoning") == 0) {
			/* The summary, then raw reasoning_text from servers
			 * that expose it. */
			static const char *const keys[] = {
			    "summary", "content"};

			if (keep_reasoning_item(&ritems, item) < 0)
				return NULL;
			for (size_t k = 0; k < 2; k++) {
				cJSON *part;

				cJSON_ArrayForEach(part,
				    cJSON_GetObjectItemCaseSensitive(
				        item, keys[k]))
				{
					cJSON *jtext =
					    cJSON_GetObjectItemCaseSensitive(
					        part, "text");

					if (cJSON_IsString(jtext) &&
					    str_append(&reasoning_buf,
					        jtext->valuestring) < 0)
						return NULL;
				}
			}
		} else if (strcmp(itype, "function_call") == 0) {
			cJSON *jcid =
			    cJSON_GetObjectItemCaseSensitive(item, "call_id");
			cJSON *jname =
			    cJSON_GetObjectItemCaseSensitive(item, "name");
			cJSON *jargs =
			    cJSON_GetObjectItemCaseSensitive(item, "arguments");
			cJSON *call, *func;

			if (tool_calls == NULL) {
				tool_calls = cJSON_CreateArray();
				if (tool_calls == NULL)
					return NULL;
			}
			call = cJSON_CreateObject();
			if (call == NULL)
				return NULL;
			cJSON_AddItemToArray(tool_calls, call);
			cJSON_AddItemToObject(call, "id",
			    cJSON_CreateString(
			        cJSON_IsString(jcid) ? jcid->valuestring : ""));
			cJSON_AddItemToObject(
			    call, "type", cJSON_CreateString("function"));
			func = cJSON_CreateObject();
			if (func == NULL)
				return NULL;
			cJSON_AddItemToObject(call, "function", func);
			cJSON_AddItemToObject(func, "name",
			    cJSON_CreateString(cJSON_IsString(jname)
			            ? jname->valuestring
			            : ""));
			cJSON_AddItemToObject(func, "arguments",
			    cJSON_CreateString(cJSON_IsString(jargs)
			            ? jargs->valuestring
			            : "{}"));
		}
	}

	out = cJSON_CreateObject();
	if (out == NULL) {
		cJSON_Delete(tool_calls);
		return NULL;
	}
	choices = cJSON_CreateArray();
	choice0 = cJSON_CreateObject();
	message = cJSON_CreateObject();
	if (choices == NULL || choice0 == NULL || message == NULL) {
		cJSON_Delete(out);
		cJSON_Delete(choices);
		cJSON_Delete(choice0);
		cJSON_Delete(message);
		cJSON_Delete(tool_calls);
		return NULL;
	}
	cJSON_AddItemToObject(out, "choices", choices);
	cJSON_AddItemToArray(choices, choice0);
	cJSON_AddItemToObject(choice0, "message", message);

	cJSON_AddItemToObject(message, "role", cJSON_CreateString("assistant"));
	if (text_buf != NULL)
		cJSON_AddItemToObject(
		    message, "content", cJSON_CreateString(text_buf));
	else
		cJSON_AddItemToObject(message, "content", cJSON_CreateNull());
	if (reasoning_buf != NULL)
		cJSON_AddItemToObject(message, "reasoning_content",
		    cJSON_CreateString(reasoning_buf));
	if (ritems != NULL) {
		cJSON_AddItemToObject(out, "provider_reasoning_items", ritems);
		ritems = NULL;
	}
	if (tool_calls != NULL)
		cJSON_AddItemToObject(message, "tool_calls", tool_calls);

	{
		cJSON *rid = cJSON_GetObjectItemCaseSensitive(in, "id");

		/* The agent keeps this to continue the chain next turn. */
		if (cJSON_IsString(rid))
			cJSON_AddItemToObject(out, "provider_response_id",
			    cJSON_CreateString(rid->valuestring));
	}

	jstatus = cJSON_GetObjectItemCaseSensitive(in, "status");
	{
		const char *mapped = map_status(in,
		    cJSON_IsString(jstatus) ? jstatus->valuestring : NULL,
		    tool_calls != NULL);
		if (mapped != NULL)
			cJSON_AddItemToObject(choice0, "finish_reason",
			    cJSON_CreateString(mapped));
		if (mapped != NULL && strcmp(mapped, "error") == 0)
			carry_error(out, in);
	}

	jusage = cJSON_GetObjectItemCaseSensitive(in, "usage");
	if (cJSON_IsObject(jusage)) {
		cJSON *jin =
		    cJSON_GetObjectItemCaseSensitive(jusage, "input_tokens");
		cJSON *jout =
		    cJSON_GetObjectItemCaseSensitive(jusage, "output_tokens");
		double itok = cJSON_IsNumber(jin) ? jin->valuedouble : 0;
		double otok = cJSON_IsNumber(jout) ? jout->valuedouble : 0;

		usage = cJSON_CreateObject();
		if (usage != NULL) {
			cJSON_AddItemToObject(
			    usage, "prompt_tokens", cJSON_CreateNumber(itok));
			cJSON_AddItemToObject(usage, "completion_tokens",
			    cJSON_CreateNumber(otok));
			cJSON_AddItemToObject(usage, "total_tokens",
			    cJSON_CreateNumber(itok + otok));
			cJSON_AddItemToObject(usage, "cache_read_tokens",
			    cJSON_CreateNumber(responses_input_detail(
			        jusage, "cached_tokens")));
			cJSON_AddItemToObject(usage, "cache_write_tokens",
			    cJSON_CreateNumber(responses_input_detail(
			        jusage, "cache_write_tokens")));
			cJSON_AddItemToObject(out, "usage", usage);
		}
	}

	return out;
}

/* Per-turn scratch state: tracks whether any function_call output item has
 * been seen (to report finish_reason "tool_calls" instead of the response's
 * own "completed" status, mirroring the non-streaming path) and each
 * function_call item's declared output_index -> call_id/name, since
 * response.function_call_arguments.delta events don't repeat them. */
struct resp_stream_state {
	bool saw_tool_call;
};

static struct resp_stream_state *
stream_state(void **state)
{
	if (*state == NULL)
		*state = calloc(1, sizeof(struct resp_stream_state));
	return *state;
}

static cJSON *
make_delta_chunk(const char *key, const char *value)
{
	cJSON *out = cJSON_CreateObject();
	cJSON *choices, *choice0, *delta;

	if (out == NULL)
		return NULL;
	choices = cJSON_CreateArray();
	choice0 = cJSON_CreateObject();
	delta = cJSON_CreateObject();
	if (choices == NULL || choice0 == NULL || delta == NULL) {
		cJSON_Delete(out);
		cJSON_Delete(choices);
		cJSON_Delete(choice0);
		cJSON_Delete(delta);
		return NULL;
	}
	cJSON_AddItemToObject(out, "choices", choices);
	cJSON_AddItemToArray(choices, choice0);
	cJSON_AddItemToObject(choice0, "delta", delta);
	if (key != NULL)
		cJSON_AddItemToObject(
		    delta, key, cJSON_CreateString(value ? value : ""));
	return out;
}

/* Build a canonical delta chunk carrying one tool_calls[] entry at `index`,
 * with optional id/name (first mention) and/or an arguments fragment. */
static cJSON *
make_tool_delta_chunk(
    int index, const char *id, const char *name, const char *args_frag)
{
	cJSON *out, *choices, *choice0, *delta, *tool_calls, *tc, *func;

	out = cJSON_CreateObject();
	choices = cJSON_CreateArray();
	choice0 = cJSON_CreateObject();
	delta = cJSON_CreateObject();
	tool_calls = cJSON_CreateArray();
	tc = cJSON_CreateObject();
	func = cJSON_CreateObject();
	if (out == NULL || choices == NULL || choice0 == NULL ||
	    delta == NULL || tool_calls == NULL || tc == NULL || func == NULL) {
		cJSON_Delete(out);
		cJSON_Delete(choices);
		cJSON_Delete(choice0);
		cJSON_Delete(delta);
		cJSON_Delete(tool_calls);
		cJSON_Delete(tc);
		cJSON_Delete(func);
		return NULL;
	}
	cJSON_AddItemToObject(out, "choices", choices);
	cJSON_AddItemToArray(choices, choice0);
	cJSON_AddItemToObject(choice0, "delta", delta);
	cJSON_AddItemToObject(delta, "tool_calls", tool_calls);
	cJSON_AddItemToArray(tool_calls, tc);
	cJSON_AddItemToObject(tc, "index", cJSON_CreateNumber(index));
	if (id != NULL)
		cJSON_AddItemToObject(tc, "id", cJSON_CreateString(id));
	cJSON_AddItemToObject(tc, "function", func);
	if (name != NULL)
		cJSON_AddItemToObject(func, "name", cJSON_CreateString(name));
	cJSON_AddItemToObject(
	    func, "arguments", cJSON_CreateString(args_frag ? args_frag : ""));
	return out;
}

static cJSON *
responses_normalize_stream_event(cJSON *raw, void **state)
{
	cJSON *jtype = cJSON_GetObjectItemCaseSensitive(raw, "type");
	const char *type = cJSON_IsString(jtype) ? jtype->valuestring : "";
	struct resp_stream_state *st;

	if (strcmp(type, "response.output_text.delta") == 0) {
		cJSON *jdelta = cJSON_GetObjectItemCaseSensitive(raw, "delta");
		return make_delta_chunk("content",
		    cJSON_IsString(jdelta) ? jdelta->valuestring : "");
	}

	/* Raw reasoning (reasoning_text) comes from servers that expose it;
	 * others send only the summary. */
	if (strcmp(type, "response.reasoning_summary_text.delta") == 0 ||
	    strcmp(type, "response.reasoning_text.delta") == 0) {
		cJSON *jdelta = cJSON_GetObjectItemCaseSensitive(raw, "delta");
		return make_delta_chunk("reasoning_content",
		    cJSON_IsString(jdelta) ? jdelta->valuestring : "");
	}

	if (strcmp(type, "response.output_item.added") == 0) {
		cJSON *item = cJSON_GetObjectItemCaseSensitive(raw, "item");
		cJSON *jitype = item
		    ? cJSON_GetObjectItemCaseSensitive(item, "type")
		    : NULL;
		cJSON *jindex =
		    cJSON_GetObjectItemCaseSensitive(raw, "output_index");
		int index =
		    cJSON_IsNumber(jindex) ? (int)jindex->valuedouble : 0;

		if (item != NULL && cJSON_IsString(jitype) &&
		    strcmp(jitype->valuestring, "function_call") == 0) {
			cJSON *jcid =
			    cJSON_GetObjectItemCaseSensitive(item, "call_id");
			cJSON *jname =
			    cJSON_GetObjectItemCaseSensitive(item, "name");

			st = stream_state(state);
			if (st != NULL)
				st->saw_tool_call = true;
			return make_tool_delta_chunk(index,
			    cJSON_IsString(jcid) ? jcid->valuestring : "",
			    cJSON_IsString(jname) ? jname->valuestring : "",
			    NULL);
		}
		return NULL;
	}

	/* A finished reasoning item, whole: the agent keeps it opaque. */
	if (strcmp(type, "response.output_item.done") == 0) {
		cJSON *item = cJSON_GetObjectItemCaseSensitive(raw, "item");
		const char *itype = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(item, "type"));
		cJSON *out, *arr = NULL;

		if (!cJSON_IsObject(item) || itype == NULL ||
		    strcmp(itype, "reasoning") != 0)
			return NULL;
		if (keep_reasoning_item(&arr, item) < 0)
			return NULL;
		out = cJSON_CreateObject();
		if (out == NULL ||
		    !cJSON_AddItemToObject(
		        out, "provider_reasoning_items", arr)) {
			cJSON_Delete(out);
			cJSON_Delete(arr);
			return NULL;
		}
		return out;
	}

	if (strcmp(type, "response.function_call_arguments.delta") == 0) {
		cJSON *jindex =
		    cJSON_GetObjectItemCaseSensitive(raw, "output_index");
		cJSON *jdelta = cJSON_GetObjectItemCaseSensitive(raw, "delta");
		int index =
		    cJSON_IsNumber(jindex) ? (int)jindex->valuedouble : 0;

		return make_tool_delta_chunk(index, NULL, NULL,
		    cJSON_IsString(jdelta) ? jdelta->valuestring : "");
	}

	if (strcmp(type, "response.completed") == 0 ||
	    strcmp(type, "response.incomplete") == 0 ||
	    strcmp(type, "response.failed") == 0) {
		cJSON *response =
		    cJSON_GetObjectItemCaseSensitive(raw, "response");
		cJSON *jstatus = response
		    ? cJSON_GetObjectItemCaseSensitive(response, "status")
		    : NULL;
		cJSON *jusage = response
		    ? cJSON_GetObjectItemCaseSensitive(response, "usage")
		    : NULL;
		cJSON *out, *choices, *choice0;
		const char *mapped;

		st = stream_state(state);
		out = cJSON_CreateObject();
		choices = cJSON_CreateArray();
		choice0 = cJSON_CreateObject();
		if (out == NULL || choices == NULL || choice0 == NULL) {
			cJSON_Delete(out);
			cJSON_Delete(choices);
			cJSON_Delete(choice0);
			return NULL;
		}
		cJSON_AddItemToObject(out, "choices", choices);
		cJSON_AddItemToArray(choices, choice0);

		{
			cJSON *rid = response
			    ? cJSON_GetObjectItemCaseSensitive(response, "id")
			    : NULL;

			if (cJSON_IsString(rid))
				cJSON_AddItemToObject(out,
				    "provider_response_id",
				    cJSON_CreateString(rid->valuestring));
		}

		mapped = map_status(response,
		    cJSON_IsString(jstatus) ? jstatus->valuestring : NULL,
		    st != NULL && st->saw_tool_call);
		if (mapped != NULL)
			cJSON_AddItemToObject(choice0, "finish_reason",
			    cJSON_CreateString(mapped));
		if (mapped != NULL && strcmp(mapped, "error") == 0 &&
		    response != NULL)
			carry_error(out, response);

		if (cJSON_IsObject(jusage)) {
			cJSON *jin = cJSON_GetObjectItemCaseSensitive(
			    jusage, "input_tokens");
			cJSON *jout = cJSON_GetObjectItemCaseSensitive(
			    jusage, "output_tokens");
			double itok =
			    cJSON_IsNumber(jin) ? jin->valuedouble : 0;
			double otok =
			    cJSON_IsNumber(jout) ? jout->valuedouble : 0;
			cJSON *cu = cJSON_CreateObject();

			if (cu != NULL) {
				cJSON_AddItemToObject(cu, "prompt_tokens",
				    cJSON_CreateNumber(itok));
				cJSON_AddItemToObject(cu, "completion_tokens",
				    cJSON_CreateNumber(otok));
				cJSON_AddItemToObject(cu, "total_tokens",
				    cJSON_CreateNumber(itok + otok));
				cJSON_AddItemToObject(cu, "cache_read_tokens",
				    cJSON_CreateNumber(responses_input_detail(
				        jusage, "cached_tokens")));
				cJSON_AddItemToObject(cu, "cache_write_tokens",
				    cJSON_CreateNumber(responses_input_detail(
				        jusage, "cache_write_tokens")));
				cJSON_AddItemToObject(out, "usage", cu);
			}
		}
		return out;
	}

	/* response.created, response.in_progress, other output_item.done,
	 * response.content_part.added/done, error, etc: nothing to merge. */
	return NULL;
}

/* Both OpenAI dialects take the bare string. */
static void
responses_forbid_tool_calls(cJSON *req)
{
	cJSON *tc = cJSON_CreateString("none");

	if (tc == NULL)
		return;
	cJSON_DeleteItemFromObjectCaseSensitive(req, "tool_choice");
	cJSON_AddItemToObject(req, "tool_choice", tc);
}

const struct clm_provider_ops clm_provider_ops_responses = {
    .forbid_tool_calls = responses_forbid_tool_calls,
    .build_request = responses_build_request,
    .build_auth_headers = NULL,
    .normalize_response = responses_normalize_response,
    .normalize_stream_event = responses_normalize_stream_event,
    .endpoint_path = "responses",
};
