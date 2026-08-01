/* tmux integration: command execution, pane operations, and custom layout
 * generation. tmux plays the role AppleScript played on macOS: it is our
 * window manager. */
#include "csshx.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_ARGS 64

/* Run "tmux <args...>" capturing trimmed stdout. Returns exit status. */
int tmux_run(char *out, size_t outsz, ...) {
    char *argv[MAX_ARGS];
    int argc = 0;
    argv[argc++] = "tmux";

    va_list ap;
    va_start(ap, outsz);
    char *a;
    while ((a = va_arg(ap, char *)) != NULL && argc < MAX_ARGS - 1)
        argv[argc++] = a;
    va_end(ap);
    argv[argc] = NULL;

    if (cfg.debug > 1) {
        fprintf(stderr, "+ ");
        for (int i = 0; i < argc; i++) fprintf(stderr, "%s ", argv[i]);
        fprintf(stderr, "\r\n");
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return -1; }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], 1);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, 2);
        close(pipefd[1]);
        execvp("tmux", argv);
        _exit(127);
    }
    close(pipefd[1]);

    char buf[8192];
    size_t got = 0;
    ssize_t n;
    while ((n = read(pipefd[0], buf + got, sizeof(buf) - 1 - got)) > 0) {
        got += (size_t)n;
        if (got >= sizeof(buf) - 1) break;
    }
    close(pipefd[0]);
    buf[got] = '\0';

    int status = 0;
    waitpid(pid, &status, 0);

    if (out && outsz > 0) {
        while (got > 0 && (buf[got - 1] == '\n' || buf[got - 1] == '\r'))
            buf[--got] = '\0';
        snprintf(out, outsz, "%s", buf);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

bool tmux_available(void) {
    return tmux_run(NULL, 0, "-V", (char *)NULL) == 0;
}

bool tmux_inside(void) {
    const char *t = getenv("TMUX");
    return t && *t;
}

int tmux_set_pane_style(const char *pane, const char *style) {
    return tmux_run(NULL, 0, "select-pane", "-t", (char *)pane,
                    "-P", (char *)style, (char *)NULL);
}

int tmux_set_pane_title(const char *pane, const char *title) {
    return tmux_run(NULL, 0, "select-pane", "-t", (char *)pane,
                    "-T", (char *)title, (char *)NULL);
}

int tmux_select_pane(const char *pane) {
    return tmux_run(NULL, 0, "select-pane", "-t", (char *)pane, (char *)NULL);
}

int tmux_kill_pane(const char *pane) {
    return tmux_run(NULL, 0, "kill-pane", "-t", (char *)pane, (char *)NULL);
}

int tmux_zoom_pane(const char *pane) {
    return tmux_run(NULL, 0, "resize-pane", "-Z", "-t", (char *)pane,
                    (char *)NULL);
}

int tmux_break_pane(const char *pane, const char *dstwin) {
    (void)dstwin;
    return tmux_run(NULL, 0, "break-pane", "-d", "-s", (char *)pane,
                    (char *)NULL);
}

int tmux_join_pane(const char *pane, const char *dstpane) {
    return tmux_run(NULL, 0, "join-pane", "-d", "-s", (char *)pane,
                    "-t", (char *)dstpane, (char *)NULL);
}

char *tmux_style(const char *fg_color, const char *bg_color) {
    unsigned fg[3], bg[3];
    bool has_fg = fg_color && *fg_color && parse_color(fg_color, fg) == 0;
    bool has_bg = bg_color && *bg_color && parse_color(bg_color, bg) == 0;
    if (!has_fg && !has_bg) return NULL;
    if (has_fg && has_bg)
        return xasprintf("fg=#%02x%02x%02x,bg=#%02x%02x%02x",
                         fg[0], fg[1], fg[2], bg[0], bg[1], bg[2]);
    if (has_fg)
        return xasprintf("fg=#%02x%02x%02x", fg[0], fg[1], fg[2]);
    return xasprintf("bg=#%02x%02x%02x", bg[0], bg[1], bg[2]);
}

/* --------------------------------------------------------------- layout */

int grid_columns(int count, int tile_x, int tile_y) {
    if (count < 1) count = 1;
    if (tile_x > 0) return tile_x;
    if (tile_y > 0) return (count + tile_y - 1) / tile_y;

    int base = 1;
    while (base * base < count) base++;
    int best_cols = base, best_score = base;
    const int tries[3] = {0, -1, 1};
    for (int t = 0; t < 3; t++) {
        int cols = base + tries[t];
        if (cols < 1) continue;
        int mod = count % cols;
        if (mod == 0) return cols;
        int score = cols - mod;
        if (score < best_score) {
            best_score = score;
            best_cols = cols;
        }
    }
    return best_cols;
}

/* tmux's layout checksum (see tmux layout-custom.c). */
static unsigned short layout_checksum(const char *s) {
    unsigned short csum = 0;
    for (; *s; s++) {
        csum = (unsigned short)((csum >> 1) + ((csum & 1) << 15));
        csum = (unsigned short)(csum + (unsigned char)*s);
    }
    return csum;
}

char *tmux_layout_string(int width, int height,
                         int master_id, int master_rows,
                         const int *slave_ids, size_t nslaves, int cols,
                         int *loc_col, int *loc_row) {
    if (nslaves == 0)
        return NULL;
    if (cols < 1) cols = 1;
    if ((size_t)cols > nslaves) cols = (int)nslaves;
    int rows = (int)((nslaves + (size_t)cols - 1) / (size_t)cols);

    int m = master_rows;
    /* grid area: below master strip and its 1-row separator */
    int grid_h = height - m - 1;
    int min_grid = rows * 2 + (rows - 1);        /* >=2 rows per pane */
    if (grid_h < min_grid) {
        m = height - 1 - min_grid;               /* shrink master */
        if (m < 2) return NULL;                  /* window too small */
        grid_h = height - m - 1;
    }

    size_t cap = 256 + nslaves * 32;
    char *body = xmalloc(cap);
    size_t len = 0;
#define APPEND(...) do { \
        len += (size_t)snprintf(body + len, cap - len, __VA_ARGS__); \
        if (len >= cap - 64) { cap *= 2; body = xrealloc(body, cap); } \
    } while (0)

    APPEND("%dx%d,0,0[", width, height);
    APPEND("%dx%d,0,0,%d", width, m, master_id);

    int row_base = (grid_h - (rows - 1)) / rows;
    int row_rem = (grid_h - (rows - 1)) % rows;
    int y = m + 1;
    size_t idx = 0;

    for (int r = 0; r < rows; r++) {
        int h = row_base + (r < row_rem ? 1 : 0);
        size_t in_row = nslaves - idx < (size_t)cols ? nslaves - idx : (size_t)cols;
        APPEND(",");
        if (in_row == 1) {
            if (loc_col) loc_col[idx] = 0;
            if (loc_row) loc_row[idx] = r;
            APPEND("%dx%d,0,%d,%d", width, h, y, slave_ids[idx]);
            idx++;
        } else {
            APPEND("%dx%d,0,%d{", width, h, y);
            int col_base = (width - ((int)in_row - 1)) / (int)in_row;
            int col_rem = (width - ((int)in_row - 1)) % (int)in_row;
            int x = 0;
            for (size_t c2 = 0; c2 < in_row; c2++) {
                int w = col_base + ((int)c2 < col_rem ? 1 : 0);
                if (c2) APPEND(",");
                if (loc_col) loc_col[idx] = (int)c2;
                if (loc_row) loc_row[idx] = r;
                APPEND("%dx%d,%d,%d,%d", w, h, x, y, slave_ids[idx]);
                idx++;
                x += w + 1;
            }
            APPEND("}");
        }
        y += h + 1;
    }
    APPEND("]");
#undef APPEND

    char *out = xasprintf("%04x,%s", layout_checksum(body), body);
    free(body);
    return out;
}

