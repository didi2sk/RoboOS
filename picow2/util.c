#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "robopico.h"

uint32_t ms_now(void) { return to_ms_since_boot(get_absolute_time()); }

/* appends printf text to dst (which must already be a string); returns the new length, never overflows */
int safe_cat(char *dst, size_t max, const char *fmt, ...) {
    size_t n = strlen(dst);
    if (n + 1 >= max) return (int)n;
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(dst + n, max - n, fmt, ap);
    va_end(ap);
    if (r < 0) { dst[n] = 0; return (int)n; }
    if ((size_t)r >= max - n) dst[max - 1] = 0;
    return (int)strlen(dst);
}

/* very small JSON reader: finds "key": and copies a string / number / true / false value. NULL if the key is missing */
const char *json_get(const char *body, const char *key, char *out, size_t max) {
    char pat[40]; snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = body;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + strlen(pat);
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') { p = q; continue; }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        size_t n = 0;
        if (*q == '"') {
            q++;
            while (*q && *q != '"' && n + 1 < max) {
                if (*q == '\\' && q[1]) {
                    q++;
                    char c = *q;
                    out[n++] = c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c;
                    q++;
                } else out[n++] = *q++;
            }
        } else {
            while (*q && *q != ',' && *q != '}' && *q != ' ' && *q != '\r' && *q != '\n' && n + 1 < max) out[n++] = *q++;
        }
        out[n] = 0;
        return out;
    }
    return NULL;
}

/* JSON string escape (no quotes added); returns the length written */
size_t json_esc(char *dst, size_t max, const char *src) {
    size_t n = 0;
    for (; *src && n + 7 < max; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') { dst[n++] = '\\'; dst[n++] = c; }
        else if (c == '\n') { dst[n++] = '\\'; dst[n++] = 'n'; }
        else if (c < 32 || c > 126) dst[n++] = '?';
        else dst[n++] = c;
    }
    if (max) dst[n] = 0;
    return n;
}

/* constant-time token check; a token shorter than 8 characters keeps the API closed */
bool token_ok(const char *given) {
    size_t tl = strlen(cfg.token);
    if (tl < 8 || !given) return false;
    size_t gl = strlen(given);
    unsigned diff = (unsigned)(tl ^ gl);
    for (size_t i = 0; i < tl; i++) diff |= (unsigned char)cfg.token[i] ^ (unsigned char)(i < gl ? given[i] : 0);
    return diff == 0;
}
