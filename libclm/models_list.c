// SPDX-License-Identifier: ISC
/*
 * Parsing of an OpenAI-compatible GET /v1/models response body -- {"data":
 * [{"id": "..."}, ...]} -- into a flat list of model ids, and of the context
 * window a catalogue entry carries. Kept in its own pure translation unit
 * (cJSON only, no libuv/curl/agent state) so it is unit-testable by compiling
 * this one file into the test, same rationale as props.c for GET /props.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cjson/cJSON.h>

#include "clm/internal.h"
#include "clm/cleanup.h"
#include "banned.h"
#include "clm/cleanup.h"

char **
clm_parse_models_list(const char *body)
{
	json_cleanup cJSON *root = NULL;
	cJSON *data, *item;
	autofreev char **list = NULL;
	size_t cap = 0, n = 0;

	if (body == NULL)
		return NULL;
	root = cJSON_Parse(body);
	if (root == NULL || !cJSON_IsObject(root))
		return NULL;

	data = cJSON_GetObjectItemCaseSensitive(root, "data");
	if (!cJSON_IsArray(data))
		return NULL;

	cJSON_ArrayForEach(item, data)
	{
		cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
		char *dup;

		if (!cJSON_IsString(id) || id->valuestring == NULL)
			continue;

		if (n + 1 >= cap) {
			size_t newcap = cap ? cap * 2 : 16;
			char **grown =
			    realloc(list, (newcap + 1) * sizeof(*grown));
			if (grown == NULL)
				return NULL;
			list = grown;
			cap = newcap;
		}
		dup = strdup(id->valuestring);
		if (dup == NULL)
			return NULL;
		list[n++] = dup;
		list[n] = NULL;
	}

	if (n == 0)
		return NULL;

	char **ret = list;
	list = NULL;
	return ret;
}

void
clm_free_models_list(char **ids)
{
	char **p;

	if (ids == NULL)
		return;
	for (p = ids; *p != NULL; p++)
		free(*p);
	free(ids);
}

/*
 * Context window of one catalogue entry. A listing can report both a nominal
 * window and, under top_provider, the window of the endpoint requests land
 * on; the second one rejects the request, so it wins. Returns 0 on success,
 * -1 when the entry says nothing usable.
 */
static int
entry_ctx(const cJSON *item, int64_t *ctx_out)
{
	const cJSON *top, *v;
	int64_t ctx = 0;

	v = cJSON_GetObjectItemCaseSensitive(item, "context_length");
	if (cJSON_IsNumber(v) && v->valuedouble > 0)
		ctx = (int64_t)v->valuedouble;

	top = cJSON_GetObjectItemCaseSensitive(item, "top_provider");
	if (cJSON_IsObject(top)) {
		v = cJSON_GetObjectItemCaseSensitive(top, "context_length");
		if (cJSON_IsNumber(v) && v->valuedouble > 0)
			ctx = (int64_t)v->valuedouble;
	}

	if (ctx <= 0)
		return -1;
	*ctx_out = ctx;
	return 0;
}

int
clm_parse_models_ctx_for(const char *body, const char *model, int64_t *ctx_out)
{
	json_cleanup cJSON *root = NULL;
	cJSON *data, *item;

	if (body == NULL || model == NULL || ctx_out == NULL)
		return -1;
	root = cJSON_Parse(body);
	if (root == NULL || !cJSON_IsObject(root))
		return -1;

	data = cJSON_GetObjectItemCaseSensitive(root, "data");
	if (!cJSON_IsArray(data))
		return -1;

	cJSON_ArrayForEach(item, data)
	{
		cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");

		if (!cJSON_IsString(id) || id->valuestring == NULL)
			continue;
		if (strcmp(id->valuestring, model) != 0)
			continue;
		return entry_ctx(item, ctx_out);
	}

	return -1;
}

/*
 * Whether a catalogue entry takes an input: 1 when it says so, -1 when it
 * lists inputs without mod, 0 when it lists none. Sources: a "capabilities"
 * array holding one of caps (llama.cpp, lgml), an "input_modalities" array
 * on the entry (Inception) or under "architecture" (OpenRouter), or a
 * "capabilities" object with "<mod>_input": {"supported": bool} (Anthropic).
 */
static int
entry_input(const cJSON *item, const char *const *caps, const char *mod)
{
	const cJSON *obj =
	    cJSON_GetObjectItemCaseSensitive(item, "capabilities");

	if (cJSON_IsObject(obj)) {
		char key[32];
		const cJSON *sup;

		(void)snprintf(key, sizeof(key), "%s_input", mod);
		sup = cJSON_GetObjectItemCaseSensitive(
		    cJSON_GetObjectItemCaseSensitive(obj, key), "supported");
		return cJSON_IsTrue(sup) ? 1 : -1;
	}
	const cJSON *lists[3] = {
	    cJSON_GetObjectItemCaseSensitive(item, "capabilities"),
	    cJSON_GetObjectItemCaseSensitive(
	        cJSON_GetObjectItemCaseSensitive(item, "architecture"),
	        "input_modalities"),
	    cJSON_GetObjectItemCaseSensitive(item, "input_modalities"),
	};
	int r = 0;

	for (size_t l = 0; l < 3; l++) {
		const cJSON *c;

		if (!cJSON_IsArray(lists[l]))
			continue;
		r = -1;
		cJSON_ArrayForEach(c, lists[l])
		{
			if (!cJSON_IsString(c))
				continue;
			if (l > 0 && strcmp(c->valuestring, mod) == 0)
				return 1;
			for (const char *const *p = caps; l == 0 && *p != NULL;
			    p++)
				if (strcmp(c->valuestring, *p) == 0)
					return 1;
		}
	}
	return r;
}

static const char *const vision_caps[] = {"multimodal", "vision", NULL};
static const char *const audio_caps[] = {"audio", NULL};

/* The catalogue entry for model in body, or NULL. */
static const cJSON *
catalogue_entry(const cJSON *root, const char *model)
{
	const cJSON *item;

	cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(root, "data"))
	{
		const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");

		if (cJSON_IsString(id) && strcmp(id->valuestring, model) == 0)
			return item;
	}
	return NULL;
}

/* A model document is the entry itself, or wrapped in "data". */
static const cJSON *
model_doc(const cJSON *root)
{
	const cJSON *doc = cJSON_GetObjectItemCaseSensitive(root, "data");

	return cJSON_IsObject(doc) ? doc : root;
}

int
clm_parse_models_vision_for(const char *body, const char *model)
{
	json_cleanup cJSON *root = NULL;

	if (body == NULL || model == NULL)
		return 0;
	root = cJSON_Parse(body);
	return entry_input(catalogue_entry(root, model), vision_caps, "image");
}

int
clm_parse_model_vision(const char *body)
{
	json_cleanup cJSON *root = NULL;

	if (body == NULL)
		return 0;
	root = cJSON_Parse(body);
	return entry_input(model_doc(root), vision_caps, "image");
}

int
clm_parse_models_audio_for(const char *body, const char *model)
{
	json_cleanup cJSON *root = NULL;

	if (body == NULL || model == NULL)
		return 0;
	root = cJSON_Parse(body);
	return entry_input(catalogue_entry(root, model), audio_caps, "audio");
}

int
clm_parse_model_audio(const char *body)
{
	json_cleanup cJSON *root = NULL;

	if (body == NULL)
		return 0;
	root = cJSON_Parse(body);
	return entry_input(model_doc(root), audio_caps, "audio");
}
