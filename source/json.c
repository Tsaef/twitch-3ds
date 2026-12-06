#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Position de la valeur associée à "key" (après les ':' et espaces).
static const char *find_value(const char *json, const char *key)
{
	if (!json)
		return NULL;
	char pat[64];
	snprintf(pat, sizeof pat, "\"%s\"", key);
	const char *p = json;
	while ((p = strstr(p, pat))) {
		p += strlen(pat);
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
			p++;
		if (*p == ':') {
			p++;
			while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
				p++;
			return p;
		}
	}
	return NULL;
}

static size_t put_utf8(char *out, unsigned cp)
{
	if (cp < 0x80) { out[0] = cp; return 1; }
	if (cp < 0x800) { out[0] = 0xC0 | (cp >> 6); out[1] = 0x80 | (cp & 63); return 2; }
	out[0] = 0xE0 | (cp >> 12);
	out[1] = 0x80 | ((cp >> 6) & 63);
	out[2] = 0x80 | (cp & 63);
	return 3;
}

bool json_str(const char *json, const char *key, char *out, size_t outsz)
{
	out[0] = 0;
	const char *p = find_value(json, key);
	if (!p || *p != '"')
		return false;
	p++;
	size_t n = 0;
	while (*p && *p != '"' && n + 4 < outsz) {
		if (*p == '\\' && p[1]) {
			p++;
			switch (*p) {
			case 'n': out[n++] = '\n'; break;
			case 't': out[n++] = '\t'; break;
			case 'r': break;
			case 'u': {
				char hex[5] = { 0 };
				strncpy(hex, p + 1, 4);
				n += put_utf8(out + n, (unsigned)strtoul(hex, NULL, 16));
				p += strlen(hex);
				break;
			}
			default: out[n++] = *p; break;
			}
			p++;
		} else {
			out[n++] = *p++;
		}
	}
	out[n] = 0;
	return true;
}

bool json_int(const char *json, const char *key, long *out)
{
	const char *p = find_value(json, key);
	if (!p || !(*p == '-' || (*p >= '0' && *p <= '9')))
		return false;
	*out = strtol(p, NULL, 10);
	return true;
}

bool json_bool(const char *json, const char *key, bool *out)
{
	const char *p = find_value(json, key);
	if (!p)
		return false;
	if (!strncmp(p, "true", 4)) { *out = true; return true; }
	if (!strncmp(p, "false", 5)) { *out = false; return true; }
	return false;
}

void json_escape(const char *in, char *out, size_t outsz)
{
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p && n + 7 < outsz; p++) {
		if (*p == '"' || *p == '\\') {
			out[n++] = '\\';
			out[n++] = *p;
		} else if (*p < 0x20) {
			n += snprintf(out + n, outsz - n, "\\u%04x", *p);
		} else {
			out[n++] = *p;
		}
	}
	out[n] = 0;
}
