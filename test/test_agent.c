// SPDX-License-Identifier: ISC
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cjson/cJSON.h>
#include <uv.h>

#include "clm/clm.h"
#include "clm/host_uv.h"
#include "clm/internal.h"
#include "clm/history.h"
#include "canned.h"
#include "tap.h"
#include "tmpdir.h"

#define CHECK(cond, msg) TAP_CHECK(cond, msg)

struct tstate {
	uv_loop_t *loop;
	struct clm_host *host;
	struct clm_agent *agent;
	int stream;
	enum clm_provider provider;
	int vision;
	int audio;
	int file_uploads; /* also points base_url at /v1/messages */
	int send_reasoning;
	int fast_timers; /* host timers fire 100 times sooner */
	const char *system_prompt;
	const char *system_prompt_suffix;
	const char *effort;
	const char *api_key; /* overrides the default "test" */
	const char *const *volatile_tools;
	int64_t context_size;
	int64_t autocompact_tokens;
	int cancel_on_text;  /* on_assistant_text cancels the turn once */
	int cancel_on_usage; /* on_usage cancels; result in cancel_rc */
	int cancel_rc;
	int turn_done;
	int turn_status;
	size_t asst_len;
	char assistant[256];
	char last_message[256]; /* content of the last assistant on_message */
	int tool_results;
	enum clm_tool_outcome last_outcome;
	char tool_content[256];
	size_t reason_len;
	char reasoning[128];
	int got_finish;
	enum clm_finish_reason finish;
	int got_usage;
	struct clm_usage usage;
	/* Permission-gate testing. */
	int perm_prompts; /* times on_permission fired */
	enum clm_permission_decision perm_decision; /* what to answer */
	char perm_reason[64];                       /* last hook reason */
	int notices;
	char notice[256];
};

static void
on_assistant_text(const char *text, void *user)
{
	struct tstate *st = user;
	int n = snprintf(st->assistant + st->asst_len,
	    sizeof(st->assistant) - st->asst_len, "%s", text ? text : "");
	if (n > 0)
		st->asst_len += (size_t)n;
	if (st->cancel_on_text) {
		st->cancel_on_text = 0;
		(void)clm_agent_cancel(st->agent);
	}
}

static void
on_tool_result(const char *name, const char *content,
    enum clm_tool_outcome outcome, void *user)
{
	struct tstate *st = user;
	(void)name;
	st->tool_results++;
	st->last_outcome = outcome;
	(void)snprintf(st->tool_content, sizeof(st->tool_content), "%s",
	    content ? content : "");
}

/*
 * Queue a tool-call assistant reply, built with cJSON so the nested
 * "arguments" string (JSON encoded inside JSON) is escaped correctly.
 * args_json is the tool's raw arguments object, e.g. {"path":"/x"}.
 */
static void
canned_tool_call(
    struct canned_server *srv, const char *name, const char *args_json)
{
	cJSON *root = cJSON_CreateObject();
	cJSON *choices = cJSON_CreateArray();
	cJSON *choice = cJSON_CreateObject();
	cJSON *message = cJSON_CreateObject();
	cJSON *calls = cJSON_CreateArray();
	cJSON *call = cJSON_CreateObject();
	cJSON *func = cJSON_CreateObject();
	char *printed;

	cJSON_AddItemToObject(func, "name", cJSON_CreateString(name));
	cJSON_AddItemToObject(func, "arguments", cJSON_CreateString(args_json));
	cJSON_AddItemToObject(call, "id", cJSON_CreateString("c1"));
	cJSON_AddItemToObject(call, "type", cJSON_CreateString("function"));
	cJSON_AddItemToObject(call, "function", func);
	cJSON_AddItemToArray(calls, call);
	cJSON_AddItemToObject(message, "role", cJSON_CreateString("assistant"));
	cJSON_AddItemToObject(message, "content", cJSON_CreateString(""));
	cJSON_AddItemToObject(message, "tool_calls", calls);
	cJSON_AddItemToObject(
	    choice, "finish_reason", cJSON_CreateString("tool_calls"));
	cJSON_AddItemToObject(choice, "message", message);
	cJSON_AddItemToArray(choices, choice);
	cJSON_AddItemToObject(root, "choices", choices);

	printed = cJSON_PrintUnformatted(root);
	canned_reply(srv, printed != NULL ? printed : "{}");
	free(printed);
	cJSON_Delete(root);
}

static const char *final_reply =
    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}";

static void
on_reasoning(const char *text, void *user)
{
	struct tstate *st = user;
	int n = snprintf(st->reasoning + st->reason_len,
	    sizeof(st->reasoning) - st->reason_len, "%s", text ? text : "");
	/* snprintf returns the full length; keep what fit. */
	if (n > 0)
		st->reason_len += (size_t)n;
	if (st->reason_len >= sizeof(st->reasoning))
		st->reason_len = sizeof(st->reasoning) - 1;
}

static void
on_finish_reason(enum clm_finish_reason reason, void *user)
{
	struct tstate *st = user;
	st->got_finish = 1;
	st->finish = reason;
}

static void
on_usage(const struct clm_usage *usage, void *user)
{
	struct tstate *st = user;
	st->got_usage = 1;
	st->usage = *usage;
	if (st->cancel_on_usage) {
		st->cancel_on_usage = 0;
		st->cancel_rc = clm_agent_cancel(st->agent);
	}
}

static void
on_notice(const char *text, void *user)
{
	struct tstate *st = user;
	st->notices++;
	(void)snprintf(st->notice, sizeof(st->notice), "%s", text ? text : "");
}

static void
on_message(const struct clm_message *msg, void *user)
{
	struct tstate *st = user;

	if (msg->role == CLM_ROLE_ASSISTANT && msg->content != NULL &&
	    !msg->content_compressed)
		(void)snprintf(st->last_message, sizeof(st->last_message), "%s",
		    msg->content);
}

static void
on_turn_done(int status, void *user)
{
	struct tstate *st = user;
	st->turn_done = 1;
	st->turn_status = status;
}

static void
on_permission(const struct clm_permission_req *req, void *user)
{
	struct tstate *st = user;
	const char *why = clm_permission_req_reason(req);

	st->perm_prompts++;
	(void)snprintf(
	    st->perm_reason, sizeof(st->perm_reason), "%s", why ? why : "");
	clm_tool_permission_respond(st->agent, req, st->perm_decision);
}

static const struct clm_callbacks callbacks = {
    .on_assistant_text = on_assistant_text,
    .on_reasoning = on_reasoning,
    .on_permission = on_permission,
    .on_tool_result = on_tool_result,
    .on_finish_reason = on_finish_reason,
    .on_usage = on_usage,
    .on_turn_done = on_turn_done,
    .on_notice = on_notice,
    .on_message = on_message,
};

/* A mock tool that completes synchronously with a fixed string. */
static void
echo_hello(struct clm_tool_invocation *inv, void *user)
{
	(void)user;
	clm_tool_complete(inv, "hello");
}

/* A mock tool that returns raw binary output (embedded NUL, non-UTF-8 bytes)
 * via clm_tool_complete_buf, to exercise inv_finalize's binary-output
 * detector (see find_binary_offset in tools.c). */
static void
emit_binary(struct clm_tool_invocation *inv, void *user)
{
	static const uint8_t data[] = {'h', 'i', 0x00, 0x89, 'P', 'N', 'G'};
	struct clm_buffer buf;

	(void)user;
	buf.data = data;
	buf.len = sizeof(data);
	clm_tool_complete_buf(inv, buf);
}

/* The uv host's own timer_set, which fast_timer_set calls. */
static int (*real_timer_set)(
    void *ctx, uint64_t ms, clm_timer_cb cb, void *arg, struct clm_timer **out);

/*
 * A rate-limit backoff is a second or more. The tests that wait one out
 * check that the turn retries, not how long it waits, so they run with
 * the waits scaled down.
 */
static int
fast_timer_set(
    void *ctx, uint64_t ms, clm_timer_cb cb, void *arg, struct clm_timer **out)
{
	return real_timer_set(ctx, ms / 100, cb, arg, out);
}

static struct clm_agent *
make_agent(struct tstate *st, int port)
{
	char url[128];
	struct clm_agent *agent = NULL;
	struct clm_cfg cfg = {0};
	int r;

	(void)snprintf(url, sizeof(url), "http://127.0.0.1:%d/v1/%s", port,
	    st->file_uploads ? "messages" : "chat/completions");
	cfg.api_key = st->api_key ? st->api_key : "test";
	cfg.base_url = url;
	cfg.provider = st->provider;
	cfg.vision = st->vision;
	cfg.audio = st->audio;
	cfg.file_uploads = st->file_uploads;
	cfg.send_reasoning = st->send_reasoning;
	cfg.model = "test-model";
	cfg.stream = st->stream;
	cfg.system_prompt = st->system_prompt;
	cfg.system_prompt_suffix = st->system_prompt_suffix;
	cfg.volatile_tools = st->volatile_tools;
	cfg.context_size = st->context_size;
	cfg.autocompact_tokens = st->autocompact_tokens;

	r = clm_host_uv_new(st->loop, &st->host);
	CHECK(r == 0, "clm_host_uv_new");
	if (st->fast_timers) {
		real_timer_set = st->host->timer_set;
		st->host->timer_set = fast_timer_set;
	}
	r = clm_agent_new(&cfg, st->host, &callbacks, st, &agent);
	CHECK(r == 0, "clm_agent_new");
	if (st->effort != NULL)
		CHECK(clm_agent_set_effort(agent, st->effort) == 0,
		    "clm_agent_set_effort");
	CHECK(clm_tools_register_shell(agent) == 0, "register shell");
	CHECK(clm_tools_register_bg(agent) == 0, "register bg");
	CHECK(clm_tools_register_monitor(agent) == 0, "register monitor");
	return agent;
}

static void
run_until_done(struct tstate *st)
{
	while (!st->turn_done)
		uv_run(st->loop, UV_RUN_ONCE);
}

static void
teardown(struct tstate *st, struct canned_server *srv)
{
	clm_agent_free(st->agent);
	clm_host_uv_free(st->host);
	canned_stop(srv);
	uv_run(st->loop, UV_RUN_DEFAULT); /* drain pending closes */
}

/* (a) A plain text prompt and a canned assistant reply. */
static void
test_text_reply(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.system_prompt = "SENTINEL_SYS_PROMPT";
	st.effort = "low";
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"hi there\"}}]}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "text turn ok");
	CHECK(strstr(st.assistant, "hi there") != NULL,
	    "assistant text delivered");
	CHECK(canned_request_count(srv) == 1, "one request");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "SENTINEL_SYS_PROMPT") != NULL,
	    "custom system prompt sent");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv),
	            "\"reasoning_effort\":\"low\"") != NULL,
	    "chat-completions effort sent");

	teardown(&st, srv);
}

/* (b) A prompt whose reply is a tool call, then a final answer. */
static void
test_tool_call(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* Turn 1: the model requests the echo tool. Turn 2: final answer. */
	canned_tool_call(srv, "echo_hello", "{}");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));

	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "tool turn ok");
	CHECK(st.tool_results == 1, "one tool result");
	CHECK(st.last_outcome == CLM_TOOL_OK, "tool outcome ok");
	CHECK(strstr(st.assistant, "done") != NULL, "final answer delivered");
	CHECK(canned_request_count(srv) == 2, "two requests (call + result)");
	/* The tool result must be fed back to the model on the second request.
	 */
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "hello") != NULL,
	    "tool result echoed back to model");

	teardown(&st, srv);
}

/* Write an 8x8 PNG header to a fresh temp file; path is a mkstemp
 * template. Returns true on success. */
static bool
write_test_png(char *path)
{
	static const uint8_t png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a,
	    '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 8, 0, 0, 0, 8, 8, 2,
	    0, 0, 0};
	int fd = mkstemp(path);
	bool ok;

	if (fd < 0)
		return false;
	ok = write(fd, png, sizeof(png)) == (ssize_t)sizeof(png);
	close(fd);
	return ok;
}

/* (b1) read_image: the image rides with the tool result as an image_url
 * data URL; a file that is not an image fails with a reason. */
static void
test_read_image(uv_loop_t *loop)
{
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	char args[128];
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	CHECK(write_test_png(img), "read_image: temp png");

	st.loop = loop;
	st.vision = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", img);
	canned_tool_call(srv, "read_image", args);
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);

	req = canned_last_request(srv);
	CHECK(st.last_outcome == CLM_TOOL_OK, "read_image: outcome ok");
	CHECK(req != NULL && strstr(req, "png 8x8") != NULL,
	    "read_image: text names type and size");
	CHECK(req != NULL &&
	        strstr(req, "\"name\":\"read_image\",\"desc") != NULL,
	    "read_image: offered when the model takes images");
	CHECK(req != NULL &&
	        strstr(req, "\"url\":\"data:image/png;base64,iVBORw0KGgo") !=
	            NULL,
	    "read_image: image sent as a data URL");
	{
		/* Chat completions: text in the tool message, the image in a
		 * user message after it. */
		const char *jb = req != NULL ? strstr(req, "\r\n\r\n") : NULL;
		cJSON *body = jb != NULL ? cJSON_Parse(jb + 4) : NULL;
		cJSON *msgs =
		    cJSON_GetObjectItemCaseSensitive(body, "messages");
		int n = cJSON_GetArraySize(msgs);
		cJSON *tool = cJSON_GetArrayItem(msgs, n - 2);
		cJSON *user = cJSON_GetArrayItem(msgs, n - 1);
		cJSON *parts =
		    cJSON_GetObjectItemCaseSensitive(user, "content");
		const char *label =
		    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
		        cJSON_GetArrayItem(parts, 0), "text"));

		CHECK(cJSON_IsString(
		          cJSON_GetObjectItemCaseSensitive(tool, "content")),
		    "read_image: tool message keeps text only");
		const char *urole = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(user, "role"));

		CHECK(urole != NULL && strcmp(urole, "user") == 0 &&
		        cJSON_GetArraySize(parts) == 2,
		    "read_image: carrier user message after the batch");
		CHECK(label != NULL &&
		        strcmp(label,
		            "image from tool read_image (call c1):") == 0,
		    "read_image: carrier labels the image");
		cJSON_Delete(body);
	}
	teardown(&st, srv);

	memset(&st, 0, sizeof(st));
	st.loop = loop;
	srv = canned_start(loop);
	canned_tool_call(srv, "read_image", "{\"path\":\"/etc\"}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);
	req = canned_last_request(srv);
	CHECK(st.last_outcome == CLM_TOOL_FAILED &&
	        strstr(req, "not a regular file") != NULL,
	    "read_image: a directory is refused");
	CHECK(strstr(req, "image_url") == NULL,
	    "read_image: no image part on failure");
	teardown(&st, srv);

	/* A FIFO is refused without waiting for a writer. */
	{
		char fifo[TEST_TMPL_MAX];
		test_tmpl(fifo, sizeof(fifo), "clm-test-fifo-XXXXXX");
		char fargs[128];
		int ffd = mkstemp(fifo);

		if (ffd >= 0) {
			close(ffd);
			unlink(fifo);
		}
		CHECK(mkfifo(fifo, 0600) == 0, "read_image: mkfifo");
		memset(&st, 0, sizeof(st));
		st.loop = loop;
		srv = canned_start(loop);
		(void)snprintf(fargs, sizeof(fargs), "{\"path\":\"%s\"}", fifo);
		canned_tool_call(srv, "read_image", fargs);
		canned_reply(srv, final_reply);
		st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
		run_until_done(&st);
		req = canned_last_request(srv);
		CHECK(st.last_outcome == CLM_TOOL_FAILED && req != NULL &&
		        strstr(req, "not a regular file") != NULL,
		    "read_image: a FIFO is refused, not waited on");
		teardown(&st, srv);
		unlink(fifo);
	}
	unlink(img);
}

/* The request body of a raw HTTP request, parsed. */
static cJSON *
request_json(const char *req)
{
	const char *jb = req != NULL ? strstr(req, "\r\n\r\n") : NULL;

	return jb != NULL ? cJSON_Parse(jb + 4) : NULL;
}

/* (b1r) read_image over the Responses API: the image goes into the
 * function_call_output as an input_image part. */
static void
test_read_image_responses(uv_loop_t *loop)
{
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	char reply[512];
	struct tstate st = {0};
	struct canned_server *srv;
	cJSON *body, *input, *item, *out = NULL;

	CHECK(write_test_png(img), "read_image responses: temp png");

	st.loop = loop;
	st.vision = 1;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	(void)snprintf(reply, sizeof(reply),
	    "{\"id\":\"r1\",\"status\":\"completed\",\"output\":[{\"type\":"
	    "\"function_call\",\"call_id\":\"c1\",\"name\":\"read_image\","
	    "\"arguments\":\"{\\\"path\\\":\\\"%s\\\"}\"}]}",
	    img);
	canned_reply(srv, reply);
	canned_reply(srv,
	    "{\"id\":\"r2\",\"status\":\"completed\",\"output\":[{\"type\":"
	    "\"message\",\"content\":[{\"type\":\"output_text\",\"text\":"
	    "\"done\"}]}]}");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);

	body = request_json(canned_last_request(srv));
	input = cJSON_GetObjectItemCaseSensitive(body, "input");
	cJSON_ArrayForEach(item, input)
	{
		const char *type = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(item, "type"));

		if (type != NULL && strcmp(type, "function_call_output") == 0)
			out = cJSON_GetObjectItemCaseSensitive(item, "output");
	}
	CHECK(cJSON_IsArray(out) && cJSON_GetArraySize(out) == 2,
	    "read_image responses: output is a parts list");
	CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
	                 cJSON_GetArrayItem(out, 0), "type")),
	          "input_text") == 0,
	    "read_image responses: text part first");
	CHECK(strncmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
	                  cJSON_GetArrayItem(out, 1), "image_url")),
	          "data:image/png;base64,", 22) == 0,
	    "read_image responses: input_image with the data URL");
	CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
	                 body, "previous_response_id")),
	          "r1") == 0,
	    "read_image responses: the result continues the call's response");
	cJSON_ArrayForEach(item, input)
	{
		const char *type = cJSON_GetStringValue(
		    cJSON_GetObjectItemCaseSensitive(item, "type"));

		CHECK(type == NULL || strcmp(type, "function_call") != 0,
		    "read_image responses: the server's own call is not "
		    "resent");
	}
	cJSON_Delete(body);
	teardown(&st, srv);
	unlink(img);
}

/* (b1a) read_image over Anthropic: the tool_result block holds a text
 * block and an image block with a base64 source. */
static void
test_read_image_anthropic(uv_loop_t *loop)
{
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	char reply[512];
	struct tstate st = {0};
	struct canned_server *srv;
	cJSON *body, *msgs, *last, *tr, *parts, *src;

	CHECK(write_test_png(img), "read_image anthropic: temp png");
	st.loop = loop;
	st.vision = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	(void)snprintf(reply, sizeof(reply),
	    "{\"id\":\"m1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\",\"name\":"
	    "\"read_image\",\"input\":{\"path\":\"%s\"}}],\"stop_reason\":"
	    "\"tool_use\",\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}",
	    img);
	canned_reply(srv, reply);
	canned_reply(srv,
	    "{\"id\":\"m2\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"text\",\"text\":\"done\"}],"
	    "\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);

	body = request_json(canned_last_request(srv));
	msgs = cJSON_GetObjectItemCaseSensitive(body, "messages");
	last = cJSON_GetArrayItem(msgs, cJSON_GetArraySize(msgs) - 1);
	tr = cJSON_GetArrayItem(
	    cJSON_GetObjectItemCaseSensitive(last, "content"), 0);
	parts = cJSON_GetObjectItemCaseSensitive(tr, "content");
	src = cJSON_GetObjectItemCaseSensitive(
	    cJSON_GetArrayItem(parts, 1), "source");
	CHECK(cJSON_IsArray(parts) && cJSON_GetArraySize(parts) == 2,
	    "read_image anthropic: tool_result holds text and image");
	CHECK(src != NULL &&
	        strcmp(cJSON_GetStringValue(
	                   cJSON_GetObjectItemCaseSensitive(src, "media_type")),
	            "image/png") == 0 &&
	        strncmp(cJSON_GetStringValue(
	                    cJSON_GetObjectItemCaseSensitive(src, "data")),
	            "iVBORw0KGgo", 11) == 0,
	    "read_image anthropic: base64 image source");
	cJSON_Delete(body);
	teardown(&st, srv);
	unlink(img);
}

static const char anth_done[] =
    "{\"id\":\"m2\",\"type\":\"message\",\"role\":\"assistant\","
    "\"content\":[{\"type\":\"text\",\"text\":\"done\"}],"
    "\"stop_reason\":\"end_turn\","
    "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}";

/* A 44-byte WAV header with no samples: enough for clm_audio_sniff. */
static bool
write_test_wav(char *path)
{
	static const uint8_t wav[] = "RIFF\x24\0\0\0WAVEfmt \x10\0\0\0"
	                             "\x01\0\x01\0\x44\xac\0\0\x88\x58\x01\0"
	                             "\x02\0\x10\0data\0\0\0\0";
	int fd = mkstemp(path);
	bool ok;

	if (fd < 0)
		return false;
	ok = write(fd, wav, sizeof(wav) - 1) == (ssize_t)(sizeof(wav) - 1);
	close(fd);
	return ok;
}

/* (b1w) read_audio on a model known to take audio: the audio goes in an
 * input_audio part in the carrier user message after the tool message. */
static void
test_read_audio(uv_loop_t *loop)
{
	char wav[TEST_TMPL_MAX];
	test_tmpl(wav, sizeof(wav), "clm-test-audio-XXXXXX");
	char args[128];
	struct tstate st = {0};
	struct canned_server *srv;
	cJSON *body, *msgs, *tool, *user, *parts, *ia;
	const char *label, *data, *format;
	int n;

	CHECK(write_test_wav(wav), "read_audio: temp wav");
	st.loop = loop;
	st.audio = 1;
	srv = canned_start(loop);
	(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", wav);
	canned_tool_call(srv, "read_audio", args);
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "listen") == 0, "submit");
	run_until_done(&st);

	CHECK(st.last_outcome == CLM_TOOL_OK, "read_audio: outcome ok");
	CHECK(strstr(canned_last_request(srv),
	          "\"name\":\"read_audio\",\"desc") != NULL,
	    "read_audio: offered when the model takes audio");
	body = request_json(canned_last_request(srv));
	msgs = cJSON_GetObjectItemCaseSensitive(body, "messages");
	n = cJSON_GetArraySize(msgs);
	tool = cJSON_GetArrayItem(msgs, n - 2);
	user = cJSON_GetArrayItem(msgs, n - 1);
	parts = cJSON_GetObjectItemCaseSensitive(user, "content");
	label = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
	    cJSON_GetArrayItem(parts, 0), "text"));
	ia = cJSON_GetObjectItemCaseSensitive(
	    cJSON_GetArrayItem(parts, 1), "input_audio");
	data =
	    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(ia, "data"));
	format = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(ia, "format"));
	CHECK(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(tool, "content")),
	    "read_audio: tool message keeps text only");
	CHECK(label != NULL &&
	        strcmp(label, "audio from tool read_audio (call c1):") == 0,
	    "read_audio: carrier labels the audio");
	CHECK(format != NULL && strcmp(format, "wav") == 0 && data != NULL &&
	        strncmp(data, "UklGRiQAAABXQVZF", 16) == 0,
	    "read_audio: input_audio holds base64 WAV");
	cJSON_Delete(body);
	{
		/* The history now holds audio: only a model known to take
		 * audio can take over. */
		struct clm_cfg c = {0};

		c.base_url = clm_agent_get_base_url(st.agent);
		c.model = "text-only";
		CHECK(clm_agent_set_provider(st.agent, &c) == -EOPNOTSUPP &&
		        strstr(clm_agent_get_last_error(st.agent),
		            "text-only is not known to take audio") != NULL,
		    "read_audio: switch to a model without audio refused");
		c.model = "omni";
		c.audio = 1;
		CHECK(clm_agent_set_provider(st.agent, &c) == 0,
		    "read_audio: switch to a model with audio allowed");
	}
	teardown(&st, srv);
	unlink(wav);
}

/* (b1x) audio unknown: read_audio is not offered, and a call anyway gets a
 * note in place of the audio. */
static void
test_read_audio_unknown(uv_loop_t *loop)
{
	char wav[TEST_TMPL_MAX];
	test_tmpl(wav, sizeof(wav), "clm-test-audio-XXXXXX");
	char args[128];
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	CHECK(write_test_wav(wav), "audio unknown: temp wav");
	st.loop = loop;
	srv = canned_start(loop);
	(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", wav);
	canned_tool_call(srv, "read_audio", args);
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "listen") == 0, "submit");
	run_until_done(&st);

	req = canned_last_request(srv);
	CHECK(req != NULL &&
	        strstr(req, "\"name\":\"read_audio\",\"desc") == NULL,
	    "audio unknown: read_audio is not in the tool list");
	CHECK(req != NULL && strstr(req, "audio omitted") != NULL &&
	        strstr(req, "input_audio") == NULL,
	    "audio unknown: a call anyway returns a note, no audio");
	teardown(&st, srv);
	unlink(wav);
}

/* (b1y) Anthropic has no audio block: the tool_result gets a note. */
static void
test_read_audio_anthropic(uv_loop_t *loop)
{
	char wav[TEST_TMPL_MAX];
	test_tmpl(wav, sizeof(wav), "clm-test-audio-XXXXXX");
	char reply[512];
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	CHECK(write_test_wav(wav), "audio anthropic: temp wav");
	st.loop = loop;
	st.audio = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	(void)snprintf(reply, sizeof(reply),
	    "{\"id\":\"m1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\",\"name\":"
	    "\"read_audio\",\"input\":{\"path\":\"%s\"}}],\"stop_reason\":"
	    "\"tool_use\",\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}",
	    wav);
	canned_reply(srv, reply);
	canned_reply(srv, anth_done);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "listen") == 0, "submit");
	run_until_done(&st);

	req = canned_last_request(srv);
	CHECK(req != NULL &&
	        strstr(req, "[audio omitted: this API does not take audio]") !=
	            NULL &&
	        strstr(req, "input_audio") == NULL &&
	        strstr(req, "UklGR") == NULL,
	    "audio anthropic: a note in place of the audio");
	teardown(&st, srv);
	unlink(wav);
}

