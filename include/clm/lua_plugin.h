// SPDX-License-Identifier: ISC
#ifndef CLM_LUA_PLUGIN_H
#define CLM_LUA_PLUGIN_H

#include <stdint.h>

#include "clm/clm_export.h"

struct clm_agent;
struct clm_lua_env;
struct clm_lua_cfg;

/*
 * Create a Lua plugin environment bound to the given agent.
 * Returns 0 on success, negative errno on failure.
 */
CLM_API int clm_lua_env_new(struct clm_agent *agent, struct clm_lua_env **out);

/*
 * Set per-tool configuration from a clm_lua_cfg. Extracts the "tools"
 * subtable and makes each plugin's section available as clm.config.
 * Must be called before clm_lua_load_plugins.
 */
CLM_API int clm_lua_env_set_config_from(
    struct clm_lua_env *env, struct clm_lua_cfg *cfg);

/*
 * Legacy: set per-tool config from a JSON string.
 */
CLM_API int clm_lua_env_set_config(
    struct clm_lua_env *env, const char *tool_config_json);

/*
 * Load all .lua files from the given directory. Each file gets its own
 * sandboxed lua_State with a capped allocator. The plugin is executed
 * immediately; it is expected to call clm.tool_register() to register tools.
 * Returns 0 on success (even if no .lua files found), negative errno on
 * hard failure (e.g. directory unreadable).
 */
CLM_API int clm_lua_load_plugins(struct clm_lua_env *env, const char *dir);

/*
 * Load one opt-in plugin, <dir>/opt/<name>.lua. clm_lua_load_plugins skips
 * the opt directory, so these load only when named. Returns 0, -ENOENT when
 * the file is missing, -EEXIST when it is already loaded, or another
 * negative errno.
 */
CLM_API int clm_lua_load_plugin(
    struct clm_lua_env *env, const char *dir, const char *name);

/*
 * Call fn with the file path of each loaded plugin, in load order. The path
 * is valid only during the call. Safe to call with NULL.
 */
typedef void (*clm_lua_plugin_fn)(const char *path, void *user);
CLM_API void clm_lua_plugins(
    struct clm_lua_env *env, clm_lua_plugin_fn fn, void *user);

/*
 * The slash commands plugins added with clm.command_register, in load
 * order. A name a plugin loaded earlier already took is skipped. The
 * strings are valid only during the call. Safe to call with NULL.
 */
typedef void (*clm_lua_command_fn)(const char *name, const char *args,
    const char *help, const char *plugin, void *user);
CLM_API void clm_lua_commands(
    struct clm_lua_env *env, clm_lua_command_fn fn, void *user);

/*
 * The end of a command run. status is 0 (text is what run returned, or
 * NULL), -EIO (text is the error), -ETIMEDOUT or -ECANCELED (the plugin
 * unloaded). text is valid only during the call.
 */
typedef void (*clm_lua_command_done_fn)(
    int status, const char *text, void *user);

/*
 * Start the plugin command name with the text after it. Returns 0, then
 * done is called exactly once, after this returns if the host has timers;
 * or -ENOENT when no plugin has the command, or another negative errno.
 */
CLM_API int clm_lua_command_run(struct clm_lua_env *env, const char *name,
    const char *arg, clm_lua_command_done_fn done, void *user);

/*
 * Free all Lua states and the environment. Safe to call with NULL.
 */
CLM_API void clm_lua_env_free(struct clm_lua_env *env);

/* ------------------------------------------------------------------ */
/* Config state: a long-lived lua_State holding the parsed config.lua  */
/* ------------------------------------------------------------------ */

/*
 * Load and evaluate a config.lua file. Keeps the lua_State alive for
 * subsequent queries. Returns NULL on failure.
 *
 * A missing file is treated as "nothing configured" and is silent: NULL is
 * returned and *errmsg (if errmsg is non-NULL) is set to NULL, since every
 * caller falls back to hardcoded defaults for this case and it is not an
 * error. A file that exists but fails to load (Lua syntax error, a runtime
 * error while it runs, or a value other than a table returned -- e.g. using
 * the reserved word `local` as a bare table key, or a config.lua missing its
 * "return {...}") is a real failure: *errmsg is set to a malloc'd,
 * human-readable description the caller should surface (free with free()).
 * errmsg may be NULL if the caller doesn't need to distinguish the two
 * cases or report the failure.
 *
 * Before evaluating config.lua, also loads a sibling secrets.lua (same
 * directory) if present and exposes it as the global clm.secrets table,
 * so config.lua -- and, since clm_lua_cfg_load_agent reuses this same
 * lua_State, agent profile files too -- can write e.g.
 * api_key = clm.secrets.tavily instead of a literal key. A missing or
 * invalid secrets.lua yields an empty clm.secrets rather than failing (and
 * is never reported through errmsg -- only config.lua's own load is).
 */
CLM_API struct clm_lua_cfg *clm_lua_cfg_load(const char *path, char **errmsg);

/*
 * Load an agent profile. If agent_name is non-NULL, loads
 * <agents_dir>/<agent_name>.lua and merges it. If NULL, reads the
 * "agent" key from the config to determine the name.
 * Returns 0 on success, or -1 on any failure (no name, a missing file, or
 * an error in it).
 */
CLM_API int clm_lua_cfg_load_agent(
    struct clm_lua_cfg *cfg, const char *agents_dir, const char *agent_name);

/* A top-level (or agent-table) integer setting, or `fallback` if unset. */
CLM_API int64_t clm_lua_cfg_get_int(
    struct clm_lua_cfg *cfg, const char *key, int64_t fallback);