static int pane_id_num(const char *pane) {
    return atoi(pane[0] == '%' ? pane + 1 : pane);
}

/* After select-layout, tmux assigns panes to layout cells by its internal
 * pane order, not by the ids embedded in the string. Fix up by swapping
 * panes until the geometry matches the desired order. */
static int reorder_panes(const char *window, char *const desired[], size_t n) {
    for (int pass = 0; pass < (int)n; pass++) {
        char out[8192];
        if (tmux_run(out, sizeof(out), "list-panes", "-t", (char *)window,
                     "-F", "#{pane_top} #{pane_left} #{pane_id}",
                     (char *)NULL) != 0)
            return -1;

        /* collect (top,left,id), insertion-sort by (top,left) */
        struct paneinfo { int top, left; char id[16]; };
        struct paneinfo panes[512];
        size_t np = 0;
        char *save = NULL;
        for (char *line = strtok_r(out, "\n", &save); line && np < 512;
             line = strtok_r(NULL, "\n", &save)) {
            if (sscanf(line, "%d %d %15s", &panes[np].top, &panes[np].left,
                       panes[np].id) == 3)
                np++;
        }
        for (size_t i = 1; i < np; i++) {
            for (size_t j = i; j > 0; j--) {
                bool lt = panes[j].top < panes[j-1].top ||
                    (panes[j].top == panes[j-1].top &&
                     panes[j].left < panes[j-1].left);
                if (!lt) break;
                struct paneinfo tmp = panes[j];
                panes[j] = panes[j-1];
                panes[j-1] = tmp;
            }
        }
        if (np != n) return -1;

        bool swapped = false;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(panes[i].id, desired[i]) != 0) {
                tmux_run(NULL, 0, "swap-pane", "-d", "-s", desired[i],
                         "-t", panes[i].id, (char *)NULL);
                swapped = true;
                break;                            /* re-query and continue */
            }
        }
        if (!swapped) return 0;
    }
    return 0;
}

