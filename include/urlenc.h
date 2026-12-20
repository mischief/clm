/* SPDX-License-Identifier: ISC */
#ifndef CLM_URLENC_H
#define CLM_URLENC_H

#include <stddef.h>

/*
 * Percent-encode in for a URL query value: RFC 3986 unreserved bytes stay,
 * all others become %XX. Writes at most outlen - 1 bytes and a NUL, and
 * stops before an escape that does not fit. strlen(in) * 3 + 1 bytes always
 * fit. Returns the length written.
 */
static inline size_t
clm_url_escape(const char *in, char *out, size_t outlen)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t o = 0;

	if (outlen == 0)
		return 0;
	for (; *in != '\0' && o + 3 < outlen; in++) {
		unsigned char c = (unsigned char)*in;

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		    c == '.' || c == '~') {
			out[o++] = (char)c;
		} else {
			out[o++] = '%';
			out[o++] = hex[c >> 4];
			out[o++] = hex[c & 15];
		}
	}
	out[o] = '\0';
	return o;
}

#endif