static const char openrouter_400[] =
    "{\"error\":{\"message\":\"Provider returned error\",\"code\":400,"
    "\"metadata\":{\"raw\":\"{\\\"error\\\":{\\\"code\\\":"
    "\\\"invalid_parameter_error\\\",\\\"message\\\":"
    "\\\"The audio is empty\\\"}}\",\"provider_name\":\"Alibaba\"}}}";

/* (b1z) The server refuses the request that first carries audio: the
 * audio is dropped with a note, the turn goes again, and the notice
 * carries the upstream error from OpenRouter's metadata.raw. */
static void
test_refused_audio_dropped(uv_loop_t *loop)
{
	char wav[TEST_TMPL_MAX];
	test_tmpl(wav, sizeof(wav), "clm-test-audio-XXXXXX");
	char args[128];
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	CHECK(write_test_wav(wav), "refused audio: temp wav");
	st.loop = loop;
	st.audio = 1;
	srv = canned_start(loop);
	(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", wav);
	canned_tool_call(srv, "read_audio", args);
	canned_reply_status(srv, 400, openrouter_400);
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "listen") == 0, "submit");
	run_until_done(&st);

	req = canned_last_request(srv);
	CHECK(st.turn_status == 0 && canned_request_count(srv) == 3,
	    "refused audio: the turn goes again and ends well");
	CHECK(strstr(canned_request(srv, 1, NULL), "input_audio") != NULL,
	    "refused audio: the first try carried the audio");
	CHECK(req != NULL && strstr(req, "input_audio") == NULL &&
	        strstr(req, "[audio dropped: the server refused") != NULL,
	    "refused audio: the retry has a note, no audio");
	CHECK(strstr(st.notice,
	          "Provider returned error (Alibaba: The audio is empty)") !=
	        NULL,
	    "refused audio: notice names the upstream error");
	CHECK(clm_agent_take_history_edited(st.agent) &&
	        !clm_agent_take_history_edited(st.agent),
	    "refused audio: history edit reported once");
	teardown(&st, srv);
	unlink(wav);
}

/* An OpenRouter error with no media to drop fails the turn and shows the
 * upstream error. */
static void
test_openrouter_error_detail(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	canned_reply_status(srv, 400, openrouter_400);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status != 0 &&
	        strcmp(clm_agent_get_last_error(st.agent),
	            "HTTP 400: Provider returned error (Alibaba: The audio is "
	            "empty)") == 0,
	    "openrouter error: upstream message shown");
	teardown(&st, srv);
}

/* Queue an Anthropic reply that calls read_image on path. */
static void
queue_read_image(struct canned_server *srv, const char *path)
{
	char reply[512];

	(void)snprintf(reply, sizeof(reply),
	    "{\"id\":\"m1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\",\"name\":"
	    "\"read_image\",\"input\":{\"path\":\"%s\"}}],\"stop_reason\":"
	    "\"tool_use\",\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}",
	    path);
	canned_reply(srv, reply);
}

/* Then the upload reply, then a final text reply. */
static void
queue_image_turn(
    struct canned_server *srv, const char *path, int status, const char *up)
{
	queue_read_image(srv, path);
	canned_reply_status(srv, status, up);
	canned_reply(srv, anth_done);
}

/* The image source of the last tool_result in an Anthropic request. */
static cJSON *
last_image_source(cJSON *body)
{
	cJSON *msgs = cJSON_GetObjectItemCaseSensitive(body, "messages");

	for (int i = cJSON_GetArraySize(msgs) - 1; i >= 0; i--) {
		cJSON *tr = cJSON_GetArrayItem(
		    cJSON_GetObjectItemCaseSensitive(
		        cJSON_GetArrayItem(msgs, i), "content"),
		    0);
		cJSON *parts = cJSON_GetObjectItemCaseSensitive(tr, "content");

		if (cJSON_IsArray(parts))
			return cJSON_GetObjectItemCaseSensitive(
			    cJSON_GetArrayItem(parts, 1), "source");
	}
	return NULL;
}

/* (b1f) An image goes up to /v1/files once; the request and every later
 * one name it by file id. */
static void
test_file_upload(uv_loop_t *loop)
{
	static const uint8_t png_magic[] = {0x89, 'P', 'N', 'G'};
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	struct tstate st = {0};
	struct canned_server *srv;
	const char *up;
	size_t uplen = 0;
	cJSON *body, *src;
	const char *sent;

	CHECK(write_test_png(img), "file upload: temp png");
	st.loop = loop;
	st.vision = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	st.file_uploads = 1;
	srv = canned_start(loop);
	queue_image_turn(srv, img, 200,
	    "{\"id\":\"file_abc\",\"type\":\"file\",\"mime_type\":"
	    "\"image/png\"}");
	canned_reply(srv, anth_done);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "file upload: turn ok");
	CHECK(canned_request_count(srv) == 3, "file upload: three requests");

	up = canned_request(srv, 1, &uplen);
	CHECK(up != NULL && strncmp(up, "POST /v1/files ", 15) == 0,
	    "file upload: posted to /v1/files");
	CHECK(up != NULL &&
	        strstr(up, "multipart/form-data; boundary=clm-") != NULL &&
	        strstr(up, "application/json") == NULL,
	    "file upload: multipart content type only");
	CHECK(up != NULL && strstr(up, "x-api-key: test") != NULL &&
	        strstr(up, "anthropic-version:") != NULL &&
	        strstr(up, "Authorization:") == NULL,
	    "file upload: anthropic auth headers");
	CHECK(up != NULL &&
	        memmem(up, uplen, png_magic, sizeof(png_magic)) != NULL &&
	        memmem(up, uplen, "expires_in_seconds", 18) != NULL,
	    "file upload: raw image bytes and expiry");

	body = request_json(canned_request(srv, 2, NULL));
	src = last_image_source(body);
	CHECK(src != NULL &&
	        strcmp(cJSON_GetStringValue(
	                   cJSON_GetObjectItemCaseSensitive(src, "type")),
	            "file") == 0 &&
	        strcmp(cJSON_GetStringValue(
	                   cJSON_GetObjectItemCaseSensitive(src, "file_id")),
	            "file_abc") == 0,
	    "file upload: image sent as file source");
	sent = canned_request(srv, 2, NULL);
	CHECK(sent != NULL && strstr(sent, "iVBORw0KGgo") == NULL,
	    "file upload: no inline image bytes");
	cJSON_Delete(body);

	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
	run_until_done(&st);
	CHECK(canned_request_count(srv) == 4, "file upload: no second upload");
	sent = canned_last_request(srv);
	CHECK(sent != NULL &&
	        strstr(sent, "\"file_id\":\"file_abc\"") != NULL &&
	        strstr(sent, "iVBORw0KGgo") == NULL,
	    "file upload: later turn reuses the file id");
	teardown(&st, srv);
	unlink(img);
}

/* (b1g) A failed upload sends the image inline and is not tried again. */
static void
test_file_upload_fails(uv_loop_t *loop)
{
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	struct tstate st = {0};
	struct canned_server *srv;
	const char *sent;

	CHECK(write_test_png(img), "upload fails: temp png");
	st.loop = loop;
	st.vision = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	st.file_uploads = 1;
	srv = canned_start(loop);
	queue_image_turn(srv, img, 500, "{\"type\":\"error\"}");
	canned_reply(srv, anth_done);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "upload fails: turn ok");
	sent = canned_request(srv, 2, NULL);
	CHECK(sent != NULL && strstr(sent, "iVBORw0KGgo") != NULL &&
	        strstr(sent, "file_id") == NULL,
	    "upload fails: image sent inline");

	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
	run_until_done(&st);
	CHECK(canned_request_count(srv) == 4, "upload fails: no retry");
	teardown(&st, srv);
	unlink(img);
}

/* (b1l) The server lost an uploaded file: upload again and resend. */
static void
test_file_upload_lost(uv_loop_t *loop)
{
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	struct tstate st = {0};
	struct canned_server *srv;
	const char *sent;

	CHECK(write_test_png(img), "upload lost: temp png");
	st.loop = loop;
	st.vision = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	st.file_uploads = 1;
	srv = canned_start(loop);
	queue_read_image(srv, img);
	canned_reply(srv, "{\"id\":\"file_abc\"}");
	canned_reply_status(srv, 404,
	    "{\"type\":\"error\",\"error\":{\"type\":\"not_found_error\","
	    "\"message\":\"File `file_abc` not found.\"}}");
	canned_reply(srv, "{\"id\":\"file_def\"}");
	canned_reply(srv, anth_done);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "upload lost: turn ok");
	CHECK(canned_request_count(srv) == 5, "upload lost: five requests");
	sent = canned_request(srv, 3, NULL);
	CHECK(sent != NULL && strncmp(sent, "POST /v1/files ", 15) == 0,
	    "upload lost: uploaded again");
	sent = canned_last_request(srv);
	CHECK(sent != NULL && strstr(sent, "\"file_id\":\"file_def\"") != NULL,
	    "upload lost: resent with the new id");
	teardown(&st, srv);
	unlink(img);
}

/* (b1h) A cancel while an upload is in flight ends the turn as cancelled. */
static void
test_file_upload_cancel(uv_loop_t *loop)
{
	char img[TEST_TMPL_MAX];
	test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
	struct tstate st = {0};
	struct canned_server *srv;
	int spins = 0;

	CHECK(write_test_png(img), "upload cancel: temp png");
	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	st.file_uploads = 1;
	srv = canned_start(loop);
	queue_image_turn(srv, img, 200, "{\"id\":\"file_abc\"}");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
	while (canned_request_count(srv) < 1 && spins++ < 10000)
		uv_run(loop, UV_RUN_ONCE);
	canned_pause_next(srv);
	while (canned_request_count(srv) < 2 && spins++ < 10000)
		uv_run(loop, UV_RUN_ONCE);
	CHECK(canned_request_count(srv) == 2, "upload cancel: upload sent");
	CHECK(clm_agent_cancel(st.agent) == 0, "upload cancel: cancel ok");
	run_until_done(&st);
	CHECK(st.turn_status == -ECANCELED, "upload cancel: turn cancelled");
	CHECK(clm_agent_get_state(st.agent) == CLM_STATE_COMPLETE,
	    "upload cancel: agent idle");
	canned_resume(srv);
	teardown(&st, srv);
	unlink(img);
}

/* (b1v) A model not known to take images, configured so or unknown:
 * read_image is not offered, and a call to it anyway returns a note
 * instead of the image. */
static void
test_read_image_no_vision(uv_loop_t *loop)
{
	static const int visions[] = {-1, 0};

	for (size_t i = 0; i < 2; i++) {
		char img[TEST_TMPL_MAX];
		test_tmpl(img, sizeof(img), "clm-test-image-XXXXXX");
		char args[128];
		struct tstate st = {0};
		struct canned_server *srv;
		const char *req;

		CHECK(write_test_png(img), "no vision: temp png");
		st.loop = loop;
		st.vision = visions[i];
		srv = canned_start(loop);
		(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", img);
		canned_tool_call(srv, "read_image", args);
		canned_reply(srv, final_reply);
		st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "look") == 0, "submit");
		run_until_done(&st);

		req = canned_last_request(srv);
		CHECK(req != NULL &&
		        strstr(req, "\"name\":\"read_image\",\"desc") == NULL,
		    "no vision: read_image is not in the tool list");
		CHECK(req != NULL && strstr(req, "image omitted") != NULL &&
		        strstr(req, "image_url") == NULL,
		    "no vision: a call anyway returns a note, no image");
		teardown(&st, srv);
		unlink(img);
	}
}

/*
 * (b2) A tool that reports raw binary output via clm_tool_complete_buf: the
 * history/request-building path must never emit invalid-UTF-8 bytes into the
 * JSON request (cJSON_CreateString on non-UTF-8 data is a landmine some
 * cJSON builds silently mishandle), so inv_finalize replaces it with a
 * human-readable warning before it ever reaches history or the wire.
 */
static void
test_binary_tool_output(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "emit_binary", "{}");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));

	def.name = "emit_binary";
	def.description = "emit binary output";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = emit_binary;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "binary tool turn ok");
	CHECK(st.tool_results == 1, "one tool result");
	CHECK(st.last_outcome == CLM_TOOL_OK, "tool outcome ok");
	CHECK(strstr(st.tool_content, "binary data at byte offset 2 of 7") !=
	        NULL,
	    "on_tool_result sees the offset warning, not raw bytes");
	CHECK(canned_request_count(srv) == 2, "two requests (call + result)");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv),
	            "binary data at byte offset 2 of 7") != NULL,
	    "warning (not raw binary) is what actually gets sent to the API");

	teardown(&st, srv);
}

/*
 * (b3) bg_exec: the model starts a real background job via bg_exec, gets
 * back an immediate "started" result (turn 1 ends normally, no waiting on
 * the child process), and once the process actually exits, its output must
 * arrive as an AUTOMATIC follow-up turn via clm_agent_notify -- a third
 * canned request the test never explicitly triggers, proving the
 * job-exit -> notify -> clm_agent_submit chain in agent.c/tool_bg.c actually
 * fires end to end (not just that bg_exec's own invocation completes).
 */
static void
test_bg_exec(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* Turn 1: the model starts a background job. Turn 2 (automatic, once
	 * the job exits): the model acknowledges the job's result. */
	canned_tool_call(srv, "bg_exec",
	    "{\"command\":\"printf bgoutput123\",\"label\":\"probe\"}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"started "
	    "it\"}}]}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"job "
	    "acknowledged\"}}]}");

	st.agent = make_agent(&st, canned_port(srv));

	CHECK(
	    clm_agent_submit(st.agent, "run a background job") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "turn 1 ok");
	CHECK(st.tool_results == 1, "bg_exec's own invocation completed once");
	CHECK(strstr(st.tool_content, "started background job") != NULL,
	    "bg_exec's immediate result is a start acknowledgement, not the "
	    "job's output");
	CHECK(strstr(st.assistant, "started it") != NULL,
	    "turn 1 final answer delivered");
	CHECK(canned_request_count(srv) == 2,
	    "two requests for turn 1 (call + start ack)");

	/* Turn 1 is done, but the background job (a real subprocess) may not
	 * have exited yet. Wait for the automatic follow-up turn its exit
	 * triggers via clm_agent_notify -- run_until_done again, watching for
	 * a second turn_done. */
	st.turn_done = 0;
	run_until_done(&st);

	CHECK(st.turn_status == 0, "turn 2 (automatic) ok");
	CHECK(strstr(st.assistant, "job acknowledged") != NULL,
	    "turn 2's final answer delivered");
	CHECK(canned_request_count(srv) == 3,
	    "job exit triggered a third request automatically");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "bgoutput123") != NULL,
	    "the job's real output reached the model in the auto-triggered "
	    "turn");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "probe") != NULL,
	    "the job's label reached the model in the auto-triggered turn");

	teardown(&st, srv);
}

/*
 * a bg_exec job outlives the invocation that started it, so freeing the agent
 * after the immediate result must detach the job before its child exits. the
 * marker keeps the child alive until after clm_agent_free() has returned.
 */
static void
test_agent_free_during_bg_exec(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm-bg-free.XXXXXX");
	char marker[128];
	char args[512];
	FILE *f;

	st.loop = loop;
	CHECK(mkdtemp(dir) != NULL, "mkdtemp");
	(void)snprintf(marker, sizeof(marker), "%s/go", dir);
	(void)snprintf(args, sizeof(args),
	    "{\"command\":\"while [ ! -f %s ]; do sleep 0.01; done; "
	    "printf bgdone\",\"label\":\"detach probe\"}",
	    marker);

	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_tool_call(srv, "bg_exec", args);
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "start a background job") == 0,
	    "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "background job start turn ok");
	CHECK(st.tool_results == 1, "bg_exec completed immediately");
	CHECK(canned_request_count(srv) == 2,
	    "background child is still blocked");

	clm_agent_free(st.agent);
	st.agent = NULL;
	canned_stop(srv);

	f = fopen(marker, "w");
	CHECK(f != NULL, "create background child marker");
	if (f != NULL)
		fclose(f);

	uv_run(loop, UV_RUN_DEFAULT);
	clm_host_uv_free(st.host);
	uv_run(loop, UV_RUN_DEFAULT);

	(void)unlink(marker);
	(void)rmdir(dir);
}

/*
 * (b2) Mid-chain autocompact: if usage crosses the threshold on a response
 * that itself requests another tool call (i.e. the turn is NOT done yet),
 * clm_agent_tools_done() must trigger clm_agent_compact() itself right then
 * -- not wait for the whole turn to finish first, which is what tui.c's own
 * end-of-turn check does and why this needed a second, earlier check inside
 * agent.c (see clm_agent_tools_done). ctx_max is never probed against the
 * canned server (no /props), so this exercises the absolute-token fallback
 * path, not the percentage one -- both share the same
 * clm_agent_over_autocompact_threshold(), so covering one covers the calc
 * for both.
 *
 * Reply sequence: (1) tool call, with usage already over
 * CLM_AUTOCOMPACT_FALLBACK_TOKENS -- clm_agent_tools_done sees this once the
 * tool finishes and, instead of proceeding straight to the next LLM call,
 * fires off (2) a compaction request. (3) is the resumed turn's real next
 * LLM call, which must still happen automatically -- if the mid-chain
 * compact swallowed the turn instead of resuming it, turn_done would never
 * fire and run_until_done would hang instead of completing.
 */
static void
test_autocompact_mid_chain(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* (1) Tool call, usage already past the 100000-token fallback. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\",\"tool_"
	    "calls\":"
	    "[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":"
	    "\"echo_hello\",\"arguments\":\"{}\"}}]}}],"
	    "\"usage\":{\"prompt_tokens\":99000,\"completion_tokens\":2000,"
	    "\"total_tokens\":101000}}");
	/* (2) Compaction's own summarization request. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"SUMMARY\"}}]}");
	/* (3) Resumed turn's real next call -- must still happen automatically.
	 */
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));

	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "mid-chain compact: turn still completes");
	CHECK(strstr(st.assistant, "done") != NULL,
	    "mid-chain compact: resumed chain delivers final answer");
	CHECK(canned_request_count(srv) == 3,
	    "mid-chain compact: tool call + compaction + resumed call");
	/* After a successful compact, usage is reset to 0 (see
	 * clm_agent_tools_done) until the next real LLM call reports a fresh
	 * figure -- confirm it's no longer sitting over threshold from the
	 * pre-compaction reading. */
	CHECK(!clm_agent_over_autocompact_threshold(st.agent),
	    "mid-chain compact: threshold cleared after compacting");

	teardown(&st, srv);
}

/*
 * A mid-chain compaction that fails in transport, for example on a stall
 * timeout, ends the turn. The server can still be busy with the summary,
 * so the agent must not send it the full history at once.
 */
static void
test_autocompact_mid_chain_transport_error(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\",\"tool_"
	    "calls\":"
	    "[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":"
	    "\"echo_hello\",\"arguments\":\"{}\"}}]}}],"
	    "\"usage\":{\"prompt_tokens\":99000,\"completion_tokens\":2000,"
	    "\"total_tokens\":101000}}");
	canned_reply_short(srv, "{\"choices\":[");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));

	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status != 0,
	    "mid-chain compact transport error: the turn fails");
	CHECK(canned_request_count(srv) == 2,
	    "mid-chain compact transport error: no resumed call");
	CHECK(clm_agent_get_state(st.agent) == CLM_STATE_ERROR,
	    "mid-chain compact transport error: agent in error state");

	teardown(&st, srv);
}

/*
 * Mid-chain autocompact on the streamed Responses API: the setup a real
 * session runs on. The chain has to be dropped (the server still holds what
 * was folded away) and the interrupted turn has to carry on by itself.
 */
static void
test_autocompact_mid_chain_responses_stream(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	const char *req;

	st.loop = loop;
	st.stream = 1;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* (1) A tool call, with usage already past the fallback threshold. */
	canned_reply(srv,
	    "data: {\"type\":\"response.output_item.added\","
	    "\"output_index\":0,\"item\":{\"type\":\"function_call\","
	    "\"call_id\":\"c1\",\"name\":\"echo_hello\"}}\n\n"
	    "data: {\"type\":\"response.function_call_arguments.delta\","
	    "\"output_index\":0,\"delta\":\"{}\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_c1\",\"status\":\"completed\","
	    "\"usage\":{\"input_tokens\":99000,\"output_tokens\":2000}}}\n\n"
	    "data: [DONE]\n\n");
	/* (2) The compaction summary, streamed like the session, in two
	 * pieces. */
	canned_reply(srv,
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"STREAMED SUM\"}\n\n"
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"MARY\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_c2\",\"status\":\"completed\"}}\n\n"
	    "data: [DONE]\n\n");
	/* (3) The resumed chain's own next call. */
	canned_reply(srv,
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"done\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_c3\",\"status\":\"completed\"}}\n\n"
	    "data: [DONE]\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(
	    st.turn_status == 0, "streamed mid-chain compact: turn completes");
	CHECK(canned_request_count(srv) == 3,
	    "streamed mid-chain compact: tool call, compaction, resumed call");
	CHECK(strstr(st.assistant, "done") != NULL,
	    "streamed mid-chain compact: the resumed chain answers");
	req = canned_request(srv, 1, NULL);
	CHECK(req != NULL && strstr(req, "\"stream\":true") != NULL,
	    "streamed mid-chain compact: the compaction streams too");
	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "previous_response_id") == NULL,
	    "streamed mid-chain compact: the rewritten history drops the "
	    "chain");
	CHECK(req != NULL && strstr(req, "STREAMED SUMMARY") != NULL,
	    "streamed mid-chain compact: the pieces join into the summary");

	teardown(&st, srv);
}

/*
 * Compaction carries the whole history, so a rate limit turns it away first.
 * Giving up leaves the context just as oversized, which asks for another
 * compaction, which is refused in turn -- so it waits and retries instead.
 */
static void
test_compact_waits_out_rate_limit(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.fast_timers = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* (1) A tool call whose usage crosses the threshold. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"echo_hello\",\"arguments\":\"{}\"}"
	    "}]}}],\"usage\":{\"prompt_tokens\":99000,"
	    "\"completion_tokens\":2000,\"total_tokens\":101000}}");
	/* (2) The compaction request, turned away. */
	canned_reply_status(srv, 429,
	    "{\"error\":{\"code\":\"rate_limit_exceeded\",\"message\":"
	    "\"Rate limit reached for gpt-5.6-luna on tokens per min (TPM): "
	    "Limit 200000. Please try again in 0.05s.\"}}");
	/* (3) The same compaction request again, this time answered. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\","
	    "\"content\":\"SUMMARY\"}}]}");
	/* (4) The resumed chain's own next call. */
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "compact rate limit: the turn still lands");
	CHECK(canned_request_count(srv) == 4,
	    "compact rate limit: the compaction request is sent again");
	CHECK(strstr(st.assistant, "done") != NULL,
	    "compact rate limit: the resumed chain answers");
	CHECK(!clm_agent_over_autocompact_threshold(st.agent),
	    "compact rate limit: the retried compaction actually shrank it");

	teardown(&st, srv);
}

/*
 * Escape during a rate-limit wait. Nothing is in flight then, so a cancel
 * used to find nothing to cancel and the wait ran to its end regardless --
 * up to a minute of a terminal that ignores you.
 */
static void
test_cancel_during_rate_limit_wait(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* A wait long enough that the test cancels well inside it. */
	canned_reply_status(srv, 429,
	    "{\"error\":{\"message\":\"Rate limit reached. Please try "
	    "again in 30s.\"}}");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");

	/* Run until the wait is parked: one request out, turn not done. Block
	 * per pass; a count of spins is too few on a slow host. */
	for (i = 0; i < 200 && canned_request_count(srv) < 1; i++)
		uv_run(loop, UV_RUN_ONCE);
	CHECK(canned_request_count(srv) == 1, "the rate-limited request went");
	CHECK(!st.turn_done, "the turn is waiting, not finished");

	/* A turn waiting out a rate limit is still a running turn. */
	for (i = 0;
	    i < 200 && clm_agent_get_state(st.agent) != CLM_STATE_RATE_LIMITED;
	    i++)
		uv_run(loop, UV_RUN_ONCE);
	CHECK(clm_agent_get_state(st.agent) == CLM_STATE_RATE_LIMITED,
	    "the turn is parked on the rate limit");
	CHECK(clm_agent_submit(st.agent, "second") == -EBUSY,
	    "a prompt during the wait does not start a second turn");
	CHECK(clm_agent_notify(st.agent, "event") == 0,
	    "an event during the wait is queued");
	for (i = 0; i < 20; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	CHECK(canned_request_count(srv) == 1,
	    "nothing is sent while the turn waits");

	CHECK(clm_agent_cancel(st.agent) == 0, "cancel reaches the wait");
	run_until_done(&st);

	CHECK(st.turn_status == -ECANCELED, "the turn ends as cancelled");
	CHECK(canned_request_count(srv) == 1,
	    "the cancelled wait never resends the request");

	teardown(&st, srv);
}

/*
 * (b3) Compaction summary from the reasoning channel: a "thinking" model can
 * spend its whole completion budget on chain-of-thought and hit
 * finish_reason "length" with an empty "content" but a non-empty
 * "reasoning" -- seen live against a local ollama reasoning model summarizing
 * a near-full context (exactly when compaction fires). extract_message_content
 * must fall back to reasoning/reasoning_content instead of reporting
 * "compaction produced no summary", or compaction can never succeed at all
 * for such a model.
 */
static void
test_compact_reasoning_fallback(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* A few ordinary turns so clm_history_compact has a real cut point. */
	for (i = 0; i < 3; i++) {
		canned_reply(srv, final_reply);
		if (i == 0)
			st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);
		st.turn_done = 0;
	}

	/* Compaction's summarization call: empty content, reasoning only. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"length\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"reasoning\":\"REASONING_ONLY_SUMMARY\"}}]}");

	CHECK(clm_agent_compact(st.agent) == 0, "compact: accepted");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "compact: reasoning fallback succeeds");
	CHECK(clm_agent_get_state(st.agent) == CLM_STATE_COMPLETE,
	    "compact: left in complete state, not error");

	teardown(&st, srv);
}

/* A content-filtered compaction is a valid provider response but has no
 * summary.  Report that distinct, actionable reason instead of falsely
 * implying the model simply returned an empty completion. */
static void
test_compact_content_filter(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	for (i = 0; i < 3; i++) {
		canned_reply(srv, final_reply);
		if (i == 0)
			st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);
		st.turn_done = 0;
	}

	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"content_filter\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\"}}]}");
	CHECK(clm_agent_compact(st.agent) == 0, "compact: accepted");
	run_until_done(&st);

	CHECK(st.turn_status == -EIO, "compact: filtered response fails turn");
	CHECK(strcmp(clm_agent_get_last_error(st.agent),
	          "compaction stopped by content filter") == 0,
	    "compact: identifies provider content filter");

	teardown(&st, srv);
}

