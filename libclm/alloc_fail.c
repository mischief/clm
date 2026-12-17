// SPDX-License-Identifier: ISC
/*
 * Test only, built with -Dalloc_fail=true: library code allocates through
 * these. CLM_ALLOC_FAIL=SEED:N[:SKIP] fails about one call in N after the
 * first SKIP calls. See test/alloc_fail.sh.
 */
#undef malloc
#undef calloc
#undef realloc
#undef strdup
#undef strndup

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void *clm_af_malloc(size_t);
void *clm_af_calloc(size_t, size_t);
void *clm_af_realloc(void *, size_t);
char *clm_af_strdup(const char *);
char *clm_af_strndup(const char *, size_t);

static uint64_t af_seed;
static uint64_t af_rate; /* 0: never fail */
static uint64_t af_skip;
static _Atomic uint64_t af_calls;

/* splitmix64: the decision for call n depends only on the seed and n. */
static uint64_t
af_mix(uint64_t x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static bool
af_fail(void)
{
	uint64_t n;

	if (af_rate == 0)
		return false;
	n = atomic_fetch_add_explicit(&af_calls, 1, memory_order_relaxed);
	return n >= af_skip && af_mix(af_seed ^ n) % af_rate == 0;
}

void *
clm_af_malloc(size_t n)
{
	return af_fail() ? NULL : malloc(n);
}

void *
clm_af_calloc(size_t m, size_t n)
{
	return af_fail() ? NULL : calloc(m, n);
}

void *
clm_af_realloc(void *p, size_t n)
{
	return af_fail() ? NULL : realloc(p, n);
}

char *
clm_af_strdup(const char *s)
{
	return af_fail() ? NULL : strdup(s);
}

char *
clm_af_strndup(const char *s, size_t n)
{
	return af_fail() ? NULL : strndup(s, n);
}

__attribute__((constructor)) static void
af_init(void)
{
	const char *e = getenv("CLM_ALLOC_FAIL");
	char *end;

	if (e == NULL || *e == '\0')
		return;
	af_seed = strtoull(e, &end, 10);
	if (*end != ':')
		return;
	af_rate = strtoull(end + 1, &end, 10);
	if (*end == ':')
		af_skip = strtoull(end + 1, NULL, 10);
}
