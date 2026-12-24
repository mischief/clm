# clm for Lua

`require("clm")` drives clm agents from a Lua 5.4 script. It is for
experiments: orchestration, evaluations, several agents at once. Plugins
that run inside the `clm` program use the sandboxed API in clm-tool(5)
instead.

The build makes `clm.so` and installs it in `LIBDIR/lua/5.4`. Point
`LUA_CPATH` at it, for example
`LUA_CPATH="$HOME/.local/lib64/lua/5.4/?.so;;"`.

## Example

```lua
local clm = require("clm")

local a = clm.agent{
    url = "http://127.0.0.1:8091/v1",
    model = "qwen3.8-27b",
    on_text = function(s) io.write(s) end,
}
a:tool{
    name = "add", description = "add two numbers", no_prompt = true,
    params = { type = "object", properties = {
        x = { type = "number" }, y = { type = "number" } } },
    invoke = function(args) return tostring(args.x + args.y) end,
}

clm.run(function()
    local text, status = a:turn("what is 2 + 3? use the add tool")
    print(text, status)
end)
```

## Config and credentials

With no `url`, an agent resolves its connection from the same `config.lua`
and `secrets.lua` the `clm` command uses, so a script never spells out a
URL or key:

```lua
local a = clm.agent{ model = "anthropic/claude-haiku-5-5" }
```

`model` is a `provider/model-id` spec: the provider half names an entry in
`config.providers`, which supplies the URL, API key, wire kind, effort and
rate limits. With no `model` at all, config's top-level `model` is used.
Options passed in the call override the config (`api_key`, `provider`,
`effort`, and so on). Pass a `url` to skip config entirely and configure the
agent by hand.

- `clm.config(path)` reads `config.lua` at `path` (and `secrets.lua` beside
  it) instead of the default `$XDG_CONFIG_HOME/clm/config.lua` or
  `~/.config/clm/config.lua`. Call it before making an agent.

## Module

- `clm.agent(opts)` makes an agent. `opts`:
  - `url`: the base URL, such as `http://host/v1`. Omit it to resolve the
    connection from config (see above).
  - `provider`: `openai` (default), `openai-responses`, `anthropic` or
    `ollama`.
  - `model`, `api_key`, `system_prompt`, `effort`, `context_size`,
    `max_iterations`.
  - `stream`: default true.
  - `max_tokens`: the most output tokens of each reply.
  - `temperature`, `top_p`, `top_k`, `min_p`, `seed`: sampler settings,
    sent as they are named. A server that does not know one may ignore
    it or refuse the request.
  - `request`: a table of more keys for each request body. A key that
    clm sets itself keeps clm's value.
  - `audio`: whether the model takes audio. Unset, it comes from the
    config's `audio` key. Only with `true` is `read_audio` offered and
    audio sent.
  - `tools`: built-in tools to add, from `"shell"`, `"bg"` and
    `"monitor"`.
  - `cache_system`: with the `openai-responses` provider, mark the end
    of the system prompt as a cache breakpoint, so agents that share
    it read it from the cache instead of writing it again.
  - `builtins`: `false` drops the file tools every agent has
    (`read_file`, `write_file`, `list_dir`, `read_image`,
    `read_audio`); a list keeps only the ones named.
  - `permission`: `"allow"`, `"deny"` (default) or
    `function(name, args, reason)` that returns true to allow. `"allow"`
    still denies a call that a `pre_tool` hook asked about.
  - Callbacks: `on_text(s)`, `on_reasoning(s)`,
    `on_tool_begin(name, args)`, `on_tool(name, output, how)` where `how`
    is `ok`, `failed` or `timedout`, `on_notice(s)`, `on_usage(t)`
    with `prompt`, `completion`, `cached` and `cache_written`, and
    `on_finish(reason)` with the finish reason string.
- `clm.run(fn, ...)` runs `fn` in a coroutine and drives the event loop
  until `fn` returns. An error in `fn` is raised again.
- `clm.spawn(fn, ...)` starts `fn` in its own coroutine. Its errors are
  printed.
