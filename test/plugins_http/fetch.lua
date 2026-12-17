-- test/plugins_http/fetch.lua
-- http.get and http.post against a live server, and a request that
-- cannot connect. Each result goes into the tool's reply.

local function show(resp, err)
	if resp == nil then
		return "err"
	end
	return resp.status .. ":" .. resp.body
end

clm.tool_register("fetch_all", {
	description = "fetch from the test server",
	no_prompt = true,
	hidden = true,
	params_schema = {
		type = "object",
		properties = { base = { type = "string" } },
	},
	invoke = function(args, ctx)
		local out = {}

		out[#out + 1] = show(http.get(args.base .. "/page",
		    { ["X-Test"] = "1" }))
		out[#out + 1] = show(http.post(args.base .. "/post", "hello",
		    { ["Content-Type"] = "text/plain" }))
		local resp, err = http.get("http://127.0.0.1:1/none")
		out[#out + 1] = (resp == nil and err ~= nil) and "refused" or "?"
		clm.sleep(10)
		out[#out + 1] = "slept"
		ctx:complete(table.concat(out, "|"))
	end,
})
