-- test/plugins_loadfail/fail.lua
-- register a tool and start a process and a timer, then fail at load.

clm.tool_register("loadfail_tool", {
    description = "never usable: the plugin fails to load",
    params_schema = { type = "object", properties = {} },
    invoke = function(args, ctx) ctx:complete("no") end,
})
clm.spawn({ "sh", "-c", "echo a; echo b" }, {
    on_line = function(line) clm.notify("line:" .. line) end,
})
clm.after(10, function() clm.notify("timer") end)
error("load fails after setup")
