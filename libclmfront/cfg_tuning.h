// SPDX-License-Identifier: ISC
/*
 * Shared by main.c and tui.c. Each key is read from the provider first and
 * the model entry second, the shape `effort` already has.
 */
#ifndef CLM_CFG_TUNING_H
#define CLM_CFG_TUNING_H

#include <string.h>

#include "clm/clm.h"
#include "clm/lua_plugin.h"

/* send_reasoning = "task" reads as CLM_REASONING_TASK; else val. */
static inline int64_t
clm_cfg_reasoning_task(const char *str, int64_t val)
{
	return str != NULL && strcmp(str, "task") == 0 ? CLM_REASONING_TASK
	                                               : val;
}

/* Context tuning for one connection: provider values, model overriding. */
static inline void
clm_cfg_apply_tuning(struct clm_lua_cfg *lcfg, const char *provider,
    const char *model, struct clm_cfg *cfg)
{
	int64_t size, tokens, pct, vision, files, audio, reasoning;

	if (lcfg == NULL || cfg == NULL || provider == NULL)
		return;

	size = clm_lua_cfg_provider_int(lcfg, provider, "context_size", 0);
	pct = clm_lua_cfg_provider_int(lcfg, provider, "autocompact_pct", 0);
	tokens =
	    clm_lua_cfg_provider_int(lcfg, provider, "autocompact_tokens", 0);
	vision = clm_lua_cfg_provider_int(lcfg, provider, "vision", 0);
	files = clm_lua_cfg_provider_int(lcfg, provider, "file_uploads", 0);
	audio = clm_lua_cfg_provider_int(lcfg, provider, "audio", 0);
	reasoning = clm_cfg_reasoning_task(
	    clm_lua_cfg_provider_str(lcfg, provider, "send_reasoning"),
	    clm_lua_cfg_provider_int(lcfg, provider, "send_reasoning", 0));

	if (model != NULL) {
		size = clm_lua_cfg_provider_model_int(
		    lcfg, provider, model, "context_size", size);
		pct = clm_lua_cfg_provider_model_int(
		    lcfg, provider, model, "autocompact_pct", pct);
		tokens = clm_lua_cfg_provider_model_int(
		    lcfg, provider, model, "autocompact_tokens", tokens);
		vision = clm_lua_cfg_provider_model_int(
		    lcfg, provider, model, "vision", vision);
		files = clm_lua_cfg_provider_model_int(
		    lcfg, provider, model, "file_uploads", files);
		audio = clm_lua_cfg_provider_model_int(
		    lcfg, provider, model, "audio", audio);
		reasoning = clm_cfg_reasoning_task(
		    clm_lua_cfg_provider_model_str(
		        lcfg, provider, model, "send_reasoning"),
		    clm_lua_cfg_provider_model_int(
		        lcfg, provider, model, "send_reasoning", reasoning));
	}

	cfg->context_size = size;
	cfg->autocompact_pct = (int)pct;
	cfg->autocompact_tokens = tokens;
	cfg->vision = vision > 0 ? 1 : vision < 0 ? -1 : 0;
	cfg->file_uploads = files > 0 ? 1 : files < 0 ? -1 : 0;
	cfg->audio = audio > 0 ? 1 : audio < 0 ? -1 : 0;
	cfg->send_reasoning = reasoning < 0   ? CLM_REASONING_NONE
	    : reasoning == CLM_REASONING_TASK ? CLM_REASONING_TASK
	                                      : CLM_REASONING_ALL;
}

#endif /* CLM_CFG_TUNING_H */
