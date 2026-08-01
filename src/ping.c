/* TCP-connect reachability filter (replaces Net::Ping from the original). */
#include "csshx.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define BATCH 128

typedef struct probe {
    char *host;
    unsigned short port;
    int fd;
    bool ok;
    bool done;
} probe_t;

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static int start_probe(probe_t *p) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%u", p->port);
    if (getaddrinfo(p->host, portstr, &hints, &res) != 0 || !res) return -1;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc == 0 || errno == EINPROGRESS) {
        p->fd = fd;
        return 0;
    }
    close(fd);
    return -1;
}

size_t ping_filter(hostspec_t *hosts, size_t n, int timeout_s, bool debug) {
    /* unique (host, port) probes; hosts sharing one probe share its fate */
    probe_t *probes = xmalloc(n * sizeof(probe_t));
    size_t nprobes = 0;
    int *probe_of = xmalloc(n * sizeof(int));   /* host index -> probe index */

    for (size_t i = 0; i < n; i++) {
        char *user = NULL, *host = NULL, *port = NULL;
        probe_of[i] = -1;
        if (parse_user_host_port(hosts[i].name, &user, &host, &port) != 0)
            continue;
        unsigned short pnum = 22;
        if (port && atoi(port) > 0) pnum = (unsigned short)atoi(port);
        for (size_t k = 0; k < nprobes; k++) {
            if (probes[k].port == pnum && !strcmp(probes[k].host, host)) {
                probe_of[i] = (int)k;
                break;
            }
        }
        if (probe_of[i] < 0) {
            probes[nprobes].host = xstrdup(host);
            probes[nprobes].port = pnum;
            probes[nprobes].fd = -1;
            probes[nprobes].ok = false;
            probes[nprobes].done = false;
            probe_of[i] = (int)nprobes++;
        }
        free(user); free(host); free(port);
    }

    for (size_t start = 0; start < nprobes; start += BATCH) {
        size_t end = start + BATCH < nprobes ? start + BATCH : nprobes;
        size_t active = 0;
        for (size_t k = start; k < end; k++) {
            if (start_probe(&probes[k]) == 0) active++;
            else probes[k].done = true;
        }

        double deadline = now_s() + timeout_s;
        while (active > 0) {
            double remain = deadline - now_s();
            if (remain <= 0) break;
            struct pollfd pfds[BATCH];
            size_t map[BATCH];
            nfds_t npfd = 0;
            for (size_t k = start; k < end; k++) {
                if (!probes[k].done && probes[k].fd >= 0) {
                    pfds[npfd].fd = probes[k].fd;
                    pfds[npfd].events = POLLOUT;
                    pfds[npfd].revents = 0;
                    map[npfd++] = k;
                }
            }
            if (npfd == 0) break;
            int rc = poll(pfds, npfd, (int)(remain * 1000));
            if (rc <= 0) break;
            for (nfds_t j = 0; j < npfd; j++) {
                if (!pfds[j].revents) continue;
                size_t k = map[j];
                int err = 0;
                socklen_t len = sizeof(err);
                getsockopt(probes[k].fd, SOL_SOCKET, SO_ERROR, &err, &len);
                probes[k].ok = (err == 0) && (pfds[j].revents & POLLOUT);
                probes[k].done = true;
                close(probes[k].fd);
                probes[k].fd = -1;
                active--;
                if (debug)
                    fprintf(stderr, "Ping %s: %s:%u\n",
                            probes[k].ok ? "Ack" : "fail",
                            probes[k].host, probes[k].port);
            }
        }
        for (size_t k = start; k < end; k++) {
            if (probes[k].fd >= 0) { close(probes[k].fd); probes[k].fd = -1; }
        }
    }

    /* compact the host list */
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
        bool keep = probe_of[i] >= 0 && probes[probe_of[i]].ok;
        if (keep) {
            hosts[out++] = hosts[i];
        } else {
            free(hosts[i].name);
            free(hosts[i].command);
        }
    }

    for (size_t k = 0; k < nprobes; k++) free(probes[k].host);
    free(probes);
    free(probe_of);
    return out;
}
