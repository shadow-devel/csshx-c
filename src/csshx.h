/*
 * csshx-c -- Cluster SSH tool for Linux (and macOS) using tmux panes.
 *
 * A port of csshx-swift (github.com/shadow-devel/csshx-swift), itself a
 * rewrite of Gavin Brock's classic csshX. One master pane broadcasts
 * keystrokes to a grid of slave ssh panes; tmux provides the "window
 * management" that AppleScript provided on macOS.
 *
 * License: Artistic License 2.0 (same as csshx-swift).
 */
#ifndef CSSHX_H
#define CSSHX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define CSSHX_VERSION "1.0.0"
#define CSSHX_PROG "csshx-c"

/* ------------------------------------------------------------------ util */

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...);
void  warnmsg(const char *fmt, ...);
void  die(const char *fmt, ...);

typedef struct strlist {
    char **items;
    size_t n, cap;
} strlist_t;

void strlist_push(strlist_t *l, char *s);       /* takes ownership */
void strlist_free(strlist_t *l);

char *shell_quote(const char *s);               /* malloc'd */
char *shell_join(char *const argv[], int argc); /* malloc'd */
int   shell_words(const char *s, strlist_t *out);
char *trim(char *s);                            /* in place */

/* Parse "user@host:port"; outputs are malloc'd or NULL. 0 on success. */
int parse_user_host_port(const char *s, char **user, char **host, char **port);

/* Colors: "{65535,0,0}" or "RRGGBB" -> 8-bit rgb. Returns 0 on success. */
int parse_color(const char *s, unsigned rgb[3]);

/* --------------------------------------------------------------- config */

typedef struct hostspec {
    char *name;
    char *command;                              /* may be NULL */
} hostspec_t;

typedef struct cluster {
    char *name;
    strlist_t hosts;
} cluster_t;

typedef struct config {
    unsigned char action_key;                   /* default 0x01, Ctrl-A */
    char *color_selected_fg, *color_selected_bg;
    char *color_disabled_fg, *color_disabled_bg;
    char *color_master_fg, *color_master_bg;
    int  master_rows;                           /* pane rows for master */
    int  tile_x, tile_y;
    char *ssh, *ssh_args, *remote_command, *login;
    int  session_max, ping_timeout, interleave, debug;
    bool ping_test, sorthosts;

    bool master, slave, help, man, version, list_clusters, bash_env;
    char *sock, *slavehost;
    int  slaveid;

    cluster_t *clusters; size_t nclusters, capclusters;
    hostspec_t *hostargs; size_t nhostargs, caphostargs;
    strlist_t config_files;
} config_t;

extern config_t cfg;                            /* the global config */

void config_init(void);
int  config_load(int argc, char **argv);        /* full startup sequence */
int  config_load_clusters(const char *path);
int  config_load_csshrc(const char *path);
int  config_load_hosts_file(const char *path);
void config_add_hostarg(const char *name, const char *command);
const cluster_t *config_find_cluster(const char *name);

/* Resolve clusters/ranges/ping into the final list. Returns count or -1. */
int config_all_hosts(hostspec_t **out);

/* ---------------------------------------------------------------- range */

/* Expand one pattern; returns number of results appended to `out`
 * (0 = nothing to expand, -1 = error). Caller re-expands results. */
int range_expand(const char *pattern, strlist_t *out);
int range_parse_list(const char *pattern, strlist_t *out);  /* "1-3,a" */

/* ----------------------------------------------------------------- ping */

/* Filter hosts[0..n) to those whose ssh port connects within timeout.
 * Rewrites the array in place; returns the new count. */
size_t ping_filter(hostspec_t *hosts, size_t n, int timeout_s, bool debug);

/* ------------------------------------------------------------------ net */

typedef struct conn {
    int fd;
    unsigned char *rbuf; size_t rlen, rcap;
    unsigned char *wbuf; size_t wlen, wcap;
    bool closed;
} conn_t;

int  net_listen_unix(const char *path);
int  net_connect_unix(const char *path);
conn_t *conn_new(int fd);                       /* sets O_NONBLOCK */
bool conn_fill(conn_t *c);                      /* false on EOF/error */
char *conn_take_line(conn_t *c);                /* malloc'd, no '\n' */
void conn_queue(conn_t *c, const void *buf, size_t len);
bool conn_flush(conn_t *c);                     /* false on error */
void conn_close(conn_t *c);
void conn_free(conn_t *c);
bool write_all(int fd, const void *buf, size_t len);

/* ------------------------------------------------------------------ pty */

/* Spawn argv on a fresh pty sized rows x cols. Returns pid, master fd
 * via *amaster; -1 on error. */
pid_t pty_spawn(char *const argv[], int *amaster,
                unsigned short rows, unsigned short cols);

/* ----------------------------------------------------------------- tmux */

/* Run tmux with the given NULL-terminated argv tail (after "tmux").
 * Captures stdout (trimmed) into out (may be NULL). 0 on success. */
int tmux_run(char *out, size_t outsz, ...);

bool tmux_available(void);
bool tmux_inside(void);                         /* $TMUX set? */

/* Pane helpers -- pane is a "%N" id string. */
int tmux_set_pane_style(const char *pane, const char *style);
int tmux_set_pane_title(const char *pane, const char *title);
int tmux_select_pane(const char *pane);
int tmux_kill_pane(const char *pane);
int tmux_zoom_pane(const char *pane);           /* toggles */
int tmux_break_pane(const char *pane, const char *dstwin);
int tmux_join_pane(const char *pane, const char *dstpane);

/* Style string "fg=#rrggbb,bg=#rrggbb" from config colors (either may be
 * NULL/empty). Returns malloc'd string or NULL if both unset. */
char *tmux_style(const char *fg_color, const char *bg_color);

/* Layout: master pane on top (master_rows high), slaves tiled below in
 * `cols` columns, in the order given. Applies via select-layout.
 * Fills grid positions: loc_col[i], loc_row[i] for each slave.
 * Returns 0 on success. */
int tmux_apply_layout(const char *window,      /* target e.g. "@3" or pane */
                      const char *master_pane,
                      char *const slave_panes[], size_t nslaves,
                      int cols, int master_rows,
                      int *loc_col, int *loc_row);

/* Build the layout string only (for tests). Caller frees. */
char *tmux_layout_string(int width, int height,
                         int master_id, int master_rows,
                         const int *slave_ids, size_t nslaves, int cols,
                         int *loc_col, int *loc_row);

/* ---------------------------------------------------------------- modes */

int launcher_main(const char *selfpath);
int master_main(const char *selfpath);
int slave_main(void);

/* grid column heuristic shared by master and layout tests */
int grid_columns(int count, int tile_x, int tile_y);

#endif /* CSSHX_H */