/* A few ordinary turns, so clm_history_compact has a cut point. */
static void
compact_turns(struct tstate *st, struct canned_server *srv)
{
	for (int i = 0; i < 3; i++) {
		canned_reply(srv, final_reply);
		if (st->agent == NULL)
			st->agent = make_agent(st, canned_port(srv));
		CHECK(clm_agent_submit(st->agent, "hi") == 0, "submit");
		run_until_done(st);
		st->turn_done = 0;
	}
}

static bool
last_has(const struct canned_server *srv, const char *s)
{
	const char *req = canned_last_request(srv);

	return req != NULL && strstr(req, s) != NULL;
}

/*
 * Compaction keeps the session effort by default, so the prompt cache
 * still hits. An explicit compaction effort applies to compaction only,
 * and a backend that refuses it gets the request again with the session
 * effort.
 */
static void
test_compact_effort(uv_loop_t *loop)
{
	static const char summary[] =
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"SUMMARY\"}}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	size_t n;

	st.loop = loop;
	st.effort = "low";
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	compact_turns(&st, srv);
	canned_reply(srv, summary);
	CHECK(clm_agent_compact(st.agent) == 0, "compact effort: accepted");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "compact effort: compaction ok");
	CHECK(last_has(srv, "\"reasoning_effort\":\"low\""),
	    "compact effort: default keeps the session effort");

	/* An explicit effort applies to compaction only. */
	compact_turns(&st, srv);
	CHECK(clm_agent_set_compact_effort(st.agent, "none") == 0,
	    "compact effort: set none");
	canned_reply(srv, summary);
	CHECK(clm_agent_compact(st.agent) == 0, "compact effort: accepted");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "compact effort: compaction ok");
	CHECK(last_has(srv, "\"reasoning_effort\":\"none\""),
	    "compact effort: compaction sends none");

	compact_turns(&st, srv);
	CHECK(last_has(srv, "\"reasoning_effort\":\"low\""),
	    "compact effort: turns keep the session effort");

	/* The backend refuses "none": one resend with the session effort. */
	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"unsupported reasoning_effort none\"}}");
	canned_reply(srv, summary);
	n = canned_request_count(srv);
	CHECK(clm_agent_compact(st.agent) == 0, "compact effort: accepted");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "compact effort: fallback succeeds");
	CHECK(canned_request_count(srv) == n + 2,
	    "compact effort: refused request is sent once more");
	CHECK(last_has(srv, "\"reasoning_effort\":\"low\""),
	    "compact effort: the resend uses the session effort");

	/* "session" is the same as the default. */
	compact_turns(&st, srv);
	CHECK(clm_agent_set_compact_effort(st.agent, "session") == 0,
	    "compact effort: set session");
	canned_reply(srv, summary);
	CHECK(clm_agent_compact(st.agent) == 0, "compact effort: accepted");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(last_has(srv, "\"reasoning_effort\":\"low\""),
	    "compact effort: session keeps the session effort");

	/* No session effort: nothing is added. */
	compact_turns(&st, srv);
	CHECK(clm_agent_set_compact_effort(st.agent, NULL) == 0,
	    "compact effort: set default");
	CHECK(clm_agent_set_effort(st.agent, NULL) == 0,
	    "compact effort: clear effort");
	canned_reply(srv, summary);
	CHECK(clm_agent_compact(st.agent) == 0, "compact effort: accepted");
	run_until_done(&st);
	CHECK(!last_has(srv, "reasoning_effort"),
	    "compact effort: no effort without a session effort");

	teardown(&st, srv);
}

/*
 * Compaction caps its output, so a model that loops on the summary stops
 * before the client's stall timeout. A backend that refuses the cap gets
 * the request again without it.
 */
static void
test_compact_cap(uv_loop_t *loop)
{
	static const char summary[] =
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"SUMMARY\"}}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	size_t n;

	st.loop = loop;
	st.effort = "low";
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	compact_turns(&st, srv);
	CHECK(
	    !last_has(srv, "\"max_tokens\""), "compact cap: turns have no cap");
	CHECK(clm_agent_set_compact_effort(st.agent, "none") == 0,
	    "compact cap: set none");
	canned_reply(srv, summary);
	CHECK(clm_agent_compact(st.agent) == 0, "compact cap: accepted");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "compact cap: compaction ok");
	CHECK(last_has(srv, "\"max_tokens\":8000"),
	    "compact cap: twice the target with effort none");

	/* The backend refuses the cap: one resend without it. */
	compact_turns(&st, srv);
	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"unsupported parameter max_tokens\"}}");
	canned_reply(srv, summary);
	n = canned_request_count(srv);
	CHECK(clm_agent_compact(st.agent) == 0, "compact cap: accepted");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "compact cap: fallback succeeds");
	CHECK(canned_request_count(srv) == n + 2,
	    "compact cap: refused request is sent once more");
	CHECK(!last_has(srv, "\"max_tokens\""),
	    "compact cap: the resend has no cap");

	/* An effort other than none leaves room to think. */
	compact_turns(&st, srv);
	CHECK(clm_agent_set_compact_effort(st.agent, "session") == 0,
	    "compact cap: set session");
	canned_reply(srv, summary);
	CHECK(clm_agent_compact(st.agent) == 0, "compact cap: accepted");
	run_until_done(&st);
	CHECK(last_has(srv, "\"max_tokens\":24384"),
	    "compact cap: room to think with an effort");

	teardown(&st, srv);
}

/* A normal content-filter finish must also leave a durable error diagnostic,
 * not merely notify the UI and report an apparently successful empty turn. */
static void
test_content_filter_fails_turn(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"content_filter\","
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\"}}]}");
	st.agent = make_agent(&st, canned_port(srv));

	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);
	CHECK(st.got_finish && st.finish == CLM_FINISH_CONTENT_FILTER,
	    "filter: emits content-filter finish reason");
	CHECK(st.turn_status == -EACCES, "filter: fails turn");
	CHECK(strcmp(clm_agent_get_last_error(st.agent),
	          "response stopped by content filter") == 0,
	    "filter: retains diagnostic");

	teardown(&st, srv);
}

/* Responses API compaction must use the provider request/response adapters:
 * its wire format calls the history `input`, and its reply has `output` rather
 * than Chat Completions' `choices`. */
static void
test_responses_compact(uv_loop_t *loop)
{
	static const char *reply =
	    "{\"status\":\"completed\",\"output\":[{\"type\":\"message\","
	    "\"content\":[{\"type\":\"output_text\",\"text\":\"done\"}]}]}";
	static const char *summary =
	    "{\"status\":\"completed\",\"output\":[{\"type\":\"message\","
	    "\"content\":[{\"type\":\"output_text\","
	    "\"text\":\"COMPACT_SUMMARY\"}]}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;
	int i;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	st.effort = "low";
	srv = canned_start(loop);
	CHECK(srv != NULL, "responses compact: canned_start");

	for (i = 0; i < 3; i++) {
		canned_reply(srv, reply);
		if (i == 0)
			st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0,
		    "responses compact: submit");
		run_until_done(&st);
		st.turn_done = 0;
	}
	canned_reply(srv, summary);

	CHECK(clm_agent_compact(st.agent) == 0, "responses compact: accepted");
	run_until_done(&st);
	req = canned_last_request(srv);
	CHECK(st.turn_status == 0, "responses compact: succeeds");
	CHECK(req != NULL && strstr(req, "\"input\"") != NULL,
	    "responses compact: request uses input");
	CHECK(req != NULL && strstr(req, "\"messages\"") == NULL,
	    "responses compact: request omits messages");
	CHECK(req != NULL &&
	        strstr(req, "\"reasoning\":{\"effort\":\"low\"}") != NULL,
	    "responses compact: session effort sent");

	teardown(&st, srv);
}

/* A failed compaction must retain the provider's actionable HTTP diagnostic,
 * just like an ordinary completion does, rather than collapsing it to the
 * unhelpful "compaction request failed". */
static void
test_compact_http_error_detail(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	for (i = 0; i < 3; i++) {
		canned_reply(srv, final_reply);
		if (i == 0)
			st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);
		st.turn_done = 0;
	}

	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"maximum context length exceeded\"}}");
	CHECK(clm_agent_compact(st.agent) == 0, "compact: accepted");
	run_until_done(&st);

	CHECK(st.turn_status == -EIO, "compact: HTTP error fails turn");
	CHECK(strcmp(clm_agent_get_last_error(st.agent),
	          "HTTP 400: maximum context length exceeded") == 0,
	    "compact: retains provider error detail");

	teardown(&st, srv);
}

/*
 * (b4) A model with no tool-calling support: the first turn (tools attached,
 * since clm always registers at least the shell/bg builtins) gets ollama's
 * real-world plain-text 400 "does not support tools" back. The turn must
 * retry with no "tools" field and succeed, firing on_notice once, and a
 * second turn must not attach "tools" again or re-fire the notice --
 * confirming tools_unsupported sticks for the session.
 */
static void
test_tools_unsupported_retry(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply_status(srv, 400,
	    "registry.ollama.ai/some/model:8b does not support tools");
	canned_reply(srv, final_reply);
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));

	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0,
	    "tools-unsupported: retry without tools succeeds");
	CHECK(st.notices == 1, "tools-unsupported: notice fired once");
	CHECK(canned_request_count(srv) == 2,
	    "tools-unsupported: failed attempt + retry");
	CHECK(strstr(canned_last_request(srv), "\"tools\"") == NULL,
	    "tools-unsupported: retry omits tools field");

	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "hi again") == 0, "submit 2");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "tools-unsupported: second turn succeeds");
	CHECK(st.notices == 1, "tools-unsupported: no repeat notice");
	CHECK(canned_request_count(srv) == 3,
	    "tools-unsupported: second turn is a single request, no retry");
	CHECK(strstr(canned_last_request(srv), "\"tools\"") == NULL,
	    "tools-unsupported: still omits tools field on later turns");

	teardown(&st, srv);
}

/* Run one turn that makes a single call of tool with args. */
static void
one_tool_call(
    uv_loop_t *loop, const char *tool, const char *args, struct tstate *st)
{
	struct canned_server *srv;

	memset(st, 0, sizeof(*st));
	st->loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	if (srv == NULL)
		return;
	canned_tool_call(srv, tool, args);
	canned_reply(srv, final_reply);
	st->agent = make_agent(st, canned_port(srv));
	CHECK(clm_agent_submit(st->agent, "go") == 0, "submit");
	run_until_done(st);
	teardown(st, srv);
}

/* Create an empty file at dir/name. */
static void
touch_in(const char *dir, const char *name)
{
	char p[256];
	FILE *f;

	(void)snprintf(p, sizeof(p), "%s/%s", dir, name);
	f = fopen(p, "w");
	CHECK(f != NULL, "create a file");
	if (f != NULL)
		fclose(f);
}

/*
 * list_dir lists names sorted, marks directories with '/', says when a
 * directory is empty, expands ~, and fails with the reason otherwise.
 */
static void
test_list_dir(uv_loop_t *loop)
{
	struct tstate st;
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm_test_XXXXXX");
	char p[256], args[320];
	const char *home = getenv("HOME");

	CHECK(mkdtemp(dir) != NULL, "mkdtemp");
	touch_in(dir, "b.txt");
	touch_in(dir, "a.txt");
	(void)snprintf(p, sizeof(p), "%s/sub", dir);
	CHECK(mkdir(p, 0700) == 0, "mkdir sub");

	(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", dir);
	one_tool_call(loop, "list_dir", args, &st);
	CHECK(st.last_outcome == CLM_TOOL_OK &&
	        strcmp(st.tool_content, "a.txt\nb.txt\nsub/\n") == 0,
	    "list_dir: names sorted, directories marked");

	(void)snprintf(args, sizeof(args), "{\"path\":\"%s/sub\"}", dir);
	one_tool_call(loop, "list_dir", args, &st);
	CHECK(st.last_outcome == CLM_TOOL_OK &&
	        strcmp(st.tool_content, "(empty)") == 0,
	    "list_dir: an empty directory says so");

	(void)snprintf(args, sizeof(args), "{\"path\":\"%s/nope\"}", dir);
	one_tool_call(loop, "list_dir", args, &st);
	CHECK(st.last_outcome == CLM_TOOL_FAILED &&
	        strstr(st.tool_content, "cannot open") != NULL,
	    "list_dir: a missing directory fails with the reason");

	one_tool_call(
	    loop, "list_dir", "{\"path\":\"~/.clm-test-no-such-dir\"}", &st);
	CHECK(st.last_outcome == CLM_TOOL_FAILED && home != NULL &&
	        strstr(st.tool_content, home) != NULL,
	    "list_dir: ~ expands to the home directory");

	one_tool_call(loop, "list_dir", "[1]", &st);
	CHECK(st.last_outcome == CLM_TOOL_FAILED &&
	        strstr(st.tool_content, "invalid arguments") != NULL,
	    "list_dir: arguments that are not an object fail");

	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/a.txt", dir);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/b.txt", dir);
	(void)unlink(p);
	(void)rmdir(dir);
}

/* (c) Real write_file then read_file builtins against a temp sandbox. */
static void
test_file_tools(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	char args[256];
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm_test_XXXXXX");
	char path[128];
	char disk[64] = {0};
	FILE *f;

	CHECK(mkdtemp(dir) != NULL, "mkdtemp");
	(void)snprintf(path, sizeof(path), "%s/greeting.txt", dir);

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	(void)snprintf(args, sizeof(args),
	    "{\"path\":\"%s\",\"content\":\"hello\"}", path);
	canned_tool_call(srv, "write_file", args);

	(void)snprintf(args, sizeof(args), "{\"path\":\"%s\"}", path);
	canned_tool_call(srv, "read_file", args);

	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "write then read") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "file turn ok");
	CHECK(st.tool_results == 2, "two tool results");
	CHECK(st.last_outcome == CLM_TOOL_OK, "read outcome ok");

	f = fopen(path, "r");
	CHECK(f != NULL, "written file exists");
	if (f != NULL) {
		size_t n = fread(disk, 1, sizeof(disk) - 1, f);
		disk[n] = '\0';
		fclose(f);
	}
	CHECK(strstr(disk, "hello") != NULL, "file content written to disk");
	CHECK(strstr(st.tool_content, "hello") != NULL,
	    "read_file returned content");

	teardown(&st, srv);
	(void)unlink(path);
	(void)rmdir(dir);
}

/*
 * write_file to /dev/full must report a failure, not a false success. A
 * buffered stdio write would succeed into the buffer and only fail at an
 * unchecked close; the raw write hits ENOSPC and reports it.
 */
static void
test_file_write_full(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	if (access("/dev/full", W_OK) != 0) {
		CHECK(1, "/dev/full unavailable; enospc check skipped");
		return;
	}
	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(
	    srv, "write_file", "{\"path\":\"/dev/full\",\"content\":\"data\"}");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(
	    clm_agent_submit(st.agent, "write to a full disk") == 0, "submit");
	run_until_done(&st);

	CHECK(st.last_outcome == CLM_TOOL_FAILED,
	    "write to /dev/full fails, not a false success");
	CHECK(strstr(st.tool_content, "cannot write") != NULL,
	    "failure names the write error");

	teardown(&st, srv);
}

/*
 * (b4) monitor_start: the model watches a command that prints lines and
 * exits. Its lines must arrive as automatic follow-up turns via
 * clm_agent_notify, the same chain bg_exec uses, except that a monitor
 * delivers while its command is still running rather than once at the end.
 * Lines printed together arrive as one message, not one message per line.
 */
static void
test_monitor_start(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "monitor_start",
	    "{\"command\":\"printf 'monline1\\nmonline2\\n'\","
	    "\"description\":\"probe\"}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"watching"
	    "\"}}]}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"lines "
	    "seen\"}}]}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"monitor "
	    "done\"}}]}");

	st.agent = make_agent(&st, canned_port(srv));

	CHECK(clm_agent_submit(st.agent, "watch something") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "turn 1 ok");
	CHECK(st.tool_results == 1, "monitor_start completed once");
	CHECK(strstr(st.tool_content, "started monitor") != NULL,
	    "monitor_start's immediate result is a start acknowledgement");
	CHECK(canned_request_count(srv) == 2,
	    "two requests for turn 1 (call + start ack)");

	/* Turn 2: the lines the command printed, delivered on their own. */
	st.turn_done = 0;
	run_until_done(&st);

	CHECK(st.turn_status == 0, "turn 2 (automatic) ok");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "monline1") != NULL &&
	        strstr(canned_last_request(srv), "monline2") != NULL,
	    "both lines reached the model in one automatic turn");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "probe") != NULL,
	    "the monitor's description reached the model");

	/* Turn 3: the closing notice, once the source ends. */
	st.turn_done = 0;
	run_until_done(&st);

	CHECK(st.turn_status == 0, "turn 3 (automatic) ok");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "stopped") != NULL,
	    "the monitor reported that it stopped");
	CHECK(canned_request_count(srv) == 4,
	    "the lines and the stop notice were two separate turns");

	teardown(&st, srv);
}

/*
 * A monitor is an event source for one agent, so freeing that agent must
 * stop it rather than leave it running with nowhere to deliver. The command
 * here never exits on its own, so nothing but the detach hook can end it.
 */
static void
test_agent_free_during_monitor(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "monitor_start",
	    "{\"command\":\"sleep 30\",\"description\":\"forever\"}");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"watching"
	    "\"}}]}");

	st.agent = make_agent(&st, canned_port(srv));

	CHECK(clm_agent_submit(st.agent, "watch forever") == 0, "submit");
	run_until_done(&st);

	CHECK(st.tool_results == 1, "monitor_start completed once");

	/* teardown frees the agent and then drains the loop: the monitor's
	 * handles must all close there, or this hangs. */
	teardown(&st, srv);
	CHECK(1, "agent freed while a monitor was running");
}

/* (d) Real shell_exec builtin via uv_spawn. */
static void
test_shell_exec(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "shell_exec", "{\"command\":\"echo hello\"}");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "echo hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "shell turn ok");
	CHECK(st.tool_results == 1, "one tool result");
	CHECK(st.last_outcome == CLM_TOOL_OK, "shell outcome ok");
	CHECK(
	    strstr(st.tool_content, "hello") != NULL, "shell output captured");

	teardown(&st, srv);
}

/* The content of the last tool result in the agent's history. */
static const char *
last_tool_content(struct tstate *st)
{
	const struct clm_message *m, *last = NULL;

	TAILQ_FOREACH(m, clm_agent_get_history(st->agent), entries)
	{
		if (m->role == CLM_ROLE_TOOL)
			last = m;
	}
	return last != NULL && last->content != NULL ? last->content : "";
}

/* Shell output past the cap keeps its last lines, not only its first. */
static void
test_shell_exec_tail(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *c;

	st.loop = loop;
	srv = canned_start(loop);
	canned_tool_call(srv, "shell_exec", "{\"command\":\"seq 1 20000\"}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "count") == 0, "tail: submit");
	run_until_done(&st);
	c = last_tool_content(&st);
	CHECK(strncmp(c, "1\n2\n3\n", 6) == 0, "tail: the head is kept");
	CHECK(strstr(c, "\n19999\n20000") != NULL,
	    "tail: the last lines are kept");
	CHECK(strstr(c,
	          "of 20000, 108894 bytes in all. The full output "
	          "was not saved.") != NULL,
	    "tail: the marker counts every line");
	teardown(&st, srv);
}

/*
 * (d2) Regression for the use-after-free described in clm issue #3: freeing
 * the agent while a shell_exec child process is still running must not let
 * that process's later exit callback touch the freed agent.
 *
 * shell_exec's own uv_process_t keeps running after clm_agent_free() returns
 * -- cancellation (clm_tools_detach(), invoked from clm_agent_free()) only
 * sends SIGTERM; the process's real exit_cb (shell_on_exit -> ... ->
 * inv_finalize) fires later, asynchronously, on the same loop. Before the
 * clm_tools_detach() fix this dereferenced the freed agent (and its already-
 * freed tool registry/history) from that later callback; run under ASan this
 * reliably aborted the test binary. The fix severs the batch from the agent
 * up front, so the delayed completion just retires quietly.
 *
 * The command sleeps long enough that clm_agent_free() below is guaranteed
 * to run while the child is still alive: submit() and dispatch (loopback
 * HTTP + uv_spawn) complete in microseconds, nowhere close to this.
 */
static void
test_agent_free_during_shell_exec(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "shell_exec", "{\"command\":\"sleep 0.2\"}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "sleep a bit") == 0, "submit");

	/* Pump the loop just enough for the canned HTTP round trip and the
	 * uv_spawn() to happen (both effectively instantaneous), but nowhere
	 * near the 0.2s the child needs to exit. */
	for (i = 0; i < 50; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	CHECK(!st.turn_done, "turn must still be waiting on the shell command");

	/* Simulate /agent switching mid-flight: free the agent while
	 * shell_exec's child process is still running. */
	clm_agent_free(st.agent);
	st.agent = NULL;

	/* Nothing will talk to the canned server again; stop it now so its
	 * listening socket doesn't keep UV_RUN_DEFAULT below from ever going
	 * idle. */
	canned_stop(srv);

	/* Drain until the child actually exits and its delayed completion
	 * runs through the detached path. Reaching here without a crash
	 * (or an ASan abort) is the test. */
	uv_run(loop, UV_RUN_DEFAULT);

	clm_host_uv_free(st.host);
	uv_run(loop, UV_RUN_DEFAULT); /* drain pending closes */
}

/*
 * (d3) Regression for the stuck-tool bug fixed alongside the process-group
 * change in shell_cancel(): a command that backgrounds a job with '&' left
 * that job running as a sibling once the $SHELL -c process itself was
 * killed. The old shell_cancel() only signalled the shell's own pid, so the
 * orphaned grandchild kept the stdout/stderr pipes open forever -- cancel
 * reported success (agent state moves on), but the tool's own invocation
 * never actually finished, and the turn hung. Before the fix this test
 * either hangs (caught by meson's default test timeout, not a clean
 * assertion) or leaves stray "sleep" processes behind; after it, cancelling
 * mid-command reaps the whole process group and the turn completes quickly.
 */
static void
test_shell_exec_cancel_backgrounded_job(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(
	    srv, "shell_exec", "{\"command\":\"sleep 30 & echo started\"}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "background a job") == 0, "submit");

	/* Pump just enough for the canned HTTP round trip and uv_spawn to
	 * happen (both effectively instantaneous), nowhere near the 30s the
	 * backgrounded sleep needs to exit on its own. */
	for (i = 0; i < 50; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	CHECK(!st.turn_done, "turn must still be waiting on the shell command");

	CHECK(clm_agent_cancel(st.agent) == 0, "cancel accepted");

	/* This is the actual regression check: without the process-group
	 * kill, the orphaned `sleep 30` keeps the pipes open and this call
	 * never returns (it just spins the loop). */
	run_until_done(&st);
	CHECK(
	    st.turn_done, "turn finished after cancelling a backgrounded job");

	teardown(&st, srv);
}

/*
 * (d4) Regression for the wedged-batch hang diagnosed on a live session
 * (fd inspection + ktrace showed the agent's own read end of a shell_exec
 * pipe still open with no writer anywhere on the system): a backgrounded
 * grandchild that additionally ignores SIGTERM (`trap '' TERM`) survives
 * shell_cancel()'s process-group kill entirely, so without the grace-period
 * escalation in shell_kill_timer_cb() the pipe never gets EOF and the turn
 * hangs forever. CLM_SHELL_KILL_GRACE_MS is set tiny so this test doesn't
 * have to wait out the production default; reaching turn_done at all (via
 * SIGKILL escalation + forced uv_close of the pipes) is the regression
 * check.
 */
static void
test_shell_exec_sigterm_ignored(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	CHECK(setenv("CLM_SHELL_KILL_GRACE_MS", "50", 1) == 0,
	    "set grace period override");

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "shell_exec",
	    "{\"command\":\"(trap '' TERM; sleep 30) & echo started\"}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "background an unkillable job") == 0,
	    "submit");

	for (i = 0; i < 50; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	CHECK(!st.turn_done, "turn must still be waiting on the shell command");

	CHECK(clm_agent_cancel(st.agent) == 0, "cancel accepted");

	/* Without the grace-period escalation, the SIGTERM-immune grandchild
	 * keeps the pipes open and this spins forever. */
	run_until_done(&st);
	CHECK(st.turn_done,
	    "turn finished after cancelling a SIGTERM-immune backgrounded "
	    "job");

	teardown(&st, srv);
	unsetenv("CLM_SHELL_KILL_GRACE_MS");
}

/*
 * (d5) libuv reaps a child only while its uv_process_t is registered, so the
 * escalation path must not close that handle early. The child here is still
 * alive when the grace period expires (it ignores SIGTERM in the
 * foreground), which is when a forced close would strand it as a zombie.
 */
static void
test_shell_exec_cancel_reaps_child(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i, wstatus;
	pid_t p = 0;

	CHECK(setenv("CLM_SHELL_KILL_GRACE_MS", "50", 1) == 0,
	    "set grace period override");

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_tool_call(srv, "shell_exec",
	    "{\"command\":\"trap '' TERM; echo started; while :; do sleep 5; "
	    "done\"}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(
	    clm_agent_submit(st.agent, "run an unkillable job") == 0, "submit");
	/* Real time, not just loop turns: the trap has to be installed before
	 * the cancel below, or the shell dies to the SIGTERM and never
	 * reaches the escalation path this test is about. */
	for (i = 0; i < 40; i++) {
		uv_run(loop, UV_RUN_NOWAIT);
		uv_sleep(10);
	}
	CHECK(!st.turn_done, "turn still waiting on the shell command");

	CHECK(clm_agent_cancel(st.agent) == 0, "cancel accepted");
	run_until_done(&st);
	teardown(&st, srv);
	unsetenv("CLM_SHELL_KILL_GRACE_MS");

	/* -1 means libuv reaped everything; a pid means it left one behind,
	 * which is the bug; 0 means one is still running, so wait. */
	for (i = 0; i < 100; i++) {
		p = waitpid(-1, &wstatus, WNOHANG);
		if (p != 0)
			break;
		uv_run(loop, UV_RUN_NOWAIT);
		uv_sleep(10);
	}
	CHECK(p < 0 && errno == ECHILD,
	    "cancelled shell child was reaped, not left a zombie");
}

/* Queue an SSE text reply split across two content deltas. */
static void
canned_stream_text(struct canned_server *srv, const char *a, const char *b)
{
	char body[1024];
	(void)snprintf(body, sizeof(body),
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"%s\"}}]}\n\n"
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"%s\"}}]}\n\n"
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
	    "\"stop\"}]}\n\n"
	    "data: [DONE]\n\n",
	    a, b);
	canned_reply(srv, body);
}

/* Queue an SSE tool-call reply with the name and arguments in separate
 * deltas. Heap, not a stack buffer: at -O2 this otherwise gets inlined into
 * its one call site (test_stream_tool), and the two functions' combined
 * frame trips -Wframe-larger-than=2048 even though neither is a problem on
 * its own -- test code, so a malloc/free here costs nothing that matters. */
static void
canned_stream_tool(struct canned_server *srv, const char *name)
{
	enum { CAP = 1024 };
	char *body = malloc(CAP);
	if (body == NULL)
		return;
	(void)snprintf(body, CAP,
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":"
	    "0,"
	    "\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"%s\","
	    "\"arguments\":\"\"}}]}}]}\n\n"
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":"
	    "0,"
	    "\"function\":{\"arguments\":\"{}\"}}]}}]}\n\n"
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_"
	    "calls\"}]}\n\n"
	    "data: [DONE]\n\n",
	    name);
	canned_reply(srv, body);
	free(body);
}

/* (e) Streamed text reply, assembled from deltas. */
static void
test_stream_text(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_stream_text(srv, "hi ", "there");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "stream text ok");
	CHECK(strstr(st.assistant, "hi there") != NULL, "deltas assembled");
	CHECK(canned_request_count(srv) == 1, "one request");

	teardown(&st, srv);
}

/* (e2) A cancelled stream keeps the text shown so far, with a mark, as an
 * assistant message: in history and through on_message. */
static void
test_stream_cancel_keeps_text(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_hold_next(srv);
	canned_reply(srv,
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"partial "
	    "reply\"}}]}\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	for (i = 0; i < 200 && strstr(st.assistant, "partial") == NULL; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	CHECK(strstr(st.assistant, "partial reply") != NULL,
	    "the held stream showed its text");

	CHECK(clm_agent_cancel(st.agent) == 0, "cancel accepted");
	run_until_done(&st);
	CHECK(strstr(st.last_message, "partial reply") != NULL &&
	        strstr(st.last_message, "[reply cancelled]") != NULL,
	    "the cancelled text is kept with a mark");

	teardown(&st, srv);
}

/* (f) Streamed tool call (name + args in separate deltas), then a final answer.
 */
static void
test_stream_tool(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_stream_tool(srv, "echo_hello");
	canned_stream_text(srv, "all ", "done");

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "stream tool ok");
	CHECK(st.tool_results == 1, "one tool result");
	CHECK(st.last_outcome == CLM_TOOL_OK, "tool outcome ok");
	CHECK(strstr(st.assistant, "done") != NULL, "final answer streamed");
	CHECK(canned_request_count(srv) == 2, "two requests");
	CHECK(canned_last_request(srv) != NULL &&
	        strstr(canned_last_request(srv), "hello") != NULL,
	    "tool result fed back");

	teardown(&st, srv);
}

/* Some message in the agent's history keeps reasoning. */
static bool
history_has_reasoning(const struct clm_agent *agent)
{
	const struct clm_message *m;

	TAILQ_FOREACH(m, clm_agent_get_history(agent), entries)
	{
		if (m->reasoning != NULL)
			return true;
	}
	return false;
}

/* Request i holds needle. */
static bool
request_has(struct canned_server *srv, size_t i, const char *needle)
{
	const char *req = canned_request(srv, i, NULL);

	return req != NULL && strstr(req, needle) != NULL;
}

/* A streamed reply's reasoning goes back with its tool call in the same
 * task. After the next user message it goes back too, unless
 * send_reasoning is CLM_REASONING_TASK. */
static void
test_reasoning_resent(uv_loop_t *loop, int send_reasoning)
{
	bool task = send_reasoning == CLM_REASONING_TASK;
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.stream = 1;
	st.send_reasoning = send_reasoning;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":"
	    "\"PLAN_\"}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":"
	    "\"ONE\"}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{"
	    "\"index\":0,\"id\":\"c1\",\"type\":\"function\",\"function\":{"
	    "\"name\":\"echo_hello\",\"arguments\":\"{}\"}}]}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
	    "\"tool_calls\"}]}\n\n"
	    "data: [DONE]\n\n");
	canned_reply(srv,
	    "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":"
	    "\"PLAN_TWO\"}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
	    "\"done\"}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
	    "\"stop\"}]}\n\n"
	    "data: [DONE]\n\n");
	canned_stream_text(srv, "next ", "answer");

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "reasoning: the tool turn succeeds");
	CHECK(request_has(srv, 1, "\"reasoning_content\":\"PLAN_ONE\""),
	    "reasoning: the tool call's reasoning goes back in its task");

	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "another task") == 0, "submit 2");
	run_until_done(&st);
	CHECK(canned_request_count(srv) == 3, "reasoning: three requests");
	if (task)
		CHECK(!request_has(srv, 2, "PLAN_ONE") &&
		        !request_has(srv, 2, "PLAN_TWO"),
		    "reasoning task: a new user message drops the reasoning");
	else
		CHECK(
		    request_has(srv, 2, "\"reasoning_content\":\"PLAN_ONE\"") &&
		        request_has(
		            srv, 2, "\"reasoning_content\":\"PLAN_TWO\""),
		    "reasoning: earlier tasks keep their reasoning");

	teardown(&st, srv);
}

