// SPDX-License-Identifier: ISC
/* Unit test for the subscription-OAuth helpers, login and token refresh
 * (libclmfront/oauth.c). It includes the .c to reach the static helpers.
 * The real transport runs once against a local server; after that, the
 * oauth_http_post pointer sends every request to fake_http_post. */
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#include "fileio.h"
#include "tmpdir.h"
#include "../libclmfront/oauth.c"

static int fails;

/* ---- fake token endpoint (rotates refresh tokens like the real one) ---- */

static pthread_mutex_t fake_mtx = PTHREAD_MUTEX_INITIALIZER;
static char fake_srv_refresh[64] = "S0";
static int fake_refresh_count = 0; /* successful rotations */
static int fake_invalid_grant = 0; /* rejected refresh attempts */
static int fake_reject_all = 0;    /* if set, reject even a valid token */

static void
fake_reset(void)
{
	pthread_mutex_lock(&fake_mtx);
	(void)snprintf(fake_srv_refresh, sizeof(fake_srv_refresh), "S0");
	fake_refresh_count = 0;
	fake_invalid_grant = 0;
	fake_reject_all = 0;
	pthread_mutex_unlock(&fake_mtx);
}

/* The fake's "server-side" current refresh token. */
static const char *
fake_curr_refresh(void)
{
	return fake_srv_refresh;
}

static int
fake_http_post(const char *url, const char *body, int *code, char **resp)
{
	cJSON *obj = cJSON_Parse(body);
	cJSON *gt, *rtobj;
	const char *gt_s, *rt_s;
	(void)url;

	pthread_mutex_lock(&fake_mtx);
	gt = cJSON_GetObjectItem(obj, "grant_type");
	gt_s = cJSON_GetStringValue(gt);
	if (gt_s != NULL && strcmp(gt_s, "refresh_token") == 0) {
		rtobj = cJSON_GetObjectItem(obj, "refresh_token");
		rt_s = cJSON_GetStringValue(rtobj);
		if (!fake_reject_all && rt_s != NULL &&
		    strcmp(rt_s, fake_srv_refresh) == 0) {
			cJSON *resp_o = cJSON_CreateObject();
			cJSON *scope_arr;

			fake_refresh_count++;
			(void)snprintf(fake_srv_refresh,
			    sizeof(fake_srv_refresh), "S%d",
			    fake_refresh_count);
			cJSON_AddStringToObject(resp_o, "access_token", "AT");
			cJSON_AddStringToObject(
			    resp_o, "refresh_token", fake_srv_refresh);
			cJSON_AddNumberToObject(resp_o, "expires_in", 3600);
			cJSON_AddNumberToObject(
			    resp_o, "refresh_token_expires_in", 86400 * 30);
			scope_arr = cJSON_CreateArray();
			cJSON_AddItemToArray(
			    scope_arr, cJSON_CreateString("user:profile"));
			cJSON_AddItemToObject(resp_o, "scope", scope_arr);
			*code = 200;
			*resp = cJSON_PrintUnformatted(resp_o);
			cJSON_Delete(resp_o);
		} else {
			fake_invalid_grant++;
			*code = 400;
			*resp =
			    strdup("{\"type\":\"error\",\"error\":{\"type\":"
			           "\"invalid_grant\",\"message\":\"token "
			           "rotated\"}}");
		}
	} else if (gt_s != NULL && strcmp(gt_s, "authorization_code") == 0) {
		const char *c =
		    cJSON_GetStringValue(cJSON_GetObjectItem(obj, "code"));
		const char *v = cJSON_GetStringValue(
		    cJSON_GetObjectItem(obj, "code_verifier"));
		const char *s =
		    cJSON_GetStringValue(cJSON_GetObjectItem(obj, "state"));

		if (c != NULL && strcmp(c, "GOODCODE") == 0 && v != NULL &&
		    strcmp(v, "VER") == 0 && s != NULL &&
		    strcmp(s, "ST") == 0) {
			*code = 200;
			*resp = strdup("{\"access_token\":\"XAT\","
			               "\"refresh_token\":\"XRT\","
			               "\"expires_in\":3600,"
			               "\"scope\":\"user:inference\"}");
		} else {
			*code = 400;
			*resp = strdup("{\"error\":\"invalid_grant\","
			               "\"error_description\":\"bad code\"}");
		}
	} else {
		*code = 400;
		*resp = strdup(
		    "{\"type\":\"error\",\"error\":{\"type\":"
		    "\"invalid_request_error\",\"message\":\"bad grant\"}}");
	}
	cJSON_Delete(obj);
	pthread_mutex_unlock(&fake_mtx);
	return 0;
}

