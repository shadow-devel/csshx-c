#include "csshx.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) die("out of memory");
    return q;
}

char *xstrdup(const char *s) {
    char *p = strdup(s ? s : "");
    if (!p) die("out of memory");
    return p;
}

char *xstrndup(const char *s, size_t n) {
    char *p = strndup(s, n);
    if (!p) die("out of memory");
    return p;
}

char *xasprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *out = NULL;
    if (vasprintf(&out, fmt, ap) < 0) die("out of memory");
    va_end(ap);
    return out;
}

void warnmsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, CSSHX_PROG ": ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\r\n");
    va_end(ap);
}

void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, CSSHX_PROG ": ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\r\n");
    va_end(ap);
    exit(1);
}

void strlist_push(strlist_t *l, char *s) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->items = xrealloc(l->items, l->cap * sizeof(char *));
    }
    l->items[l->n++] = s;
}

void strlist_free(strlist_t *l) {
    for (size_t i = 0; i < l->n; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->n = l->cap = 0;
}

char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

char *shell_quote(const char *s) {
    bool safe = *s != '\0';
    for (const char *p = s; *p; p++) {
        if (!(isalnum((unsigned char)*p) || strchr("@%+=:,./-_", *p))) {
            safe = false;
            break;
        }
    }
    if (safe) return xstrdup(s);

    /* wrap in single quotes, ' -> '\'' */
    size_t len = 2;
    for (const char *p = s; *p; p++) len += (*p == '\'') ? 4 : 1;
    char *out = xmalloc(len + 1);
    char *o = out;
    *o++ = '\'';
    for (const char *p = s; *p; p++) {
        if (*p == '\'') { memcpy(o, "'\\''", 4); o += 4; }
        else *o++ = *p;
    }
    *o++ = '\'';
    *o = '\0';
    return out;
}

char *shell_join(char *const argv[], int argc) {
    size_t len = 0;
    char **quoted = xmalloc((size_t)argc * sizeof(char *));
    for (int i = 0; i < argc; i++) {
        quoted[i] = shell_quote(argv[i]);
        len += strlen(quoted[i]) + 1;
    }
    char *out = xmalloc(len + 1);
    char *o = out;
    for (int i = 0; i < argc; i++) {
        if (i) *o++ = ' ';
        size_t l = strlen(quoted[i]);
        memcpy(o, quoted[i], l);
        o += l;
        free(quoted[i]);
    }
    *o = '\0';
    free(quoted);
    return out;
}

/* Minimal shell-style word splitting (single/double quotes, backslash). */
int shell_words(const char *s, strlist_t *out) {
    const char *p = s;
    char *cur = xmalloc(strlen(s) + 1);
    size_t cl = 0;
    bool started = false;

    while (*p) {
        if (isspace((unsigned char)*p)) {
            if (started) {
                cur[cl] = '\0';
                strlist_push(out, xstrdup(cur));
                cl = 0;
                started = false;
            }
            p++;
        } else if (*p == '\'') {
            started = true;
            p++;
            while (*p && *p != '\'') cur[cl++] = *p++;
            if (*p) p++;
        } else if (*p == '"') {
            started = true;
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1] && strchr("\"\\$`", p[1])) p++;
                cur[cl++] = *p++;
            }
            if (*p) p++;
        } else if (*p == '\\') {
            started = true;
            p++;
            if (*p) cur[cl++] = *p++;
        } else {
            started = true;
            cur[cl++] = *p++;
        }
    }
    if (started) {
        cur[cl] = '\0';
        strlist_push(out, xstrdup(cur));
    }
    free(cur);
    return 0;
}

int parse_user_host_port(const char *s, char **user, char **host, char **port) {
    *user = *host = *port = NULL;
    const char *rest = s;
    const char *at = strchr(rest, '@');
    if (at) {
        if (at == rest) return -1;
        *user = xstrndup(rest, (size_t)(at - rest));
        rest = at + 1;
    }
    const char *colon = strchr(rest, ':');
    if (colon) {
        *port = xstrdup(colon + 1);
        *host = xstrndup(rest, (size_t)(colon - rest));
    } else {
        *host = xstrdup(rest);
    }
    if (!**host) {
        free(*user); free(*host); free(*port);
        *user = *host = *port = NULL;
        return -1;
    }
    return 0;
}

int parse_color(const char *s, unsigned rgb[3]) {
    while (isspace((unsigned char)*s)) s++;
    if (*s == '{') {
        unsigned r, g, b;
        if (sscanf(s, "{ %u , %u , %u }", &r, &g, &b) == 3 &&
            r <= 65535 && g <= 65535 && b <= 65535) {
            rgb[0] = r / 257; rgb[1] = g / 257; rgb[2] = b / 257;
            return 0;
        }
        return -1;
    }
    if (strlen(s) >= 6) {
        unsigned v;
        char hex[7];
        memcpy(hex, s, 6);
        hex[6] = '\0';
        for (int i = 0; i < 6; i++)
            if (!isxdigit((unsigned char)hex[i])) return -1;
        v = (unsigned)strtoul(hex, NULL, 16);
        rgb[0] = (v >> 16) & 0xFF; rgb[1] = (v >> 8) & 0xFF; rgb[2] = v & 0xFF;
        return 0;
    }
    return -1;
}