/* A server that names the field "reasoning" gets it back by that name;
 * send_reasoning -1 sends none. */
static void
test_reasoning_key_and_off(uv_loop_t *loop, int send_reasoning)
{
	static const char *call =
	    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
	    "null,\"reasoning\":\"PLAN_KEY\",\"tool_calls\":[{\"id\":\"c1\","
	    "\"type\":\"function\",\"function\":{\"name\":\"echo_hello\","
	    "\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}";
	static const char *done =
	    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
	    "\"done\"},\"finish_reason\":\"stop\"}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.send_reasoning = send_reasoning;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv, call);
	canned_reply(srv, done);

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "reasoning key: the turn succeeds");
	if (send_reasoning < 0)
		CHECK(!request_has(srv, 1, "PLAN_KEY"),
		    "reasoning off: no reasoning goes back");
	else
		CHECK(request_has(srv, 1, "\"reasoning\":\"PLAN_KEY\"") &&
		        !request_has(srv, 1, "reasoning_content"),
		    "reasoning key: it goes back under the server's name");

	teardown(&st, srv);
}

/* A tool-call reply that carries commentary text keeps that text on its
 * assistant message in history, so the model sees it on the next step and
 * does not repeat it (bug 9283b4a). Reasoning stays beside it too. */
static void
test_tool_call_keeps_commentary(uv_loop_t *loop)
{
	static const char *call =
	    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
	    "\"Yes, I can see renders.\",\"reasoning\":\"PLAN_KEY\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"echo_hello\",\"arguments\":\"{}\"}}]},"
	    "\"finish_reason\":\"tool_calls\"}]}";
	static const char *done =
	    "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":"
	    "\"done\"},\"finish_reason\":\"stop\"}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	const struct clm_message *m;
	bool found = false;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv, call);
	canned_reply(srv, done);

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "commentary: the tool turn succeeds");

	TAILQ_FOREACH(m, clm_agent_get_history(st.agent), entries)
	{
		if (m->role == CLM_ROLE_ASSISTANT &&
		    !TAILQ_EMPTY(&m->tool_calls)) {
			found = true;
			CHECK(m->content != NULL &&
			        strcmp(m->content, "Yes, I can see renders.") ==
			            0,
			    "commentary text is kept beside the tool calls");
			CHECK(m->reasoning != NULL &&
			        strcmp(m->reasoning, "PLAN_KEY") == 0,
			    "reasoning is still kept beside the tool calls");
		}
	}
	CHECK(found, "an assistant tool-call message exists in history");

	teardown(&st, srv);
}

/* (g) Streamed reasoning channel, finish_reason, and usage/timings. */
static void
test_stream_meta(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":"
	    "\"hmm\"}}]}\n\n"
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"answer\"}}]}"
	    "\n\n"
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
	    "\"stop\"}]}\n\n"
	    "data: "
	    "{\"choices\":[],\"usage\":{\"prompt_tokens\":10,\"completion_"
	    "tokens\":5,"
	    "\"total_tokens\":15},\"timings\":{\"predicted_per_second\":42.5}}"
	    "\n\n"
	    "data: [DONE]\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "think") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "meta turn ok");
	CHECK(strstr(st.reasoning, "hmm") != NULL, "reasoning delivered");
	CHECK(strstr(st.assistant, "answer") != NULL, "content delivered");
	CHECK(st.got_finish && st.finish == CLM_FINISH_STOP,
	    "finish_reason stop");
	CHECK(st.got_usage && st.usage.prompt_tokens == 10 &&
	        st.usage.completion_tokens == 5,
	    "usage tokens");
	CHECK(st.usage.total_tokens == 15, "usage total");
	CHECK(st.usage.tokens_per_sec > 42.0 && st.usage.tokens_per_sec < 43.0,
	    "usage tok/s");

	teardown(&st, srv);
}

/* Timings on the finish chunk and usage on a later one, as lgml sends them:
 * the speed still reaches the usage. */
static void
test_stream_split_timings(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "data: "
	    "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"}}]}\n\n"
	    "data: "
	    "{\"usage\":null,\"timings\":{\"predicted_per_second\":17.5},"
	    "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
	    "\"stop\"}]}\n\n"
	    "data: "
	    "{\"choices\":[],\"usage\":{\"prompt_tokens\":4,\"completion_"
	    "tokens\":1,\"total_tokens\":5}}\n\n"
	    "data: [DONE]\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "split timings turn ok");
	CHECK(st.got_usage && st.usage.prompt_tokens == 4,
	    "usage from its own chunk");
	CHECK(st.usage.tokens_per_sec > 17.0 && st.usage.tokens_per_sec < 18.0,
	    "tok/s from the finish chunk");

	teardown(&st, srv);
}

/*
 * The connection probe learns the context window from the model document a
 * hosted API serves (Anthropic's GET /v1/models/<id>), since there is no
 * /props to ask. Without it the context gauge has no denominator and
 * compaction runs off a fixed token count instead.
 */
static void
test_anthropic_ctx_max(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* First the health probe's model list, then the model document. */
	canned_reply(srv, "{\"data\":[{\"id\":\"test-model\"}]}");
	canned_reply(srv,
	    "{\"type\":\"model\",\"id\":\"test-model\","
	    "\"max_input_tokens\":1000000,\"max_tokens\":128000}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_get_ctx_max(st.agent) == 0, "ctx_max unknown at first");
	CHECK(clm_agent_check_connection(st.agent) == 0, "check_connection");
	/* NOWAIT so a probe that never fires fails the check below instead of
	 * parking the suite in uv_run forever. */
	for (i = 0; i < 20000 && clm_agent_get_ctx_max(st.agent) == 0; i++)
		uv_run(loop, UV_RUN_NOWAIT);

	CHECK(clm_agent_get_ctx_max(st.agent) == 1000000,
	    "ctx_max learned from the model document");
	CHECK(canned_request_count(srv) == 2, "health probe plus model fetch");

	teardown(&st, srv);
}

/*
 * Compaction sends the tool schemas even though it must not call a tool:
 * they head the prefix the provider caches, so omitting them turns every
 * compaction into a full-price prefill of the whole history. The call is
 * held to prose by the dialect's own tool_choice instead.
 */
static void
test_compact_keeps_tools(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;
	int i;

	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	for (i = 0; i < 3; i++) {
		canned_reply(srv,
		    "{\"id\":\"m1\",\"type\":\"message\","
		    "\"role\":\"assistant\",\"content\":[{\"type\":\"text\","
		    "\"text\":\"ok\"}],\"stop_reason\":\"end_turn\","
		    "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}");
		if (i == 0)
			st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);
		st.turn_done = 0;
	}
	canned_reply(srv,
	    "{\"id\":\"m2\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"text\",\"text\":\"SUMMARY\"}],"
	    "\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}");

	CHECK(clm_agent_compact(st.agent) == 0, "compact accepted");
	run_until_done(&st);
	req = canned_last_request(srv);

	CHECK(st.turn_status == 0, "compact succeeds");
	CHECK(req != NULL && strstr(req, "\"tools\":[") != NULL,
	    "compaction carries the tool schemas");
	CHECK(req != NULL &&
	        strstr(req, "\"tool_choice\":{\"type\":\"none\"}") != NULL,
	    "compaction forbids tool calls");

	teardown(&st, srv);
}

/*
 * The kept tail is sized, not counted: what survives a fold stays inside the
 * budget, so a history full of huge tool results cannot come back over the
 * threshold that triggered the fold and start it looping.
 */
/* Rough size of a history, the same measure compaction budgets against. */
static size_t
history_bytes(const struct clm_history *h)
{
	const struct clm_message *m;
	size_t n = 0;

	TAILQ_FOREACH(m, h, entries)
	n += (size_t)m->content_len + 32;
	return n;
}

static void
test_compact_within_budget(void)
{
	struct clm_history h;
	struct clm_message *m;
	char big[4096];
	int i, kept;
	size_t before_bytes;

	memset(big, 'x', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';

	clm_history_init(&h);
	clm_history_add_system(&h, "sys", NULL);
	for (i = 0; i < 6; i++) {
		char answer[2048];

		memset(answer, 'a' + i, sizeof(answer) - 1);
		answer[sizeof(answer) - 1] = '\0';
		clm_history_add_user(&h, "small question", NULL);
		clm_history_add_assistant_text(&h, answer, NULL);
	}

	/* Budget large enough for every small turn: all but one survive. */
	/* A history that already fits the budget still folds when asked:
	 * "/compact" is a request to shrink, and reporting no progress there
	 * reads as a failure. */
	before_bytes = history_bytes(&h);
	CHECK(clm_history_compact_within(&h, "SUMMARY", 100000, 2, NULL) > 0,
	    "budget compact: folds something");
	kept = 0;
	TAILQ_FOREACH(m, &h, entries)
	if (m->role == CLM_ROLE_USER)
		kept++;
	CHECK(kept >= 2 && kept <= 6,
	    "budget compact: the summary replaces the older turns");
	CHECK(history_bytes(&h) <= 100000,
	    "budget compact: the kept tail fits the budget");
	CHECK(history_bytes(&h) <= before_bytes / 2 + 2048,
	    "budget compact: an oversized budget still halves the history");
	clm_history_free(&h);

	/* Same shape, but each answer is 4 KiB and the budget is 6 KiB, so
	 * only the floor of two turns fits. */
	clm_history_init(&h);
	clm_history_add_system(&h, "sys", NULL);
	for (i = 0; i < 6; i++) {
		clm_history_add_user(&h, "small question", NULL);
		clm_history_add_assistant_text(&h, big, NULL);
	}
	CHECK(clm_history_compact_within(&h, "SUMMARY", 6144, 2, NULL) > 0,
	    "budget compact: folds under a tight budget");
	CHECK(history_bytes(&h) <= 6144 + 1024,
	    "budget compact: a tight budget still bounds the tail");
	/* Nothing left worth folding: the caller must not be told otherwise,
	 * or it compacts again on the next turn and never stops. */
	CHECK(clm_history_compact_within(&h, "SUMMARY", 6144, 2, NULL) == 0,
	    "budget compact: a second fold reports no progress");
	clm_history_free(&h);
}

/*
 * A Responses API failure is not a content filter. Reporting one as the
 * other hid the server's own message -- a rate limit read as "stopped by
 * content filter", with the retry advice thrown away.
 */
static void
test_responses_failure_is_not_a_filter(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"status\":\"failed\",\"output\":[],"
	    "\"error\":{\"code\":\"server_error\","
	    "\"message\":\"The model produced no output. Please try again "
	    "in 8.562s.\"}}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status != 0, "failed response ends the turn in error");
	CHECK(st.got_finish && st.finish != CLM_FINISH_CONTENT_FILTER,
	    "a failed response is not reported as a content filter");
	CHECK(strstr(clm_agent_get_last_error(st.agent), "no output") != NULL,
	    "the server's own message survives");
	CHECK(strstr(clm_agent_get_last_error(st.agent), "8.562s") != NULL,
	    "including the retry advice");

	teardown(&st, srv);
}

/*
 * The genuine filter still reports as one: this API says so with an
 * incomplete response whose incomplete_details name the reason.
 */
static void
test_responses_real_content_filter(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"status\":\"incomplete\",\"output\":[],"
	    "\"incomplete_details\":{\"reason\":\"content_filter\"}}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	CHECK(st.got_finish && st.finish == CLM_FINISH_CONTENT_FILTER,
	    "an incomplete response naming the filter reports one");

	teardown(&st, srv);
}

/*
 * The Responses API reports a rate limit two ways: as a 429, and as a failed
 * response inside an ordinary 200. Both have to be waited out -- the second
 * kind ended the turn immediately, with no wait and no sign of one.
 */
static void
test_responses_rate_limit_is_waited_out(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.fast_timers = 1;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"status\":\"failed\",\"output\":[],"
	    "\"error\":{\"code\":\"rate_limit_exceeded\","
	    "\"message\":\"Rate limit reached for gpt-5.6-luna on tokens "
	    "per min (TPM): Limit 200000. Please try again in 0.05s.\"}}");
	canned_reply(srv,
	    "{\"id\":\"resp_ok\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"done\"}]}]}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0,
	    "a rate limit inside a 200 does not end the turn");
	CHECK(canned_request_count(srv) == 2,
	    "the request is sent again after waiting");
	CHECK(strstr(st.assistant, "done") != NULL,
	    "the retried turn delivers its answer");

	teardown(&st, srv);
}

/*
 * The Responses API keeps the conversation, so a follow-up sends only what
 * is new and points at the previous response. A rewrite of the history
 * (compaction here) invalidates that: the server cannot be told to forget,
 * so the next request has to carry everything again.
 */
static void
test_responses_chain(uv_loop_t *loop)
{
	static const char *reply =
	    "{\"id\":\"resp_1\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"firstreply\"}]}]}";
	static const char *reply2 =
	    "{\"id\":\"resp_2\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"ok\"}]}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv, reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "openingturn") == 0, "submit");
	run_until_done(&st);
	st.turn_done = 0;
	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "previous_response_id") == NULL,
	    "chain: the opening request has nothing to continue from");

	canned_reply(srv, reply2);
	CHECK(clm_agent_submit(st.agent, "secondturn") == 0, "submit again");
	run_until_done(&st);
	st.turn_done = 0;
	req = canned_last_request(srv);
	CHECK(req != NULL &&
	        strstr(req, "\"previous_response_id\":\"resp_1\"") != NULL,
	    "chain: the follow-up continues from the first response");
	CHECK(req != NULL && strstr(req, "openingturn") == NULL,
	    "chain: the follow-up leaves the sent history out");
	CHECK(req != NULL && strstr(req, "firstreply") == NULL,
	    "chain: the follow-up leaves the server's own reply out");
	CHECK(req != NULL && strstr(req, "secondturn") != NULL,
	    "chain: the follow-up carries the new turn");

	/* A chain the server finds a tool result missing from is dropped,
	 * and the turn is sent again in full. */
	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"No tool output found for function "
	    "call call_x.\",\"type\":\"invalid_request_error\"}}");
	canned_reply(srv, reply2);
	CHECK(clm_agent_submit(st.agent, "thirdturn") == 0, "submit third");
	run_until_done(&st);
	st.turn_done = 0;
	req = canned_last_request(srv);
	CHECK(st.turn_status == 0, "chain: the resent turn succeeds");
	CHECK(req != NULL && strstr(req, "previous_response_id") == NULL &&
	        strstr(req, "openingturn") != NULL,
	    "chain: a missing tool output resends the whole conversation");

	/* A call with no result anywhere: the full resend fails the same way,
	 * so the history is repaired and sent once more. */
	{
		struct clm_history h;
		struct clm_message *m;

		clm_history_init(&h);
		clm_history_add_user(&h, "earlier", NULL);
		m = clm_history_add_assistant_tool_calls(&h, NULL, NULL);
		clm_message_add_tool_call(m, "call_lost", "shell_exec", "{}");
		CHECK(clm_agent_restore_history(st.agent, &h) == 0,
		    "chain: restore a history with a lost result");
		clm_history_free(&h);
	}
	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"No tool output found for function "
	    "call call_lost.\",\"type\":\"invalid_request_error\"}}");
	canned_reply(srv, reply2);
	CHECK(
	    clm_agent_submit(st.agent, "afterloss") == 0, "submit after loss");
	run_until_done(&st);
	st.turn_done = 0;
	req = canned_last_request(srv);
	CHECK(st.turn_status == 0 && req != NULL &&
	        strstr(req, "tool result missing") != NULL,
	    "chain: a lost result is repaired and the turn sent again");

	/* Compaction rewrites history, so the chain must be abandoned. */
	canned_reply(srv,
	    "{\"id\":\"resp_3\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"SUMMARY\"}]}]}");
	CHECK(clm_agent_compact(st.agent) == 0, "compact accepted");
	run_until_done(&st);
	st.turn_done = 0;
	req = canned_last_request(srv);
	/* The summarize call carries the conversation itself, so it must not
	 * claim to continue one -- it used to send a dangling borrow of the
	 * id the fold had just freed. */
	CHECK(req != NULL && strstr(req, "previous_response_id") == NULL,
	    "chain: the summarize request continues nothing");

	canned_reply(srv, reply2);
	CHECK(clm_agent_submit(st.agent, "third") == 0, "submit after compact");
	run_until_done(&st);
	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "previous_response_id") == NULL,
	    "chain: a rewritten history is sent in full, not continued");

	teardown(&st, srv);
}

/* Offset of needle in request i, or -1. */
static long
request_pos(struct canned_server *srv, size_t i, const char *needle)
{
	const char *req = canned_request(srv, i, NULL);
	const char *p = req != NULL ? strstr(req, needle) : NULL;

	return p != NULL ? (long)(p - req) : -1;
}

/* The assistant message with or without tool calls holds needle in its
 * reasoning items, made by model. */
static bool
history_items_have(const struct clm_agent *agent, bool calls,
    const char *needle, const char *model)
{
	const struct clm_message *m;

	TAILQ_FOREACH(m, clm_agent_get_history(agent), entries)
	{
		if (m->role != CLM_ROLE_ASSISTANT ||
		    TAILQ_EMPTY(&m->tool_calls) == calls)
			continue;
		if (m->reasoning_items != NULL &&
		    strstr(m->reasoning_items, needle) != NULL &&
		    m->reasoning_model != NULL &&
		    strcmp(m->reasoning_model, model) == 0)
			return true;
	}
	return false;
}

/*
 * Responses API reasoning items stay on their assistant messages. They are
 * left out while the server chain holds, go back before their own items
 * when the chain breaks, and are left out for another model.
 */
