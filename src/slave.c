/* The slave process: runs in each tmux pane. Spawns ssh under a fresh pty,
 * mirrors the pane's stdin/stdout to it, and additionally feeds it
 * whatever the master broadcasts over the unix socket. */
#include "csshx.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t got_winch = 0;
static void on_winch(int sig) { (void)sig; got_winch = 1; }

static struct termios saved_tio;
static bool tio_saved = false;

static void term_raw(void) {
    struct termios t;
    if (tcgetattr(0, &t) != 0) return;
    if (!tio_saved) { saved_tio = t; tio_saved = true; }
    cfmakeraw(&t);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &t);
}

static void term_restore(void) {
    if (tio_saved) tcsetattr(0, TCSANOW, &saved_tio);
}

static void get_winsize(unsigned short *rows, unsigned short *cols) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ioctl(0, TIOCGWINSZ, &ws);
    *rows = ws.ws_row ? ws.ws_row : 24;
    *cols = ws.ws_col ? ws.ws_col : 80;
}

int slave_main(void) {
    if (!*cfg.slavehost) { warnmsg("No host name passed by launcher"); return 1; }
    if (!*cfg.sock) { warnmsg("--sock is required for --slave"); return 1; }

    char *user = NULL, *host = NULL, *port = NULL;
    if (parse_user_host_port(cfg.slavehost, &user, &host, &port) != 0) {
        warnmsg("Bad host [%s]", cfg.slavehost);
        return 1;
    }
    if (!user && *cfg.login) user = xstrdup(cfg.login);

    /* build ssh argv */
    strlist_t args = {0};
    strlist_push(&args, xstrdup(cfg.ssh));
    shell_words(cfg.ssh_args, &args);
    if (user) { strlist_push(&args, xstrdup("-l")); strlist_push(&args, xstrdup(user)); }
    if (port) { strlist_push(&args, xstrdup("-p")); strlist_push(&args, xstrdup(port)); }
    strlist_push(&args, xstrdup(host));
    if (*cfg.remote_command) strlist_push(&args, xstrdup(cfg.remote_command));
    strlist_push(&args, NULL);

    /* pane title (tmux picks up OSC 2) + clear */
    printf("\033]2;%s\007\033[2J\033[0;0H", cfg.slavehost);
    if (cfg.debug) {
        for (size_t i = 0; args.items[i]; i++) printf("%s ", args.items[i]);
        printf("\r\n");
    }
    fflush(stdout);

    unsigned short rows, cols;
    get_winsize(&rows, &cols);
    int ptyfd = -1;
    pid_t pid = pty_spawn(args.items, &ptyfd, rows, cols);
    if (pid <= 0 || ptyfd < 0) {
        warnmsg("Failed to spawn %s", cfg.ssh);
        return 1;
    }

    signal(SIGWINCH, on_winch);
    signal(SIGPIPE, SIG_IGN);
    term_raw();

    /* Master connection is attempted from inside the relay loop so ssh
     * output is never stalled or lost while the master starts up. */
    conn_t *sock = NULL;
    int connect_attempts = 0;
    double next_connect = 0;

    unsigned char buf[4096];
    bool stdin_open = true;
    int exit_status = 0;

    for (;;) {
        if (!sock && connect_attempts < 30) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            double now = (double)ts.tv_sec + ts.tv_nsec / 1e9;
            if (now >= next_connect) {
                connect_attempts++;
                next_connect = now + 0.5;
                int fd = net_connect_unix(cfg.sock);
                if (fd >= 0) {
                    sock = conn_new(fd);
                    char *greet = xasprintf("slave %d %s\n",
                                            cfg.slaveid, cfg.slavehost);
                    conn_queue(sock, greet, strlen(greet));
                    free(greet);
                    conn_flush(sock);
                } else if (connect_attempts == 30) {
                    warnmsg("Could not reach %s master at %s; running unlinked",
                            CSSHX_PROG, cfg.sock);
                }
            }
        }

        if (got_winch) {
            got_winch = 0;
            struct winsize ws;
            memset(&ws, 0, sizeof(ws));
            get_winsize(&ws.ws_row, &ws.ws_col);
            ioctl(ptyfd, TIOCSWINSZ, &ws);
        }

        struct pollfd fds[3];
        nfds_t nfds = 0;
        fds[nfds].fd = ptyfd;
        fds[nfds].events = POLLIN;
        fds[nfds++].revents = 0;
        int stdin_slot = -1, sock_slot = -1;
        if (stdin_open) {
            stdin_slot = (int)nfds;
            fds[nfds].fd = 0;
            fds[nfds].events = POLLIN;
            fds[nfds++].revents = 0;
        }
        if (sock && !sock->closed) {
            sock_slot = (int)nfds;
            fds[nfds].fd = sock->fd;
            fds[nfds].events = POLLIN | (sock->wlen ? POLLOUT : 0);
            fds[nfds++].revents = 0;
        }

        int n = poll(fds, nfds, 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* pty output -> pane (drained before anything can break the loop) */
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t r = read(ptyfd, buf, sizeof(buf));
            if (r > 0) write_all(1, buf, (size_t)r);
            else break;                            /* ssh exited */
        }

        /* pane keyboard -> pty */
        if (stdin_slot >= 0 && (fds[stdin_slot].revents & (POLLIN | POLLHUP))) {
            ssize_t r = read(0, buf, sizeof(buf));
            if (r > 0) {
                write_all(ptyfd, buf, (size_t)r);
            } else {
                stdin_open = false;                /* pane closed under us */
                kill(pid, SIGHUP);
            }
        }

        /* master broadcast -> pty */
        if (sock_slot >= 0 && sock) {
            short ev = fds[sock_slot].revents;
            if (ev & POLLOUT) {
                if (!conn_flush(sock)) { conn_free(sock); sock = NULL; }
            }
            if (sock && (ev & (POLLIN | POLLHUP))) {
                if (conn_fill(sock)) {
                    if (sock->rlen) {
                        write_all(ptyfd, sock->rbuf, sock->rlen);
                        sock->rlen = 0;
                    }
                } else {
                    conn_free(sock);
                    sock = NULL;
                }
            }
        }
    }

    close(ptyfd);
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) != pid) waitpid(pid, &status, 0);
    if (WIFEXITED(status)) exit_status = WEXITSTATUS(status);

    if (exit_status == 255 && stdin_open) {
        /* ssh itself failed (bad host, refused, auth...): exiting now would
         * make tmux close the pane and take the error with it. Hold the
         * pane, and our master connection so the master keeps it in the
         * grid, until a key is pressed here or the master goes away.
         * Broadcast input is drained and ignored. */
        printf("\r\n%s: ssh to %s failed (exit 255) - press any key to close",
               CSSHX_PROG, cfg.slavehost);
        fflush(stdout);
        for (;;) {
            struct pollfd hp[2];
            nfds_t hn = 0;
            hp[hn].fd = 0; hp[hn].events = POLLIN; hp[hn++].revents = 0;
            if (sock && !sock->closed) {
                hp[hn].fd = sock->fd; hp[hn].events = POLLIN; hp[hn++].revents = 0;
            }
            if (poll(hp, hn, -1) < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (hp[0].revents) break;              /* key pressed / pane gone */
            if (hn > 1 && hp[1].revents) {
                if (!conn_fill(sock)) break;       /* master exited */
                sock->rlen = 0;
            }
        }
    }

    if (sock) conn_free(sock);
    term_restore();
    printf("\r\n%s: ssh to %s exited\r\n", CSSHX_PROG, cfg.slavehost);
    free(user); free(host); free(port);
    return exit_status;
}
