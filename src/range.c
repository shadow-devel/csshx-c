/* Host range expansion, ported from csshx-swift's HostRange.swift:
 *   host[1-10]  host[a-f]  h[1,3,7]  192.168.0.0/24  host:[2200-2203]  host+4
 */
#include "csshx.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define NETMASK_MAX 65536

/* "1-5,9,c" -> items. Numeric ranges preserve zero padding. */
int range_parse_list(const char *pattern, strlist_t *out) {
    const char *comma = strchr(pattern, ',');
    if (comma) {
        char *copy = xstrdup(pattern);
        for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ","))
            range_parse_list(tok, out);
        free(copy);
        return 0;
    }

    const char *dash = strchr(pattern, '-');
    if (dash && dash != pattern && dash[1]) {
        char *lo = xstrndup(pattern, (size_t)(dash - pattern));
        const char *hi = dash + 1;

        char *e1, *e2;
        long a = strtol(lo, &e1, 10);
        long b = strtol(hi, &e2, 10);
        if (*e1 == '\0' && *e2 == '\0' && a <= b) {
            int width = (lo[0] == '0') ? (int)strlen(lo) : 0;
            for (long n = a; n <= b; n++)
                strlist_push(out, xasprintf("%0*ld", width, n));
            free(lo);
            return 0;
        }
        if (strlen(lo) == 1 && strlen(hi) == 1 &&
            isalpha((unsigned char)lo[0]) && isalpha((unsigned char)hi[0]) &&
            lo[0] <= hi[0]) {
            for (char c = lo[0]; c <= hi[0]; c++)
                strlist_push(out, xasprintf("%c", c));
            free(lo);
            return 0;
        }
        free(lo);
    }

    strlist_push(out, xstrdup(pattern));
    return 0;
}

static int resolve_ipv4(const char *host, uint32_t *ip) {
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) == 1) {
        *ip = ntohl(a.s_addr);
        return 0;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    for (struct addrinfo *p = res; p; p = p->ai_next) {
        if (p->ai_family == AF_INET) {
            *ip = ntohl(((struct sockaddr_in *)p->ai_addr)->sin_addr.s_addr);
            freeaddrinfo(res);
            return 0;
        }
    }
    freeaddrinfo(res);
    return -1;
}

static int expand_netmask(const char *host, const char *mask,
                          const char *user, const char *port, strlist_t *out) {
    uint32_t hostip;
    if (resolve_ipv4(host, &hostip) != 0) {
        warnmsg("Bad hostname in mask [%s]", host);
        return -1;
    }

    uint32_t maskbits;
    char *end;
    long cidr = strtol(mask, &end, 10);
    if (*end == '\0' && cidr >= 0 && cidr <= 32) {
        maskbits = (cidr == 0) ? 0 : (uint32_t)(~UINT32_C(0) << (32 - cidr));
    } else {
        struct in_addr m;
        if (inet_pton(AF_INET, mask, &m) != 1) {
            warnmsg("Bad netmask [%s]", mask);
            return -1;
        }
        maskbits = ntohl(m.s_addr);
    }

    uint32_t start = hostip;
    uint32_t endip = (~maskbits) | hostip;
    if (endip < start) return 0;
    uint64_t count = (uint64_t)endip - start + 1;
    if (count > NETMASK_MAX) {
        warnmsg("Netmask [%s/%s] expands to %llu hosts; refusing (max %d)",
                host, mask, (unsigned long long)count, NETMASK_MAX);
        return -1;
    }
    for (uint64_t ip = start; ip <= endip; ip++)
        strlist_push(out, xasprintf("%s%u.%u.%u.%u%s%s",
            user, (unsigned)(ip >> 24) & 0xFF, (unsigned)(ip >> 16) & 0xFF,
            (unsigned)(ip >> 8) & 0xFF, (unsigned)ip & 0xFF,
            *port ? ":" : "", port));
    return (int)count;
}

int range_expand(const char *pattern, strlist_t *out) {
    size_t before = out->n;

    /* repeat: host+N */
    const char *plus = strrchr(pattern, '+');
    if (plus && plus != pattern && plus[1]) {
        char *end;
        long count = strtol(plus + 1, &end, 10);
        if (*end == '\0' && count > 0) {
            char *base = xstrndup(pattern, (size_t)(plus - pattern));
            for (long i = 0; i < count; i++)
                strlist_push(out, xstrdup(base));
            free(base);
            return (int)(out->n - before);
        }
    }

    char *user = NULL, *host = NULL, *port = NULL;
    if (parse_user_host_port(pattern, &user, &host, &port) != 0) return 0;
    char *userpfx = user ? xasprintf("%s@", user) : xstrdup("");
    char *portsfx = port ? port : xstrdup("");

    int rc = 0;

    /* port range host:[2200-2203] */
    size_t plen = strlen(portsfx);
    if (plen >= 2 && portsfx[0] == '[' && portsfx[plen - 1] == ']') {
        char *inner = xstrndup(portsfx + 1, plen - 2);
        strlist_t items = {0};
        range_parse_list(inner, &items);
        for (size_t i = 0; i < items.n; i++)
            strlist_push(out, xasprintf("%s%s:%s", userpfx, host, items.items[i]));
        strlist_free(&items);
        free(inner);
        rc = (int)(out->n - before);
        goto done;
    }

    /* netmask a.b.c.d/N */
    char *slash = strchr(host, '/');
    if (slash) {
        *slash = '\0';
        rc = expand_netmask(host, slash + 1, userpfx, portsfx, out);
        goto done;
    }

    /* bracket range in hostname */
    char *open = strchr(host, '[');
    char *close = open ? strchr(open, ']') : NULL;
    if (open && close) {
        char *pre = xstrndup(host, (size_t)(open - host));
        char *inner = xstrndup(open + 1, (size_t)(close - open - 1));
        const char *post = close + 1;
        strlist_t items = {0};
        range_parse_list(inner, &items);
        for (size_t i = 0; i < items.n; i++)
            strlist_push(out, xasprintf("%s%s%s%s%s%s", userpfx, pre,
                items.items[i], post, *portsfx ? ":" : "", portsfx));
        strlist_free(&items);
        free(pre);
        free(inner);
        rc = (int)(out->n - before);
        goto done;
    }

done:
    free(user); free(host); free(portsfx); free(userpfx);
    return rc;
}