static void
test_responses_reasoning_items(uv_loop_t *loop, int stream)
{
	static const char *call =
	    "{\"id\":\"resp_1\",\"status\":\"completed\",\"output\":["
	    "{\"type\":\"reasoning\",\"id\":\"rs_1\",\"summary\":[],"
	    "\"encrypted_content\":\"ENC_ONE\"},"
	    "{\"type\":\"function_call\",\"call_id\":\"c1\","
	    "\"name\":\"echo_hello\",\"arguments\":\"{}\"}]}";
	static const char *call_sse =
	    "data: {\"type\":\"response.output_item.done\","
	    "\"output_index\":0,\"item\":{\"type\":\"reasoning\","
	    "\"id\":\"rs_1\",\"summary\":[],"
	    "\"encrypted_content\":\"ENC_ONE\"}}\n\n"
	    "data: {\"type\":\"response.output_item.added\","
	    "\"output_index\":1,\"item\":{\"type\":\"function_call\","
	    "\"call_id\":\"c1\",\"name\":\"echo_hello\"}}\n\n"
	    "data: {\"type\":\"response.function_call_arguments.delta\","
	    "\"output_index\":1,\"delta\":\"{}\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_1\",\"status\":\"completed\"}}\n\n"
	    "data: [DONE]\n\n";
	static const char *text =
	    "{\"id\":\"resp_2\",\"status\":\"completed\",\"output\":["
	    "{\"type\":\"reasoning\",\"id\":\"rs_2\",\"summary\":[],"
	    "\"encrypted_content\":\"ENC_TWO\"},"
	    "{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"done\"}]}]}";
	static const char *text_sse =
	    "data: {\"type\":\"response.output_item.done\","
	    "\"output_index\":0,\"item\":{\"type\":\"reasoning\","
	    "\"id\":\"rs_2\",\"summary\":[],"
	    "\"encrypted_content\":\"ENC_TWO\"}}\n\n"
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"done\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_2\",\"status\":\"completed\"}}\n\n"
	    "data: [DONE]\n\n";
	static const char *plain =
	    "{\"id\":\"resp_3\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"ok\"}]}]}";
	static const char *plain_sse =
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"ok\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_3\",\"status\":\"completed\"}}\n\n"
	    "data: [DONE]\n\n";
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	struct clm_cfg cfg = {0};
	char url[128];
	size_t last;
	long fc;

	st.loop = loop;
	st.stream = stream;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv, stream ? call_sse : call);
	canned_reply(srv, stream ? text_sse : text);

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "reasoning items: the tool turn succeeds");
	CHECK(request_has(
	          srv, 0, "\"include\":[\"reasoning.encrypted_content\"]"),
	    "reasoning items: the request asks for encrypted reasoning");
	CHECK(request_has(srv, 1, "\"previous_response_id\":\"resp_1\"") &&
	        !request_has(srv, 1, "ENC_ONE"),
	    "reasoning items: a held chain does not resend them");
	CHECK(history_items_have(st.agent, true, "ENC_ONE", "test-model"),
	    "reasoning items: the tool call message keeps its items");
	CHECK(history_items_have(st.agent, false, "ENC_TWO", "test-model"),
	    "reasoning items: the text reply keeps its items");

	/* The server drops the chain: the full resend replays the items. */
	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"No tool output found for function "
	    "call call_x.\",\"type\":\"invalid_request_error\"}}");
	canned_reply(srv, stream ? plain_sse : plain);
	CHECK(clm_agent_submit(st.agent, "next") == 0, "submit next");
	run_until_done(&st);
	st.turn_done = 0;
	last = canned_request_count(srv) - 1;
	fc = request_pos(srv, last, "\"type\":\"function_call\"");
	CHECK(st.turn_status == 0 &&
	        !request_has(srv, last, "previous_response_id"),
	    "reasoning items: the turn is resent in full");
	CHECK(request_pos(srv, last, "ENC_ONE") >= 0 &&
	        request_pos(srv, last, "ENC_ONE") < fc,
	    "reasoning items: the call's items go back before the call");
	CHECK(request_pos(srv, last, "ENC_TWO") >
	        request_pos(srv, last, "function_call_output"),
	    "reasoning items: the reply's items go back before the reply");

	/* The same model on another server: its key does not match. */
	(void)snprintf(url, sizeof(url),
	    "http://localhost:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;
	cfg.api_key = "test";
	cfg.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	cfg.model = "test-model";
	CHECK(clm_agent_set_provider(st.agent, &cfg) == 0, "switch server");
	canned_reply(srv, stream ? plain_sse : plain);
	CHECK(clm_agent_submit(st.agent, "other server") == 0, "submit 3");
	run_until_done(&st);
	st.turn_done = 0;
	last = canned_request_count(srv) - 1;
	CHECK(request_has(srv, last, "use the tool") &&
	        !request_has(srv, last, "ENC_ONE") &&
	        !request_has(srv, last, "ENC_TWO"),
	    "reasoning items: another server gets none");

	/* Another model cannot read them. */
	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.base_url = url;
	cfg.model = "other-model";
	CHECK(clm_agent_set_provider(st.agent, &cfg) == 0, "switch model");
	canned_reply(srv, stream ? plain_sse : plain);
	CHECK(clm_agent_submit(st.agent, "after switch") == 0, "submit 3");
	run_until_done(&st);
	last = canned_request_count(srv) - 1;
	CHECK(request_has(srv, last, "use the tool") &&
	        !request_has(srv, last, "ENC_ONE") &&
	        !request_has(srv, last, "ENC_TWO"),
	    "reasoning items: another model gets none");

	/* Chat completions does not know the field. */
	st.turn_done = 0;
	cfg.provider = CLM_PROVIDER_OPENAI;
	cfg.model = "test-model";
	CHECK(clm_agent_set_provider(st.agent, &cfg) == 0, "switch to chat");
	if (stream)
		canned_stream_text(srv, "o", "k");
	else
		canned_reply(srv,
		    "{\"choices\":[{\"message\":{\"role\":\"assistant\","
		    "\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}");
	CHECK(clm_agent_submit(st.agent, "on chat") == 0, "submit 4");
	run_until_done(&st);
	last = canned_request_count(srv) - 1;
	CHECK(st.turn_status == 0 && request_has(srv, last, "on chat") &&
	        !request_has(srv, last, "reasoning_items") &&
	        !request_has(srv, last, "reasoning_model"),
	    "reasoning items: chat completions gets none");

	teardown(&st, srv);
}

/*
 * A stateless Responses server, as Groq and OpenRouter are: it refuses
 * "include" and previous_response_id. Each refusal costs one request, and
 * later requests leave the field out and carry the reasoning items.
 */
static void
test_responses_stateless_server(uv_loop_t *loop)
{
	static const char *call =
	    "{\"id\":\"resp_1\",\"status\":\"completed\",\"output\":["
	    "{\"type\":\"reasoning\",\"id\":\"rs_1\",\"summary\":[],"
	    "\"content\":[{\"type\":\"reasoning_text\",\"text\":\"RAW_ONE\"}]},"
	    "{\"type\":\"function_call\",\"call_id\":\"c1\","
	    "\"name\":\"echo_hello\",\"arguments\":\"{}\"}]}";
	static const char *plain =
	    "{\"id\":\"resp_2\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"ok\"}]}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply_status(srv, 400,
	    "{\"error\":{\"message\":\"Field 'include' is not supported\","
	    "\"type\":\"invalid_request_error\"}}");
	canned_reply(srv, call);
	canned_reply_status(srv, 400,
	    "{\"error\":{\"code\":\"invalid_prompt\",\"message\":"
	    "\"previous_response_id is not supported on this proxy.\"}}");
	canned_reply(srv, plain);
	canned_reply(srv, plain);

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(st.turn_status == 0, "stateless: the tool turn succeeds");
	CHECK(request_has(srv, 0, "\"include\"") &&
	        !request_has(srv, 1, "\"include\""),
	    "stateless: a refused include is sent once");
	CHECK(request_has(srv, 2, "previous_response_id") &&
	        !request_has(srv, 3, "previous_response_id") &&
	        request_has(srv, 3, "RAW_ONE"),
	    "stateless: a refused chain is resent in full with the items");

	CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
	run_until_done(&st);
	CHECK(st.turn_status == 0 && canned_request_count(srv) == 5,
	    "stateless: the next turn takes one request");
	CHECK(!request_has(srv, 4, "previous_response_id") &&
	        !request_has(srv, 4, "\"include\"") &&
	        request_has(srv, 4, "RAW_ONE"),
	    "stateless: it carries the items, with no chain or include");

	teardown(&st, srv);
}

/* One Responses API tool call, the shape provider_responses.c expects. */
static void
canned_responses_tool_call(struct canned_server *srv, const char *name)
{
	char body[512];

	(void)snprintf(body, sizeof(body),
	    "{\"id\":\"resp_call\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"function_call\",\"call_id\":\"c1\","
	    "\"name\":\"%s\",\"arguments\":\"{}\"}]}",
	    name);
	canned_reply(srv, body);
}

/*
 * A superseded tool result rewrites history the server cannot be told
 * about, so the chain has to be abandoned -- volatile tools and a
 * continued conversation cannot both apply to the same turn.
 */
static void
test_responses_chain_dropped_by_supersede(uv_loop_t *loop)
{
	static const char *const volatile_tools[] = {"echo_hello", NULL};
	static const char *reply =
	    "{\"id\":\"resp_1\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"ok\"}]}]}";
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	const char *req;
	int i;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	st.volatile_tools = volatile_tools;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	def.flags = CLM_TOOL_NO_PROMPT;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	/* Two turns that each call the volatile tool: the second supersedes
	 * the first result, so it cannot continue the chain. */
	for (i = 0; i < 2; i++) {
		canned_responses_tool_call(srv, "echo_hello");
		canned_reply(srv, reply);
		CHECK(
		    clm_agent_submit(st.agent, "use the tool") == 0, "submit");
		run_until_done(&st);
		st.turn_done = 0;
	}

	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "previous_response_id") == NULL,
	    "chain: a superseded result forces the history to be resent");

	teardown(&st, srv);
}

/*
 * An account whose throughput limit binds long before its context window
 * needs an absolute compaction threshold: a percentage of a million-token
 * window never fires when the practical ceiling is a tenth of that.
 */
static void
test_autocompact_absolute_cap(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	int i;

	st.loop = loop;
	st.context_size = 1000000;
	st.autocompact_tokens = 20000;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	/* 30k tokens used: nowhere near half the window, over the cap. */
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"ok\"}}],"
	    "\"usage\":{\"prompt_tokens\":29000,"
	    "\"completion_tokens\":1000,\"total_tokens\":30000}}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	CHECK(clm_agent_over_autocompact_threshold(st.agent),
	    "absolute cap triggers compaction below the window percentage");

	for (i = 0; i < 2; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	teardown(&st, srv);
}

/*
 * A rate limit is a pause, not a failure: the server says how long to wait,
 * so the turn waits and sends the same request again. Ending the turn there
 * is what made a busy account unusable.
 */
static void
test_rate_limit_retry(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.fast_timers = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply_status(srv, 429,
	    "{\"error\":{\"code\":\"rate_limit_exceeded\",\"message\":"
	    "\"Rate limit reached for gpt-5.6-luna on tokens per min (TPM): "
	    "Limit 200000, Used 181884, Requested 46658. Please try again in "
	    "0.05s.\"}}");
	canned_reply(srv, final_reply);

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "the turn survives a rate limit");
	CHECK(canned_request_count(srv) == 2,
	    "the same request is sent again after waiting");
	CHECK(strstr(st.assistant, "done") != NULL,
	    "the retried turn delivers its answer");

	teardown(&st, srv);
}

/*
 * The wait comes out of the server's own words, whatever unit it used, and
 * a message that says nothing usable still yields a bounded wait rather
 * than a dead turn.
 */
static void
test_rate_limit_delay_forms(uv_loop_t *loop)
{
	static const char *const bodies[] = {
	    "{\"error\":{\"message\":\"Rate limited. Please try again in "
	    "20ms.\"}}",
	    "{\"error\":{\"message\":\"Slow down, no advice here.\"}}",
	};
	size_t i;

	for (i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
		struct tstate st = {0};
		struct canned_server *srv = canned_start(loop);

		st.loop = loop;
		st.fast_timers = 1;
		CHECK(srv != NULL, "canned_start");
		canned_reply_status(srv, 429, bodies[i]);
		canned_reply(srv, final_reply);

		st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);

		CHECK(st.turn_status == 0, "rate limit waited out");
		CHECK(canned_request_count(srv) == 2, "request repeated");
		teardown(&st, srv);
	}
}

/*
 * The backoff between rate-limit retries. The server's suggestion is a floor
 * to beat, not an instruction: it says when this client's bucket refills,
 * which is wrong when several agents share one budget. Each attempt waits at
 * least twice as long as the last, up to a cap.
 */
static void
test_rate_limit_backoff_grows(void)
{
	const char *soon =
	    "{\"error\":{\"message\":\"Rate limit reached. Please try "
	    "again in 1.987s.\"}}";
	const char *nothing = "{\"error\":{\"message\":\"Slow down.\"}}";
	uint64_t prev;
	int i;

	CHECK(clm_rl_retry_delay_ms(soon, 0) >= 1987,
	    "the first wait honours a server suggestion longer than the floor");
	CHECK(clm_rl_retry_delay_ms(soon, 3) > clm_rl_retry_delay_ms(soon, 0),
	    "a later attempt waits longer than the first for the same advice");

	prev = 0;
	for (i = 0; i < 6; i++) {
		uint64_t d = clm_rl_retry_delay_ms(soon, i);

		CHECK(d > prev, "each attempt waits longer than the last");
		CHECK(d <= 60000, "no wait exceeds the cap");
		prev = d;
	}

	CHECK(clm_rl_retry_delay_ms(nothing, 0) > 0,
	    "advice-free rate limits still yield a wait");
	CHECK(clm_rl_retry_delay_ms(NULL, 12) <= 60000,
	    "growth saturates at the cap rather than overflowing");
	CHECK(clm_rl_retry_delay_ms(soon, -1) > 0,
	    "a nonsense attempt count is clamped, not shifted by");
}

/*
 * The Responses API streamed: the path a real session runs on. Covers the
 * pieces the non-streaming tests never reach -- the chain id and usage
 * arriving on response.completed, and a failure carrying the server's own
 * message rather than being called a content filter.
 */
static void
test_responses_stream(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	st.loop = loop;
	st.stream = 1;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"hi \"}\n\n"
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"there\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_s1\",\"status\":\"completed\","
	    "\"usage\":{\"input_tokens\":120,\"output_tokens\":7,"
	    "\"input_tokens_details\":{\"cached_tokens\":100}}}}\n\n"
	    "data: [DONE]\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);
	st.turn_done = 0;

	CHECK(st.turn_status == 0, "streamed responses turn ok");
	CHECK(strstr(st.assistant, "hi there") != NULL,
	    "streamed deltas assembled");
	CHECK(st.got_usage && st.usage.prompt_tokens == 120 &&
	        st.usage.cache_read_tokens == 100,
	    "streamed usage carries the cache split");

	/* The id from the completed event continues the next request. */
	canned_reply(srv,
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"resp_s2\",\"status\":\"completed\"}}\n\n"
	    "data: [DONE]\n\n");
	CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
	run_until_done(&st);
	st.turn_done = 0;
	req = canned_last_request(srv);
	CHECK(req != NULL &&
	        strstr(req, "\"previous_response_id\":\"resp_s1\"") != NULL,
	    "streamed chain continues from the completed response");

	/* A failed response is an error carrying the server's words. */
	canned_reply(srv,
	    "data: {\"type\":\"response.failed\",\"response\":"
	    "{\"id\":\"resp_s3\",\"status\":\"failed\",\"error\":"
	    "{\"code\":\"server_error\",\"message\":"
	    "\"upstream exploded\"}}}\n\n"
	    "data: [DONE]\n\n");
	CHECK(clm_agent_submit(st.agent, "boom") == 0, "submit failing turn");
	run_until_done(&st);

	CHECK(st.got_finish && st.finish != CLM_FINISH_CONTENT_FILTER,
	    "a streamed failure is not called a content filter");
	CHECK(strstr(clm_agent_get_last_error(st.agent), "upstream exploded") !=
	        NULL,
	    "a streamed failure keeps the server's message");

	teardown(&st, srv);
}

/*
 * (g2) Anthropic Messages API: request shape (auth headers, system pulled
 * out of messages[], max_tokens) and a non-streaming text reply translated
 * back from Anthropic's content-block response shape.
 */
static void
test_anthropic_text_reply(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	st.system_prompt = "SENTINEL_SYS_PROMPT";
	st.system_prompt_suffix = "SENTINEL_HOST_BLOCK";
	st.effort = "low";
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"text\",\"text\":\"hi there\"}],"
	    "\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":11,\"output_tokens\":4,"
	    "\"cache_read_input_tokens\":100,"
	    "\"cache_creation_input_tokens\":20}}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "anthropic text turn ok");
	CHECK(strstr(st.assistant, "hi there") != NULL,
	    "assistant text delivered");
	CHECK(st.got_finish && st.finish == CLM_FINISH_STOP,
	    "end_turn mapped to stop");
	/* Anthropic's input_tokens counts only the uncached tail; the cached
	 * prefix must be folded back in so prompt_tokens means the whole
	 * prompt (what the context gauge and autocompact threshold read). */
	CHECK(st.got_usage && st.usage.prompt_tokens == 131 &&
	        st.usage.completion_tokens == 4,
	    "anthropic usage translated");
	CHECK(st.usage.total_tokens == 135, "cached prefix in total tokens");
	CHECK(st.usage.cache_read_tokens == 100 &&
	        st.usage.cache_write_tokens == 20,
	    "cache token breakout reported");

	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "x-api-key: test") != NULL,
	    "x-api-key header sent");
	CHECK(req != NULL && strstr(req, "anthropic-version:") != NULL,
	    "anthropic-version header sent");
	CHECK(req != NULL && strstr(req, "Authorization:") == NULL,
	    "no bearer header for anthropic");
	CHECK(req != NULL && strstr(req, "x-anthropic-billing-header:") == NULL,
	    "no billing marker for an api key");
	CHECK(req != NULL && strstr(req, "\"system\":") != NULL,
	    "system sent as top-level field");
	CHECK(req != NULL && strstr(req, "SENTINEL_SYS_PROMPT") != NULL,
	    "system prompt text sent");
	/* Host facts ride at the end of the system prompt, ahead of the cache
	 * breakpoint, so they stay in the cached prefix. */
	CHECK(req != NULL && strstr(req, "SENTINEL_HOST_BLOCK") != NULL,
	    "system prompt suffix sent");
	CHECK(req != NULL && strstr(req, "\"max_tokens\":") != NULL,
	    "max_tokens sent");
	/* Effort is spelled differently per dialect; Anthropic nests it in
	 * output_config. */
	CHECK(req != NULL &&
	        strstr(req, "\"output_config\":{\"effort\":\"low\"}") != NULL,
	    "anthropic effort sent");
	/* Explicit cache breakpoints: one on the system block (covering the
	 * tools + system prefix) and one at the end of the history. */
	CHECK(req != NULL &&
	        strstr(req, "\"system\":[{\"type\":\"text\"") != NULL,
	    "system sent as a text block array");
	CHECK(req != NULL &&
	        strstr(req,
	            "\"cache_control\":{\"type\":\"ephemeral\"}}],"
	            "\"messages\"") != NULL,
	    "system block carries a cache breakpoint");
	CHECK(req != NULL &&
	        strstr(req,
	            "\"content\":[{\"type\":\"text\",\"text\":\"hello\","
	            "\"cache_control\":{\"type\":\"ephemeral\"}}]") != NULL,
	    "history breakpoint on last message");
	CHECK(req != NULL && strstr(req, "\"role\":\"system\"") == NULL,
	    "no system role left in messages[]");

	teardown(&st, srv);
}

/* (g2a) A Claude subscription OAuth token (sk-ant-oat...) must select the
 * Bearer + anthropic-beta auth scheme instead of x-api-key, while keeping
 * the anthropic-version header the server also requires. */
static void
test_anthropic_oauth_reply(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	st.api_key = "sk-ant-oat01-testtoken";
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"text\",\"text\":\"hi there\"}],"
	    "\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":11,\"output_tokens\":4}}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "anthropic oauth turn ok");
	CHECK(strstr(st.assistant, "hi there") != NULL,
	    "assistant text delivered");

	req = canned_last_request(srv);
	CHECK(req != NULL &&
	        strstr(req, "Authorization: Bearer sk-ant-oat01-testtoken") !=
	            NULL,
	    "oauth token sent as Bearer");
	CHECK(req != NULL &&
	        strstr(req, "anthropic-beta: oauth-2025-04-20") != NULL,
	    "oauth beta header sent");
	CHECK(req != NULL && strstr(req, "anthropic-version:") != NULL,
	    "anthropic-version header sent");
	CHECK(req != NULL && strstr(req, "x-api-key:") == NULL,
	    "no x-api-key header for oauth token");
	CHECK(req != NULL &&
	        strstr(req,
	            "User-Agent: claude-cli/2.1.296 (external, sdk-cli)") !=
	            NULL,
	    "oauth UA masquerades as claude-cli");
	CHECK(req != NULL && strstr(req, "User-Agent: clm/") == NULL,
	    "oauth UA is not the clm default");
	CHECK(req != NULL &&
	        strstr(req, "x-anthropic-billing-header: cc_version=") != NULL,
	    "oauth billing marker prepended to system");
	CHECK(req != NULL &&
	        strstr(req, "\"type\":\"text\",\"text\":\"hello\"") != NULL,
	    "history still present after the system marker");

	teardown(&st, srv);
}

/* (g3) Anthropic tool_use in a non-streaming reply, then a tool_result fed
 * back on the next turn. */
static void
test_anthropic_tool_call(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	const char *req;

	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_1\","
	    "\"name\":\"echo_hello\",\"input\":{}}],"
	    "\"stop_reason\":\"tool_use\","
	    "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}");
	canned_reply(srv,
	    "{\"id\":\"msg_2\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"text\",\"text\":\"done\"}],"
	    "\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":8,\"output_tokens\":2}}");

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "echo_hello";
	def.description = "echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "anthropic tool turn ok");
	CHECK(st.tool_results == 1, "one tool result");
	CHECK(st.last_outcome == CLM_TOOL_OK, "tool outcome ok");
	CHECK(strstr(st.assistant, "done") != NULL, "final answer delivered");
	CHECK(canned_request_count(srv) == 2, "two requests");

	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "\"tool_result\"") != NULL,
	    "tool result sent as tool_result block");
	CHECK(req != NULL && strstr(req, "\"tool_use_id\":\"toolu_1\"") != NULL,
	    "tool_use_id round-tripped");

	teardown(&st, srv);
}

/* Queue a message while the tool runs, like a background job notice. */
static void
notify_hello(struct clm_tool_invocation *inv, void *user)
{
	(void)clm_agent_notify(user, "steer");
	clm_tool_complete(inv, "hello");
}

/* A cancel from the streamed-text callback, with more of the stream in the
 * same buffer, ends the turn at once and shows no more text. */
static void
test_cancel_from_text_cb(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv,
	    "data: {\"choices\":[{\"index\":0,\"delta\":"
	    "{\"content\":\"one \"}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":"
	    "{\"content\":\"two \"}}]}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":"
	    "{\"content\":\"three\"},\"finish_reason\":\"stop\"}]}\n\n"
	    "data: [DONE]\n\n");
	canned_reply(srv,
	    "data: {\"choices\":[{\"index\":0,\"delta\":"
	    "{\"content\":\"after\"},\"finish_reason\":\"stop\"}]}\n\n"
	    "data: [DONE]\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	st.cancel_on_text = 1;
	CHECK(clm_agent_submit(st.agent, "count") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == -ECANCELED, "text cancel: turn is cancelled");
	CHECK(strcmp(st.assistant, "one ") == 0,
	    "text cancel: no text after the cancel");

	/* The agent still works, and the loop runs on without the old
	 * stream. */
	st.turn_done = 0;
	st.asst_len = 0;
	st.assistant[0] = '\0';
	CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
	run_until_done(&st);
	CHECK(st.turn_status == 0 && strcmp(st.assistant, "after") == 0,
	    "text cancel: the next turn runs");

	teardown(&st, srv);
}

/* Queue two messages while the tool runs. */
static void
notify_two(struct clm_tool_invocation *inv, void *user)
{
	(void)clm_agent_notify(user, "one");
	(void)clm_agent_notify(user, "two");
	clm_tool_complete(inv, "hello");
}

/* True if the request's last two messages are user messages "a" and "b". */
static bool
ends_with_users(const char *req, const char *a, const char *b)
{
	cJSON *body = request_json(req);
	cJSON *msgs = cJSON_GetObjectItemCaseSensitive(body, "messages");
	int n = cJSON_GetArraySize(msgs);
	const char *want[2] = {a, b};
	bool ok = n >= 2;

	for (int i = 0; ok && i < 2; i++) {
		cJSON *m = cJSON_GetArrayItem(msgs, n - 2 + i);

		ok = strcmp(cJSON_GetStringValue(
		                cJSON_GetObjectItemCaseSensitive(m, "role")),
		         "user") == 0 &&
		    strcmp(cJSON_GetStringValue(
		               cJSON_GetObjectItemCaseSensitive(m, "content")),
		        want[i]) == 0;
	}
	cJSON_Delete(body);
	return ok;
}

/* Each queued message is a user message of its own, both mid-turn and when
 * the turn ends first; the late ones start only one follow-up turn. */
static void
test_notify_separate(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	static const char done[] =
	    "{\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"done\"}}]}";

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv,
	    "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"index\":0,"
	    "\"message\":{\"role\":\"assistant\",\"content\":\"\","
	    "\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\","
	    "\"function\":{\"name\":\"notify_two\",\"arguments\":\"{}\"}"
	    "}]}}]}");
	canned_reply(srv, done);
	canned_reply(srv, done);
	canned_reply(srv, done);

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "notify_two";
	def.description = "notify twice";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = notify_two;
	def.user = st.agent;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	CHECK(canned_request_count(srv) == 2, "mid-turn: two requests");
	CHECK(ends_with_users(canned_last_request(srv), "one", "two"),
	    "mid-turn: each message is a user message of its own");

	/* Queued while the last request is out: the turn lands first. */
	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
	CHECK(clm_agent_notify(st.agent, "three") == 0, "notify three");
	CHECK(clm_agent_notify(st.agent, "four") == 0, "notify four");
	run_until_done(&st);
	st.turn_done = 0;
	if (clm_agent_get_state(st.agent) == CLM_STATE_THINKING)
		run_until_done(&st);
	CHECK(canned_request_count(srv) == 4, "turn end: one follow-up turn");
	CHECK(ends_with_users(canned_last_request(srv), "three", "four"),
	    "turn end: each message is a user message of its own");

	teardown(&st, srv);
}

/* A cancel from on_usage, after a reply with a tool call has arrived and
 * before the call runs, ends the turn: the tool does not run. */
static void
test_cancel_from_usage_cb(uv_loop_t *loop)
{
	for (int stream = 0; stream < 2; stream++) {
		struct tstate st = {0};
		struct canned_server *srv;
		struct clm_tool_def def = {0};

		st.loop = loop;
		st.stream = stream;
		srv = canned_start(loop);
		CHECK(srv != NULL, "canned_start");
		if (stream)
			canned_reply(srv,
			    "data: {\"choices\":[{\"index\":0,\"delta\":"
			    "{\"tool_calls\":[{\"index\":0,\"id\":\"c1\","
			    "\"type\":\"function\",\"function\":{\"name\":"
			    "\"echo_hello\",\"arguments\":\"{}\"}}]},"
			    "\"finish_reason\":\"tool_calls\"}]}\n\n"
			    "data: "
			    "{\"choices\":[],\"usage\":{\"prompt_tokens\":"
			    "5,\"completion_tokens\":2,\"total_tokens\":7}}\n\n"
			    "data: [DONE]\n\n");
		else
			canned_reply(srv,
			    "{\"choices\":[{\"finish_reason\":\"tool_calls\","
			    "\"index\":0,\"message\":{\"role\":\"assistant\","
			    "\"content\":\"\",\"tool_calls\":[{\"id\":\"c1\","
			    "\"type\":\"function\",\"function\":{\"name\":"
			    "\"echo_hello\",\"arguments\":\"{}\"}}]}}],"
			    "\"usage\":{\"prompt_tokens\":5,"
			    "\"completion_tokens\":2,\"total_tokens\":7}}");
		canned_reply(srv, final_reply);
		canned_reply(srv, final_reply);

		st.agent = make_agent(&st, canned_port(srv));
		def.name = "echo_hello";
		def.description = "echo hello";
		def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
		def.invoke = echo_hello;
		CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

		st.cancel_on_usage = 1;
		CHECK(
		    clm_agent_submit(st.agent, "use the tool") == 0, "submit");
		run_until_done(&st);
		CHECK(st.got_usage, "usage cancel: on_usage ran");
		CHECK(st.cancel_rc == 0, "usage cancel: cancel accepted");
		CHECK(st.turn_status == -ECANCELED,
		    "usage cancel: turn is cancelled");
		CHECK(
		    st.tool_results == 0, "usage cancel: the tool did not run");
		CHECK(canned_request_count(srv) == 1,
		    "usage cancel: no request after the cancel");

		st.turn_done = 0;
		CHECK(clm_agent_submit(st.agent, "again") == 0, "submit again");
		run_until_done(&st);
		CHECK(st.turn_status == 0, "usage cancel: the next turn runs");

		teardown(&st, srv);
	}
}

