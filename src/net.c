#include "csshx.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int fill_sockaddr(const char *path, struct sockaddr_un *addr) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr->sun_path)) return -1;
    strcpy(addr->sun_path, path);
    return 0;
}

int net_listen_unix(const char *path) {
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    if (fill_sockaddr(path, &addr) != 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 32) != 0) {
        close(fd);
        return -1;
    }
    chmod(path, 0700);
    return fd;
}

int net_connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    if (fill_sockaddr(path, &addr) != 0 ||
        connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

conn_t *conn_new(int fd) {
    conn_t *c = xmalloc(sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return c;
}

bool conn_fill(conn_t *c) {
    unsigned char tmp[4096];
    for (;;) {
        ssize_t n = read(c->fd, tmp, sizeof(tmp));
        if (n > 0) {
            if (c->rlen + (size_t)n > c->rcap) {
                c->rcap = (c->rlen + (size_t)n) * 2;
                c->rbuf = xrealloc(c->rbuf, c->rcap);
            }
            memcpy(c->rbuf + c->rlen, tmp, (size_t)n);
            c->rlen += (size_t)n;
            if ((size_t)n < sizeof(tmp)) return true;
        } else if (n == 0) {
            return false;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            if (errno == EINTR) continue;
            return false;
        }
    }
}

char *conn_take_line(conn_t *c) {
    unsigned char *nl = memchr(c->rbuf, '\n', c->rlen);
    if (!nl) return NULL;
    size_t len = (size_t)(nl - c->rbuf);
    char *line = xstrndup((char *)c->rbuf, len);
    size_t remain = c->rlen - len - 1;
    memmove(c->rbuf, nl + 1, remain);
    c->rlen = remain;
    return line;
}

void conn_queue(conn_t *c, const void *buf, size_t len) {
    if (c->wlen + len > c->wcap) {
        c->wcap = (c->wlen + len) * 2;
        c->wbuf = xrealloc(c->wbuf, c->wcap);
    }
    memcpy(c->wbuf + c->wlen, buf, len);
    c->wlen += len;
}

bool conn_flush(conn_t *c) {
    while (c->wlen > 0) {
        ssize_t n = write(c->fd, c->wbuf, c->wlen);
        if (n > 0) {
            memmove(c->wbuf, c->wbuf + n, c->wlen - (size_t)n);
            c->wlen -= (size_t)n;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            if (errno == EINTR) continue;
            return false;
        }
    }
    return true;
}

void conn_close(conn_t *c) {
    if (!c->closed) {
        c->closed = true;
        close(c->fd);
    }
}

void conn_free(conn_t *c) {
    conn_close(c);
    free(c->rbuf);
    free(c->wbuf);
    free(c);
}

bool write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (errno == EINTR || errno == EAGAIN) {
            usleep(1000);
        } else {
            return false;
        }
    }
    return true;
}