/* ---- SHA-256 / b64url / PKCE ---- */

static void
check_sha256(void)
{
	struct clm_sha256 sh;
	unsigned char d[CLM_SHA256_DIGEST];
	const char *want = "ba7816bf8f01cfea414140de5dae2223"
	                   "b00361a396177a9cb410ff61f20015ad";
	char got[80];
	int i;
	size_t o = 0;

	clm_sha256_init(&sh);
	clm_sha256_update(&sh, "abc", 3);
	clm_sha256_final(&sh, d);
	for (i = 0; i < CLM_SHA256_DIGEST; i++)
		o += (size_t)snprintf(got + o, sizeof(got) - o, "%02x", d[i]);
	if (strcmp(got, want) != 0) {
		clm_dprintf(STDOUT_FILENO, "  FAIL sha256(abc): %s\n", got);
		fails++;
	} else {
		clm_dprintf(STDOUT_FILENO, "  ok sha256(abc)\n");
	}
}

static void
check_b64url(void)
{
	char b[128];

	b64url_encode((const unsigned char *)"any carnal pleasure.", 20, b);
	if (strcmp(b, "YW55IGNhcm5hbCBwbGVhc3VyZS4") != 0) {
		clm_dprintf(STDOUT_FILENO, "  FAIL b64url: %s\n", b);
		fails++;
	} else {
		clm_dprintf(STDOUT_FILENO, "  ok b64url\n");
	}
}

static void
check_pkce(void)
{
	char v[128], c[64], c2[64];
	struct clm_sha256 sh;
	unsigned char d[CLM_SHA256_DIGEST];
	size_t i;

	if (clm_oauth_pkce(v, sizeof(v), c, sizeof(c)) != 0) {
		clm_dprintf(STDOUT_FILENO, "  FAIL pkce generation\n");
		fails++;
		return;
	}
	if (strlen(v) != 86) {
		clm_dprintf(
		    STDOUT_FILENO, "  FAIL verifier len %zu\n", strlen(v));
		fails++;
	}
	if (strlen(c) != 43) {
		clm_dprintf(
		    STDOUT_FILENO, "  FAIL challenge len %zu\n", strlen(c));
		fails++;
	}
	for (i = 0; i < strlen(v); i++) {
		char ch = v[i];
		if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
		        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) {
			clm_dprintf(STDOUT_FILENO,
			    "  FAIL verifier charset at %zu\n", i);
			fails++;
			break;
		}
	}
	clm_sha256_init(&sh);
	clm_sha256_update(&sh, v, strlen(v));
	clm_sha256_final(&sh, d);
	b64url_encode(d, CLM_SHA256_DIGEST, c2);
	if (strcmp(c, c2) != 0) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL challenge != b64url(sha256(verifier))\n");
		fails++;
	} else {
		clm_dprintf(STDOUT_FILENO, "  ok pkce\n");
	}
}

/* ---- token-store resolve / refresh (fake transport, no network) ---- */

static char *
temp_store_path(void)
{
	const char *scratch = getenv("CLM_SCRATCH");
	char tmpl[1024];
	int fd;

	if (scratch != NULL && scratch[0] != '\0')
		(void)snprintf(
		    tmpl, sizeof(tmpl), "%s/oauth-test-store-XXXXXX", scratch);
	else
		test_tmpl(tmpl, sizeof(tmpl), "oauth-test-store-XXXXXX");
	fd = mkstemp(tmpl);
	if (fd < 0)
		return NULL;
	close(fd);
	(void)unlink(tmpl);
	return strdup(tmpl);
}

/* Remove a store and the lock file that store_lock leaves beside it. */
static void
remove_store(const char *path)
{
	char lk[1024];

	(void)snprintf(lk, sizeof(lk), "%s.lock", path);
	(void)unlink(path);
	(void)unlink(lk);
}

/* Write a store with the given access/refresh tokens and lifetime. */
static void
write_store(
    const char *path, const char *access, const char *refresh, long expires_in)
{
	(void)clm_oauth_store_save(path, CLM_ANTHROPIC_OAUTH_CLIENT_ID, access,
	    refresh, expires_in, expires_in, "user:profile");
}