/* max_tokens goes out under each provider's name, extra keys are added,
 * and a key clm set keeps clm's value. */
static void
test_request_opts(uv_loop_t *loop)
{
	static const struct {
		enum clm_provider provider;
		const char *key;
		const char *reply;
	} cases[] = {
	    {CLM_PROVIDER_OPENAI, "max_completion_tokens", NULL},
	    {CLM_PROVIDER_OLLAMA, "max_tokens", NULL},
	    {CLM_PROVIDER_OPENAI_RESPONSES, "max_output_tokens",
	        "{\"id\":\"r1\",\"status\":\"completed\",\"output\":[{\"type\":"
	        "\"message\",\"role\":\"assistant\",\"content\":[{\"type\":"
	        "\"output_text\",\"text\":\"done\"}]}]}"},
	    {CLM_PROVIDER_ANTHROPIC, "max_tokens",
	        "{\"id\":\"m1\",\"type\":\"message\",\"role\":\"assistant\","
	        "\"content\":[{\"type\":\"text\",\"text\":\"done\"}],"
	        "\"stop_reason\":\"end_turn\"}"},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct tstate st = {0};
		struct canned_server *srv;
		cJSON *body;

		st.loop = loop;
		st.provider = cases[i].provider;
		srv = canned_start(loop);
		CHECK(srv != NULL, "canned_start");
		canned_reply(
		    srv, cases[i].reply != NULL ? cases[i].reply : final_reply);
		st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_set_max_tokens(st.agent, 77) == 0,
		    "request opts: set max_tokens");
		CHECK(
		    clm_agent_set_request_extra(st.agent,
		        "{\"temperature\":0.25,\"seed\":7,\"model\":\"x\"}") ==
		        0,
		    "request opts: set extra");
		CHECK(clm_agent_set_request_extra(st.agent, "[1]") == -EINVAL,
		    "request opts: an array is refused");
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);

		body = request_json(canned_last_request(srv));
		CHECK(
		    (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(
		        body, cases[i].key)) == 77,
		    "request opts: max_tokens under the provider's name");
		CHECK(
		    (int)(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(
		              body, "temperature")) *
		        100) == 25 &&
		        (int)cJSON_GetNumberValue(
		            cJSON_GetObjectItemCaseSensitive(body, "seed")) ==
		            7,
		    "request opts: extra keys are added");
		CHECK(
		    strcmp(cJSON_GetStringValue(
		               cJSON_GetObjectItemCaseSensitive(body, "model")),
		        "x") != 0,
		    "request opts: clm's model stays");
		cJSON_Delete(body);
		teardown(&st, srv);
	}
}

/* (g3e) Anthropic: a message queued during a tool rides after the
 * tool_result blocks, and an empty reply leaves an assistant turn in history so
 * the next prompt is a turn of its own. */
static void
test_anthropic_empty_after_tool(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	cJSON *body, *msgs, *m, *blocks, *trc;
	char *s;
	int n;

	st.loop = loop;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "{\"id\":\"msg_1\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_1\","
	    "\"name\":\"notify_hello\",\"input\":{}}],"
	    "\"stop_reason\":\"tool_use\","
	    "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}");
	canned_reply(srv,
	    "{\"id\":\"msg_2\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[],\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":8,\"output_tokens\":1}}");
	canned_reply(srv,
	    "{\"id\":\"msg_3\",\"type\":\"message\",\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"text\",\"text\":\"done\"}],"
	    "\"stop_reason\":\"end_turn\","
	    "\"usage\":{\"input_tokens\":9,\"output_tokens\":2}}");

	st.agent = make_agent(&st, canned_port(srv));
	def.name = "notify_hello";
	def.description = "notify and echo hello";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = notify_hello;
	def.user = st.agent;
	CHECK(clm_tool_add(st.agent, &def) == 0, "clm_tool_add");

	CHECK(clm_agent_submit(st.agent, "use the tool") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "empty reply: turn ok");
	CHECK(st.finish == CLM_FINISH_EMPTY, "empty reply: finish is empty");

	body = request_json(canned_last_request(srv));
	msgs = cJSON_GetObjectItemCaseSensitive(body, "messages");
	m = cJSON_GetArrayItem(msgs, cJSON_GetArraySize(msgs) - 1);
	blocks = cJSON_GetObjectItemCaseSensitive(m, "content");
	n = cJSON_GetArraySize(blocks);
	trc = cJSON_GetObjectItemCaseSensitive(
	    cJSON_GetArrayItem(blocks, 0), "content");
	CHECK(n == 2, "queued: tool_result, then the message");
	CHECK(cJSON_IsString(trc) && strcmp(trc->valuestring, "hello") == 0,
	    "queued: tool output stays alone inside the tool_result");
	CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
	                 cJSON_GetArrayItem(blocks, 1), "text")),
	          "steer") == 0,
	    "queued: message is a text block of the user turn");
	cJSON_Delete(body);

	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "continue") == 0, "submit continue");
	run_until_done(&st);
	CHECK(
	    strstr(st.assistant, "done") != NULL, "continue: answer delivered");

	body = request_json(canned_last_request(srv));
	msgs = cJSON_GetObjectItemCaseSensitive(body, "messages");
	n = cJSON_GetArraySize(msgs);
	m = cJSON_GetArrayItem(msgs, n - 2);
	s = cJSON_PrintUnformatted(m);
	CHECK(strcmp(cJSON_GetStringValue(
	                 cJSON_GetObjectItemCaseSensitive(m, "role")),
	          "assistant") == 0 &&
	        strstr(s, "[empty response]") != NULL,
	    "continue: placeholder assistant turn before the prompt");
	free(s);
	s = cJSON_PrintUnformatted(cJSON_GetArrayItem(msgs, n - 1));
	CHECK(strstr(s, "continue") != NULL && strstr(s, "tool_result") == NULL,
	    "continue: prompt is a user turn of its own");
	free(s);
	cJSON_Delete(body);

	teardown(&st, srv);
}

/*
 * Anthropic streaming of a tool call: content_block_start names the tool,
 * input_json_delta events carry its input in pieces, and a thinking_delta
 * reaches on_reasoning. The pieces join into one call that runs.
 */
static void
test_anthropic_stream_tool(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	char dir[TEST_TMPL_MAX];
	test_tmpl(dir, sizeof(dir), "clm_test_XXXXXX");
	char body[2048];
	const char *req;
	size_t len;

	CHECK(mkdtemp(dir) != NULL, "mkdtemp");
	touch_in(dir, "only.txt");
	st.loop = loop;
	st.stream = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	if (srv == NULL)
		return;

	(void)snprintf(body, sizeof(body),
	    "event: message_start\n"
	    "data: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\","
	    "\"usage\":{\"input_tokens\":9}}}\n\n"
	    "event: content_block_start\n"
	    "data: {\"type\":\"content_block_start\",\"index\":0,"
	    "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n"
	    "event: content_block_delta\n"
	    "data: {\"type\":\"content_block_delta\",\"index\":0,"
	    "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"look\"}}\n\n"
	    "event: content_block_start\n"
	    "data: {\"type\":\"content_block_start\",\"index\":1,"
	    "\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\","
	    "\"name\":\"list_dir\",\"input\":{}}}\n\n"
	    "event: content_block_delta\n"
	    "data: {\"type\":\"content_block_delta\",\"index\":1,"
	    "\"delta\":{\"type\":\"input_json_delta\","
	    "\"partial_json\":\"{\\\"pa\"}}\n\n"
	    "event: content_block_delta\n"
	    "data: {\"type\":\"content_block_delta\",\"index\":1,"
	    "\"delta\":{\"type\":\"input_json_delta\","
	    "\"partial_json\":\"th\\\":\\\"%s\\\"}\"}}\n\n"
	    "event: content_block_stop\n"
	    "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
	    "event: message_delta\n"
	    "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
	    "\"tool_use\"},\"usage\":{\"output_tokens\":5}}\n\n"
	    "event: message_stop\n"
	    "data: {\"type\":\"message_stop\"}\n\n",
	    dir);
	canned_reply(srv, body);
	canned_reply(srv,
	    "event: content_block_delta\n"
	    "data: {\"type\":\"content_block_delta\",\"index\":0,"
	    "\"delta\":{\"type\":\"text_delta\",\"text\":\"done\"}}\n\n"
	    "event: message_delta\n"
	    "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
	    "\"end_turn\"},\"usage\":{\"output_tokens\":1}}\n\n"
	    "event: message_stop\n"
	    "data: {\"type\":\"message_stop\"}\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "list it") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "stream tool: turn ok");
	CHECK(strstr(st.reasoning, "look") != NULL,
	    "stream tool: thinking_delta reaches on_reasoning");
	CHECK(!history_has_reasoning(st.agent),
	    "stream tool: the thinking summary is not kept in history");
	CHECK(st.tool_results == 1 && st.last_outcome == CLM_TOOL_OK &&
	        strcmp(st.tool_content, "only.txt\n") == 0,
	    "stream tool: the input pieces join into one call");
	req = canned_request(srv, 1, &len);
	CHECK(req != NULL && strstr(req, "\"tool_use_id\":\"tu_1\"") != NULL,
	    "stream tool: the result goes back under the call's id");
	CHECK(strstr(st.assistant, "done") != NULL, "stream tool: final text");

	teardown(&st, srv);
	(void)snprintf(body, sizeof(body), "%s/only.txt", dir);
	(void)unlink(body);
	(void)rmdir(dir);
}

/* (g4) Anthropic streaming: text deltas and message_delta usage. */
static void
test_anthropic_stream(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.stream = 1;
	st.provider = CLM_PROVIDER_ANTHROPIC;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");

	canned_reply(srv,
	    "event: message_start\n"
	    "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\","
	    "\"usage\":{\"input_tokens\":9,\"cache_read_input_tokens\":50,"
	    "\"cache_creation_input_tokens\":0}}}\n\n"
	    "event: content_block_start\n"
	    "data: {\"type\":\"content_block_start\",\"index\":0,"
	    "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
	    "event: content_block_delta\n"
	    "data: {\"type\":\"content_block_delta\",\"index\":0,"
	    "\"delta\":{\"type\":\"text_delta\",\"text\":\"hi \"}}\n\n"
	    "event: content_block_delta\n"
	    "data: {\"type\":\"content_block_delta\",\"index\":0,"
	    "\"delta\":{\"type\":\"text_delta\",\"text\":\"there\"}}\n\n"
	    "event: content_block_stop\n"
	    "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
	    "event: message_delta\n"
	    "data: "
	    "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_"
	    "turn\"},"
	    "\"usage\":{\"output_tokens\":3}}\n\n"
	    "event: message_stop\n"
	    "data: {\"type\":\"message_stop\"}\n\n");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "anthropic stream ok");
	CHECK(strstr(st.assistant, "hi there") != NULL,
	    "streamed deltas assembled");
	CHECK(st.got_finish && st.finish == CLM_FINISH_STOP,
	    "end_turn mapped to stop");
	CHECK(st.got_usage && st.usage.prompt_tokens == 59 &&
	        st.usage.completion_tokens == 3,
	    "input/output tokens combined");
	CHECK(st.usage.cache_read_tokens == 50 &&
	        st.usage.cache_write_tokens == 0,
	    "streamed cache token breakout");

	teardown(&st, srv);
}

/*
 * (h) After a turn ends in the error state (here: a dead endpoint), the agent
 * must accept a new prompt rather than rejecting it as "turn already in
 * progress". This regresses a bug where a cancelled/errored turn left the
 * agent stuck: every later submit returned -EBUSY until restart.
 */
static void
test_recover_after_error(uv_loop_t *loop)
{
	struct tstate st = {0};

	st.loop = loop;
	/* Port 1 has nothing listening, so the turn fails to connect. */
	st.agent = make_agent(&st, 1);

	CHECK(
	    clm_agent_submit(st.agent, "first") == 0, "first submit accepted");
	run_until_done(&st);
	CHECK(st.turn_status != 0, "first turn errored (no server)");
	CHECK(clm_agent_get_state(st.agent) == CLM_STATE_ERROR,
	    "left in error state");

	/* The real assertion: a second prompt is not wedged by the error. */
	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "second") == 0,
	    "second submit accepted after error (not -EBUSY)");
	run_until_done(&st);

	clm_agent_free(st.agent);
	clm_host_uv_free(st.host);
	uv_run(loop, UV_RUN_DEFAULT); /* drain pending closes */
}

/*
 * (h2) Same bug as (h) above, but for clm_agent_set_provider instead of
 * clm_agent_submit: a turn that ends in CLM_STATE_ERROR must not
 * permanently lock out reconfiguring the agent. Concretely, this is what
 * let a TUI user get stuck after e.g. switching to a model their plan
 * doesn't allow -- the turn 403's into CLM_STATE_ERROR, and every
 * subsequent /model or /provider (both call clm_agent_set_provider) then
 * failed with -EBUSY forever, with no way to switch to a working model
 * short of restarting.
 */
static void
test_set_provider_after_error(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct clm_cfg cfg = {0};

	st.loop = loop;
	/* Port 1 has nothing listening, so the turn fails to connect. */
	st.agent = make_agent(&st, 1);

	CHECK(clm_agent_submit(st.agent, "first") == 0, "submit accepted");
	run_until_done(&st);
	CHECK(st.turn_status != 0, "turn errored (no server)");
	CHECK(clm_agent_get_state(st.agent) == CLM_STATE_ERROR,
	    "left in error state");

	/* The real assertion: reconfiguring is not wedged by the error. */
	cfg.base_url = "http://127.0.0.1:1/v1/chat/completions";
	cfg.model = "some-other-model";
	CHECK(clm_agent_set_provider(st.agent, &cfg) == 0,
	    "set_provider accepted after error (not -EBUSY)");

	clm_agent_free(st.agent);
	clm_host_uv_free(st.host);
	uv_run(loop, UV_RUN_DEFAULT); /* drain pending closes */
}

/*
 * (i) clm_parse_props: derive the per-conversation context budget from a
 * llama.cpp /props body, divide across slots, and reject non-llama.cpp or
 * malformed bodies. Pure function, no server needed.
 */
static void
test_parse_props(void)
{
	int64_t ctx = 0;

	/* Single slot: ctx is the full n_ctx. */
	ctx = 0;
	CHECK(clm_parse_props(
	          "{\"build_info\":\"b1\",\"total_slots\":1,"
	          "\"default_generation_settings\":{\"n_ctx\":262144}}",
	          &ctx) == 0,
	    "props: parses n_ctx");
	CHECK(ctx == 262144, "props: single-slot ctx is full n_ctx");

	/* Multiple slots: context is shared, so the budget is divided. */
	ctx = 0;
	CHECK(clm_parse_props(
	          "{\"build_info\":\"b1\",\"total_slots\":4,"
	          "\"default_generation_settings\":{\"n_ctx\":262144}}",
	          &ctx) == 0,
	    "props: parses with slots");
	CHECK(ctx == 65536, "props: ctx divided across slots");

	/* No build_info => not llama.cpp => rejected. */
	ctx = -1;
	CHECK(clm_parse_props(
	          "{\"default_generation_settings\":{\"n_ctx\":262144}}",
	          &ctx) < 0,
	    "props: no build_info rejected");
	CHECK(ctx == -1, "props: ctx untouched on reject");

	/* Missing n_ctx and outright garbage are rejected. */
	CHECK(clm_parse_props("{\"build_info\":\"b1\"}", &ctx) < 0,
	    "props: missing n_ctx rejected");
	CHECK(clm_parse_props("not json", &ctx) < 0, "props: garbage rejected");
	CHECK(clm_parse_props(NULL, &ctx) < 0, "props: NULL rejected");
}

/*
 * (i2) clm_parse_models_list: extract ids from an OpenAI-compatible GET
 * /v1/models body, in order, skipping malformed entries; reject garbage.
 * Pure function, no server needed.
 */
static void
test_parse_models_list(void)
{
	char **ids;

	ids = clm_parse_models_list(
	    "{\"object\":\"list\",\"data\":["
	    "{\"id\":\"auto\",\"object\":\"model\"},"
	    "{\"id\":\"kimi-k2.6\",\"object\":\"model\"}]}");
	CHECK(ids != NULL, "models_list: parses a two-entry catalog");
	if (ids != NULL) {
		CHECK(strcmp(ids[0], "auto") == 0,
		    "models_list: first id in order");
		CHECK(strcmp(ids[1], "kimi-k2.6") == 0,
		    "models_list: second id in order");
		CHECK(ids[2] == NULL, "models_list: NULL-terminated");
		clm_free_models_list(ids);
	}

	/* An entry missing "id" (or with a non-string id) is skipped, not
	 * fatal to the rest of the list. */
	ids = clm_parse_models_list(
	    "{\"data\":[{\"object\":\"model\"},{\"id\":\"ok\"},{\"id\":123}]}");
	CHECK(ids != NULL, "models_list: malformed entries skipped, not fatal");
	if (ids != NULL) {
		CHECK(strcmp(ids[0], "ok") == 0,
		    "models_list: only the valid entry kept");
		CHECK(ids[1] == NULL,
		    "models_list: skipped entries don't appear");
		clm_free_models_list(ids);
	}

	/* Wrong shape, garbage, empty, and NULL are all rejected. */
	CHECK(clm_parse_models_list("{\"data\":[]}") == NULL,
	    "models_list: empty data array rejected");
	CHECK(clm_parse_models_list("{\"object\":\"list\"}") == NULL,
	    "models_list: missing data field rejected");
	CHECK(clm_parse_models_list("{\"data\":\"not-an-array\"}") == NULL,
	    "models_list: non-array data rejected");
	CHECK(clm_parse_models_list("not json") == NULL,
	    "models_list: garbage rejected");
	CHECK(
	    clm_parse_models_list(NULL) == NULL, "models_list: NULL rejected");
}

/*
 * (i3) clm_parse_models_ctx_for: pull one model's window out of a catalogue
 * listing, preferring the routed endpoint's window over the nominal one.
 */
static void
test_parse_models_ctx_for(void)
{
	static const char catalog[] =
	    "{\"data\":["
	    "{\"id\":\"a\",\"context_length\":8192},"
	    "{\"id\":\"b\",\"context_length\":1048576,"
	    "\"top_provider\":{\"context_length\":524288}},"
	    "{\"id\":\"c\"}]}";
	int64_t ctx = 0;

	CHECK(clm_parse_models_ctx_for(catalog, "a", &ctx) == 0 && ctx == 8192,
	    "models_ctx: nominal window when there is no top_provider");
	ctx = 0;
	CHECK(
	    clm_parse_models_ctx_for(catalog, "b", &ctx) == 0 && ctx == 524288,
	    "models_ctx: top_provider window wins over the nominal one");
	CHECK(clm_parse_models_ctx_for(catalog, "c", &ctx) < 0,
	    "models_ctx: entry without a window rejected");
	CHECK(clm_parse_models_ctx_for(catalog, "missing", &ctx) < 0,
	    "models_ctx: unknown model rejected");
	CHECK(clm_parse_models_ctx_for("{\"data\":[]}", "a", &ctx) < 0,
	    "models_ctx: empty catalog rejected");
	CHECK(clm_parse_models_ctx_for("not json", "a", &ctx) < 0,
	    "models_ctx: garbage rejected");
	CHECK(clm_parse_models_ctx_for(NULL, "a", &ctx) < 0,
	    "models_ctx: NULL body rejected");
	CHECK(clm_parse_models_ctx_for("{\"data\":[]}", NULL, &ctx) < 0,
	    "models_ctx: NULL model rejected");
}

/*
 * (i4) clm_parse_model_ctx: a model document reports its window as
 * max_input_tokens or context_length, bare or inside a "data" envelope.
 */
static void
test_parse_model_ctx(void)
{
	int64_t ctx = 0;

	CHECK(clm_parse_model_ctx("{\"max_input_tokens\":200000}", &ctx) == 0 &&
	        ctx == 200000,
	    "model_ctx: bare max_input_tokens");
	ctx = 0;
	CHECK(clm_parse_model_ctx("{\"context_length\":65536}", &ctx) == 0 &&
	        ctx == 65536,
	    "model_ctx: bare context_length");
	ctx = 0;
	CHECK(clm_parse_model_ctx(
	          "{\"data\":{\"id\":\"m\",\"context_length\":131072}}",
	          &ctx) == 0 &&
	        ctx == 131072,
	    "model_ctx: window inside a data envelope");
	CHECK(clm_parse_model_ctx("{\"context_length\":0}", &ctx) < 0,
	    "model_ctx: zero window rejected");
	CHECK(clm_parse_model_ctx("{\"id\":\"m\"}", &ctx) < 0,
	    "model_ctx: document without a window rejected");
	CHECK(clm_parse_model_ctx("not json", &ctx) < 0,
	    "model_ctx: garbage rejected");
	CHECK(clm_parse_model_ctx(NULL, &ctx) < 0, "model_ctx: NULL rejected");
}

/*
 * (i5) clm_clean_text: nroff overstrike collapses like col(1), escape
 * sequences and stray control bytes go away, text is left alone.
 */
static void
test_parse_vision(void)
{
	CHECK(clm_parse_props_vision("{\"modalities\":{\"vision\":true}}") == 1,
	    "vision: llama.cpp props true");
	CHECK(
	    clm_parse_props_vision("{\"modalities\":{\"vision\":false}}") == -1,
	    "vision: llama.cpp props false");
	CHECK(clm_parse_props_vision("{\"build_info\":\"x\"}") == 0,
	    "vision: props without modalities is unknown");
	CHECK(clm_parse_models_vision_for(
	          "{\"data\":[{\"id\":\"a\",\"capabilities\":[\"completion\"]},"
	          "{\"id\":\"g\",\"capabilities\":[\"completion\","
	          "\"multimodal\"]}]}",
	          "g") == 1,
	    "vision: lgml multimodal capability");
	CHECK(
	    clm_parse_models_vision_for(
	        "{\"data\":[{\"id\":\"a\",\"capabilities\":[\"completion\"]}]}",
	        "a") == -1,
	    "vision: capabilities without vision");
	CHECK(clm_parse_models_vision_for(
	          "{\"data\":[{\"id\":\"gpt\",\"owned_by\":\"system\"}]}",
	          "gpt") == 0,
	    "vision: no capabilities list is unknown");
	CHECK(clm_parse_model_vision(
	          "{\"id\":\"g\",\"capabilities\":[\"vision\"]}") == 1,
	    "vision: model document");

	static const char orouter[] =
	    "{\"data\":[{\"id\":\"q/omni\",\"architecture\":"
	    "{\"input_modalities\":[\"text\",\"image\",\"audio\"]}},"
	    "{\"id\":\"d/text\",\"architecture\":"
	    "{\"input_modalities\":[\"text\"]}}]}";

	CHECK(clm_parse_models_vision_for(orouter, "q/omni") == 1 &&
	        clm_parse_models_audio_for(orouter, "q/omni") == 1,
	    "input_modalities: omni model takes images and audio");
	CHECK(clm_parse_models_vision_for(orouter, "d/text") == -1 &&
	        clm_parse_models_audio_for(orouter, "d/text") == -1,
	    "input_modalities: text model takes neither");
	CHECK(clm_parse_models_audio_for(orouter, "missing") == 0,
	    "input_modalities: unlisted model is unknown");

	static const char flat[] =
	    "{\"data\":[{\"id\":\"mercury-3\","
	    "\"input_modalities\":[\"text\"]},"
	    "{\"id\":\"see\",\"input_modalities\":[\"text\",\"image\"]}]}";

	CHECK(clm_parse_models_vision_for(flat, "mercury-3") == -1,
	    "input_modalities: on the entry, a text model takes no images");
	CHECK(clm_parse_models_vision_for(flat, "see") == 1,
	    "input_modalities: on the entry, an image model takes images");
	CHECK(clm_parse_model_vision(
	          "{\"id\":\"claude\",\"capabilities\":"
	          "{\"image_input\":{\"supported\":true}}}") == 1,
	    "vision: anthropic image_input supported");
	CHECK(clm_parse_model_vision(
	          "{\"id\":\"c\",\"capabilities\":"
	          "{\"image_input\":{\"supported\":false}}}") == -1,
	    "vision: anthropic image_input unsupported");
	CHECK(clm_parse_props_audio("{\"modalities\":{\"audio\":true}}") == 1,
	    "audio: llama.cpp props true");
	CHECK(clm_parse_model_audio("{\"id\":\"g\",\"capabilities\":"
	                            "[\"completion\",\"audio\"]}") == 1,
	    "audio: capability in a model document");
	CHECK(clm_parse_model_audio("{\"id\":\"g\",\"capabilities\":"
	                            "[\"multimodal\"]}") == -1,
	    "audio: multimodal alone means images");
}

/* An unreachable server: the failed probe releases the waiting turn at
 * once, not after CLM_CAPS_WAIT_MS. Port 1 refuses the connection. */
