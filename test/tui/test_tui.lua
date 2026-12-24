-- SPDX-License-Identifier: ISC
--
-- Deterministic TUI regression tests. They drive the real clm binary on a pty
-- against the built-in mock server and assert on the rendered terminal grid.
-- The binary under test comes from the CLM_BIN environment variable.

local here = arg[0]:match("^(.*)/[^/]*$") or "."
package.path = here .. "/?.lua;" .. package.path

local sys = require("sys")
local mock = require("mock")
local driver = require("driver")

driver.TEST_DIR = here:match("^(.*)/[^/]*$") or ".."

local BIN = os.getenv("CLM_BIN") or "clm"
local STATE_HOME = driver.STATE_HOME
local SESSIONS = STATE_HOME .. "/clm"

-- Blank columns the tui keeps between the transcript and each screen edge.
local MARGIN = 2

local failures = {}

local function check(cond, msg)
	print((cond and "ok  " or "FAIL") .. "  " .. msg)
	if not cond then
		failures[#failures + 1] = msg
	end
end

-- A condition the rest of the test cannot run without.
local function must(cond, msg)
	if not cond then
		error(msg, 0)
	end
end

local function has(s, sub)
	return s:find(sub, 1, true) ~= nil
end

-- sys.run with stderr in the captured output too.
local function run_both(argv, env)
	return sys.run({ "/bin/sh", "-c", 'exec "$0" "$@" 2>&1',
	    table.unpack(argv) }, env)
end

-- Pump the given instances until pred() is true or timeout seconds pass.
-- Returns pred's last answer.
local function wait_until(pred, timeout, ...)
	local tuis = { ... }
	local deadline = sys.now() + timeout

	while not pred() do
		if sys.now() >= deadline then
			return false
		end
		for _, t in ipairs(tuis) do
			t:pump(0.05)
		end
	end
	return true
end

local function at(s, sub)
	return s:find(sub, 1, true)
end

local function count(s, sub)
	local n = 0
	local i = 1

	while true do
		local a = s:find(sub, i, true)
		if a == nil then
			return n
		end
		n = n + 1
		i = a + #sub
	end
end

local function words(s)
	local out = {}

	for w in s:gmatch("%S+") do
		out[#out + 1] = w
	end
	return out
end

local function trim(s)
	return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

-- Transcript lines with the left margin removed.
local function body(t)
	local out = {}

	for i, ln in ipairs(t:lines()) do
		out[i] = ln:sub(1, MARGIN) == string.rep(" ", MARGIN) and
		    ln:sub(MARGIN + 1) or ln
	end
	return out
end

-- Every line but the status bar and the input box.
local function transcript_lines(t)
	local l = t:lines()
	local out = {}

	for i = 1, #l - 2 do
		out[i] = l[i]
	end
	return out
end

local function transcript(t)
	return table.concat(transcript_lines(t), "\n")
end

-- The status bar: the line above the input box, whose first row starts
-- with the "> " prompt.
local function status_line(t)
	local l = t:lines()

	for i = #l, 2, -1 do
		if l[i]:match("^>") then
			return l[i - 1]
		end
	end
	return ""
end

-- Wait for the turn to end: the status bar shows the turn's tok/s in
-- place of the busy spinner.
local function wait_idle(t, timeout)
	return wait_until(function()
		return has(status_line(t), "tok/s")
	end, timeout or 5, t)
end

local function last_line(t)
	local l = t:lines()

	return l[#l]
end

local function read_file(path)
	local f = io.open(path, "r")

	if f == nil then
		return nil
	end
	local s = f:read("a")
	f:close()
	return s
end

local function exists(path)
	return sys.stat(path) ~= nil
end

local function jsonl_set(dir)
	local out = {}

	for _, f in ipairs(sys.listdir(dir)) do
		if f:sub(-6) == ".jsonl" then
			out[f] = true
		end
	end
	return out
end

-- The .jsonl session logs that appeared since `before` was taken.
local function new_sessions(before)
	local out = {}

	for f in pairs(jsonl_set(SESSIONS)) do
		if not before[f] then
			out[#out + 1] = f
		end
	end
	table.sort(out)
	return out
end

-- The text of every session log in the run, joined.
local function session_logs()
	local out = {}

	for f in pairs(jsonl_set(SESSIONS)) do
		out[#out + 1] = read_file(SESSIONS .. "/" .. f) or ""
	end
	return table.concat(out, "\n")
end

local function nonblank(lines)
	local out = {}

	for _, ln in ipairs(lines) do
		if trim(ln) ~= "" then
			out[#out + 1] = ln
		end
	end
	return out
end

local tests = {}

tests.connection = function(url)
	local t = driver.new(BIN, url, { rows = 12, cols = 60 })

	check(t:wait_for("[online]", 10),
	    "connection: status bar shows [online] against a live server")
	t:close()
end

tests.offline = function()
	-- Point at a port nothing is listening on; expect an offline marker.
	local t = driver.new(BIN, "http://127.0.0.1:1/v1/chat/completions",
	    { rows = 12, cols = 60 })

	check(t:wait_for("offline", 10),
	    "connection: status bar shows offline when unreachable")
	t:close()
end

tests.agent = function(url)
	local t = driver.new(BIN, url, { rows = 12, cols = 60 })

	if not t:wait_for("[online]", 10) then
		t:pump(1.0)
	end
	-- test/config/clm/config.lua resolves agent "test" to the model
	-- "mock/mock-model".
	check(has(t:text(), "[mock/mock-model:test]"),
	    "agent: status bar shows provider/model:agent from config")
	t:close()
end

tests.markdown = function(url)
	local t = driver.new(BIN, url, { rows = 24, cols = 70 })

	t:send("show me fruit\r")
	-- "Yellow" is the last table cell, so waiting for it means the whole
	-- streamed reply has arrived.
	must(t:wait_for("Yellow", 15), "no response rendered")
	local txt = t:text()
	check(has(txt, "Fruit"), "markdown: heading text present")
	check(has(txt, "Apple") and has(txt, "Banana"),
	    "markdown: list/table items")
	check(has(txt, "│") or has(txt, "─"),
	    "markdown: table drawn with box characters")
	check(t:any_bold("bold"), "markdown: **bold** rendered bold")
	t:close()
end

tests.scrollback = function(url)
	-- A short terminal, so the canned reply overflows and can be paged.
	local t = driver.new(BIN, url, { rows = 10, cols = 40 })

	t:send("show me fruit\r")
	must(t:wait_for("Colour", 15) or t:wait_for("Fruit", 5),
	    "no response to scroll")
	local bottom = t:text()
	t:send(driver.PGUP)
	t:send(driver.PGUP)
	t:pump(0.4)
	local scrolled = t:text()
	check(scrolled ~= bottom, "scrollback: PgUp changes the viewport")
	check(has(scrolled, "Fruit"),
	    "scrollback: PgUp reveals earlier content")
	t:send(driver.PGDN)
	t:send(driver.PGDN)
	t:send(driver.PGDN)
	t:pump(0.4)
	check(t:text() ~= scrolled, "scrollback: PgDn returns toward bottom")
	t:close()
end

tests.scroll_stable = function(url)
	-- Scroll is stored as a distance from the bottom, so a growing
	-- transcript must not drag the viewport forward under a reader.
	-- Only the transcript rows are compared: the status bar's spinner
	-- animates independent of scroll.
	local t = driver.new(BIN, url, { rows = 10, cols = 40 })

	t:send("show me fruit\r")
	must(t:wait_for("Colour", 15), "no first response")
	t:send(driver.PGUP)
	t:send(driver.PGUP)
	t:pump(0.4)
	local scrolled = transcript(t)
	check(has(scrolled, "Fruit"), "scroll-stable: scrolled up into history")

	-- Submit a second prompt while scrolled up and sample the viewport
	-- partway through its reply.
	t:send("slowtest show me fruit again\r")
	t:pump(0.3)
	check(transcript(t) == scrolled,
	    "scroll-stable: viewport unchanged partway through a new " ..
	    "streamed reply while scrolled up")

	wait_idle(t)
	check(transcript(t) == scrolled,
	    "scroll-stable: viewport still unchanged once the new reply " ..
	    "finishes streaming")

	-- Following the bottom must still work once the user scrolls back.
	t:send(driver.PGDN)
	t:send(driver.PGDN)
	t:send(driver.PGDN)
	t:pump(0.4)
	check(transcript(t) ~= scrolled,
	    "scroll-stable: PgDn still returns toward the bottom")
	t:close()
end

tests.end_key = function(url)
	-- End on an empty input line jumps the transcript to the bottom; End
	-- while editing a line still only moves the cursor.
	local t = driver.new(BIN, url, { rows = 10, cols = 40 })

	t:send("show me fruit\r")
	must(t:wait_for("Colour", 15), "no first response")
	t:send(driver.PGUP)
	t:send(driver.PGUP)
	t:pump(0.4)
	local before = transcript(t)
	check(has(before, "Fruit"), "end: scrolled up into history")

	t:send(driver.END) -- input is empty here
	t:pump(0.4)
	local after = transcript(t)
	check(after ~= before,
	    "end: jumps the transcript to the bottom from an empty input")
	check(has(after, "Colour"),
	    "end: bottom of the transcript is now visible")

	t:send(driver.PGUP)
	t:send(driver.PGUP)
	t:pump(0.4)
	t:send("hello")
	t:pump(0.2)
	local typed = transcript(t)
	t:send(driver.END)
	t:pump(0.3)
	check(transcript(t) == typed,
	    "end: with text typed, only moves the input cursor, " ..
	    "doesn't scroll")
	t:close()
end

tests.resize = function(url)
	local t = driver.new(BIN, url, { rows = 24, cols = 70 })

	t:send("show me fruit\r")
	must(t:wait_for("Apple", 15), "no response before resize")
	t:resize(20, 40)
	check(has(t:text(), "Apple"), "resize: content survives narrow reflow")
	t:resize(28, 100)
	check(has(t:text(), "Apple"), "resize: content survives wide reflow")
	t:close()
end

tests.margin = function(url)
	local cols = 60
	local t = driver.new(BIN, url, { rows = 24, cols = cols })

	t:send("show me fruit\r")
	must(t:wait_for("Apple", 15), "no response to measure")
	local rows = nonblank(transcript_lines(t))
	local all_indented = #rows > 0
	local widest = 0
	for _, ln in ipairs(rows) do
		if ln:sub(1, MARGIN) ~= string.rep(" ", MARGIN) then
			all_indented = false
		end
		local w = utf8.len(ln) or #ln
		if w > widest then
			widest = w
		end
	end
	check(all_indented,
	    "margin: no transcript line starts at the left edge")
	check(widest > cols - 2 * MARGIN - 8,
	    "margin: some line is long enough to reach the right edge")
	check(widest <= cols - MARGIN,
	    "margin: no transcript line runs into the right edge")
	t:close()

	-- The gutters belong to no window. Whatever a full-width window drew
	-- there must not survive it moving or shrinking.
	t = driver.new(BIN, url, { rows = 14, cols = cols })
	t:wait_for("online", 8)
	t:send("show me fruit\r")
	must(t:wait_for("Apple", 15), "no response before resize")
	t:send(string.rep("x", 200)) -- grow the input box
	t:wait_for(string.rep("x", 40), 2)
	t:send(driver.CTRL_U) -- shrink it back, vacating those rows
	wait_until(function()
		return not has(t:text(), "xxxxxxxxxx")
	end, 2, t)
	local left_clear = true
	local right_clear = true
	local lines = t:lines()
	for i = 1, #lines - 2 do
		if trim(lines[i]:sub(1, MARGIN)) ~= "" then
			left_clear = false
		end
		if (utf8.len(lines[i]) or #lines[i]) > cols - MARGIN then
			right_clear = false
		end
	end
	check(left_clear, "margin: the left gutter is clear after the box shrinks")
	check(right_clear,
	    "margin: the right gutter is clear after the box shrinks")
	t:close()

	-- A screen too narrow to spare the columns drops the margin rather
	-- than squeezing the text.
	t = driver.new(BIN, url, { rows = 10, cols = 7 })
	t:send("show me fruit\r")
	local any_flush = false
	wait_until(function()
		rows = nonblank(transcript_lines(t))
		for _, ln in ipairs(rows) do
			if trim(ln:sub(1, 1)) ~= "" then
				any_flush = true
			end
		end
		return any_flush
	end, 5, t)
	check(#rows > 0 and any_flush,
	    "margin: dropped when the screen cannot spare it")
	t:close()
end

tests.editing = function(url)
	local t = driver.new(BIN, url, { rows = 12, cols = 60 })

	t:send("hello world")
	t:pump(0.3)
	check(has(t:text(), "hello world"), "edit: typed text shows in input")
	t:send(driver.CTRL_A) -- cursor to start
	t:send(driver.CTRL_K) -- kill to end (the whole line)
	t:pump(0.3)
	local bare = trim(last_line(t))
	check(bare == ">" or bare == "",
	    "edit: ^A then ^K clears the input line")
	t:send(driver.CTRL_Y) -- yank it back
	t:pump(0.3)
	check(has(t:text(), "hello world"),
	    "edit: ^Y yanks the killed text back")
	t:send(driver.CTRL_U) -- kill to start, clearing it again
	t:pump(0.3)
	check(not has(last_line(t), "hello world"),
	    "edit: ^U clears the restored line")
	t:close()
end

-- Input that exactly fills a row, and input taller than the capped box: the
-- text stays drawn and the caret sits right after the last character.
tests.input_wrap = function(url)
	local t = driver.new(BIN, url, { rows = 12, cols = 40 })
	local function find(needle)
		for i, ln in ipairs(t:lines()) do
			local at = ln:find(needle, 1, true)
			if at then
				return i - 1, at - 1
			end
		end
	end

	t:pump(0.3)
	t:send(("a"):rep(37) .. "Z") -- "> " plus 38 fills 40 columns
	t:pump(0.3)
	local zy, zx = find("Z")
	local cy, cx = t:cursor()
	check(zy ~= nil and zx == 39, "wrap: a full row keeps its text")
	check(zy ~= nil and cy == zy + 1 and cx == 0,
	    "wrap: after a full row the caret starts the next row")

	t:send(driver.CTRL_U)
	t:send(("a"):rep(259) .. "Z") -- more rows than the box holds
	t:pump(0.3)
	zy, zx = find("Z")
	cy, cx = t:cursor()
	check(zy ~= nil and cy == zy and cx == zx + 1,
	    "wrap: in a capped box the caret follows the text")
	t:close()
end

tests.history = function(url)
	local t = driver.new(BIN, url, { rows = 12, cols = 60 })

	t:wait_for("online", 8)
	t:send("alpha one\r")
	t:pump(0.3)
	t:send("bravo two\r")
	t:pump(0.3)
	t:send(driver.UP) -- most recent
	t:pump(0.3)
	check(has(last_line(t), "bravo two"),
	    "history: Up recalls the most recent prompt")
	t:send(driver.UP) -- older
	t:pump(0.3)
	check(has(last_line(t), "alpha one"),
	    "history: Up again recalls the older prompt")
	t:send(driver.DOWN)
	t:pump(0.3)
	check(has(last_line(t), "bravo two"),
	    "history: Down returns toward the newer prompt")
	t:close()
end

tests.commands = function(url)
	local t = driver.new(BIN, url, { rows = 20, cols = 80 })

	t:wait_for("online", 8)
	t:send("/help\r")
	t:pump(0.4)
	t:send("\27[6~") -- PageDown to the commands
	t:pump(0.4)
	check(has(t:text(), "/clear") and has(t:text(), "/provider"),
	    "commands: /help lists commands")
	t:send("show me fruit\r")
	must(t:wait_for("Yellow", 15), "no reply before clear")
	wait_idle(t) -- so nothing re-appends after clear
	t:send("/clear\r")
	wait_until(function()
		return not has(t:text(), "Apple")
	end, 2, t)
	check(not has(t:text(), "Apple"),
	    "commands: /clear wipes the transcript")
	t:close()
end

tests.effort = function(url)
	local t = driver.new(BIN, url, { rows = 20, cols = 70 })

	t:wait_for("online", 8)
	t:send("/effort\r")
	t:pump(0.4)
	check(has(t:text(), "effort:"),
	    "effort: bare command reports the level")
	t:send("/effort low\r")
	t:pump(0.4)
	check(has(t:text(), "effort: low"), "effort: level accepted")
	t:send("/effort \t")
	t:wait_for("xhigh", 2)
	local txt = t:text()
	check(has(txt, "xhigh") and has(txt, "medium"),
	    "effort: TAB lists the levels")
	t:send(driver.CTRL_U)
	t:pump(0.2)
	t:send("/effo\t")
	wait_until(function()
		return has(last_line(t), "/effort")
	end, 2, t)
	check(has(t:text(), "/effort"), "effort: command name completes")
	t:send(driver.CTRL_U)
	t:send("/effort \t")
	wait_until(function()
		return count(t:text(), "xhigh") >= 2
	end, 2, t)
	-- A second listing stays apart from the first.
	local blank_after = false
	local l = body(t)
	for i = 1, #l - 1 do
		if trim(l[i]) == "default" then
			blank_after = trim(l[i + 1]) == ""
		end
	end
	check(blank_after, "effort: a blank line ends each TAB listing")
	t:send(driver.CTRL_U)
	t:close()
end

tests.queueing = function(url)
	local t = driver.new(BIN, url, { rows = 20, cols = 70 })

	t:wait_for("online", 8)
	-- The first prompt starts a slow turn; the second queues mid-turn.
	t:send("slowtest first\r")
	t:pump(0.15)
	t:send("second\r")
	check(t:wait_for("(queued)", 3),
	    "queueing: a prompt sent while busy shows the queue marker")
	-- Both turns done: each logs one assistant reply.
	wait_until(function()
		return count(session_logs(), '"role":"assistant"') >= 2
	end, 8, t)
	check(not has(t:text(), "turn already in progress"),
	    "queueing: no in-progress rejection reaches the transcript")
	t:send("/quit\r")
	t:pump(0.8)
	t:close()

	-- The queued line reaching the agent is the point, and the session
	-- log is a steadier witness than a grid mid-repaint.
	local logged = ""
	for _, f in ipairs(sys.listdir(SESSIONS)) do
		if f:sub(-6) == ".jsonl" then
			logged = logged .. (read_file(SESSIONS .. "/" .. f) or "")
		end
	end
	check(has(logged, '"second"'),
	    "queueing: the queued prompt is submitted when the turn ends")

	-- Same path from idle: a prompt typed with no turn running still has
	-- to reach the agent.
	t = driver.new(BIN, url, { rows = 20, cols = 70 })
	t:wait_for("online", 8)
	t:send("show me fruit\r")
	check(t:wait_for("Yellow", 15),
	    "queueing: an idle prompt still runs a turn")
	check(not has(t:text(), "turn already in progress"),
	    "queueing: idle submit is not rejected")
	t:close()
end

tests.permission = function(url)
	-- "shelltest" makes the mock emit a shell_exec call, which the tui
	-- gates behind the permission prompt.
	local t = driver.new(BIN, url, { rows = 24, cols = 80 })

	t:wait_for("online", 8)
	t:send("shelltest please\r")
	must(t:wait_for("allow tool", 15), "no permission prompt")
	local txt = t:text()
	check(has(txt, "shell_exec"), "permission: prompt names the tool")
	check(has(txt, "command: echo hi"),
	    "permission: single-line parameter stays beside its name")
	check(has(txt, "(y) once"), "permission: prompt shows the key choices")
	t:send("y")
	t:wait_for("allowed", 3)
	check(has(t:text(), "allowed"), "permission: 'y' approves the call")
	t:close()

	-- A multi-line argument gets its own indented block. The screen is
	-- tall enough that the follow-up reply does not scroll the summary
	-- away before it is read.
	t = driver.new(BIN, url, { rows = 40, cols = 80 })
	t:wait_for("online", 8)
	t:send("multilinetest please\r")
	must(t:wait_for("allow tool", 15), "no multiline permission prompt")
	txt = t:text()
	check(has(txt, "command:") and has(txt, "printf one") and
	    has(txt, "doas true"),
	    "permission: multiline value is shown below its name")
	check(has(txt, "stdin:") and has(txt, "first line") and
	    has(txt, "second line"),
	    "permission: multiline argument contents are retained")
	check(has(txt, "timeout_ms: 10000"),
	    "permission: later single-line parameter remains readable")
	-- Approve, then check the one-line tool summary: a newline inside the
	-- command is escaped, not flattened into a space.
	t:send("y")
	t:wait_for("ran 1 command", 5)
	local lines = {}
	for _, ln in ipairs(body(t)) do
		lines[ln] = true
	end
	check(lines["  executing shell command"],
	    "tool summary: verb on its own line")
	check(lines["    printf one"] and lines["    cat /tmp/x"] and
	    lines["    doas true"],
	    "tool summary: each command line drawn on its own line")
	t:close()

	-- An edit's arguments follow the order the tool declares, not the
	-- order the model emitted them.
	t = driver.new(BIN, url, { rows = 24, cols = 80 })
	t:wait_for("online", 8)
	t:send("edittest please\r")
	must(t:wait_for("allow tool", 15), "no edit permission prompt")
	txt = t:text()
	check(has(txt, "old_str: before text") and
	    has(txt, "new_str: after text"),
	    "permission: edit arguments are shown")
	check(at(txt, "path: /tmp/x") < at(txt, "old_str: before text") and
	    at(txt, "old_str: before text") < at(txt, "new_str: after text"),
	    "permission: path, then replaced text, then replacement")
	check(at(txt, "new_str: after text") < at(txt, "replace_all: false"),
	    "permission: unordered arguments follow the named ones")
	t:send("n")
	t:wait_for("denied", 3)
	t:close()

	-- A fresh session, deny this time.
	t = driver.new(BIN, url, { rows = 24, cols = 80 })
	t:wait_for("online", 8)
	t:send("shelltest please\r")
	must(t:wait_for("allow tool", 15), "no permission prompt (deny)")
	t:send("n")
	t:wait_for("denied", 3)
	check(has(t:text(), "denied"), "permission: 'n' denies the call")
	t:close()
end

tests.cancel = function(url)
	local t = driver.new(BIN, url, { rows = 20, cols = 70 })

	t:wait_for("online", 8)
	t:send("slowtest show me fruit\r")
	t:pump(0.15) -- the turn is now streaming
	t:send(driver.ESCAPE)
	must(t:wait_for("[cancelled]", 5), "cancel not reflected")
	check(has(t:text(), "[cancelled]"),
	    "cancel: Escape cancels an in-flight turn")
	t:send("hello again\r")
	t:pump(0.3)
	check(has(t:text(), "hello again"),
	    "cancel: input works after cancel")
	t:close()
end

tests.cancel_tools = function(url)
	-- Escape must stop the calls a batch has not started yet, not just
	-- the ones already running.
	local scratch = mock.scratch()
	local many = mock.many_calls()

	for _, f in ipairs(sys.listdir(scratch)) do
		os.remove(scratch .. "/" .. f)
	end
	local t = driver.new(BIN, url,
	    { rows = 20, cols = 80, args = { "--allow-all-tools" } })
	t:wait_for("online", 8)
	t:send("manytest please\r")
	must(t:wait_for("executing shell command", 15), "no tool call")
	-- The tool rate limit lets a burst of 8 start at once.
	wait_until(function()
		return #sys.listdir(scratch) >= 8
	end, 2, t)
	local started = #sys.listdir(scratch)
	check(started < many,
	    "cancel: the rate limit leaves part of the batch parked")
	t:send(driver.ESCAPE)
	must(t:wait_for("cancelled", 8), "cancel not reflected")
	-- The tool rate limit refills one call a second, so a parked call
	-- that still ran would show within this time.
	t:pump(2.5)
	check(#sys.listdir(scratch) <= started + 1,
	    "cancel: parked calls do not run after the turn is cancelled")
	t:send("hello again\r")
	check(t:wait_for("Apple", 15),
	    "cancel: a new turn runs after cancel")
	t:close()
end

tests.tool_escapes = function(url)
	-- Overstrike and escape sequences never reach the transcript.
	local t = driver.new(BIN, url,
	    { rows = 40, cols = 80, args = { "--allow-all-tools" } })

	t:wait_for("online", 8)
	t:send("escapetest please\r")
	must(t:wait_for("NAME", 15), "tool output never arrived")
	-- The echoed command line holds the escapes as literal text, so look
	-- at the tool's own output line, not the whole screen.
	local out = nil
	for _, ln in ipairs(t:lines()) do
		if has(ln, "NAME") and out == nil then
			out = trim(ln)
		end
	end
	check(out == "NAME int red",
	    "escapes: overstrike collapses and the colour escape is gone")
	t:close()
end

tests.shell_escape = function(url)
	-- "! <cmd>" runs the command and sends its output to the model at
	-- once, with no prompt typed and no echo of the message it sends.
	local reqlog = STATE_HOME .. "/shell-requests.jsonl"

	mock.request_log(reqlog)
	local t = driver.new(BIN, url, { rows = 30, cols = 80 })
	t:wait_for("online", 8)
	t:send("! echo shellmark\r")
	check(t:wait_for("Yellow", 15),
	    "shell_escape: the model answers the output unprompted")
	local txt = t:text()
	check(has(txt, "[! exit 0]") and count(txt, "shellmark") == 2 and
	    not has(txt, "[shell]"),
	    "shell_escape: output shows once, with no echo of the message")
	t:close()
	mock.request_log(nil)
	check(has(read_file(reqlog) or "", "[shell] $ echo shellmark\\n"
	    .. "shellmark\\n[! exit 0]"),
	    "shell_escape: the request holds the [shell] block")
end

tests.expand_command = function(url)
	-- A long shell command is clamped in the collapsed view and shown
	-- whole once ^O expands tool detail.
	local t = driver.new(BIN, url,
	    { rows = 40, cols = 80, args = { "--allow-all-tools" } })

	t:wait_for("online", 8)
	t:send("longtest please\r")
	must(t:wait_for("executing shell command", 15), "no tool call")
	t:wait_for("...", 2)
	check(has(t:text(), "...") and not has(t:text(), "xEND"),
	    "command: the long command is clamped with an ellipsis")
	t:send("\15") -- ^O
	t:wait_for("xEND", 2)
	check(has(t:text(), "xEND"),
	    "command: ^O expands the clamped command in full")
	t:close()
end

tests.paste = function(url)
	-- A pasted multi-line block must land as one submitted turn, not one
	-- per embedded newline.
	local reqlog = STATE_HOME .. "/paste-requests.jsonl"

	mock.request_log(reqlog)
	local t = driver.new(BIN, url, { rows = 24, cols = 80 })

	t:wait_for("online", 8)
	t:send(driver.PASTE_START .. "line one\rline two\rline three" ..
	    driver.PASTE_END)
	t:pump(0.3)
	check((read_file(reqlog) or "") == "",
	    "paste: embedded newlines don't auto-submit while pasting")
	check(has(t:text(), "line one") and has(t:text(), "line three"),
	    "paste: all three lines landed in the input box")

	t:send("\r")
	must(t:wait_for("Apple", 15), "no reply after submitting paste")
	-- Give any queued split turns time to reach the server: they would
	-- go right after the first turn ends.
	wait_until(function()
		return has(status_line(t), "tok/s")
	end, 5, t)
	t:pump(0.2)
	local txt = t:text()
	mock.request_log(nil)
	local log = read_file(reqlog) or ""
	check(count(log, "\n") == 1 and
	    has(log, "line one\\nline two\\nline three"),
	    "paste: the whole paste became exactly one submitted turn")
	check(has(txt, "line one") and has(txt, "line two") and
	    has(txt, "line three"),
	    "paste: all three lines appear in the submitted turn")
	t:close()

	-- The caret belongs after the last pasted character. The box lays the
	-- text out with newlines as hard breaks.
	t = driver.new(BIN, url, { rows = 24, cols = 80 })
	t:wait_for("online", 8)
	t:send("shape: ")
	t:send(driver.PASTE_START ..
	    "    typedef int (*handler)(int fd, void *user);\r\r" ..
	    "    int add_io(int fd, handler h, void *user);" ..
	    driver.PASTE_END)
	t:wait_for("add_io", 2)
	local lines = t:lines()
	local last = 1
	for i, ln in ipairs(lines) do
		if trim(ln) ~= "" then
			last = i
		end
	end
	local cy, cx = t:cursor()
	check(cy == last - 1 and cx == (utf8.len(lines[last]) or #lines[last]),
	    "paste: the caret sits after the last pasted character")
	t:close()

	-- A paste far past the old fixed 1 KiB line buffer must arrive whole.
	t = driver.new(BIN, url, { rows = 24, cols = 80 })
	t:wait_for("online", 8)
	local parts = {}
	for i = 0, 119 do
		parts[#parts + 1] = string.format(
		    "log line %03d filler filler filler", i)
	end
	local big = table.concat(parts, "\r")
	check(#big > 4000, "paste: fixture is well past the old limit")
	t:send(driver.PASTE_START .. big .. driver.PASTE_END)
	t:pump(0.6)
	t:send("\r")
	must(t:wait_for("Apple", 15), "no reply after big paste")
	wait_until(function()
		return has(status_line(t), "tok/s")
	end, 5, t)
	t:send("/quit\r")
	t:pump(0.8)
	t:close()

	local logged = ""
	for _, f in ipairs(sys.listdir(SESSIONS)) do
		if f:sub(-6) == ".jsonl" then
			logged = logged .. (read_file(SESSIONS .. "/" .. f) or "")
		end
	end
	check(has(logged, "log line 000") and has(logged, "log line 119"),
	    "paste: a paste past the old 1 KiB cap arrives whole")
end

tests.session = function(url)
	-- A conversation is logged to a session file, and --resume replays it.
	local before = jsonl_set(SESSIONS)
	local t = driver.new(BIN, url, { rows = 24, cols = 110 })

	t:wait_for("online", 8)
	t:send("show me fruit\r")
	must(t:wait_for("Yellow", 15), "no reply to log")
	wait_idle(t)
	-- /session names the log this run writes, and the status bar carries
	-- the same short id.
	t:send("/session\r")
	t:wait_for("resume: clm --resume", 2)
	local txt = t:text()
	check(has(txt, "session: ") and has(txt, "resume: clm --resume"),
	    "session: /session prints the id and how to resume it")
	local short = nil
	for ln in txt:gmatch("[^\n]+") do
		if trim(ln):sub(1, 6) == "short:" then
			local w = words(ln)
			short = w[#w]
		end
	end
	check(short ~= nil and #short == 8,
	    "session: /session reports an 8-character short id")
	check(short ~= nil and has(status_line(t), short),
	    "session: the status bar carries the short id")
	t:send("/quit\r")
	t:pump(0.8)
	t:close()

	local created = new_sessions(before)
	check(#created >= 1, "session: a .jsonl session log was written")
	must(#created >= 1, "no session log to resume")
	local file = created[#created]
	local sid = file:sub(1, #file - 6)
	check(short == nil or sid:sub(-8) == short,
	    "session: the short id is the tail of the full one")
	local log = read_file(SESSIONS .. "/" .. file) or ""
	check(has(log, '"type": "meta"') or has(log, '"type":"meta"'),
	    "session: log starts with a meta line")
	check(has(log, "show me fruit"), "session: the user prompt was logged")

	-- A later model record must win over the creation metadata. Check the
	-- request itself: a replayed transcript alone cannot show this.
	local path = SESSIONS .. "/" .. file
	local out = io.open(path, "a")
	must(out ~= nil, "session: could not update the test log")
	out:write('\n{"type":"model","model":"other-model",'
	    .. '"provider":"mock"}\n')
	out:close()

	local reqlog = STATE_HOME .. "/resume-model-requests.jsonl"
	mock.request_log(reqlog)
	t = driver.new(BIN, url, { rows = 24, cols = 70,
	    args = { "--resume", sid:sub(-8) } })
	must(t:wait_for("resumed session", 10), "no resume banner")
	txt = t:text()
	check(has(txt, "show me fruit"),
	    "resume: the old prompt is replayed in the transcript")
	check(has(txt, "Apple") or has(txt, "Fruit"),
	    "resume: the old reply is replayed in the transcript")
	-- The resumed conversation must accept a new turn.
	t:send("show me fruit\r")
	check(t:wait_for("Yellow", 15),
	    "resume: a follow-up turn works after resuming")
	t:close()
	mock.request_log(nil)
	local resumed_model = nil
	for ln in (read_file(reqlog) or ""):gmatch("[^\n]+") do
		local req = json.decode(ln)
		if req.model ~= nil then
			resumed_model = req.model
		end
	end
	check(resumed_model == "other-model",
	    "resume: the follow-up request uses the last switched model")
end

tests.resume_collapse = function(url)
	-- A replayed transcript folds older tool clusters, same as a live one.
	local before = jsonl_set(SESSIONS)
	local t = driver.new(BIN, url,
	    { rows = 40, cols = 100, args = { "--allow-all-tools" } })

	t:wait_for("online", 8)
	t:send("shelltest one\r")
	must(t:wait_for("Yellow", 15), "no reply to the first turn")
	t:send("shelltest two\r")
	must(t:wait_for("ran 1 command", 15), "no second cluster")
	wait_idle(t)
	t:send("/quit\r")
	t:pump(0.8)
	t:close()

	local created = new_sessions(before)
	if #created == 0 then
		check(false, "resume: a session log was written")
		return
	end
	local file = created[#created]
	local sid = file:sub(1, #file - 6)

	t = driver.new(BIN, url, { rows = 40, cols = 100,
	    args = { "--resume", sid:sub(-8) } })
	must(t:wait_for("resumed session", 10), "no resume banner")
	t:wait_for("(^O to expand)", 2)
	local txt = t:text()
	check(has(txt, "(^O to expand)"),
	    "resume: an older tool cluster is collapsed")
	local head = txt:sub(1, (at(txt, "shelltest two") or #txt) - 1)
	check(not has(head, "shell_exec"),
	    "resume: the collapsed cluster's own lines are gone")
	t:close()
end

tests.session_compact = function(url)
	-- /compact rewrites the session log, so a resume starts compacted.
	local before = jsonl_set(SESSIONS)
	local t = driver.new(BIN, url, { rows = 24, cols = 70 })

	t:wait_for("online", 8)
	-- Enough turns that the leading context update is not half the log.
	for i = 1, 6 do
		t:send("show me fruit\r")
		must(wait_until(function()
			return count(session_logs(), '"role":"assistant"') >= i
		end, 15, t), "no reply to log")
	end
	t:send("/compact\r")
	must(t:wait_for("compacting", 10), "no compaction started")
	-- The rewrite is done once the old log is kept as .bak.
	wait_until(function()
		for _, f in ipairs(new_sessions(before)) do
			if exists(SESSIONS .. "/" .. f .. ".bak") then
				return true
			end
		end
		return false
	end, 10, t)
	t:send("/quit\r")
	t:pump(0.8)
	t:close()

	local created = new_sessions(before)
	check(#created == 1, "compact: one session log for the run")
	must(#created >= 1, "no session log to inspect")
	local path = SESSIONS .. "/" .. created[1]
	local kinds = {}
	local msgs = {}
	for ln in (read_file(path) or ""):gmatch("[^\n]+") do
		if trim(ln) ~= "" then
			local rec = json.decode(ln)
			kinds[#kinds + 1] = rec.type
			if rec.type == "msg" then
				msgs[#msgs + 1] = rec
			end
		end
	end
	check(kinds[1] == "meta", "compact: rewritten log keeps its meta line")
	local all_msg = true
	local no_system = true
	local prompts = 0
	local users = {}
	for i = 2, #kinds do
		if kinds[i] == "prompt" then
			prompts = prompts + 1
		elseif kinds[i] ~= "msg" then
			all_msg = false
		end
	end
	for _, m in ipairs(msgs) do
		if m.role == "system" then
			no_system = false
		end
		local c = m.content or ""
		if m.role == "user" and c:sub(1, 16) ~= "[context update]" then
			users[#users + 1] = c
		end
	end
	check(all_msg, "compact: every later line is a message or the prompt")
	check(prompts == 1, "compact: the rewrite keeps one prompt record")
	check(no_system,
	    "compact: the rebuilt-on-resume system prologue stays out")
	-- The mock answers the summarize call with its usual reply, so the
	-- summary shows up as a user message carrying assistant-looking text.
	local summarized = false
	for _, c in ipairs(users) do
		if has(c, "Fruit") then
			summarized = true
		end
	end
	check(summarized, "compact: the summary replaced the folded turns")
	local typed = 0
	for _, c in ipairs(users) do
		if c == "show me fruit" then
			typed = typed + 1
		end
	end
	check(typed < 6, "compact: fewer prompts remain than were typed")
	check(not exists(path .. ".tmp"),
	    "compact: no temporary file left behind")

	-- One cycle of the pre-compaction log survives beside it.
	local bak = path .. ".bak"
	check(exists(bak), "compact: the previous log is kept as .bak")
	if exists(bak) then
		local bak_users = 0
		for ln in (read_file(bak) or ""):gmatch("[^\n]+") do
			if trim(ln) ~= "" and json.decode(ln).role == "user" then
				bak_users = bak_users + 1
			end
		end
		check(bak_users >= 3,
		    "compact: the backup still holds the folded turns")
	end
end

tests.clear_gauge = function(url)
	-- /clear drops the context gauge along with the history it measured.
	local t = driver.new(BIN, url, { rows = 24, cols = 80 })

	t:wait_for("online", 8)
	t:send("show me fruit\r")
	must(t:wait_for("Yellow", 15), "no reply")
	wait_until(function()
		return has(status_line(t), "%")
	end, 3, t)
	check(has(status_line(t), "%"),
	    "clear_gauge: the gauge appears once a turn reports usage")
	t:send("/clear\r")
	t:pump(0.8)
	check(not has(status_line(t), "%"),
	    "clear_gauge: /clear takes the gauge away with the history")
	t:close()
end

tests.scratch = function(url)
	-- Each session gets a private scratch dir, named in the prompt and
	-- the environment so the agent puts working files there.
	local cache = STATE_HOME .. "/cache"
	local reqlog = STATE_HOME .. "/scratch-requests.jsonl"

	mock.request_log(reqlog)
	local t = driver.new(BIN, url, { rows = 20, cols = 100 })
	t:wait_for("online", 8)
	t:send("/session\r")
	t:wait_for("resume: clm --resume", 2)
	local sid = nil
	for ln in t:text():gmatch("[^\n]+") do
		if trim(ln):sub(1, 8) == "session:" then
			local w = words(ln)
			sid = w[#w]
		end
	end
	check(sid ~= nil, "scratch: session id available")
	t:send("say something\r") -- one request, so the prompt goes out
	wait_idle(t)
	t:send("/quit\r")
	t:pump(0.8)
	t:close()
	mock.request_log(nil)

	-- The first context update names the session, so an agent can tell
	-- another one where to reach it. Read it off the wire.
	local facts = ""
	for ln in (read_file(reqlog) or ""):gmatch("[^\n]+") do
		for _, m in ipairs(json.decode(ln).messages or {}) do
			local c = m.content or ""
			if m.role == "user" and c:sub(1, 16) == "[context update]" then
				facts = facts .. c
			end
		end
	end
	check(sid ~= nil and has(facts, "this session's id: " .. sid),
	    "scratch: the context update names this session's id")

	local root = cache .. "/clm/scratch"
	local st = sys.stat(root)
	check(st ~= nil and st.dir, "scratch: the scratch root is created")
	if st ~= nil and sid ~= nil then
		local found = false
		for _, f in ipairs(sys.listdir(root)) do
			if f == sid then
				found = true
			end
		end
		check(found, "scratch: the directory is named after the session")
		local dst = sys.stat(root .. "/" .. sid)
		check(dst ~= nil and dst.mode == tonumber("700", 8),
		    "scratch: private to the user")
	end
end

tests.scratch_clear = function(url)
	-- /clear starts a new session, so the scratch dir, CLM_SCRATCH and
	-- the id in the prompt move to it.
	local root = STATE_HOME .. "/cache/clm/scratch"
	local reqlog = STATE_HOME .. "/scratch-clear-requests.jsonl"

	mock.request_log(reqlog)
	local t = driver.new(BIN, url, { rows = 30, cols = 120 })
	t:wait_for("online", 8)
	t:send("say something\r")
	wait_until(function()
		return has(status_line(t), "tok/s")
	end, 5, t)
	t:send("/clear\r")
	must(t:wait_for("[new session ", 5), "no new session")
	local sid = t:text():match("%[new session ([%w%-]+)%]")
	must(sid ~= nil, "no new session id")
	t:send("! echo SCR=$CLM_SCRATCH\r")
	must(t:wait_for("[! exit 0]", 10), "the ! command never ended")
	check(has(t:text(), "SCR=" .. root .. "/" .. sid),
	    "scratch_clear: CLM_SCRATCH names the new session's dir")
	wait_until(function()
		return has(read_file(reqlog) or "", "this session's id: " .. sid)
	end, 5, t)
	t:send("/quit\r")
	t:pump(0.8)
	t:close()
	mock.request_log(nil)

	local last = nil
	for ln in (read_file(reqlog) or ""):gmatch("[^\n]+") do
		last = ln
	end
	check(last ~= nil and has(last, "this session's id: " .. sid) and
	    has(last, "scratch directory for this session: " .. root .. "/" ..
	    sid), "scratch_clear: the prompt names the new session and dir")
	local st = sys.stat(root .. "/" .. sid)
	check(st ~= nil and st.dir, "scratch_clear: the new dir exists")
end

tests.help_popup = function(url)
	-- ^G opens a scrollable popup of keys and slash commands.
	local t = driver.new(BIN, url, { rows = 24, cols = 80 })

	t:wait_for("online", 8)
	check(has(status_line(t), "^G help"),
	    "help: the status bar names the help key")
	t:send("\7")
	t:pump(0.4)
	check(has(t:text(), "Esc") and has(t:text(), "^G close"),
	    "help: ^G opens the popup with the keys")
	t:send("\27[6~") -- PageDown
	t:pump(0.4)
	check(has(t:text(), "/reasoning") and has(t:text(), "/compact"),
	    "help: PageDown scrolls to the slash commands")
	t:send("\7")
	t:pump(0.4)
	check(not has(t:text(), "^G close"), "help: ^G closes the popup")

	-- Typing closes the popup and goes to the input line.
	t:send("/help\r")
	t:pump(0.4)
	check(has(t:text(), "^G close"), "help: /help opens the popup")
	t:send("x")
	t:pump(0.4)
	check(not has(t:text(), "^G close") and has(last_line(t), "> x"),
	    "help: a typed key closes the popup and is kept")
	t:close()
end

tests.plugin_commands = function(url)
	-- A plugin's slash commands run, complete, and show in the popup.
	local t = driver.new(BIN, url, { rows = 40, cols = 100,
	    args = { "-p", here .. "/../plugins_cmd" } })

	t:wait_for("online", 8)
	t:send("/hello there\r")
	check(t:wait_for("hello there", 5),
	    "plugin commands: /hello runs and prints its text")
	t:send("/boom\r")
	check(t:wait_for("kaboom", 5),
	    "plugin commands: an error shows with its message")
	t:send("/hel\t")
	t:wait_for("/hello", 2)
	check(has(t:text(), "/help") and has(t:text(), "/hello"),
	    "plugin commands: TAB offers built-in and plugin names")
	t:send("\21") -- ^U clears the line
	t:send("\7")
	t:pump(0.4)
	t:send("\27[6~\27[6~") -- PageDown twice: the bottom of the popup
	t:pump(0.4)
	local txt = t:text()
	check(has(txt, "plugin commands") and has(txt, "say hello (a)"),
	    "plugin commands: the popup lists them with their plugin")
	check(not has(txt, "from b"),
	    "plugin commands: a name another plugin took is left out")
	t:close()
end

tests.plugin_load = function(url)
	-- /plugin load adds an opt-in plugin while clm runs. With history it
	-- asks first, since new tools reset the prompt cache.
	local dir = STATE_HOME .. "/plugins-load"
	local reqlog = STATE_HOME .. "/plugin-requests.jsonl"

	sys.mkdir(dir)
	sys.mkdir(dir .. "/opt")
	for _, name in ipairs({ "demo", "demo2" }) do
		local f = assert(io.open(dir .. "/opt/" .. name .. ".lua", "w"))
		f:write(string.format([=[
clm.tool_register("%s_tool", {
    description = "test tool",
    params_schema = { type = "object", properties = {} },
    invoke = function(args, ctx) ctx:complete("ok") end,
})
]=], name))
		f:close()
	end

	mock.request_log(reqlog)
	local t = driver.new(BIN, url,
	    { rows = 40, cols = 100, args = { "-p", dir } })
	t:wait_for("online", 8)

	t:send("/plugin lo\t")
	wait_until(function()
		return has(last_line(t), "/plugin load")
	end, 2, t)
	check(has(last_line(t), "/plugin load"),
	    "plugin_load: TAB completes the verb")
	t:send("\t")
	t:wait_for("demo2", 2)
	check(has(t:text(), "demo") and has(t:text(), "demo2"),
	    "plugin_load: TAB lists the opt-in plugins")
	t:send("\21/plugin load demo\r")
	check(t:wait_for("[plugin demo loaded]", 5),
	    "plugin_load: an empty session loads without asking")
	t:send("/plugin load de\t")
	wait_until(function()
		return has(last_line(t), "/plugin load demo2")
	end, 2, t)
	check(has(last_line(t), "/plugin load demo2"),
	    "plugin_load: TAB leaves out a loaded plugin")
	t:send("\21/plugin load demo\r")
	check(t:wait_for("already loaded", 5),
	    "plugin_load: a second load is refused")

	t:send("hello\r")
	t:wait_for("Yellow", 15)
	t:send("/plugin load demo2\r")
	check(t:wait_for("reset the prompt cache", 5),
	    "plugin_load: with history it asks first")
	t:send("n")
	check(t:wait_for("-> cancelled", 5), "plugin_load: n cancels")
	t:send("/plugin load demo2\r")
	t:wait_for("(y) load", 5)
	t:send("y")
	check(t:wait_for("[plugin demo2 loaded]", 5), "plugin_load: y loads")
	t:send("/plugin\r")
	t:wait_for("loaded plugins:", 3)
	check(has(t:text(), "loaded plugins:"), "plugin_load: /plugin lists")

	t:send("again\r")
	wait_until(function()
		return has(read_file(reqlog) or "", '"again"')
	end, 5, t)
	t:close()
	mock.request_log(nil)
	local reqs = {}
	for ln in (read_file(reqlog) or ""):gmatch("[^\n]+") do
		local seen = {}
		for _, tool in ipairs(json.decode(ln).tools or {}) do
			seen[(tool["function"] or tool).name] = true
		end
		reqs[#reqs + 1] = seen
	end
	check(#reqs >= 2, "plugin_load: two requests reached the server")
	check(reqs[1] and reqs[1].demo_tool and not reqs[1].demo2_tool,
	    "plugin_load: the first request offers only demo_tool")
	check(reqs[#reqs] and reqs[#reqs].demo_tool and reqs[#reqs].demo2_tool,
	    "plugin_load: the last request offers both tools")
end

tests.narrow_status = function(url)
	-- A narrow status bar drops the least useful pieces first, and the
	-- live status and the gauge stay longest.
	local t = driver.new(BIN, url, { rows = 24, cols = 110 })

	t:wait_for("online", 8)
	t:send("show me fruit\r")
	must(t:wait_for("Yellow", 15), "no reply")
	wait_until(function()
		local s = status_line(t)
		return has(s, "tok/s") and has(s, "%")
	end, 5, t)
	local wide = status_line(t)
	check(has(wide, "[online]") and has(wide, "%") and
	    has(wide, "^G help"), "status: a wide bar shows every piece")

	t:resize(24, 50)
	t:pump(0.8)
	local mid = status_line(t)
	check(has(mid, "%") and not has(mid, "[online]") and
	    not has(mid, "^G help"),
	    "status: at 50 columns the gauge stays, the hints go")
	check(utf8.len(mid) <= 50, "status: the bar fits in 50 columns")

	t:resize(24, 30)
	t:pump(0.8)
	local narrow = status_line(t)
	check(narrow ~= "" and utf8.len(narrow) <= 30,
	    "status: the bar fits in 30 columns")
	t:close()
end

tests.allow_all = function(url)
	-- --allow-all-tools runs tool calls without the permission prompt,
	-- and says so where it cannot be missed.
	local t = driver.new(BIN, url,
	    { rows = 20, cols = 100, args = { "--allow-all-tools" } })

	t:wait_for("online", 8)
	check(has(status_line(t), "[allow-all]"),
	    "allow-all: the status bar says the session is ungated")
	t:send("shelltest please\r")
	-- The gated path would stop here waiting for y/n.
	check(t:wait_for("hi", 15), "allow-all: the tool runs without asking")
	check(not has(t:text(), "allow tool"),
	    "allow-all: no permission prompt appeared")
	t:close()
end

tests.config_error = function(url)
	-- A config.lua that fails to load stops a run with no person to see
	-- the error: built-in defaults would lack its guard plugins.
	local cfgdir = STATE_HOME .. "/badcfg"
	local reqlog = STATE_HOME .. "/config-error-requests.jsonl"
	local env = { XDG_CONFIG_HOME = cfgdir, XDG_STATE_HOME = STATE_HOME,
	    XDG_CACHE_HOME = STATE_HOME .. "/cache" }

	sys.mkdir(cfgdir .. "/clm")
	local f = io.open(cfgdir .. "/clm/config.lua", "w")
	must(f ~= nil, "config_error: cannot write the test config")
	f:write('return { model = nosuch.model }\n')
	f:close()
	mock.request_log(reqlog)
	local code, out = run_both({ BIN, "-u", url, "-m", "mock-model",
	    "-o", "config error oneshot" }, env)
	check(code ~= 0 and has(out, "config.lua failed to load"),
	    "config_error: -o exits with an error")
	code, out = run_both({ "/bin/sh", "-c",
	    'echo config error pipe | exec "$0" -u "$1" -m mock-model',
	    BIN, url }, env)
	check(code ~= 0 and has(out, "config.lua failed to load"),
	    "config_error: piped stdin exits with an error")
	mock.request_log(nil)
	check(not has(read_file(reqlog) or "", "config error"),
	    "config_error: no prompt reaches the server")
end

tests.auto_no_hook = function(url)
	-- Auto mode with no pre_tool hook stays on, runs the call without a
	-- prompt, and warns that no hook is loaded.
	local t = driver.new(BIN, url, { rows = 30, cols = 90,
	    args = { "--auto" } })

	t:wait_for("online", 8)
	check(has(t:text(), "[auto]"), "auto_no_hook: auto mode stays on")
	check(has(t:text(), "no pre_tool hook loaded"),
	    "auto_no_hook: the tui warns that no hook is loaded")
	t:send("shelltest please\r")
	check(t:wait_for("ran 1 command", 15),
	    "auto_no_hook: the call runs")
	check(not has(t:text(), "allow tool"),
	    "auto_no_hook: no permission prompt")

	-- /auto prints one notice, not a second one about the hook.
	t:send("/auto off\r")
	t:wait_for("auto mode off", 8)
	local _, before = t:text():gsub("%[auto mode", "")
	t:send("/auto\r")
	t:wait_for("[auto]", 8)
	local _, after = t:text():gsub("%[auto mode", "")
	check(after == before + 1 and not has(t:text(), "unless a hook"),
	    "auto_no_hook: /auto prints one notice")
	t:close()

	local code, out = run_both({ BIN, "-u", url, "-m", "mock-model",
	    "--auto", "-o", "shelltest please" }, {})
	check(code == 0, "auto_no_hook: a one-shot run succeeds")
	check(has(out, "no pre_tool hook loaded"),
	    "auto_no_hook: a one-shot run warns that no hook is loaded")
end

tests.queue_two = function(url)
	-- Two lines typed while a tool runs show once each as user text,
	-- never again as an event.
	local t = driver.new(BIN, url, { rows = 30, cols = 90,
	    args = { "--auto" } })

	t:wait_for("online", 8)
	t:send("sleeptest please\r")
	must(t:wait_for("sleep 1", 10), "queue_two: the call starts")
	t:send("alpha line\r")
	t:send("beta line\r")
	wait_until(function()
		return count(session_logs(), '"role":"assistant"') >= 2
	end, 15, t)
	wait_idle(t, 5)
	local txt = t:text()
	check(count(txt, "alpha line") == 1,
	    "queue_two: the first line shows once")
	check(count(txt, "beta line") == 1,
	    "queue_two: the second line shows once")
	check(not has(txt, "event>"), "queue_two: no event line")
	local logged = session_logs()
	check(has(logged, '"content":"alpha line"') and
	    has(logged, '"content":"beta line"'),
	    "queue_two: each line is a message of its own")
	t:close()
end

tests.queue_status = function(url)
	-- A line queued behind a reply starts the next turn when the reply
	-- ends. While that turn streams, the status bar says thinking.
	local t = driver.new(BIN, url, { rows = 20, cols = 90 })

	t:wait_for("online", 8)
	t:send("slowtest first\r")
	t:pump(0.15)
	t:send("second\r")
	must(t:wait_for("(queued)", 3), "queue_status: the line is queued")
	must(wait_until(function()
		return count(session_logs(), '"role":"assistant"') >= 1
	end, 10, t), "queue_status: the first reply ends")
	t:pump(0.3)
	local st = status_line(t)
	check(has(st, "thinking"),
	    "queue_status: the queued turn shows thinking, got: " .. st)
	wait_until(function()
		return count(session_logs(), '"role":"assistant"') >= 2
	end, 15, t)
	t:close()
end

tests.mcp_spawn_fail = function(url)
	-- A stdio MCP server whose command does not exist: uv_spawn fails
	-- after libuv has already put the client's pipe and process handles
	-- on the loop, so the client cannot simply be freed. Getting that
	-- wrong leaves the loop walking freed memory and the exit path dies
	-- in uv_loop_close, long after the failed connect.
	local cfgdir = STATE_HOME .. "/badmcp"

	sys.mkdir(cfgdir .. "/clm")
	local f = io.open(cfgdir .. "/clm/config.lua", "w")
	must(f ~= nil, "mcp_spawn_fail: cannot write the test config")
	f:write([[
return {
    model = "mock/mock-model",
    providers = {
        mock = {
            kind = "openai",
            url = "http://127.0.0.1:0/v1",
            context_size = 100000,
            models = { ["mock-model"] = {} },
        },
    },
    tools = {},
    mcp_servers = {
        {
            name = "nosuch",
            transport = "stdio",
            command = { "/nonexistent/clm-test-mcp-server" },
        },
    },
}
]])
	f:close()

	local t = driver.new(BIN, url,
	    { rows = 12, cols = 60, env = { XDG_CONFIG_HOME = cfgdir } })

	check(t:wait_for("nosuch: failed to start", 10),
	    "mcp_spawn_fail: the unstartable server is reported, not fatal")

	-- Exit the way a user does, and insist the process got there itself.
	t:send("/quit\r")
	local pid = t.pid
	local deadline = sys.now() + 10.0
	local got, code = 0, nil
	while sys.now() < deadline do
		got, code = sys.wait(pid, true)
		if got == pid then
			break
		end
		t:drain(0.05, 0.01)
	end
	check(got == pid and code == 0,
	    "mcp_spawn_fail: exits cleanly with a handle-less MCP client")
	if got == pid then
		t.pid = nil
	end
	t:close()
end

tests.peers = function(url)
	-- Two clm instances discover each other over their sockets, and a
	-- message from one lands in the other's transcript between turns.
	local run = STATE_HOME .. "/run"

	sys.mkdir(run)
	sys.setenv("XDG_RUNTIME_DIR", run)
	local d = run .. "/clm"

	local a = driver.new(BIN, url, { rows = 30, cols = 100 })
	local b = driver.new(BIN, url, { rows = 30, cols = 100 })
	a:wait_for("online", 8)
	b:wait_for("online", 8)

	local socks = {}
	local metas = {}
	for _, f in ipairs(sys.listdir(d)) do
		if f:sub(-5) == ".sock" then
			socks[#socks + 1] = f
		elseif f:sub(-5) == ".json" then
			metas[#metas + 1] = f
		end
	end
	check(#socks == 2, "peers: each instance binds its own socket")
	check(#metas == 2, "peers: each announces itself for discovery")
	if #metas > 0 then
		local meta = json.decode(read_file(d .. "/" .. metas[1]) or "{}")
		check(meta.id and meta.name and meta.model and meta.cwd and
		    meta.pid, "peers: the announcement carries who and where")
	end

	local function short_id(t)
		local id = nil
		for _, ln in ipairs(t:lines()) do
			if ln:match("^ %x%x%x%x%x%x%x%x ") then
				id = words(ln)[1]
			end
		end
		return id
	end

	local b_id = short_id(b)
	check(b_id ~= nil, "peers: target's short id is on screen")

	-- /clear starts a new session, and the socket carries the session id.
	b:send("/clear\r")
	wait_until(function()
		local id = short_id(b)
		return id ~= nil and id ~= b_id
	end, 5, b)
	local new_id = short_id(b)
	check(new_id ~= nil and new_id ~= b_id,
	    "peers: /clear gives the instance a new session id")
	local moved = false
	local stale = false
	for _, f in ipairs(sys.listdir(d)) do
		if f:sub(-5) == ".sock" then
			local stem = f:sub(1, #f - 5)
			if new_id ~= nil and stem:sub(-#new_id) == new_id then
				moved = true
			end
			if b_id ~= nil and stem:sub(-#b_id) == b_id then
				stale = true
			end
		end
	end
	check(moved, "peers: /clear moves the socket to the new session id")
	check(not stale, "peers: the socket for the cleared session is gone")

	-- The mock turns "peersend to=<id>" into one agent_send call.
	a:send("peersend to=" .. new_id .. " please\r")
	must(a:wait_for("allow tool agent_send", 15),
	    "no permission prompt for agent_send")
	check(true, "peers: sending to another agent asks first")
	a:send("y")
	wait_until(function()
		-- The message starts a turn in b; /model below needs it done.
		return has(b:text(), "hello from the other agent") and
		    has(b:text(), "Yellow") and has(status_line(b), "tok/s")
	end, 5, a, b)
	check(has(b:text(), "hello from the other agent"),
	    "peers: the message reaches the agent at its new id")
	check(has(b:text(), "peer "),
	    "peers: the transcript marks it as coming from a peer")

	-- The announcement is what a listing reports, so it has to track a
	-- model switch.
	local b_meta = nil
	for _, f in ipairs(sys.listdir(d)) do
		if f:sub(-5) == ".json" and
		    f:sub(1, #f - 5):sub(-#new_id) == new_id then
			b_meta = f
		end
	end
	check(b_meta ~= nil, "peers: the cleared session announces itself")
	if b_meta ~= nil then
		b:send("/model other-model\r")
		local meta
		wait_until(function()
			meta = json.decode(read_file(d .. "/" .. b_meta) or
			    "{}")
			return meta.model == "other-model"
		end, 5, b)
		check(meta.model == "other-model",
		    "peers: /model updates the announced model")
	end
	a:close()
	b:close()

	-- Both instances are gone: their sockets must not be left behind.
	local leftover = 0
	for _, f in ipairs(sys.listdir(d)) do
		if f:sub(-5) == ".sock" then
			leftover = leftover + 1
		end
	end
	check(leftover == 0, "peers: sockets are removed on exit")

	-- A killed instance cleans up too.
	local function count_socks()
		local n = 0
		for _, f in ipairs(sys.listdir(d)) do
			if f:sub(-5) == ".sock" then
				n = n + 1
			end
		end
		return n
	end

	local t = driver.new(BIN, url, { rows = 30, cols = 100 })
	t:wait_for("online", 8)
	check(count_socks() > 0, "peers: the instance bound a socket")
	sys.kill(t.pid, sys.SIGTERM)
	-- Keep reading: a pty whose output nobody drains blocks the writer,
	-- and a blocked clm never reaches its exit path.
	local deadline = sys.now() + 5
	while sys.now() < deadline and count_socks() > 0 do
		t:pump(0.1)
	end
	check(count_socks() == 0, "peers: SIGTERM removes the socket")
	t:close()

	-- A headless run can message a running agent without advertising
	-- itself: it exits in seconds, so a socket answering for it would
	-- only mislead whoever found it.
	t = driver.new(BIN, url, { rows = 30, cols = 100 })
	t:wait_for("online", 8)
	local tui_id = short_id(t)
	local code, out = run_both({ BIN, "-u", url, "-m", "mock-model", "-o",
	    "peersend to=" .. tostring(tui_id) .. " please" },
	    { CLM_YOLO = "1" })
	check(code == 0, "peers: the headless run completes")
	check(has(out, "delivered to"),
	    "peers: a headless run can send to a running agent")
	check(count_socks() == 1,
	    "peers: the headless run does not announce itself")
	code, out = sys.run({ BIN, "-u", url, "-m", "mock-model", "-o",
	    "hello" }, {})
	check(code == 0 and out:sub(-1) == "\n" and not has(out, " tok") and
	    not has(out, "[tool:"),
	    "peers: one-shot stdout holds only the answer, ended by a newline")
	code, out = sys.run({ "/bin/sh", "-c",
	    'printf "hello\\nfrom stdin\\n" | exec "$0" -u "$1" -m mock-model -o -',
	    BIN, url }, {})
	check(code == 0 and #out > 1, "peers: -o - takes the prompt from stdin")
	code, out = run_both({ "/bin/sh", "-c",
	    'exec "$0" -u "$1" -m mock-model -o - </dev/null', BIN, url }, {})
	check(code == 1 and has(out, "empty prompt"),
	    "peers: -o - with empty stdin is an error")
	t:wait_for("hello from the other agent", 5)
	check(has(t:text(), "hello from the other agent"),
	    "peers: the running agent receives it")

	-- clm peer send delivers from the shell, and a reply to it fails
	-- with advice instead of a lookup error.
	code, out = sys.run({ BIN, "peer", "list" }, {})
	check(code == 0 and has(out, tostring(tui_id)),
	    "peers: clm peer list shows the running agent")
	code, out = sys.run({ BIN, "peer", "send", tostring(tui_id), "from",
	    "shell" }, {})
	check(code == 0 and has(out, "delivered to"),
	    "peers: clm peer send delivers to a running agent")
	t:wait_for("peer cli", 5)
	check(has(t:text(), "peer cli"),
	    "peers: clm peer send shows as a message from cli")
	code, out = sys.run({ BIN, "peer", "send", "nobody-here", "x" }, {})
	check(code == 1, "peers: clm peer send to no agent exits 1")
	code, out = sys.run({ BIN, "peer", "-h" }, {})
	check(code == 0 and has(out, "peer listen --name"),
	    "peers: clm peer -h prints the usage")
	code, out = sys.run({ BIN, "peer", "bogus" }, {})
	check(code == 2, "peers: an unknown peer command exits 2")
	code, out = run_both({ BIN, "-u", url, "-m", "mock-model", "-o",
	    "peersend to=cli please" }, { CLM_YOLO = "1" })
	check(has(out, "cannot receive"),
	    "peers: agent_send to cli says it cannot receive")
	t:send("/quit\r")
	t:pump(0.8)
	t:close()

	-- A resumed transcript shows the message as it showed live.
	t = driver.new(BIN, url, { rows = 30, cols = 100,
	    args = { "--resume", tostring(tui_id) } })
	must(t:wait_for("resumed session", 10), "no resume banner")
	check(has(t:text(), "peer cli") and
	    not has(t:text(), "[message from agent"),
	    "peers: a resumed transcript marks peer messages")
	t:close()
end

tests.agent_switch = function(url)
	-- /agent builds a whole new agent. Its peer tools and its socket have
	-- to come with it: the old socket pointed at the agent just freed, and
	-- the new agent had no agents_list or agent_send at all.
	local run = STATE_HOME .. "/run-agent"
	local reqlog = STATE_HOME .. "/agent-requests.jsonl"

	sys.mkdir(run)
	sys.setenv("XDG_RUNTIME_DIR", run)
	local d = run .. "/clm"
	local function socks()
		local n = 0
		for _, f in ipairs(sys.listdir(d)) do
			if f:sub(-5) == ".sock" then
				n = n + 1
			end
		end
		return n
	end

	-- The shared test config points its provider at a dead port, which is
	-- fine until a profile switch connects there. Use one that reaches
	-- the mock server.
	local cfg = STATE_HOME .. "/agent-config"
	local base = url:gsub("/chat/completions$", "")

	sys.mkdir(cfg)
	sys.mkdir(cfg .. "/clm")
	sys.mkdir(cfg .. "/clm/agents")
	local function put(path, text)
		local f = assert(io.open(path, "w"))
		f:write(text)
		f:close()
	end
	put(cfg .. "/clm/config.lua", string.format([=[return {
    agent = "test",
    model = "mock/mock-model",
    providers = { mock = { kind = "openai", url = %q,
        models = { ["mock-model"] = {} } } },
}
]=], base))
	put(cfg .. "/clm/agents/test.lua", [=[return {
    system_prompt = "You are a test agent.",
    model = "mock/mock-model",
}
]=])

	mock.request_log(reqlog)
	local a = driver.new(BIN, url,
	    { rows = 30, cols = 100, env = { XDG_CONFIG_HOME = cfg } })
	a:wait_for("online", 8)
	check(socks() == 1, "agent_switch: the first agent has a socket")
	a:send("/agent test\r")
	wait_until(function()
		return has(a:text(), "[switched to agent: test]") and socks() == 1
	end, 5, a)
	check(has(a:text(), "[switched to agent: test]"),
	    "agent_switch: the profile switch happened")
	check(socks() == 1,
	    "agent_switch: one socket after the switch, on the new session")

	-- The new agent still has the peer tools: the next request offers them.
	a:send("hello\r")
	a:wait_for("Yellow", 15)
	a:close()
	mock.request_log(nil)
	local seen = {}
	for ln in (read_file(reqlog) or ""):gmatch("[^\n]+") do
		for _, t in ipairs(json.decode(ln).tools or {}) do
			local f = t["function"] or t
			seen[f.name] = true
		end
	end
	check(seen.agents_list and seen.agent_send,
	    "agent_switch: the new agent offers agents_list and agent_send")
	check(seen.shell_exec, "agent_switch: and the shell tool")
	check(socks() == 0, "agent_switch: the socket goes when the agent does")
end

tests.pipe = function(url)
	-- Piped stdin: every line runs as its own turn, in order, and EOF
	-- waits for the last turn instead of cancelling it.
	local reqlog = STATE_HOME .. "/pipe-requests.jsonl"

	mock.request_log(reqlog)
	local code, out = run_both({ "/bin/sh", "-c",
	    'printf "pipe one\\npipe two\\npipe three" | ' ..
	    'exec "$0" -u "$1" -m mock-model', BIN, url },
	    { XDG_CONFIG_HOME = driver.TEST_DIR .. "/config",
	      XDG_STATE_HOME = STATE_HOME,
	      XDG_CACHE_HOME = STATE_HOME .. "/cache" })
	mock.request_log(nil)
	check(code == 0 and not has(out, "error"),
	    "pipe: exits 0 with no error")
	check(count(out, "Yellow") == 3, "pipe: each of three lines gets a reply")
	local log = read_file(reqlog) or ""
	local a, b, c = at(log, "pipe one"), at(log, "pipe two"),
	    at(log, "pipe three")
	check(a and b and c and a < b and b < c,
	    "pipe: the lines go to the model in order")
end

tests.models = function(url)
	-- clm models lists config.lua's models; --remote asks each server.
	local env = { XDG_CONFIG_HOME = driver.TEST_DIR .. "/config",
	    XDG_STATE_HOME = STATE_HOME, XDG_CACHE_HOME = STATE_HOME .. "/cache" }
	local code, out = run_both({ BIN, "models" }, env)

	check(code == 0 and out:match("%* mock/mock%-model%s+openai\n") and
	    out:match("\n  mock/other%-model%s+openai\n"),
	    "models: lists the config's models and stars the default")
	code, out = run_both({ BIN, "models", "--json" }, env)
	check(code == 0 and has(out, '"name":"mock/mock-model"') and
	    has(out, '"default":true') and has(out, '"kind":"openai"'),
	    "models: --json gives the same list")
	code, out = run_both({ BIN, "models", "nosuch" }, env)
	check(code == 1 and has(out, "no provider nosuch"),
	    "models: an unknown provider is an error")

	local cfgdir = STATE_HOME .. "/models-remote"
	sys.mkdir(cfgdir)
	sys.mkdir(cfgdir .. "/clm")
	local f = assert(io.open(cfgdir .. "/clm/config.lua", "w"))
	f:write(([[
return {
    model = "live/mock-model",
    providers = {
        live = { kind = "openai", url = %q, models = {} },
        dead = { kind = "openai", url = "http://127.0.0.1:1/v1" },
    },
}
]]):format(url))
	f:close()
	env.XDG_CONFIG_HOME = cfgdir
	code, out = run_both({ BIN, "models", "--remote", "live" }, env)
	check(code == 0 and out:match("%* live/mock%-model%s+openai\n"),
	    "models: --remote lists the server's models, got: " .. out)
	code, out = run_both({ BIN, "models", "--remote" }, env)
	check(code == 1 and has(out, "live/mock-model") and
	    has(out, "models: dead:"),
	    "models: a server that fails is reported, and the rest still list")
end

tests.peer_midstream = function(url)
	-- A peer message that arrives while a reply streams shows after the
	-- reply, so it does not cut the reply's markdown in two.
	local run = STATE_HOME .. "/run-mid"

	sys.mkdir(run)
	sys.setenv("XDG_RUNTIME_DIR", run)
	local t = driver.new(BIN, url, { rows = 40, cols = 100 })
	t:wait_for("online", 8)
	local id = nil
	for _, ln in ipairs(t:lines()) do
		id = ln:match("^ (%x%x%x%x%x%x%x%x) ") or id
	end
	must(id ~= nil, "peer_midstream: no short id on screen")
	t:send("slowtest\r")
	must(t:wait_for("Colour", 10), "peer_midstream: the table never began")
	local code = sys.run({ BIN, "peer", "send", id, "midmark" }, {})
	check(code == 0, "peer_midstream: clm peer send delivers")
	check(t:wait_for("midmark", 10), "peer_midstream: the message shows")
	wait_idle(t)
	local txt = t:text()
	check(not has(txt, "| Yellow |") and not has(txt, "| Red |"),
	    "peer_midstream: the table renders whole, with no raw row")
	local y, m = at(txt, "Yellow"), at(txt, "midmark")
	check(y and m and y < m, "peer_midstream: the message follows the reply")
	t:close()
end

-- The order tests run in when none are named.
local ORDER = { "connection", "offline", "agent", "markdown", "scrollback",
	"scroll_stable", "end_key", "resize", "margin", "editing", "history",
	"commands", "effort", "queueing", "permission", "cancel",
	"cancel_tools", "tool_escapes", "shell_escape", "paste", "session",
	"resume_collapse",
	"session_compact", "clear_gauge", "scratch", "scratch_clear", "peers",
	"agent_switch",
	"allow_all",
	"help_popup", "narrow_status", "plugin_commands", "plugin_load",
	"mcp_spawn_fail", "pipe", "peer_midstream", "config_error",
	"auto_no_hook", "queue_two", "queue_status", "models" }

local selected = {}
for i = 1, #arg do
	selected[#selected + 1] = arg[i]
end
if #selected == 0 then
	selected = ORDER
end
for _, name in ipairs(selected) do
	if tests[name] == nil then
		io.stderr:write("unknown TUI test: " .. name .. "\n")
		return 2
	end
end

local url = mock.start()
for _, name in ipairs(selected) do
	local ok, err = pcall(tests[name], url)
	if not ok then
		check(false, name .. ": " .. tostring(err))
	end
end
mock.stop()
sys.rmtree(STATE_HOME)

if #failures > 0 then
	print("\n" .. #failures .. " check(s) failed")
	return 1
end
print("\nall TUI checks passed")
return 0