/*
 * Query a string field from the resolved agent config.
 * Returns NULL if the field is absent or not a string.
 * The returned pointer is valid for the lifetime of the cfg.
 */
CLM_API const char *clm_lua_cfg_get_str(
    struct clm_lua_cfg *cfg, const char *key);

/*
 * Query an array-of-strings field, checking the resolved agent config
 * first and falling back to the top level (same precedence as
 * clm_lua_cfg_get_str). Returns a malloc'd NULL-terminated array of
 * malloc'd strings -- free with clm_lua_cfg_free_str_list() -- so the
 * result outlives the cfg, unlike the borrowed get_str pointers.
 * Non-string entries are skipped. NULL if the field is absent, not a
 * table, or holds no strings.
 */
CLM_API char **clm_lua_cfg_get_str_list(
    struct clm_lua_cfg *cfg, const char *key);

/* Free a list from clm_lua_cfg_get_str_list. Safe to call with NULL. */
CLM_API void clm_lua_cfg_free_str_list(char **list);

/*
 * Returns the agent name actually resolved by the most recent successful
 * clm_lua_cfg_load_agent() call, or NULL if that has not yet succeeded.
 * Use this (not config.agent via clm_lua_cfg_get_str) to display which
 * agent is actually active -- it reflects any -a/--agent override, not
 * just config.lua's static default.
 */
CLM_API const char *clm_lua_cfg_get_agent_name(struct clm_lua_cfg *cfg);

/*
 * Query a string field from a named provider in config.providers -- a
 * connection: url, api_key, kind (wire dialect), rate_tokens_per_sec,
 * rate_burst. e.g. clm_lua_cfg_provider_str(cfg, "huggingface", "url")
 * Returns NULL if not found.
 */
CLM_API const char *clm_lua_cfg_provider_str(
    struct clm_lua_cfg *cfg, const char *provider_name, const char *key);

/* Same as above but for integer values. Returns fallback if not set. A
 * boolean reads as 1 (true) or -1 (false). */
CLM_API int64_t clm_lua_cfg_provider_int(struct clm_lua_cfg *cfg,
    const char *provider_name, const char *key, int64_t fallback);

/*
 * Query a string field from a model, nested under its owning provider and
 * keyed by the literal wire model id: config.providers[provider_name].
 * models[model_id]. The only fields expected there today are numeric
 * (context_size, autocompact_pct -- see clm_lua_cfg_provider_model_int
 * below); this exists for symmetry with clm_lua_cfg_provider_str and any
 * future string-valued per-model field.
 *
 * A model is always addressed as an explicit (provider_name, model_id)
 * pair -- see libclmfront/model_spec.h's split_provider_model(), which every
 * model-taking call site (config.lua's top-level `model`, -m/--model,
 * /model) uses to split a "provider/model-id" spec into these two
 * arguments before calling here. There is deliberately no "look up a
 * model by id alone" API: model_id is just a table key, and the same id
 * could exist under more than one provider with different meaning, so an
 * unaddressed lookup would be ambiguous by construction.
 *
 * e.g. clm_lua_cfg_provider_model_str(cfg, "openrouter", "gpt-fast", "kind")
 * Returns NULL if not found.
 */
CLM_API const char *clm_lua_cfg_provider_model_str(struct clm_lua_cfg *cfg,
    const char *provider_name, const char *model_id, const char *key);

/* Same as above but for integer values. Returns fallback if not set. A
 * boolean reads as 1 (true) or -1 (false). */
CLM_API int64_t clm_lua_cfg_provider_model_int(struct clm_lua_cfg *cfg,
    const char *provider_name, const char *model_id, const char *key,
    int64_t fallback);

/*
 * List entry names (keys) for discoverability (e.g. a TUI /model or
 * /provider command with no argument listing what's available):
 * table="providers" lists the top-level config.providers keys; "models"
 * lists every model found across all providers' nested models{} tables,
 * flattened into one list of "provider/model-id" compound strings (the
 * same addressed spec format clm_lua_cfg_provider_model_str/int and every
 * model-taking call site expect -- see split_provider_model() in
 * libclmfront/model_spec.h), since a bare model id alone doesn't uniquely name
 * anything once more than one provider is configured. Names are returned
 * in Lua's (unspecified) iteration order; the caller should sort if a
 * stable display order matters.
 *
 * Returns a malloc'd NULL-terminated array, free with
 * clm_lua_cfg_free_str_list(). Returns NULL if nothing matches.
 */
CLM_API char **clm_lua_cfg_list_names(
    struct clm_lua_cfg *cfg, const char *table);

/*
 * Get the tools config as a JSON string (for clm_lua_env_set_config).
 * Caller owns the returned string (free with free()). NULL if no tools.
 */
CLM_API char *clm_lua_cfg_tools_json(struct clm_lua_cfg *cfg);

/*
 * Get the mcp_servers config as a JSON string (array of server tables; see
 * clm/mcp.h for the fields each entry needs per transport).
 * Caller owns the returned string (free with free()). NULL if unset.
 */
CLM_API char *clm_lua_cfg_mcp_servers_json(struct clm_lua_cfg *cfg);

/*
 * Free the config state.
 */
CLM_API void clm_lua_cfg_free(struct clm_lua_cfg *cfg);

/* Legacy: load config and return tools JSON. Caller frees. */
CLM_API char *clm_lua_load_config(const char *path);

#endif /* CLM_LUA_PLUGIN_H */