- `clm.sleep(ms)` waits inside a coroutine.
- `clm.post(url, body[, headers])` sends an HTTP POST from inside a
  coroutine and returns `status, body`, or `nil, err`. The content type
  is JSON unless `headers` (a name to value table) says otherwise.
- `clm.exec(cmd[, opts])` runs `cmd` with `/bin/sh -c` from inside a
  coroutine, while the loop keeps running. It returns `code, output`, or
  `nil, output, why` when the command timed out or died by a signal.
  `output` holds stdout and stderr together. `opts`: `cwd`, `stdin` (a
  string), `timeout_ms` (default 120000; 0 for none) and `max` (bytes of
  output kept, default 1 MiB). The command runs in a process group of its
  own; when it times out, or exits while a job it started still holds its
  output, the group is killed after a grace period (5 seconds, or
  `CLM_SHELL_KILL_GRACE_MS`). Commands still running when the Lua state
  closes are killed. Plugins cannot call it.
- `clm.step()` runs ready work once, without waiting.
- `clm.complete(opts)` runs one request with no agent loop, no tools and
  no history, for batch and structured-output jobs. `opts`: `prompt`
  (required), `model`/`url`/`provider`/`api_key`/`effort` (resolved from
  config like `clm.agent`), `system`, `schema`, `stream` (default
  false), and the request options of `clm.agent` (`max_tokens`, the
  sampler settings and `request`). Returns a table with `text` (or `json` when `schema` is set),
  `usage` and `stop_reason`, or nil and a message. Call it inside
  `clm.run`, so several can run at once with `clm.spawn`.
  `on_text(s)` and `on_reasoning(s)` get the reply as it streams; giving
  one turns streaming on. When one returns `false`, the request stops,
  and the result has the text so far and `stop_reason` `"cancelled"`.

## Agent

- `a:turn(prompt[, opts])` returns `text, 0`, or `nil, err, status`.
  When `max_iterations` ends the turn, it returns the last assistant
  text and a negative status (`-E2BIG`).
  Inside a coroutine it waits there while other coroutines run; outside
  one it runs the loop until the turn ends. `opts.schema` is a JSON
  Schema (a Lua table) the reply must match; the turn then returns the
  decoded object in place of `text`, or `nil` and a message if the reply
  is not valid JSON. The schema applies to that turn only.
- `a:tool{name, description, params, invoke, no_prompt, timeout_ms}`.
  `invoke(args)` runs in a coroutine, so it may call `clm.sleep` or
  another agent's `turn`. Its return value is the result; an error fails
  the call.
- `a:on("pre_tool", fn)`: `fn(call)` with `call.name` and `call.args`
  returns nil, or a table with `allow`, `deny` or `ask` (a reason) and
  `args` (new arguments). It runs in a coroutine. One per agent.
- `a:on("turn_start", fn)` with `info.prompt`, and `a:on("turn_end", fn)`
  with `info.status`, `info.text` and `info.stop_reason`. These run as
  plain calls.
- `a:on("message", fn)`: `fn(msg)` for each message as it enters the
  history, in the shape `a:history()` gives: the prompt, context updates,
  assistant replies with their `tool_calls`, tool results and `notify`
  text. It runs as a plain call. Compaction and `a:clear()` rewrite the
  history without calling it.
- `a:prompt_set(key, text)` sets a system prompt part; nil removes it.
- `a:notify(text)` delivers an event: it starts a turn when the agent is
  idle, or joins the running one.
- `a:clear()` starts a fresh conversation with the same settings. It
  fails while a turn runs.
- `a:stop_reason()` is why the last turn's final response ended, as a
  string (`"stop"`, `"length"`, `"tool_calls"`, ...), or nil before any
  turn. A reply with no text gives `"empty"`, or `"length"` when the
  token limit ended it; the turn then returns `""` as its text.
- `a:cancel()`, `a:history()` (the messages as tables), `a:state()`,
  `a:error()`, `a:close()`. Closing ends a turn that waits on the agent.

All agents share one event loop, so call `clm.run` from the main chunk,
not from inside a coroutine.