static void
check_resolve_fresh(void)
{
	char *path = temp_store_path();
	char *tok = NULL, *err = NULL;
	int rc;

	if (path == NULL) {
		fails++;
		return;
	}
	fake_reset();
	write_store(path, "AT0", "RT0", 86400 * 30); /* valid for a month */
	fake_reject_all = 1; /* any refresh attempt must fail */
	rc = clm_oauth_resolve(path, NULL, &tok, &err);
	if (!(rc == 0 && tok != NULL && strcmp(tok, "AT0") == 0)) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL resolve uses fresh access without network "
		    "(rc=%d err=%s)\n",
		    rc, err ? err : "?");
		fails++;
	} else {
		clm_dprintf(STDOUT_FILENO,
		    "  ok resolve uses fresh access without network\n");
	}
	if (fake_refresh_count != 0) {
		clm_dprintf(
		    STDOUT_FILENO, "  FAIL resolve refreshed a fresh token\n");
		fails++;
	}
	free(tok);
	free(err);
	remove_store(path);
	free(path);
}

static void
check_resolve_expired_refreshes(void)
{
	char *path = temp_store_path();
	char *tok = NULL, *err = NULL;
	int rc;

	if (path == NULL) {
		fails++;
		return;
	}
	fake_reset();
	write_store(path, "AT0", fake_curr_refresh(), -3600); /* expired */
	rc = clm_oauth_resolve(path, NULL, &tok, &err);
	if (!(rc == 0 && tok != NULL && strcmp(tok, "AT0") != 0)) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL expired access triggers refresh (rc=%d err=%s)\n",
		    rc, err ? err : "?");
		fails++;
	} else {
		clm_dprintf(
		    STDOUT_FILENO, "  ok expired access triggers refresh\n");
	}
	if (fake_refresh_count != 1) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL expected 1 refresh, saw %d\n", fake_refresh_count);
		fails++;
	}
	if (strcmp(fake_curr_refresh(), "S1") != 0) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL server refresh token advanced to S1\n");
		fails++;
	}
	/* Store must now hold the refreshed access token and rotated refresh.
	 */
	{
		struct clm_oauth_store st;

		if (clm_oauth_store_load(path, &st) != 0 ||
		    st.access_token == NULL ||
		    strcmp(st.access_token, "AT") != 0 ||
		    st.refresh_token == NULL ||
		    strcmp(st.refresh_token, "S1") != 0) {
			clm_dprintf(STDOUT_FILENO,
			    "  FAIL store holds rotated pair after refresh\n");
			fails++;
		} else {
			clm_dprintf(STDOUT_FILENO,
			    "  ok store holds rotated pair after refresh\n");
		}
		clm_oauth_store_free(&st);
	}
	free(tok);
	free(err);
	remove_store(path);
	free(path);
}

static void
check_resolve_revoked_errors(void)
{
	char *path = temp_store_path();
	char *tok = NULL, *err = NULL;
	int rc;

	if (path == NULL) {
		fails++;
		return;
	}
	fake_reset();
	write_store(path, "AT0", "RT0", -3600);
	fake_reject_all = 1;
	rc = clm_oauth_resolve(path, NULL, &tok, &err);
	if (rc == 0) {
		clm_dprintf(
		    STDOUT_FILENO, "  FAIL revoked refresh should fail\n");
		fails++;
	} else if (err == NULL || strstr(err, "re-authorize") == NULL ||
	    strstr(err, "invalid_grant (token rotated)") == NULL) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL revoked refresh error mentions re-authorize: %s\n",
		    err ? err : "(null)");
		fails++;
	} else {
		clm_dprintf(STDOUT_FILENO,
		    "  ok revoked refresh reports re-authorize\n");
	}
	if (fake_invalid_grant != 1) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL revoked refresh is tried once, saw %d\n",
		    fake_invalid_grant);
		fails++;
	}
	free(tok);
	free(err);
	remove_store(path);
	free(path);
}

/* ---- concurrency: two sessions sharing one store ---- */

struct resolve_arg {
	const char *path;
	int rc;
	char *tok;
};

static void *
resolver_thread(void *arg)
{
	struct resolve_arg *a = arg;
	char *err = NULL;

	a->rc = clm_oauth_resolve(a->path, NULL, &a->tok, &err);
	free(err);
	return NULL;
}