int tmux_apply_layout(const char *window, const char *master_pane,
                      char *const slave_panes[], size_t nslaves,
                      int cols, int master_rows,
                      int *loc_col, int *loc_row) {
    char size[64];
    if (tmux_run(size, sizeof(size), "display-message", "-p",
                 "-t", (char *)window,
                 "#{window_width} #{window_height}", (char *)NULL) != 0)
        return -1;
    int w = 0, h = 0;
    if (sscanf(size, "%d %d", &w, &h) != 2 || w < 10 || h < 6) return -1;

    if (nslaves == 0) return 0;

    int *ids = xmalloc(nslaves * sizeof(int));
    for (size_t i = 0; i < nslaves; i++) ids[i] = pane_id_num(slave_panes[i]);

    char *layout = tmux_layout_string(w, h, pane_id_num(master_pane),
                                      master_rows, ids, nslaves, cols,
                                      loc_col, loc_row);
    free(ids);

    int rc = -1;
    if (layout) {
        rc = tmux_run(NULL, 0, "select-layout", "-t", (char *)window,
                      layout, (char *)NULL);
        free(layout);
    }
    if (rc != 0) {
        /* fallback: even tiling (loses the master strip, but functional) */
        tmux_run(NULL, 0, "select-layout", "-t", (char *)window, "tiled",
                 (char *)NULL);
    }

    /* desired visual order: master first, then slaves row-major */
    char **desired = xmalloc((nslaves + 1) * sizeof(char *));
    desired[0] = (char *)master_pane;
    for (size_t i = 0; i < nslaves; i++) desired[i + 1] = slave_panes[i];
    reorder_panes(window, desired, nslaves + 1);
    free(desired);
    return rc;
}