static void
test_caps_wait_offline(uv_loop_t *loop)
{
	struct tstate st = {0};
	uint64_t t0;

	st.loop = loop;
	st.agent = make_agent(&st, 1);
	CHECK(clm_agent_check_connection(st.agent) == 0, "offline: probe");
	t0 = uv_hrtime();
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);
	CHECK(st.turn_status != 0 && uv_hrtime() - t0 < 1000000000ull,
	    "offline: the turn fails without waiting out the probe timer");
	clm_agent_free(st.agent);
	clm_host_uv_free(st.host);
	uv_run(st.loop, UV_RUN_DEFAULT);
}

/* A probe that never answers: the turn goes when the wait timer fires, and
 * the fired timer is released (LeakSanitizer checks). */
static void
test_caps_wait_timeout(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.fast_timers = 1;
	st.context_size = 32768;
	srv = canned_start(loop);
	/* Replies go in the order they are sent: the paused probe's last. */
	canned_pause_next(srv);
	canned_reply(srv, final_reply);
	canned_reply(srv, "{\"data\":[]}");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_check_connection(st.agent) == 0, "caps timeout: probe");
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "caps timeout: submit");
	run_until_done(&st);
	CHECK(st.turn_status == 0, "caps timeout: the turn goes without it");
	canned_resume(srv);
	teardown(&st, srv);
}

/* A catalogue without the model falls through to /props, which must name
 * the model: a server with many models answers for its default one. */
static void
test_props_names_model(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	st.loop = loop;
	srv = canned_start(loop);
	canned_reply(srv, "{\"data\":[]}");
	canned_reply(srv,
	    "{\"build_info\":\"b1\",\"default_generation_settings\":"
	    "{\"n_ctx\":262144},\"total_slots\":1}");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_check_connection(st.agent) == 0, "props model: probe");
	for (int i = 0; i < 1000 &&
	    (canned_request_count(srv) < 2 || !LIST_EMPTY(&st.agent->probes));
	    i++)
		uv_run(loop, UV_RUN_ONCE);
	req = canned_request(srv, 1, NULL);
	CHECK(req != NULL &&
	        strncmp(req, "GET /props?model=test-model ", 28) == 0,
	    "props model: the probe names the model");
	CHECK(clm_agent_get_ctx_max(st.agent) == 262144,
	    "props model: the window comes from /props");
	teardown(&st, srv);
}

/* The first turn waits for the catalogue, which says the model takes
 * audio: read_audio is offered with no audio key in config. */
static void
test_caps_wait(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const char *post;

	st.loop = loop;
	st.context_size = 32768; /* no window probe after the catalogue */
	srv = canned_start(loop);
	canned_reply(srv,
	    "{\"data\":[{\"id\":\"test-model\",\"architecture\":"
	    "{\"input_modalities\":[\"text\",\"audio\"]}}]}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_check_connection(st.agent) == 0, "caps wait: probe");
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);

	post = canned_request(srv, 1, NULL);
	CHECK(strncmp(canned_request(srv, 0, NULL), "GET ", 4) == 0 &&
	        post != NULL && strncmp(post, "POST ", 5) == 0,
	    "caps wait: the turn went after the catalogue");
	CHECK(post != NULL &&
	        strstr(post, "\"name\":\"read_audio\",\"desc") != NULL,
	    "caps wait: catalogue turns on read_audio");
	teardown(&st, srv);
}

static void
test_clean_text(void)
{
	uint8_t buf[128];
	size_t n;

#define CLEAN(lit)                                                             \
	(memcpy(buf, (lit), sizeof(lit) - 1),                                  \
	    n = clm_clean_text(buf, sizeof(lit) - 1), buf[n] = '\0',           \
	    (char *)buf)

	CHECK(strcmp(CLEAN("N\bNA\bAM\bME\bE"), "NAME") == 0,
	    "clean_text: bold overstrike collapses to one copy");
	CHECK(strcmp(CLEAN("_\bi_\bn_\bt"), "int") == 0,
	    "clean_text: underline overstrike keeps the letter");
	CHECK(strcmp(CLEAN("a\b\bb"), "b") == 0,
	    "clean_text: repeated backspace deletes repeatedly");
	CHECK(strcmp(CLEAN("\ba"), "a") == 0,
	    "clean_text: a leading backspace deletes nothing");
	CHECK(strcmp(CLEAN("\xc3\xa9\bx"), "x") == 0,
	    "clean_text: backspace deletes a whole multi-byte character");
	CHECK(strcmp(CLEAN("a\x1b[31mred\x1b[0m"), "ared") == 0,
	    "clean_text: CSI colour sequences are dropped");
	CHECK(strcmp(CLEAN("a\x1b]0;title\x07"
	                   "b"),
	          "ab") == 0,
	    "clean_text: an OSC sequence is dropped up to its BEL");
	CHECK(strcmp(CLEAN("a\x1b]0;title\x1b\\b"), "ab") == 0,
	    "clean_text: an OSC sequence is dropped up to its string end");
	CHECK(strcmp(CLEAN("a\x1bMb"), "ab") == 0,
	    "clean_text: a two-byte escape is dropped");
	CHECK(strcmp(CLEAN("a\rb\x07"
	                   "c"),
	          "abc") == 0,
	    "clean_text: carriage return and bell are dropped");
	CHECK(strcmp(CLEAN("one\ttwo\nthree\n"), "one\ttwo\nthree\n") == 0,
	    "clean_text: tabs and newlines survive");
	CHECK(strcmp(CLEAN("plain \xc3\xa9 text"), "plain \xc3\xa9 text") == 0,
	    "clean_text: ordinary text is untouched");
	CHECK(strcmp(CLEAN("a\x1b["), "a") == 0,
	    "clean_text: a truncated escape sequence eats no text");
	CHECK(clm_clean_text(NULL, 10) == 0, "clean_text: NULL rejected");
#undef CLEAN
}

/* Count messages of a given role in a history. */
static int
count_role(struct clm_history *h, enum clm_role role)
{
	struct clm_message *m;
	int n = 0;
	TAILQ_FOREACH(m, h, entries)
	if (m->role == role)
		n++;
	return n;
}

/*
 * (j) clm_history_compact: collapse old turns into one summary while keeping
 * the system prologue and recent user turns, without splitting a tool
 * exchange. Pure history surgery, no server.
 */
static void
test_history_compact(void)
{
	struct clm_history h;
	struct clm_message *m;
	struct clm_tool_call *tc;

	clm_history_init(&h);

	/* system + 4 user turns; turn 2 includes a tool call/result pair. */
	clm_history_add_system(&h, "SYSPROMPT", NULL);

	clm_history_add_user(&h, "turn1", NULL);
	clm_history_add_assistant_text(&h, "reply1", NULL);

	clm_history_add_user(&h, "turn2", NULL);
	m = clm_history_add_assistant_tool_calls(&h, NULL, NULL);
	tc = clm_message_add_tool_call(m, "call1", "shell_exec", "{}");
	CHECK(tc != NULL, "compact: seed tool call");
	clm_history_add_tool_result(&h, "call1", "shell_exec", "tool output",
	    strlen("tool output"), NULL);
	clm_history_add_assistant_text(&h, "reply2", NULL);

	clm_history_add_user(&h, "turn3", NULL);
	clm_history_add_assistant_text(&h, "reply3", NULL);

	clm_history_add_user(&h, "turn4", NULL);
	clm_history_add_assistant_text(&h, "reply4", NULL);

	/* Keep the last 2 user turns; summarize turns 1-2 (incl. the tool
	 * pair). Returns the number of messages folded (> 0 here). */
	CHECK(clm_history_compact(&h, "SUMMARY", 2, NULL) > 0, "compact: ok");

	/* System message preserved exactly once, still first and unchanged. */
	m = TAILQ_FIRST(&h);
	CHECK(m != NULL && m->role == CLM_ROLE_SYSTEM &&
	        strcmp(m->content, "SYSPROMPT") == 0,
	    "compact: system preserved");
	CHECK(count_role(&h, CLM_ROLE_SYSTEM) == 1, "compact: one system msg");

	/* The summary replaced the old turns: it sits right after system. */
	m = TAILQ_NEXT(m, entries);
	CHECK(m != NULL && m->role == CLM_ROLE_USER &&
	        strcmp(m->content, "SUMMARY") == 0,
	    "compact: summary after system");

	/* Recent turns kept verbatim; old ones (turn1/turn2 + tool pair) gone.
	 */
	CHECK(count_role(&h, CLM_ROLE_TOOL) == 0,
	    "compact: old tool result removed (not orphaned)");
	{
		int found_turn3 = 0, found_turn4 = 0, found_old = 0;
		TAILQ_FOREACH(m, &h, entries)
		{
			if (m->content == NULL)
				continue;
			if (strcmp(m->content, "turn3") == 0)
				found_turn3 = 1;
			if (strcmp(m->content, "turn4") == 0)
				found_turn4 = 1;
			if (strcmp(m->content, "turn1") == 0 ||
			    strcmp(m->content, "turn2") == 0)
				found_old = 1;
		}
		CHECK(found_turn3 && found_turn4, "compact: recent turns kept");
		CHECK(!found_old, "compact: old turns dropped");
	}

	/* Not enough turns to compact => no-op. */
	{
		struct clm_history h2;
		clm_history_init(&h2);
		clm_history_add_system(&h2, "S", NULL);
		clm_history_add_user(&h2, "only", NULL);
		clm_history_add_assistant_text(&h2, "r", NULL);
		CHECK(clm_history_compact(&h2, "SUMMARY", 2, NULL) == 0,
		    "compact: too-short is ok");
		{
			int users = count_role(&h2, CLM_ROLE_USER);
			CHECK(users == 1,
			    "compact: too-short unchanged (no summary)");
		}
		clm_history_free(&h2);
	}

	clm_history_free(&h);
}

/*
 * (j2) clm_history_compact fallback: a forever-mode agentic history has one
 * user message ever (the mission) followed by a long autonomous tool-exchange
 * chain -- no user boundary to cut at. Compaction must fall back to cutting
 * at exchange heads, keeping the mission verbatim, instead of no-oping
 * forever (the "compact forever" loop this guards against: over threshold ->
 * summarize -> fold nothing -> still over threshold -> repeat).
 */
static void
test_history_compact_agentic(void)
{
	struct clm_history h;
	struct clm_message *m;

	clm_history_init(&h);
	clm_history_add_system(&h, "SYSPROMPT", NULL);
	clm_history_add_user(&h, "MISSION", NULL);

	/* 4 tool exchanges, no further user messages. */
	for (int i = 0; i < 4; i++) {
		char id[16], out[16];
		snprintf(id, sizeof(id), "call%d", i);
		snprintf(out, sizeof(out), "out%d", i);
		m = clm_history_add_assistant_tool_calls(&h, NULL, NULL);
		CHECK(
		    clm_message_add_tool_call(m, id, "local_map", "{}") != NULL,
		    "agentic compact: seed call");
		clm_history_add_tool_result(
		    &h, id, "local_map", out, strlen(out), NULL);
	}

	/* Keep the last 2 exchanges; exchanges 0-1 fold into the summary. */
	CHECK(clm_history_compact(&h, "SUMMARY", 2, NULL) > 0,
	    "agentic compact: folded");

	/* Shape: system, MISSION kept verbatim, then the summary. */
	m = TAILQ_FIRST(&h);
	CHECK(m != NULL && m->role == CLM_ROLE_SYSTEM,
	    "agentic compact: system first");
	m = TAILQ_NEXT(m, entries);
	CHECK(m != NULL && m->role == CLM_ROLE_USER &&
	        strcmp(m->content, "MISSION") == 0,
	    "agentic compact: mission kept");
	m = TAILQ_NEXT(m, entries);
	CHECK(m != NULL && m->role == CLM_ROLE_USER &&
	        strcmp(m->content, "SUMMARY") == 0,
	    "agentic compact: summary after mission");

	/* Last 2 exchanges intact and still paired; older results folded. */
	CHECK(count_role(&h, CLM_ROLE_TOOL) == 2,
	    "agentic compact: 2 results kept");
	{
		int found_old = 0, found_recent = 0;
		TAILQ_FOREACH(m, &h, entries)
		{
			if (m->role != CLM_ROLE_TOOL || m->content == NULL)
				continue;
			if (strcmp(m->content, "out0") == 0 ||
			    strcmp(m->content, "out1") == 0)
				found_old = 1;
			if (strcmp(m->content, "out2") == 0 ||
			    strcmp(m->content, "out3") == 0)
				found_recent = 1;
		}
		CHECK(!found_old && found_recent,
		    "agentic compact: oldest exchanges folded");
	}

	/* <= keep_recent exchanges total: no valid cut, must report no
	 * progress (0) with the history untouched -- the caller uses that to
	 * distinguish a real fold from a futile summarize call. */
	{
		struct clm_history h2;
		clm_history_init(&h2);
		clm_history_add_system(&h2, "S", NULL);
		clm_history_add_user(&h2, "M", NULL);
		m = clm_history_add_assistant_tool_calls(&h2, NULL, NULL);
		CHECK(clm_message_add_tool_call(m, "c1", "t", "{}") != NULL,
		    "agentic compact: seed short call1");
		clm_history_add_tool_result(
		    &h2, "c1", "t", "o1", strlen("o1"), NULL);
		m = clm_history_add_assistant_tool_calls(&h2, NULL, NULL);
		CHECK(clm_message_add_tool_call(m, "c2", "t", "{}") != NULL,
		    "agentic compact: seed short call2");
		clm_history_add_tool_result(
		    &h2, "c2", "t", "o2", strlen("o2"), NULL);
		CHECK(clm_history_compact(&h2, "SUMMARY", 2, NULL) == 0,
		    "agentic compact: too-short no-op");
		CHECK(count_role(&h2, CLM_ROLE_TOOL) == 2,
		    "agentic compact: too-short unchanged");
		clm_history_free(&h2);
	}

	clm_history_free(&h);
}

static void
test_history_supersede(void)
{
	struct clm_history h;
	struct clm_message *m;
	const char *stub = "[superseded by newer local_map]";

	clm_history_init(&h);
	clm_history_add_system(&h, "S", NULL);

	/* Turn 1: local_map + examine results. */
	clm_history_add_user(&h, "turn1", NULL);
	m = clm_history_add_assistant_tool_calls(&h, NULL, NULL);
	clm_message_add_tool_call(m, "c1", "local_map", "{}");
	clm_message_add_tool_call(m, "c2", "examine", "{}");
	clm_history_add_tool_result(
	    &h, "c1", "local_map", "MAP v1", strlen("MAP v1"), NULL);
	clm_history_add_tool_result(
	    &h, "c2", "examine", "a door", strlen("a door"), NULL);
	clm_history_add_assistant_text(&h, "r1", NULL);

	/* Turn 2: a fresh local_map batch (its result not yet recorded). */
	clm_history_add_user(&h, "turn2", NULL);
	m = clm_history_add_assistant_tool_calls(&h, NULL, NULL);
	clm_message_add_tool_call(m, "c3", "local_map", "{}");

	CHECK(clm_history_supersede_tool(&h, "local_map", stub) == 1,
	    "supersede: one prior result stubbed");
	clm_history_add_tool_result(
	    &h, "c3", "local_map", "MAP v2", strlen("MAP v2"), NULL);

	{
		int v1_stubbed = 0, v2_live = 0, examine_kept = 0;
		TAILQ_FOREACH(m, &h, entries)
		{
			if (m->role != CLM_ROLE_TOOL || m->content == NULL)
				continue;
			if (strcmp(m->tool_call_id, "c1") == 0 &&
			    strcmp(m->content, stub) == 0)
				v1_stubbed = 1;
			if (strcmp(m->content, "MAP v2") == 0)
				v2_live = 1;
			if (strcmp(m->content, "a door") == 0)
				examine_kept = 1;
		}
		CHECK(v1_stubbed, "supersede: old result stubbed in place");
		CHECK(v2_live, "supersede: fresh result untouched");
		CHECK(examine_kept, "supersede: other tools untouched");
	}
	/* Message count unchanged: stubbed, never removed, so every
	 * tool_call keeps its paired result. */
	CHECK(count_role(&h, CLM_ROLE_TOOL) == 3, "supersede: no orphans");

	/* Second pass with the same stub: idempotent, nothing re-stubbed. */
	m = clm_history_add_assistant_tool_calls(&h, NULL, NULL);
	clm_message_add_tool_call(m, "c4", "local_map", "{}");
	CHECK(clm_history_supersede_tool(&h, "local_map", stub) == 1,
	    "supersede: v2 stubbed once v3 batch opens");
	CHECK(clm_history_supersede_tool(&h, "local_map", stub) == 0,
	    "supersede: already-stubbed entries left alone");

	clm_history_free(&h);
}

/* A NO_PROMPT variant of the echo tool, to check the gate is bypassed. */
static void
echo_ok(struct clm_tool_invocation *inv, void *user)
{
	(void)user;
	clm_tool_complete(inv, "ok");
}

/* (k) Denying a gated tool completes it as failed, and the prompt fired. */
static void
test_perm_deny(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.perm_decision = CLM_PERM_DENY_ONCE;
	srv = canned_start(loop);
	canned_tool_call(srv, "echo_hello", "{}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));

	def.name = "echo_hello";
	def.description = "echo";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "perm: add tool");
	CHECK(clm_agent_submit(st.agent, "use it") == 0, "perm: submit");
	run_until_done(&st);

	CHECK(st.perm_prompts == 1, "perm: prompt fired once");
	CHECK(st.last_outcome == CLM_TOOL_FAILED, "perm: deny -> failed");
	teardown(&st, srv);
}

/* (l) A NO_PROMPT tool runs without ever firing the permission prompt. */
static void
test_perm_no_prompt(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.perm_decision = CLM_PERM_DENY_ONCE; /* would deny if asked */
	srv = canned_start(loop);
	canned_tool_call(srv, "echo_ok", "{}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));

	def.name = "echo_ok";
	def.description = "echo";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_ok;
	def.flags = CLM_TOOL_NO_PROMPT;
	CHECK(clm_tool_add(st.agent, &def) == 0, "perm: add NO_PROMPT tool");
	CHECK(clm_agent_submit(st.agent, "use it") == 0, "perm: submit");
	run_until_done(&st);

	CHECK(st.perm_prompts == 0, "perm: NO_PROMPT never prompts");
	CHECK(st.last_outcome == CLM_TOOL_OK, "perm: NO_PROMPT ran");
	teardown(&st, srv);
}

/* (m) ALLOW_ALWAYS is remembered: a second call of the same tool in the
 * session does not prompt again. */
static void
test_perm_remember(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	st.perm_decision = CLM_PERM_ALLOW_ALWAYS;
	srv = canned_start(loop);
	/* Two separate turns, each invoking the tool once. */
	canned_tool_call(srv, "echo_hello", "{}");
	canned_reply(srv, final_reply);
	canned_tool_call(srv, "echo_hello", "{}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));

	def.name = "echo_hello";
	def.description = "echo";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "perm: add tool");

	CHECK(clm_agent_submit(st.agent, "first") == 0, "perm: submit 1");
	run_until_done(&st);
	st.turn_done = 0;
	CHECK(clm_agent_submit(st.agent, "second") == 0, "perm: submit 2");
	run_until_done(&st);

	CHECK(st.perm_prompts == 1, "perm: ALWAYS remembered (prompted once)");
	teardown(&st, srv);
}

/* (n) With no on_permission handler, gated tools are denied (default-deny),
 * but a NO_PROMPT tool still runs. */
static void
test_perm_no_handler(uv_loop_t *loop)
{
	static const struct clm_callbacks no_perm_cb = {
	    .on_assistant_text = on_assistant_text,
	    .on_tool_result = on_tool_result,
	    .on_turn_done = on_turn_done,
	};
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_cfg cfg = {0};
	struct clm_tool_def def = {0};
	char url[128];

	st.loop = loop;
	srv = canned_start(loop);
	canned_tool_call(srv, "echo_hello", "{}");
	canned_reply(srv, final_reply);

	(void)snprintf(url, sizeof(url),
	    "http://127.0.0.1:%d/v1/chat/completions", canned_port(srv));
	cfg.api_key = "test";
	cfg.base_url = url;
	cfg.provider = CLM_PROVIDER_OPENAI;
	cfg.model = "test-model";
	CHECK(clm_host_uv_new(loop, &st.host) == 0, "perm: host");
	CHECK(clm_agent_new(&cfg, st.host, &no_perm_cb, &st, &st.agent) == 0,
	    "perm: agent with no handler");

	def.name = "echo_hello";
	def.description = "echo";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_hello;
	CHECK(clm_tool_add(st.agent, &def) == 0, "perm: add tool");
	CHECK(clm_agent_submit(st.agent, "use it") == 0, "perm: submit");
	run_until_done(&st);

	CHECK(st.last_outcome == CLM_TOOL_FAILED, "perm: no handler -> denied");
	clm_agent_free(st.agent);
	clm_host_uv_free(st.host);
	canned_stop(srv);
	uv_run(loop, UV_RUN_DEFAULT);
}

/* (o) A HIDDEN tool is not advertised to the model, but a visible one is. */
static void
test_hidden_tool(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def vis = {0}, hid = {0};
	const char *req;

	st.loop = loop;
	srv = canned_start(loop);
	canned_reply(
	    srv, final_reply); /* plain answer; we inspect the request */
	st.agent = make_agent(&st, canned_port(srv));

	vis.name = "visible_tool";
	vis.description = "seen";
	vis.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	vis.invoke = echo_ok;
	CHECK(clm_tool_add(st.agent, &vis) == 0, "hidden: add visible");

	hid.name = "secret_tool";
	hid.description = "unseen";
	hid.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	hid.invoke = echo_ok;
	hid.flags = CLM_TOOL_HIDDEN;
	CHECK(clm_tool_add(st.agent, &hid) == 0, "hidden: add hidden");

	CHECK(clm_agent_submit(st.agent, "hi") == 0, "hidden: submit");
	run_until_done(&st);

	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "visible_tool") != NULL,
	    "hidden: visible tool advertised");
	CHECK(req != NULL && strstr(req, "secret_tool") == NULL,
	    "hidden: hidden tool NOT advertised");
	teardown(&st, srv);
}

/*
 * A stream error event has no choices, and the Responses and Anthropic
 * normalizers drop it. The turn must still fail with the server's words,
 * not finish as an empty answer.
 */
static void
test_stream_error_event(uv_loop_t *loop)
{
	static const struct {
		enum clm_provider provider;
		const char *body;
	} cases[] = {
	    {CLM_PROVIDER_OPENAI,
	        "data: {\"error\":{\"message\":\"chat went wrong\"}}\n\n"
	        "data: [DONE]\n\n"},
	    {CLM_PROVIDER_OPENAI_RESPONSES,
	        "data: {\"type\":\"error\",\"code\":\"server_error\","
	        "\"message\":\"responses went wrong\"}\n\n"},
	    {CLM_PROVIDER_ANTHROPIC,
	        "event: error\n"
	        "data: {\"type\":\"error\",\"error\":{\"type\":"
	        "\"overloaded_error\",\"message\":\"anthropic went "
	        "wrong\"}}\n\n"},
	};
	static const char *const want[] = {
	    "chat went wrong", "responses went wrong", "anthropic went wrong"};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct tstate st = {0};
		struct canned_server *srv;
		const char *err;

		st.loop = loop;
		st.stream = 1;
		st.provider = cases[i].provider;
		srv = canned_start(loop);
		CHECK(srv != NULL, "canned_start");
		canned_reply(srv, cases[i].body);
		st.agent = make_agent(&st, canned_port(srv));
		CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
		run_until_done(&st);

		err = clm_agent_get_last_error(st.agent);
		CHECK(st.turn_status < 0, "stream error event fails the turn");
		CHECK(err != NULL && strstr(err, want[i]) != NULL,
		    "stream error event keeps the server's message");
		teardown(&st, srv);
	}
}

/* Some chat servers send a running usage count on every chunk; the final
 * chunk holds the totals. */
static void
test_stream_usage_last(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.stream = 1;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv,
	    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"}}],"
	    "\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":1}}\n\n"
	    "data: {\"choices\":[{\"index\":0,\"delta\":{},"
	    "\"finish_reason\":\"stop\"}],\"usage\":null}\n\n"
	    "data: {\"choices\":[],"
	    "\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":9}}\n\n"
	    "data: [DONE]\n\n");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "submit");
	run_until_done(&st);

	CHECK(st.turn_status == 0, "usage stream ok");
	CHECK(st.got_usage && st.usage.completion_tokens == 9,
	    "the final usage chunk wins over a running count");
	teardown(&st, srv);
}

/* Servers that expose raw reasoning send reasoning_text, not a summary. */
static void
test_responses_reasoning_text(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv,
	    "{\"id\":\"r1\",\"status\":\"completed\",\"output\":["
	    "{\"type\":\"reasoning\",\"summary\":[],\"content\":[{\"type\":"
	    "\"reasoning_text\",\"text\":\"rawthought\"}]},"
	    "{\"type\":\"message\",\"content\":[{\"type\":\"output_text\","
	    "\"text\":\"ok\"}]}]}");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);
	CHECK(strstr(st.reasoning, "rawthought") != NULL,
	    "reasoning_text content reaches on_reasoning");
	CHECK(!history_has_reasoning(st.agent),
	    "responses: the server keeps the reasoning, not the history");
	teardown(&st, srv);

	memset(&st, 0, sizeof(st));
	st.loop = loop;
	st.stream = 1;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv,
	    "data: {\"type\":\"response.reasoning_text.delta\","
	    "\"delta\":\"streamthought\"}\n\n"
	    "data: {\"type\":\"response.output_text.delta\","
	    "\"delta\":\"ok\"}\n\n"
	    "data: {\"type\":\"response.completed\",\"response\":"
	    "{\"id\":\"r2\",\"status\":\"completed\"}}\n\n");
	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	run_until_done(&st);
	CHECK(strstr(st.reasoning, "streamthought") != NULL,
	    "reasoning_text deltas reach on_reasoning");
	teardown(&st, srv);
}

/* The system message content of the last request, or "". */
static void
last_system(struct canned_server *srv, char *out, size_t len)
{
	cJSON *body = request_json(canned_last_request(srv));
	cJSON *sys = cJSON_GetArrayItem(
	    cJSON_GetObjectItemCaseSensitive(body, "messages"), 0);
	const char *s = cJSON_GetStringValue(
	    cJSON_GetObjectItemCaseSensitive(sys, "content"));

	(void)snprintf(out, len, "%s", s != NULL ? s : "");
	cJSON_Delete(body);
}