static void
check_concurrent_resolve(void)
{
	char *path = temp_store_path();
	pthread_t t1, t2;
	struct resolve_arg a = {0}, b = {0};
	int ok;

	if (path == NULL) {
		fails++;
		return;
	}
	fake_reset();
	write_store(path, "AT0", fake_curr_refresh(), -3600); /* both expired */

	a.path = path;
	b.path = path;
	pthread_create(&t1, NULL, resolver_thread, &a);
	pthread_create(&t2, NULL, resolver_thread, &b);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);

	ok = a.rc == 0 && b.rc == 0 && a.tok != NULL && b.tok != NULL;
	if (!ok) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL concurrent resolves both succeed (a=%d b=%d)\n",
		    a.rc, b.rc);
		fails++;
	}
	if (fake_refresh_count != 1) {
		clm_dprintf(STDOUT_FILENO,
		    "  FAIL concurrent resolves did exactly 1 refresh, saw "
		    "%d\n",
		    fake_refresh_count);
		fails++;
	} else {
		clm_dprintf(STDOUT_FILENO,
		    "  ok concurrent resolves: 1 refresh, both got tokens\n");
	}
	free(a.tok);
	free(b.tok);
	remove_store(path);
	free(path);
}

static void
check(int ok, const char *what)
{
	clm_dprintf(STDOUT_FILENO, "  %s %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		fails++;
}

/* ---- login: code exchange and store ---- */

static void
check_exchange_and_save(void)
{
	char *path = temp_store_path();
	char *err = NULL;
	struct clm_oauth_store st;
	int rc;

	if (path == NULL) {
		fails++;
		return;
	}
	rc = clm_oauth_exchange_and_save(path, "GOODCODE", "VER", "ST", &err);
	check(rc == 0 && err == NULL, "exchange and save succeeds");
	rc = clm_oauth_store_load(path, &st);
	check(rc == 0 && st.access_token != NULL &&
	        strcmp(st.access_token, "XAT") == 0 &&
	        st.refresh_token != NULL &&
	        strcmp(st.refresh_token, "XRT") == 0,
	    "exchange writes the token pair to the store");
	if (rc == 0)
		clm_oauth_store_free(&st);
	remove_store(path);

	rc = clm_oauth_exchange_and_save(path, "BADCODE", "VER", "ST", &err);
	check(rc != 0 && err != NULL &&
	        strcmp(err, "invalid_grant (bad code)") == 0,
	    "a refused exchange reports the server's error");
	check(access(path, F_OK) != 0, "a refused exchange writes no store");
	free(err);
	remove_store(path);
	free(path);
}

/* scopes_join: strings joined by single spaces, other entries skipped. */
static void
check_scopes_join(void)
{
	static const struct {
		const char *json;
		const char *want; /* NULL: no result */
	} cases[] = {
	    {"[]", NULL},
	    {"[1, true]", NULL},
	    {"{\"a\":\"b\"}", NULL},
	    {"[\"user:inference\"]", "user:inference"},
	    {"[\"a\", 2, \"bc\", null, \"\", \"d\"]", "a bc  d"},
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		cJSON *j = cJSON_Parse(cases[i].json);
		char *got = scopes_join(j);

		check(cases[i].want == NULL
		        ? got == NULL
		        : got != NULL && strcmp(got, cases[i].want) == 0,
		    "scopes_join joins the string entries");
		free(got);
		cJSON_Delete(j);
	}
	check(scopes_join(NULL) == NULL, "scopes_join takes NULL");
}

/* strecpy stops at the end pointer, terminates, and chains. */
static void
check_strecpy(void)
{
	char buf[8];
	char *e = buf + sizeof(buf);
	char *p;

	p = strecpy(buf, e, "abc");
	p = strecpy(p, e, "de");
	check(p == buf + 5 && strcmp(buf, "abcde") == 0, "strecpy chains");
	p = strecpy(p, e, "fghij");
	check(p == e - 1 && strcmp(buf, "abcdefg") == 0,
	    "strecpy stops at the end and terminates");
	check(strecpy(p, e, "x") == e - 1 && strcmp(buf, "abcdefg") == 0,
	    "strecpy at the end copies nothing");
}

/* The Anthropic error shape: {"error":{"type","message"}}. */
static void
check_error_object(void)
{
	char *at = NULL, *rt = NULL, *eb = NULL;
	long ei, rei;
	int rc;

	fake_reset();
	fake_reject_all = 1;
	rc = token_post("u",
	    "{\"grant_type\":\"refresh_token\",\"refresh_token\":\"S0\"}", &at,
	    &rt, &ei, &rei, NULL, &eb);
	check(rc == -2 && eb != NULL &&
	        strcmp(eb, "invalid_grant (token rotated)") == 0,
	    "an error object reads as type (message)");
	free(eb);
}

static void
check_expand(void)
{
	char *p;

	setenv("HOME", "/home/test", 1);
	p = clm_oauth_expand("~/x/y");
	check(p != NULL && strcmp(p, "/home/test/x/y") == 0,
	    "expand replaces ~/ with HOME");
	free(p);
	p = clm_oauth_expand("/abs");
	check(p != NULL && strcmp(p, "/abs") == 0, "expand copies other paths");
	free(p);
	check(clm_oauth_expand(NULL) == NULL, "expand of NULL is NULL");
}

/* ---- the real transport, against a local one-shot server ---- */

struct one_shot {
	int lfd;
	char req[4096];
};

static void *
one_shot_serve(void *arg)
{
	struct one_shot *o = arg;
	static const char reply[] = "HTTP/1.1 200 OK\r\n"
	                            "Content-Type: application/json\r\n"
	                            "Content-Length: 11\r\n"
	                            "Connection: close\r\n\r\n"
	                            "{\"ok\":true}";
	size_t len = 0;
	int fd = accept(o->lfd, NULL, NULL);

	if (fd < 0)
		return NULL;
	/* The request is small; read until the body's closing brace. */
	while (len < sizeof(o->req) - 1) {
		ssize_t n = read(fd, o->req + len, sizeof(o->req) - 1 - len);

		if (n <= 0)
			break;
		len += (size_t)n;
		o->req[len] = '\0';
		if (strstr(o->req, "\r\n\r\n") != NULL &&
		    o->req[len - 1] == '}')
			break;
	}
	if (write(fd, reply, sizeof(reply) - 1) < 0)
		clm_dprintf(
		    STDERR_FILENO, "one_shot write: %s\n", strerror(errno));
	close(fd);
	return NULL;
}

static void
check_http_post_json(void)
{
	struct one_shot o = {0};
	struct sockaddr_in sa = {0};
	socklen_t sl = sizeof(sa);
	pthread_t t;
	char url[64], *resp = NULL;
	int code = 0, rc;

	o.lfd = socket(AF_INET, SOCK_STREAM, 0);
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (o.lfd < 0 || bind(o.lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    listen(o.lfd, 1) != 0 ||
	    getsockname(o.lfd, (struct sockaddr *)&sa, &sl) != 0) {
		check(0, "local server starts");
		return;
	}
	(void)snprintf(
	    url, sizeof(url), "http://127.0.0.1:%d/token", ntohs(sa.sin_port));
	pthread_create(&t, NULL, one_shot_serve, &o);
	rc = http_post_json(url, "{\"a\":1}", &code, &resp);
	pthread_join(t, NULL);
	close(o.lfd);
	check(rc == 0 && code == 200 && resp != NULL &&
	        strcmp(resp, "{\"ok\":true}") == 0,
	    "http_post_json returns status and body");
	check(strstr(o.req, "Content-Type: application/json") != NULL &&
	        strstr(o.req, "anthropic-beta: oauth-") != NULL &&
	        strstr(o.req, "{\"a\":1}") != NULL,
	    "http_post_json sends the JSON body and headers");
	free(resp);
	resp = NULL;
	check(http_post_json("http://127.0.0.1:1/", "{}", &code, &resp) == -1 &&
	        resp == NULL,
	    "http_post_json fails on a refused connection");
}

int
main(void)
{
	check_http_post_json();
	oauth_http_post = fake_http_post;
	check_exchange_and_save();
	check_scopes_join();
	check_strecpy();
	check_error_object();
	check_expand();
	check_sha256();
	check_b64url();
	check_pkce();
	check_resolve_fresh();
	check_resolve_expired_refreshes();
	check_resolve_revoked_errors();
	check_concurrent_resolve();
	if (fails != 0) {
		clm_dprintf(
		    STDOUT_FILENO, "oauth: %d check(s) failed\n", fails);
		return 1;
	}
	clm_dprintf(STDOUT_FILENO, "oauth: all checks passed\n");
	return 0;
}
