/* The launcher: what runs when you type `csshx-c host1 host2 ...`.
 * Creates a tmux session (or window, when already inside tmux) with the
 * master pane, splits one pane per host, reports pane ids to the master
 * over the unix socket, then attaches. */
#include "csshx.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *self_command(const char *selfpath, const char *mode,
                          const char *sock, const hostspec_t *host, int id) {
    strlist_t args = {0};
    strlist_push(&args, xstrdup(selfpath));
    strlist_push(&args, xstrdup(mode));
    strlist_push(&args, xstrdup("--sock"));
    strlist_push(&args, xstrdup(sock));
    if (cfg.debug) {
        strlist_push(&args, xstrdup("--debug"));
        strlist_push(&args, xasprintf("%d", cfg.debug));
    }
    if (*cfg.login) {
        strlist_push(&args, xstrdup("--login"));
        strlist_push(&args, xstrdup(cfg.login));
    }
    for (size_t i = 0; i < cfg.config_files.n; i++) {
        strlist_push(&args, xstrdup("--config"));
        strlist_push(&args, xstrdup(cfg.config_files.items[i]));
    }
    if (host) {
        strlist_push(&args, xstrdup("--slavehost"));
        strlist_push(&args, xstrdup(host->name));
        strlist_push(&args, xstrdup("--slaveid"));
        strlist_push(&args, xasprintf("%d", id));
        strlist_push(&args, xstrdup("--ssh"));
        strlist_push(&args, xstrdup(cfg.ssh));
        strlist_push(&args, xstrdup("--ssh_args"));
        strlist_push(&args, xstrdup(cfg.ssh_args));
        const char *rc = host->command ? host->command : cfg.remote_command;
        if (rc && *rc) {
            strlist_push(&args, xstrdup("--remote_command"));
            strlist_push(&args, xstrdup(rc));
        }
    } else {
        strlist_push(&args, xstrdup("--tile_x"));
        strlist_push(&args, xasprintf("%d", cfg.tile_x));
        strlist_push(&args, xstrdup("--tile_y"));
        strlist_push(&args, xasprintf("%d", cfg.tile_y));
        strlist_push(&args, xstrdup("--master_rows"));
        strlist_push(&args, xasprintf("%d", cfg.master_rows));
    }
    char *cmd = shell_join(args.items, (int)args.n);
    strlist_free(&args);
    return cmd;
}

/* Send one protocol line to the master and wait (briefly) until it is
 * written, so the master hears about each pane as soon as it exists. */
static void send_line(conn_t *conn, const char *line) {
    conn_queue(conn, line, strlen(line));
    for (int i = 0; i < 100 && conn->wlen > 0; i++) {
        struct pollfd p = { .fd = conn->fd, .events = POLLOUT, .revents = 0 };
        if (poll(&p, 1, 100) > 0 && !conn_flush(conn)) break;
    }
}

int launcher_main(const char *selfpath) {
    if (!tmux_available())
        die("tmux is required but was not found in PATH");

    hostspec_t *hosts = NULL;
    int nhosts = config_all_hosts(&hosts);
    if (nhosts < 0) return 1;

    /* socket path */
    char *sock;
    if (*cfg.sock) {
        sock = xstrdup(cfg.sock);
    } else {
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp) tmp = "/tmp";
        char *tmpl = xasprintf("%s/%s.XXXXXX", tmp, CSSHX_PROG);
        if (!mkdtemp(tmpl)) die("mkdtemp %s: %s", tmpl, strerror(errno));
        sock = xasprintf("%s/sock", tmpl);
        free(tmpl);
    }
    free(cfg.sock);
    cfg.sock = xstrdup(sock);

    bool inside = tmux_inside();
    char session[64] = "";
    char master_pane[64] = "";

    char *master_cmd = self_command(selfpath, "--master", sock, NULL, 0);
    int rc;
    if (inside) {
        rc = tmux_run(master_pane, sizeof(master_pane),
                      "new-window", "-P", "-F", "#{pane_id}",
                      "-n", "cluster", master_cmd, (char *)NULL);
    } else {
        snprintf(session, sizeof(session), "csshx-%d", (int)getpid());
        rc = tmux_run(master_pane, sizeof(master_pane),
                      "new-session", "-d", "-P", "-F", "#{pane_id}",
                      "-s", session, "-n", "cluster",
                      "-x", "220", "-y", "60",
                      master_cmd, (char *)NULL);
    }
    free(master_cmd);
    if (rc != 0 || master_pane[0] != '%')
        die("Master pane failed to open (tmux error)");

    /* wait for the master to listen */
    int fd = -1;
    for (int i = 0; i < 40 && fd < 0; i++) {
        fd = net_connect_unix(sock);
        if (fd < 0) usleep(500000);
    }
    if (fd < 0) die("No master (gave up waiting on %s)", sock);
    conn_t *conn = conn_new(fd);

    /* Identify ourselves before any slave pane exists: until the master
     * knows the launcher is connected (and not yet "done"), a slave that
     * dies at once must not look like the end of the whole session. */
    char *greeting = xasprintf("launcher\nmaster %s\n", master_pane);
    send_line(conn, greeting);
    free(greeting);

    for (int i = 0; i < nhosts; i++) {
        int id = i + 1;
        char *cmd = self_command(selfpath, "--slave", sock, &hosts[i], id);
        char pane[64] = "";
        rc = tmux_run(pane, sizeof(pane),
                      "split-window", "-d", "-P", "-F", "#{pane_id}",
                      "-t", master_pane, cmd, (char *)NULL);
        free(cmd);
        if (rc != 0 || pane[0] != '%') {
            warnmsg("Failed to open pane for %s", hosts[i].name);
            continue;
        }
        /* keep panes evenly sized so further splits never run out of room */
        tmux_run(NULL, 0, "select-layout", "-t", master_pane, "tiled",
                 (char *)NULL);
        char *line = xasprintf("slave %d %s\n", id, pane);
        send_line(conn, line);
        free(line);
    }
    send_line(conn, "done\n");
    conn_free(conn);
    free(sock);

    if (!inside) {
        if (getenv("CSSHX_NO_ATTACH")) {
            printf("%s: session %s ready (not attaching: CSSHX_NO_ATTACH)\n",
                   CSSHX_PROG, session);
            return 0;
        }
        execlp("tmux", "tmux", "attach-session", "-t", session, (char *)NULL);
        die("exec tmux attach: %s", strerror(errno));
    }
    return 0;
}