/* Prompt parts follow the system prompt in key order, in every request,
 * and never enter the history. */
static void
test_prompt_parts(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	const struct clm_message *m;
	char sys[4096];
	size_t n;

	st.loop = loop;
	st.system_prompt = "BASE";
	srv = canned_start(loop);
	canned_reply(srv, final_reply);
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));

	CHECK(clm_agent_set_prompt_part(st.agent, "irc", "on IRC as llama") ==
	            0 &&
	        clm_agent_set_prompt_part(st.agent, "cron", "2 jobs") == 0,
	    "parts: set two");
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "parts: submit");
	run_until_done(&st);
	st.turn_done = 0;
	last_system(srv, sys, sizeof(sys));
	n = strlen(sys);
	CHECK(strncmp(sys, "BASE", 4) == 0 && n > 30 &&
	        strcmp(sys + n - strlen("\n\n2 jobs\n\non IRC as llama"),
	            "\n\n2 jobs\n\non IRC as llama") == 0,
	    "parts: they follow the prompt, sorted by key");
	m = TAILQ_FIRST(clm_agent_get_history(st.agent));
	CHECK(m != NULL && strstr(m->content, "llama") == NULL,
	    "parts: the history keeps the prompt alone");

	CHECK(clm_agent_set_prompt_part(st.agent, "cron", NULL) == 0,
	    "parts: remove one");
	CHECK(clm_agent_submit(st.agent, "again") == 0, "parts: submit again");
	run_until_done(&st);
	last_system(srv, sys, sizeof(sys));
	CHECK(strstr(sys, "2 jobs") == NULL && strstr(sys, "llama") != NULL,
	    "parts: a removed part is gone");
	teardown(&st, srv);
}

static void
emit_rules(struct clm_tool_invocation *inv, void *user)
{
	(void)user;
	clm_tool_complete(inv,
	    "abcde\xE2\x80\x95\xE2\x80\x95\xE2\x80\x95"
	    "\xE2\x80\x95\xE2\x80\x95\xE2\x80\x95"
	    "\xE2\x80\x95\xE2\x80\x95\xE2\x80\x95");
}

/* Output cut at the cap keeps whole characters. */
static void
test_output_cap_utf8(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};

	st.loop = loop;
	srv = canned_start(loop);
	canned_tool_call(srv, "rules", "{}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	def.name = "rules";
	def.description = "print a rule";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = emit_rules;
	def.flags = CLM_TOOL_NO_PROMPT;
	def.output_cap = 25;
	CHECK(clm_tool_add(st.agent, &def) == 0, "cap: add tool");
	CHECK(clm_agent_submit(st.agent, "go") == 0, "cap: submit");
	run_until_done(&st);
	CHECK(strncmp(st.tool_content, "ab\n[output cut:", 15) == 0,
	    "cap: the head ends where the long word's budget runs out");
	CHECK(strstr(st.tool_content, "inside line 1 of 1") != NULL,
	    "cap: the marker says the cut is inside one line");
	CHECK(strstr(st.tool_content, "]\n\xE2\x80\x95") != NULL &&
	        st.tool_content[strlen(st.tool_content) - 1] == '\x95',
	    "cap: the tail is one whole character");
	teardown(&st, srv);
}

/* 400 lines of digits: about 30 KB, and about one token per byte. */
static void
emit_digits(struct clm_tool_invocation *inv, void *user)
{
	size_t cap = 400 * 80, len = 0;
	char *buf = malloc(cap);

	(void)user;
	if (buf == NULL) {
		clm_tool_fail(inv, "out of memory");
		return;
	}
	for (int i = 1; i <= 400; i++)
		len += (size_t)snprintf(buf + len, cap - len,
		    "line %d: "
		    "31415926535897932384626433832795028841971693993751\n",
		    i);
	clm_tool_complete(inv, buf);
	free(buf);
}

struct spool_seen {
	size_t len;
	int calls;
};

static int
spool_capture(const char *call_id, const char *tool, const void *data,
    size_t len, char *path, size_t pathsz, void *user)
{
	struct spool_seen *s = user;

	(void)call_id;
	(void)data;
	s->len = len;
	s->calls++;
	(void)snprintf(path, pathsz, "/spool/%s.txt", tool);
	return 0;
}

/* Digit-heavy output past the token budget keeps whole lines from the
 * head and the tail, and names the spool file in the marker. */
static void
test_output_cut_tokens(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct clm_tool_def def = {0};
	struct spool_seen seen = {0};
	const char *c;

	st.loop = loop;
	srv = canned_start(loop);
	canned_tool_call(srv, "digits", "{}");
	canned_reply(srv, final_reply);
	st.agent = make_agent(&st, canned_port(srv));
	clm_agent_set_spool(st.agent, spool_capture, &seen);
	def.name = "digits";
	def.description = "print digits";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = emit_digits;
	def.flags = CLM_TOOL_NO_PROMPT;
	CHECK(clm_tool_add(st.agent, &def) == 0, "cut: add tool");
	CHECK(clm_agent_submit(st.agent, "go") == 0, "cut: submit");
	run_until_done(&st);
	c = last_tool_content(&st);
	CHECK(
	    seen.calls == 1 && seen.len > 20000, "cut: the spool gets it all");
	CHECK(strlen(c) < 8192, "cut: the result fits the byte cap");
	CHECK(strncmp(c, "line 1: ", 8) == 0, "cut: the head is kept");
	CHECK(strstr(c, "line 400: 3141") != NULL, "cut: the tail is kept");
	CHECK(strstr(c, "line 200: ") == NULL, "cut: the middle is left out");
	CHECK(strstr(c, "\n[output cut: about ") != NULL &&
	        strstr(c, "of 400, ") != NULL &&
	        strstr(c, "Full output: /spool/digits.txt;") != NULL,
	    "cut: the marker names the lines and the spool file");
	CHECK(strstr(c, "]\nline ") != NULL, "cut: the tail starts a line");
	teardown(&st, srv);
}

/* With cache_system, the Responses request sends the system prompt as a
 * developer message ending in an explicit breakpoint, and usage reports
 * cache writes. */
static void
test_responses_cache_system(uv_loop_t *loop)
{
	static const char *reply =
	    "{\"id\":\"resp_1\",\"status\":\"completed\",\"output\":"
	    "[{\"type\":\"message\",\"content\":[{\"type\":"
	    "\"output_text\",\"text\":\"ok\"}]}],\"usage\":{\"input_tokens\":"
	    "2000,\"output_tokens\":5,\"input_tokens_details\":{"
	    "\"cached_tokens\":300,\"cache_write_tokens\":1500}}}";
	struct tstate st = {0};
	struct canned_server *srv;
	const char *req;

	st.loop = loop;
	st.provider = CLM_PROVIDER_OPENAI_RESPONSES;
	st.system_prompt = "CACHEDPROMPT";
	srv = canned_start(loop);
	canned_reply(srv, reply);
	st.agent = make_agent(&st, canned_port(srv));
	clm_agent_set_cache_system(st.agent, true);
	CHECK(clm_agent_submit(st.agent, "hello") == 0, "cache: submit");
	run_until_done(&st);
	req = canned_last_request(srv);
	CHECK(req != NULL && strstr(req, "\"role\":\"developer\"") != NULL &&
	        strstr(req, "\"role\":\"system\"") == NULL,
	    "cache: the system prompt goes as a developer message");
	CHECK(req != NULL &&
	        strstr(req,
	            "\"prompt_cache_breakpoint\":{\"mode\":"
	            "\"explicit\"}") != NULL,
	    "cache: it ends in an explicit breakpoint");
	CHECK(req != NULL && strstr(req, "CACHEDPROMPT") != NULL,
	    "cache: the prompt text is kept");
	CHECK(st.got_usage && st.usage.cache_write_tokens == 1500 &&
	        st.usage.cache_read_tokens == 300,
	    "cache: usage reports cache reads and writes");
	teardown(&st, srv);
}

/* A pre_tool hook for the tests: answers now, or parks the gate. */
struct hook_state {
	enum clm_gate_verdict verdict;
	const char *reason;
	const char *args;
	int park;        /* keep the gate for a later answer */
	int extra_calls; /* tool calls the model makes after the first */
	int calls;
	char seen[64]; /* tool name the hook saw */
	struct clm_tool_gate *gate;
	char turn_log[256]; /* turn hook events */
};

static void
test_pre_tool(struct clm_tool_gate *gate, void *user)
{
	struct hook_state *hs = user;

	hs->calls++;
	(void)snprintf(hs->seen, sizeof(hs->seen), "%s",
	    clm_tool_gate_name(gate) ? clm_tool_gate_name(gate) : "");
	if (hs->park) {
		hs->gate = gate;
		return;
	}
	clm_tool_gate_respond(gate, hs->verdict, hs->reason, hs->args);
}

static void
test_turn(const struct clm_turn_info *info, void *user)
{
	struct hook_state *hs = user;
	size_t n = strlen(hs->turn_log);

	(void)snprintf(hs->turn_log + n, sizeof(hs->turn_log) - n, "%s[%s]",
	    info->event == CLM_TURN_START ? "start" : "end",
	    info->event == CLM_TURN_START ? info->prompt
	                                  : (info->text ? info->text : "-"));
}

/* Completes with its own arguments, to show what reached it. */
static void
echo_args(struct clm_tool_invocation *inv, void *user)
{
	(void)user;
	clm_tool_complete(inv, clm_tool_invocation_args(inv));
}

static void
hook_timer_cb(uv_timer_t *t)
{
	struct hook_state *hs = t->data;

	if (hs->gate != NULL) {
		struct clm_tool_gate *g = hs->gate;

		hs->gate = NULL;
		clm_tool_gate_respond(g, hs->verdict, hs->reason, hs->args);
	}
	uv_close((uv_handle_t *)t, NULL);
}

/* Run one echo_args call (NO_PROMPT) through a pre_tool hook. */
static void
run_hooked_call(uv_loop_t *loop, struct tstate *st, struct hook_state *hs,
    struct canned_server **srvp)
{
	struct clm_tool_def def = {0};

	st->loop = loop;
	st->perm_decision = CLM_PERM_DENY_ONCE;
	*srvp = canned_start(loop);
	for (int i = 0; i <= hs->extra_calls; i++)
		canned_tool_call(*srvp, "echo_args", "{\"x\":1}");
	canned_reply(*srvp, final_reply);
	st->agent = make_agent(st, canned_port(*srvp));
	def.name = "echo_args";
	def.description = "echo";
	def.params_schema = "{\"type\":\"object\",\"properties\":{}}";
	def.invoke = echo_args;
	def.flags = CLM_TOOL_NO_PROMPT;
	CHECK(clm_tool_add(st->agent, &def) == 0, "hook: add tool");
	CHECK(clm_agent_add_pre_tool_hook(st->agent, test_pre_tool, hs) == 0,
	    "hook: add pre_tool hook");
	CHECK(clm_agent_add_turn_hook(st->agent, test_turn, hs) == 0,
	    "hook: add turn hook");
	CHECK(clm_agent_submit(st->agent, "go") == 0, "hook: submit");
}

static void
test_pre_tool_hooks(uv_loop_t *loop)
{
	struct canned_server *srv;

	/* Deny: the tool never runs, the model sees why. */
	{
		struct tstate st = {0};
		struct hook_state hs = {
		    .verdict = CLM_GATE_DENY, .reason = "not today"};

		run_hooked_call(loop, &st, &hs, &srv);
		run_until_done(&st);
		CHECK(hs.calls == 1 && strcmp(hs.seen, "echo_args") == 0,
		    "hook: saw the call once");
		CHECK(st.last_outcome == CLM_TOOL_FAILED &&
		        strstr(st.tool_content, "not today") != NULL,
		    "hook: deny fails the call with the reason");
		CHECK(strcmp(hs.turn_log, "start[go]end[done]") == 0,
		    "hook: turn hooks see the prompt and the final text");
		teardown(&st, srv);
	}

	/* A model that keeps trying blocked calls is stopped. */
	{
		struct tstate st = {0};
		struct hook_state hs = {.verdict = CLM_GATE_DENY,
		    .reason = "still no",
		    .extra_calls = 2};

		run_hooked_call(loop, &st, &hs, &srv);
		run_until_done(&st);
		CHECK(hs.calls == 3 && st.turn_status == -EPERM,
		    "hook: three denials in a turn stop it");
		CHECK(strstr(clm_agent_get_last_error(st.agent), "blocked 3") !=
		        NULL,
		    "hook: the stop says why");
		teardown(&st, srv);
	}

	/* A later answer that rewrites the arguments. */
	{
		struct tstate st = {0};
		struct hook_state hs = {.verdict = CLM_GATE_PASS,
		    .reason = "looks fine",
		    .args = "{\"x\":2}",
		    .park = 1};
		uv_timer_t t;

		run_hooked_call(loop, &st, &hs, &srv);
		while (hs.gate == NULL && !st.turn_done)
			uv_run(loop, UV_RUN_ONCE);
		uv_timer_init(loop, &t);
		t.data = &hs;
		uv_timer_start(&t, hook_timer_cb, 5, 0);
		run_until_done(&st);
		CHECK(st.last_outcome == CLM_TOOL_OK &&
		        strcmp(st.tool_content, "{\"x\":2}") == 0,
		    "hook: a late pass runs the call with the new arguments");
		CHECK(st.perm_prompts == 0, "hook: pass keeps NO_PROMPT");
		CHECK(strcmp(st.notice, "allowed by hook: looks fine") == 0,
		    "hook: a pass reason reaches on_notice");
		teardown(&st, srv);
	}

	/* Ask: the permission gate runs even for a NO_PROMPT tool. */
	{
		struct tstate st = {0};
		struct hook_state hs = {
		    .verdict = CLM_GATE_ASK, .reason = "looks risky"};

		run_hooked_call(loop, &st, &hs, &srv);
		run_until_done(&st);
		CHECK(st.perm_prompts == 1 &&
		        strcmp(st.perm_reason, "looks risky") == 0,
		    "hook: ask reaches the permission gate with its reason");
		CHECK(st.last_outcome == CLM_TOOL_FAILED,
		    "hook: the denied prompt fails the call");
		teardown(&st, srv);
	}

	/* Cancel while the hook holds the gate; its late answer is harmless. */
	{
		struct tstate st = {0};
		struct hook_state hs = {.verdict = CLM_GATE_PASS, .park = 1};

		run_hooked_call(loop, &st, &hs, &srv);
		while (hs.gate == NULL && !st.turn_done)
			uv_run(loop, UV_RUN_ONCE);
		CHECK(clm_agent_cancel(st.agent) == 0, "hook: cancel");
		run_until_done(&st);
		CHECK(st.turn_status == -ECANCELED, "hook: turn cancelled");
		CHECK(clm_tool_gate_respond(
		          hs.gate, CLM_GATE_PASS, NULL, NULL) == 0,
		    "hook: a late answer only frees the gate");
		CHECK(clm_agent_remove_pre_tool_hook(
		          st.agent, test_pre_tool, &hs) == 0 &&
		        clm_agent_remove_pre_tool_hook(
		            st.agent, test_pre_tool, &hs) == -ENOENT,
		    "hook: remove finds the hook once");
		teardown(&st, srv);
	}
}

/*
 * Free an agent while its model request and a health probe are still in
 * flight, as an /agent switch can. Neither reply may reach the freed agent.
 */
static void
test_agent_free_during_request(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	canned_reply(srv, "{\"object\":\"list\",\"data\":[]}");
	canned_reply(srv,
	    "{\"choices\":[{\"message\":{\"role\":\"assistant\","
	    "\"content\":\"never seen\"},\"finish_reason\":\"stop\"}]}");

	st.agent = make_agent(&st, canned_port(srv));
	CHECK(clm_agent_check_connection(st.agent) == 0, "health probe");
	CHECK(clm_agent_submit(st.agent, "hi") == 0, "submit");
	clm_agent_free(st.agent);
	st.agent = NULL;
	CHECK(!st.turn_done, "a freed agent reports no turn");

	/* Let the probe finish against the server, then drain. */
	for (int i = 0; i < 50; i++)
		uv_run(loop, UV_RUN_NOWAIT);
	canned_stop(srv);
	uv_run(loop, UV_RUN_DEFAULT);
	clm_host_uv_free(st.host);
	uv_run(loop, UV_RUN_DEFAULT);
}

/* What a model listing answered: ids joined by commas, or the error. */
struct models_seen {
	int done;
	char ids[128];
	char err[128];
};

static void
on_models_ok(char **ids, void *user)
{
	struct models_seen *m = user;
	size_t i, off = 0;

	for (i = 0; ids[i] != NULL && off < sizeof(m->ids); i++) {
		int n = snprintf(m->ids + off, sizeof(m->ids) - off, "%s%s",
		    i > 0 ? "," : "", ids[i]);
		if (n < 0)
			break;
		off += (size_t)n;
	}
	m->done++;
}

static void
on_models_err(const char *msg, void *user)
{
	struct models_seen *m = user;

	(void)snprintf(m->err, sizeof(m->err), "%s", msg);
	m->done++;
}

/* Start a listing, by probe when url is set, and run until it answers. */
static void
list_models_once(struct tstate *st, const char *url, struct models_seen *m)
{
	int r;

	memset(m, 0, sizeof(*m));
	if (url == NULL)
		r = clm_agent_list_models(
		    st->agent, on_models_ok, on_models_err, m);
	else
		r = clm_agent_probe_models(st->agent, url,
		    CLM_PROVIDER_ANTHROPIC, "k-123", on_models_ok,
		    on_models_err, m);
	CHECK(r == 0, "model listing starts");
	while (r == 0 && m->done == 0)
		uv_run(st->loop, UV_RUN_ONCE);
}

/*
 * Model listing answers through exactly one callback: the ids of a
 * catalog, or why there are none. A probe of another endpoint uses that
 * endpoint's own auth.
 */
static void
test_list_models(uv_loop_t *loop)
{
	struct tstate st = {0};
	struct canned_server *srv;
	struct models_seen m;
	const char *req;
	char url[128];
	size_t len;
	int port;

	st.loop = loop;
	srv = canned_start(loop);
	CHECK(srv != NULL, "canned_start");
	if (srv == NULL)
		return;
	port = canned_port(srv);
	st.agent = make_agent(&st, port);

	canned_reply(srv, "{\"data\":[{\"id\":\"m-a\"},{\"id\":\"m-b\"}]}");
	list_models_once(&st, NULL, &m);
	CHECK(m.done == 1 && strcmp(m.ids, "m-a,m-b") == 0,
	    "a catalog lists its ids in order");
	req = canned_request(srv, 0, &len);
	CHECK(req != NULL && strncmp(req, "GET /v1/models ", 15) == 0,
	    "the listing is a GET of the models url");

	canned_reply_status(srv, 500, "{}");
	list_models_once(&st, NULL, &m);
	CHECK(m.done == 1 && strcmp(m.err, "HTTP 500") == 0,
	    "an error status is reported");

	canned_reply(srv, "{\"object\":\"list\"}");
	list_models_once(&st, NULL, &m);
	CHECK(m.done == 1 &&
	        strncmp(m.err, "unexpected response shape",
	            strlen("unexpected response shape")) == 0,
	    "a body without data[] is reported");

	canned_reply(srv, "{\"data\":[{\"id\":\"claude-x\"}]}");
	(void)snprintf(
	    url, sizeof(url), "http://127.0.0.1:%d/v1/messages", port);
	list_models_once(&st, url, &m);
	CHECK(m.done == 1 && strcmp(m.ids, "claude-x") == 0,
	    "a probe lists another endpoint's catalog");
	req = canned_request(srv, 3, &len);
	CHECK(req != NULL && strncmp(req, "GET /v1/models ", 15) == 0 &&
	        strstr(req, "x-api-key: k-123") != NULL,
	    "a probe sends that provider's auth");

	/* Nothing listens on the port once the server is gone. */
	clm_agent_free(st.agent);
	clm_host_uv_free(st.host);
	canned_stop(srv);
	uv_run(loop, UV_RUN_DEFAULT);
	st.agent = make_agent(&st, port);
	list_models_once(&st, NULL, &m);
	CHECK(m.done == 1 && m.err[0] != '\0' && m.ids[0] == '\0',
	    "an unreachable server is reported");
	clm_agent_free(st.agent);
	clm_host_uv_free(st.host);
	uv_run(loop, UV_RUN_DEFAULT);
}

static int
test_agent_suite(void *arg)
{
	(void)arg;
	uv_loop_t loop;
	char logpath[TEST_TMPL_MAX];
	test_tmpl(logpath, sizeof(logpath), "clm-agent-log-XXXXXX");
	static char logbuf[65536];
	int lfd;
	FILE *lf;

	/* The log opens on the first clm_debug call, so set it first. */
	lfd = mkstemp(logpath);
	CHECK(lfd >= 0, "debug log temp file");
	if (lfd >= 0) {
		close(lfd);
		CHECK(setenv("CLM_DEBUG_LOG", logpath, 1) == 0, "set log");
	}

	uv_loop_init(&loop);
	test_text_reply(&loop);
	test_tool_call(&loop);
	test_read_image(&loop);
	test_read_image_responses(&loop);
	test_read_image_anthropic(&loop);
	test_file_upload(&loop);
	test_file_upload_fails(&loop);
	test_file_upload_lost(&loop);
	test_file_upload_cancel(&loop);
	test_read_image_no_vision(&loop);
	test_read_audio(&loop);
	test_read_audio_unknown(&loop);
	test_read_audio_anthropic(&loop);
	test_refused_audio_dropped(&loop);
	test_openrouter_error_detail(&loop);
	test_caps_wait(&loop);
	test_props_names_model(&loop);
	test_caps_wait_offline(&loop);
	test_caps_wait_timeout(&loop);
	test_binary_tool_output(&loop);
	test_bg_exec(&loop);
	test_agent_free_during_bg_exec(&loop);
	test_autocompact_mid_chain(&loop);
	test_autocompact_mid_chain_responses_stream(&loop);
	test_autocompact_mid_chain_transport_error(&loop);
	test_compact_waits_out_rate_limit(&loop);
	test_cancel_during_rate_limit_wait(&loop);
	test_compact_reasoning_fallback(&loop);
	test_compact_content_filter(&loop);
	test_compact_effort(&loop);
	test_compact_cap(&loop);
	test_content_filter_fails_turn(&loop);
	test_responses_compact(&loop);
	test_compact_http_error_detail(&loop);
	test_tools_unsupported_retry(&loop);
	test_file_tools(&loop);
	test_file_write_full(&loop);
	test_monitor_start(&loop);
	test_agent_free_during_monitor(&loop);
	test_shell_exec(&loop);
	test_shell_exec_tail(&loop);
	test_agent_free_during_shell_exec(&loop);
	test_agent_free_during_request(&loop);
	test_shell_exec_cancel_backgrounded_job(&loop);
	test_shell_exec_sigterm_ignored(&loop);
	test_shell_exec_cancel_reaps_child(&loop);
	test_stream_text(&loop);
	test_stream_cancel_keeps_text(&loop);
	test_stream_tool(&loop);
	test_reasoning_resent(&loop, 0);
	test_reasoning_resent(&loop, CLM_REASONING_TASK);
	test_reasoning_key_and_off(&loop, 0);
	test_reasoning_key_and_off(&loop, -1);
	test_tool_call_keeps_commentary(&loop);
	test_stream_meta(&loop);
	test_stream_split_timings(&loop);
	test_responses_stream(&loop);
	test_stream_error_event(&loop);
	test_stream_usage_last(&loop);
	test_responses_reasoning_text(&loop);
	test_rate_limit_retry(&loop);
	test_rate_limit_delay_forms(&loop);
	test_rate_limit_backoff_grows();
	test_autocompact_absolute_cap(&loop);
	test_responses_chain(&loop);
	test_responses_reasoning_items(&loop, 0);
	test_responses_reasoning_items(&loop, 1);
	test_responses_stateless_server(&loop);
	test_responses_cache_system(&loop);
	test_responses_chain_dropped_by_supersede(&loop);
	test_responses_failure_is_not_a_filter(&loop);
	test_responses_rate_limit_is_waited_out(&loop);
	test_responses_real_content_filter(&loop);
	test_compact_within_budget();
	test_compact_keeps_tools(&loop);
	test_anthropic_ctx_max(&loop);
	test_anthropic_text_reply(&loop);
	test_anthropic_oauth_reply(&loop);
	test_anthropic_tool_call(&loop);
	test_anthropic_empty_after_tool(&loop);
	test_cancel_from_usage_cb(&loop);
	test_request_opts(&loop);
	test_notify_separate(&loop);
	test_cancel_from_text_cb(&loop);
	test_anthropic_stream(&loop);
	test_recover_after_error(&loop);
	test_set_provider_after_error(&loop);
	test_parse_props();
	test_parse_models_list();
	test_parse_models_ctx_for();
	test_parse_model_ctx();
	test_clean_text();
	test_parse_vision();
	test_history_compact();
	test_history_compact_agentic();
	test_history_supersede();
	test_perm_deny(&loop);
	test_perm_no_prompt(&loop);
	test_perm_remember(&loop);
	test_perm_no_handler(&loop);
	test_hidden_tool(&loop);
	test_pre_tool_hooks(&loop);
	test_prompt_parts(&loop);
	test_output_cap_utf8(&loop);
	test_output_cut_tokens(&loop);
	test_list_models(&loop);
	test_list_dir(&loop);
	test_anthropic_stream_tool(&loop);
	uv_loop_close(&loop);

	/* clm_debug wrote time-stamped lines to CLM_DEBUG_LOG. */
	lf = lfd >= 0 ? fopen(logpath, "r") : NULL;
	CHECK(lf != NULL, "the debug log exists");
	if (lf != NULL) {
		size_t n = fread(logbuf, 1, sizeof(logbuf) - 1, lf);

		logbuf[n] = '\0';
		fclose(lf);
		CHECK(strstr(logbuf, "] posting body: {") != NULL,
		    "requests reach the debug log");
	}
	if (lfd >= 0)
		(void)unlink(logpath);

	return 0;
}

int
main(void)
{
	TAP_ADD("agent", test_agent_suite, NULL);
	return tap_run();
}
