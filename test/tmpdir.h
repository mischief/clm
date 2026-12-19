// SPDX-License-Identifier: ISC
#ifndef CLM_TEST_TMPDIR_H
#define CLM_TEST_TMPDIR_H

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* Room for a temp file template. Keep it short: a template can be a
 * directory for unix sockets, and their paths have a limit of 108 bytes. */
#define TEST_TMPL_MAX 64

/* Put a mkstemp or mkdtemp template for name in $TMPDIR. Use /tmp when
 * TMPDIR is not set or the template does not fit. */
static inline void
test_tmpl(char *buf, size_t len, const char *name)
{
	const char *dir = getenv("TMPDIR");
	int n = -1;

	if (dir != NULL && dir[0] != '\0')
		n = snprintf(buf, len, "%s/%s", dir, name);
	if (n < 0 || (size_t)n >= len)
		(void)snprintf(buf, len, "/tmp/%s", name);
}

/* Remove a test's XDG_RUNTIME_DIR and the clm/ directory the peer code
 * makes in it. Both must be empty. */
static inline void
test_rm_runtime(const char *dir)
{
	char sub[TEST_TMPL_MAX + 8];

	(void)snprintf(sub, sizeof(sub), "%s/clm", dir);
	(void)rmdir(sub);
	(void)rmdir(dir);
}

#endif
