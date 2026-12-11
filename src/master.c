/* The master process: runs in the top tmux pane. Broadcasts keyboard input
 * to all enabled slaves and manages pane arrangement via tmux. */
#include "csshx.h"

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* ----------------------------------------------------------- structures */

typedef struct slave_rec {
    int id;
    char *hostname;
    char *pane;                  /* "%N", NULL until launcher reports it */
    conn_t *conn;
    bool ever_connected;
    double registered_at;
    bool disabled, selected, hidden;
    int col, row;                /* grid location, -1 = unplaced */
} slave_rec_t;

enum mode { M_INPUT, M_ACTION, M_ENABLE, M_SENDSTRING, M_SORT, M_ADDHOST };

static struct {
    const char *selfpath;
    const char *pane;            /* our own pane id ($TMUX_PANE) */
    int listener;
    conn_t *launcher;
    conn_t **pending; size_t npending, cappending;
    slave_rec_t *slaves; size_t nslaves, capslaves;
    enum mode mode;
    unsigned char *inbuf; size_t inlen, incap;
    bool need_redraw;
    char last_title[1024];
    bool sort_by_host;
    int *grid; int grid_rows, grid_cols;   /* slave ids, -1 = empty */
    int sel_x, sel_y;
    int zoomed_id;               /* -1 = none */
    double started_at;
    bool ever_had_conn;
    bool need_arrange;           /* retile after a slave's pane went away */
    bool launcher_done;          /* launcher sent "done": all panes reported */
    bool auto_cols;              /* column count is ours to pick (no tile_x
                                    from the user, no g/G yet) */
    int *dead_ids; size_t ndead, capdead;  /* slaves that connected and died */
} M;

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------- termios */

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

static void term_sane(void) {
    struct termios t;
    if (tcgetattr(0, &t) != 0) return;
    if (!tio_saved) { saved_tio = t; tio_saved = true; }
    t.c_lflag |= (ICANON | ECHO | ECHOE | ECHOK | ISIG);
    t.c_iflag |= ICRNL;
    t.c_oflag |= (OPOST | ONLCR);
    tcsetattr(0, TCSANOW, &t);
}

static void term_restore(void) {
    if (tio_saved) tcsetattr(0, TCSANOW, &saved_tio);
}

static volatile sig_atomic_t got_winch = 0;
static void on_winch(int sig) { (void)sig; got_winch = 1; }

/* -------------------------------------------------------- slave helpers */

static slave_rec_t *find_slave(int id) {
    for (size_t i = 0; i < M.nslaves; i++)
        if (M.slaves[i].id == id) return &M.slaves[i];
    return NULL;
}

static slave_rec_t *record_for(int id) {
    slave_rec_t *s = find_slave(id);
    if (s) return s;
    if (M.nslaves == M.capslaves) {
        M.capslaves = M.capslaves ? M.capslaves * 2 : 16;
        M.slaves = xrealloc(M.slaves, M.capslaves * sizeof(slave_rec_t));
    }
    s = &M.slaves[M.nslaves++];
    memset(s, 0, sizeof(*s));
    s->id = id;
    s->hostname = xstrdup("");
    s->registered_at = now_s();
    s->col = s->row = -1;
    return s;
}

static void remove_slave(slave_rec_t *s) {
    free(s->hostname);
    free(s->pane);
    if (s->conn) conn_free(s->conn);
    size_t idx = (size_t)(s - M.slaves);
    memmove(&M.slaves[idx], &M.slaves[idx + 1],
            (M.nslaves - idx - 1) * sizeof(slave_rec_t));
    M.nslaves--;
    M.need_redraw = true;
}

static int cmp_by_id(const void *a, const void *b) {
    return ((const slave_rec_t *)a)->id - ((const slave_rec_t *)b)->id;
}
static int cmp_by_host(const void *a, const void *b) {
    return strcmp(((const slave_rec_t *)a)->hostname,
                  ((const slave_rec_t *)b)->hostname);
}

/* Ordered array of pointers into M.slaves; caller frees. */
static slave_rec_t **ordered_slaves(size_t *out_n) {
    qsort(M.slaves, M.nslaves, sizeof(slave_rec_t),
          M.sort_by_host ? cmp_by_host : cmp_by_id);
    slave_rec_t **list = xmalloc((M.nslaves ? M.nslaves : 1) * sizeof(void *));
    for (size_t i = 0; i < M.nslaves; i++) list[i] = &M.slaves[i];
    *out_n = M.nslaves;
    return list;
}

static size_t connected_count(void) {
    size_t n = 0;
    for (size_t i = 0; i < M.nslaves; i++)
        if (M.slaves[i].conn) n++;
    return n;
}

static bool any_hidden(void) {
    for (size_t i = 0; i < M.nslaves; i++)
        if (M.slaves[i].hidden) return true;
    return false;
}

static void mark_dead(int id) {
    if (M.ndead == M.capdead) {
        M.capdead = M.capdead ? M.capdead * 2 : 16;
        M.dead_ids = xrealloc(M.dead_ids, M.capdead * sizeof(int));
    }
    M.dead_ids[M.ndead++] = id;
}

static bool is_dead(int id) {
    for (size_t i = 0; i < M.ndead; i++)
        if (M.dead_ids[i] == id) return true;
    return false;
}

static size_t paned_count(void) {
    size_t n = 0;
    for (size_t i = 0; i < M.nslaves; i++)
        if (M.slaves[i].pane) n++;
    return n;
}

static int next_slave_id(void) {
    int max = 0;
    for (size_t i = 0; i < M.nslaves; i++)
        if (M.slaves[i].id > max) max = M.slaves[i].id;
    for (size_t i = 0; i < M.ndead; i++)
        if (M.dead_ids[i] > max) max = M.dead_ids[i];
    return max + 1;
}

/* ------------------------------------------------------------ broadcast */

static void broadcast(const unsigned char *buf, size_t len) {
    if (!len) return;
    for (size_t i = 0; i < M.nslaves; i++) {
        slave_rec_t *s = &M.slaves[i];
        if (!s->disabled && s->conn) {
            conn_queue(s->conn, buf, len);
            conn_flush(s->conn);
        }
    }
}

static void send_to(slave_rec_t *s, const char *str) {
    if (s->conn) {
        conn_queue(s->conn, str, strlen(str));
        conn_flush(s->conn);
    }
}

/* --------------------------------------------------------------- colors */

static void apply_slave_style(slave_rec_t *s) {
    if (!s->pane) return;
    const char *fg = NULL, *bg = NULL;
    /* precedence per the original: bg prefers selected, fg prefers disabled */
    if (s->selected && *cfg.color_selected_bg) bg = cfg.color_selected_bg;
    else if (s->disabled && *cfg.color_disabled_bg) bg = cfg.color_disabled_bg;
    if (s->disabled && *cfg.color_disabled_fg) fg = cfg.color_disabled_fg;
    else if (s->selected && *cfg.color_selected_fg) fg = cfg.color_selected_fg;

    char *style = tmux_style(fg, bg);
    tmux_set_pane_style(s->pane, style ? style : "default");
    free(style);
}

static void set_disabled(slave_rec_t *s, bool v) {
    if (s->disabled == v) return;
    s->disabled = v;
    apply_slave_style(s);
}

static void set_selected(slave_rec_t *s, bool v) {
    if (s->selected == v) return;
    s->selected = v;
    apply_slave_style(s);
}

/* ------------------------------------------------------------- layout */

static void grid_store(int rows, int cols) {
    free(M.grid);
    M.grid_rows = rows;
    M.grid_cols = cols;
    M.grid = xmalloc((size_t)rows * (size_t)cols * sizeof(int));
    for (int i = 0; i < rows * cols; i++) M.grid[i] = -1;
}

static slave_rec_t *slave_at(int x, int y) {
    if (y < 0 || y >= M.grid_rows || x < 0 || x >= M.grid_cols) return NULL;
    int id = M.grid[y * M.grid_cols + x];
    return id >= 0 ? find_slave(id) : NULL;
}

static void unhide_all(void) {
    for (size_t i = 0; i < M.nslaves; i++) {
        slave_rec_t *s = &M.slaves[i];
        if (s->pane && s->hidden) {
            tmux_join_pane(s->pane, M.pane);
            s->hidden = false;
        }
    }
    M.zoomed_id = -1;
}

static void arrange(void) {
    unhide_all();

    size_t n;
    slave_rec_t **list = ordered_slaves(&n);

    /* only slaves that have panes participate */
    char **panes = xmalloc((n ? n : 1) * sizeof(char *));
    slave_rec_t **placed = xmalloc((n ? n : 1) * sizeof(void *));
    size_t np = 0;
    for (size_t i = 0; i < n; i++) {
        if (list[i]->pane) {
            panes[np] = list[i]->pane;
            placed[np++] = list[i];
        }
    }

    if (np > 0) {
        /* While the column count is automatic, pick it afresh for the panes
         * that exist now, so the grid shrinks as sessions end. */
        int cols = grid_columns((int)np, M.auto_cols ? 0 : cfg.tile_x,
                                cfg.tile_y);
        if (cols > (int)np) cols = (int)np;
        if (cols < 1) cols = 1;
        if (M.auto_cols) cfg.tile_x = cols;
        int *lc = xmalloc(np * sizeof(int));
        int *lr = xmalloc(np * sizeof(int));
        for (size_t i = 0; i < np; i++) { lc[i] = (int)i % cols; lr[i] = (int)i / cols; }

        tmux_apply_layout(M.pane, M.pane, panes, np, cols, cfg.master_rows,
                          lc, lr);

        int rows = (int)((np + (size_t)cols - 1) / (size_t)cols);
        grid_store(rows, cols);
        for (size_t i = 0; i < np; i++) {
            placed[i]->col = lc[i];
            placed[i]->row = lr[i];
            M.grid[lr[i] * cols + lc[i]] = placed[i]->id;
            apply_slave_style(placed[i]);
        }
        free(lc);
        free(lr);
    }

    /* master pane styling and focus */
    char *style = tmux_style(cfg.color_master_fg, cfg.color_master_bg);
    if (style) {
        tmux_set_pane_style(M.pane, style);
        free(style);
    }
    tmux_select_pane(M.pane);

    free(panes);
    free(placed);
    free(list);
}

static void zoom(slave_rec_t *rec) {
    for (size_t i = 0; i < M.nslaves; i++) {
        slave_rec_t *s = &M.slaves[i];
        if (s != rec && s->pane && !s->hidden) {
            tmux_break_pane(s->pane, NULL);
            s->hidden = true;
        }
    }
    if (rec->pane) {
        char *panes[1] = { rec->pane };
        tmux_apply_layout(M.pane, M.pane, panes, 1, 1, cfg.master_rows,
                          NULL, NULL);
    }
    M.zoomed_id = rec->id;
    tmux_select_pane(M.pane);
}

static void hide_all(void) {
    for (size_t i = 0; i < M.nslaves; i++) {
        slave_rec_t *s = &M.slaves[i];
        if (s->pane && !s->hidden) {
            tmux_break_pane(s->pane, NULL);
            s->hidden = true;
        }
    }
}

/* --------------------------------------------------------- selection */

static void selection_set(bool on) {
    slave_rec_t *s = slave_at(M.sel_x, M.sel_y);
    if (s) set_selected(s, on);
}

static void select_move(int dx, int dy, int move_count) {
    if (M.grid_rows < 1 || M.grid_cols < 1) return;
    if (move_count > M.grid_rows * M.grid_cols + 2) return;  /* empty grid */
    selection_set(false);

    int extra_x = 0, extra_y = 0;
    if (dx && move_count > M.grid_cols) { extra_y = 1; move_count = 0; }
    if (dy && move_count > M.grid_rows) { extra_x = 1; move_count = 0; }

    M.sel_x = ((M.sel_x + dx + extra_x) % M.grid_cols + M.grid_cols) % M.grid_cols;
    M.sel_y = ((M.sel_y + dy + extra_y) % M.grid_rows + M.grid_rows) % M.grid_rows;

    slave_rec_t *s = slave_at(M.sel_x, M.sel_y);
    if (s) set_selected(s, true);
    else select_move(dx, dy, move_count + 1);
}

/* Ctrl-A space: disable current sole-enabled slave, enable next in grid. */
static void select_next(slave_rec_t *cur) {
    if (cur->col < 0 || M.grid_rows < 1 || M.grid_cols < 1) return;
    int x = cur->col + 1, y = cur->row;
    slave_rec_t *next = NULL;

    for (;;) {
        while (y < M.grid_rows) {
            while (x < M.grid_cols) {
                if (x == cur->col && y == cur->row) return;  /* full wrap */
                slave_rec_t *cand = slave_at(x, y);
                if (cand) { next = cand; goto found; }
                x++;
            }
            y++;
            x = 0;
        }
        y = 0;
    }
found:
    set_disabled(cur, true);
    if (M.zoomed_id == cur->id) {
        /* swap which pane is zoomed */
        if (next->pane && next->hidden) {
            tmux_join_pane(next->pane, M.pane);
            next->hidden = false;
        }
        if (cur->pane) {
            tmux_break_pane(cur->pane, NULL);
            cur->hidden = true;
        }
        if (next->pane) {
            char *panes[1] = { next->pane };
            tmux_apply_layout(M.pane, M.pane, panes, 1, 1, cfg.master_rows,
                              NULL, NULL);
        }
        M.zoomed_id = next->id;
        tmux_select_pane(M.pane);
    }
    set_disabled(next, false);
}

/* ------------------------------------------------------------ rendering */

static const char *action_key_name(void) {
    static char name[16];
    unsigned char k = cfg.action_key;
    if (k < 32) snprintf(name, sizeof(name), "Ctrl-%c", 'A' + k - 1);
    else snprintf(name, sizeof(name), "%c", k);
    return name;
}

static void print_prompt(void) {
    const char *ak = action_key_name();
    switch (M.mode) {
    case M_INPUT:
        printf("Input to terminal: (%s to enter control mode)\r\n", ak);
        break;
    case M_ACTION: {
        size_t enabled = 0;
        for (size_t i = 0; i < M.nslaves; i++)
            if (!M.slaves[i].disabled) enabled++;
        printf("Actions (Esc to exit, %s to send %s to input)\r\n", ak, ak);
        printf("[c]reate window, [r]etile, s[o]rt, [e]nable/disable input, "
               "e[n]able all, %s[t]oggle enabled, [m/h] hide, [s]end text, "
               "[g/G]rid, e[x]it\r\n",
               (M.nslaves > 1 && enabled == 1) ? "[Space] Enable next, " : "");
        break;
    }
    case M_ENABLE:
        printf("Select pane with Arrow keys or h,j,k,l: (Esc to exit)\r\n");
        printf("[e]nable input, [d]isable input, disable [o]thers, "
               "disable [O]thers and zoom, [t]oggle input\r\n");
        break;
    case M_SENDSTRING:
        printf("Send string to all active panes: (Esc to exit)\r\n");
        printf("[h]ostname, [c]onnection string, [p]ane id, [s]lave id\r\n");
        break;
    case M_SORT:
        printf("Choose sort order: (Esc to exit)\r\n[h]ostname, slave [i]d\r\n");
        break;
    case M_ADDHOST:
        printf("Add Host: ");
        break;
    }
    fflush(stdout);
}

static void redraw(void) {
    printf("\033[2J\033[0;0H");
    print_prompt();
    M.need_redraw = false;
}

static void update_title(void) {
    char title[1024];
    size_t len = 0;
    len += (size_t)snprintf(title + len, sizeof(title) - len, "Master - ");
    size_t n;
    slave_rec_t **list = ordered_slaves(&n);
    for (size_t i = 0; i < n && len < sizeof(title) - 2; i++) {
        if (!*list[i]->hostname) continue;
        len += (size_t)snprintf(title + len, sizeof(title) - len, "%s%s",
                                (i ? ", " : ""), list[i]->hostname);
    }
    free(list);
    if (strcmp(title, M.last_title) != 0) {
        snprintf(M.last_title, sizeof(M.last_title), "%s", title);
        printf("\033]2;%s\007", title);
        fflush(stdout);
    }
}

/* ----------------------------------------------------- input state machine */

static void set_mode(enum mode m);
static void parse_current(void);

static void switch_and_parse(enum mode m) {
    set_mode(m);
    parse_current();
}

static void set_mode(enum mode m) {
    if (M.mode == m) return;
    M.mode = m;
    if (m == M_ADDHOST) term_sane();
    else term_raw();
    if (m == M_ENABLE) selection_set(true);
    M.need_redraw = true;
}

static void consume(size_t k) {
    memmove(M.inbuf, M.inbuf + k, M.inlen - k);
    M.inlen -= k;
}

static void beep_consume(void) {
    consume(1);
    printf("\007");
    fflush(stdout);
}

static void parse_input(void) {
    /* CSI cursor keys -> SS3, same trick as the originals */
    for (size_t i = 0; i + 2 < M.inlen; i++) {
        if (M.inbuf[i] == 0x1B && M.inbuf[i+1] == '[' &&
            M.inbuf[i+2] >= 'A' && M.inbuf[i+2] <= 'D')
            M.inbuf[i+1] = 'O';
    }
    for (size_t i = 0; i < M.inlen; i++) {
        if (M.inbuf[i] == cfg.action_key) {
            broadcast(M.inbuf, i);
            consume(i + 1);
            switch_and_parse(M_ACTION);
            return;
        }
    }
    broadcast(M.inbuf, M.inlen);
    M.inlen = 0;
}

static void spawn_slave_pane(const char *hostname);

static void parse_action(void) {
    while (M.inlen > 0) {
        unsigned char c = M.inbuf[0];
        if (c == 0x1B) {
            consume(1);
            switch_and_parse(M_INPUT);
            return;
        }
        if (c == cfg.action_key) {
            consume(1);
            broadcast(&cfg.action_key, 1);
            switch_and_parse(M_INPUT);
            return;
        }
        switch (c) {
        case 'r':
            consume(1);
            arrange();
            switch_and_parse(M_INPUT);
            return;
        case 'o': consume(1); switch_and_parse(M_SORT); return;
        case 'c': consume(1); switch_and_parse(M_ADDHOST); return;
        case 'e': consume(1); switch_and_parse(M_ENABLE); return;
        case 's': consume(1); switch_and_parse(M_SENDSTRING); return;
        case 'G':
            consume(1);
            M.auto_cols = false;
            cfg.tile_x = cfg.tile_x > 1 ? cfg.tile_x - 1 : 1;
            arrange();
            break;
        case 'g': {
            consume(1);
            M.auto_cols = false;
            int maxc = (int)(paned_count() ? paned_count() : 1);
            cfg.tile_x = cfg.tile_x < maxc ? cfg.tile_x + 1 : maxc;
            arrange();
            break;
        }
        case 'n':
            consume(1);
            unhide_all();
            for (size_t i = 0; i < M.nslaves; i++)
                set_disabled(&M.slaves[i], false);
            arrange();
            switch_and_parse(M_INPUT);
            return;
        case 't':
            consume(1);
            for (size_t i = 0; i < M.nslaves; i++)
                set_disabled(&M.slaves[i], !M.slaves[i].disabled);
            switch_and_parse(M_INPUT);
            return;
        case ' ': {
            consume(1);
            slave_rec_t *only = NULL;
            size_t enabled = 0;
            for (size_t i = 0; i < M.nslaves; i++)
                if (!M.slaves[i].disabled) { only = &M.slaves[i]; enabled++; }
            if (enabled == 1) select_next(only);
            switch_and_parse(M_INPUT);
            return;
        }
        case 'm':
        case 'h':
        case 0x08:                /* Ctrl-H */
            consume(1);
            hide_all();
            switch_and_parse(M_INPUT);
            return;
        case 'x':
            consume(1);
            for (size_t i = 0; i < M.nslaves; i++)
                if (M.slaves[i].pane) tmux_kill_pane(M.slaves[i].pane);
            unlink(cfg.sock);
            term_restore();
            exit(0);
        default:
            beep_consume();
        }
    }
}

/* Consume one direction key (arrows or hjkl); 0 = none, sets dx/dy. */
static int take_direction(int *dx, int *dy) {
    if (M.inlen == 0) return 0;
    unsigned char c = M.inbuf[0];
    if (c == 0x1B && M.inlen >= 3 &&
        (M.inbuf[1] == '[' || M.inbuf[1] == 'O')) {
        switch (M.inbuf[2]) {
        case 'A': *dx = 0; *dy = -1; consume(3); return 1;
        case 'B': *dx = 0; *dy = 1;  consume(3); return 1;
        case 'C': *dx = 1; *dy = 0;  consume(3); return 1;
        case 'D': *dx = -1; *dy = 0; consume(3); return 1;
        default: return 0;
        }
    }
    switch (c) {
    case 'l': *dx = 1; *dy = 0;  consume(1); return 1;
    case 'h': *dx = -1; *dy = 0; consume(1); return 1;
    case 'k': *dx = 0; *dy = -1; consume(1); return 1;
    case 'j': *dx = 0; *dy = 1;  consume(1); return 1;
    default: return 0;
    }
}

static void parse_enable(void) {
    while (M.inlen > 0) {
        int dx, dy;
        if (take_direction(&dx, &dy)) {
            select_move(dx, dy, 1);
            continue;
        }
        unsigned char c = M.inbuf[0];
        if (c == 0x1B) {
            if (M.inlen >= 2 && (M.inbuf[1] == '[' || M.inbuf[1] == 'O')) {
                if (M.inlen < 3) return;   /* incomplete escape sequence */
                consume(3);                /* unrecognized sequence: swallow */
                continue;
            }
            consume(1);
            selection_set(false);
            switch_and_parse(M_INPUT);
            return;
        }
        slave_rec_t *sel;
        switch (c) {
        case '\r':
            consume(1);
            selection_set(false);
            switch_and_parse(M_INPUT);
            return;
        case 'd':
            consume(1);
            if ((sel = slave_at(M.sel_x, M.sel_y))) set_disabled(sel, true);
            break;
        case 'e':
            consume(1);
            if ((sel = slave_at(M.sel_x, M.sel_y))) set_disabled(sel, false);
            break;
        case 't':
            consume(1);
            if ((sel = slave_at(M.sel_x, M.sel_y)))
                set_disabled(sel, !sel->disabled);
            break;
        case 'o':
            consume(1);
            if ((sel = slave_at(M.sel_x, M.sel_y))) {
                for (size_t i = 0; i < M.nslaves; i++)
                    if (&M.slaves[i] != sel) set_disabled(&M.slaves[i], true);
                set_disabled(sel, false);
                selection_set(false);
                switch_and_parse(M_INPUT);
                return;
            }
            break;
        case 'O':
            consume(1);
            if ((sel = slave_at(M.sel_x, M.sel_y))) {
                for (size_t i = 0; i < M.nslaves; i++)
                    if (&M.slaves[i] != sel) set_disabled(&M.slaves[i], true);
                set_disabled(sel, false);
                selection_set(false);
                zoom(sel);
                switch_and_parse(M_INPUT);
                return;
            }
            break;
        default:
            beep_consume();
        }
    }
}

static void parse_sendstring(void) {
    while (M.inlen > 0) {
        unsigned char c = M.inbuf[0];
        switch (c) {
        case 'c':
            consume(1);
            for (size_t i = 0; i < M.nslaves; i++)
                if (!M.slaves[i].disabled)
                    send_to(&M.slaves[i], M.slaves[i].hostname);
            switch_and_parse(M_INPUT);
            return;
        case 'h':
            consume(1);
            for (size_t i = 0; i < M.nslaves; i++) {
                if (M.slaves[i].disabled) continue;
                char *user = NULL, *host = NULL, *port = NULL;
                if (parse_user_host_port(M.slaves[i].hostname,
                                         &user, &host, &port) == 0) {
                    send_to(&M.slaves[i], host);
                    free(user); free(host); free(port);
                }
            }
            switch_and_parse(M_INPUT);
            return;
        case 'p':
            consume(1);
            for (size_t i = 0; i < M.nslaves; i++)
                if (!M.slaves[i].disabled && M.slaves[i].pane)
                    send_to(&M.slaves[i], M.slaves[i].pane);
            switch_and_parse(M_INPUT);
            return;
        case 's':
            consume(1);
            for (size_t i = 0; i < M.nslaves; i++) {
                if (M.slaves[i].disabled) continue;
                char idstr[16];
                snprintf(idstr, sizeof(idstr), "%d", M.slaves[i].id);
                send_to(&M.slaves[i], idstr);
            }
            switch_and_parse(M_INPUT);
            return;
        case 0x1B:
            consume(1);
            switch_and_parse(M_INPUT);
            return;
        default:
            beep_consume();
        }
    }
}

static void parse_sort(void) {
    while (M.inlen > 0) {
        unsigned char c = M.inbuf[0];
        switch (c) {
        case 'h':
            consume(1);
            M.sort_by_host = true;
            arrange();
            switch_and_parse(M_INPUT);
            return;
        case 'i':
            consume(1);
            M.sort_by_host = false;
            arrange();
            switch_and_parse(M_INPUT);
            return;
        case 0x1B:
            consume(1);
            switch_and_parse(M_INPUT);
            return;
        default:
            beep_consume();
        }
    }
}

static void parse_addhost(void) {
    /* cancel on Esc before newline */
    size_t nl = M.inlen;
    for (size_t i = 0; i < M.inlen; i++)
        if (M.inbuf[i] == '\n') { nl = i; break; }
    for (size_t i = 0; i < nl; i++) {
        if (M.inbuf[i] == 0x1B) {
            M.inlen = 0;
            switch_and_parse(M_INPUT);
            return;
        }
    }
    if (nl == M.inlen) return;                    /* need more input */

    char *line = xstrndup((char *)M.inbuf, nl);
    consume(nl + 1);
    char *host = trim(line);
    if (*host) spawn_slave_pane(host);
    free(line);
    switch_and_parse(M_INPUT);
}

static void parse_current(void) {
    switch (M.mode) {
    case M_INPUT: parse_input(); break;
    case M_ACTION: parse_action(); break;
    case M_ENABLE: parse_enable(); break;
    case M_SENDSTRING: parse_sendstring(); break;
    case M_SORT: parse_sort(); break;
    case M_ADDHOST: parse_addhost(); break;
    }
}

/* ------------------------------------------------------- pane spawning */

static void spawn_slave_pane(const char *hostname) {
    int id = next_slave_id();
    slave_rec_t *rec = record_for(id);
    free(rec->hostname);
    rec->hostname = xstrdup(hostname);

    strlist_t args = {0};
    strlist_push(&args, xstrdup(M.selfpath));
    strlist_push(&args, xstrdup("--slave"));
    strlist_push(&args, xstrdup("--sock"));
    strlist_push(&args, xstrdup(cfg.sock));
    strlist_push(&args, xstrdup("--slavehost"));
    strlist_push(&args, xstrdup(hostname));
    strlist_push(&args, xstrdup("--slaveid"));
    strlist_push(&args, xasprintf("%d", id));
    strlist_push(&args, xstrdup("--ssh"));
    strlist_push(&args, xstrdup(cfg.ssh));
    strlist_push(&args, xstrdup("--ssh_args"));
    strlist_push(&args, xstrdup(cfg.ssh_args));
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
    if (*cfg.remote_command) {
        strlist_push(&args, xstrdup("--remote_command"));
        strlist_push(&args, xstrdup(cfg.remote_command));
    }

    char *cmd = shell_join(args.items, (int)args.n);
    strlist_free(&args);

    char pane[64];
    int rc = tmux_run(pane, sizeof(pane), "split-window", "-d", "-P",
                      "-F", "#{pane_id}", "-t", (char *)M.pane,
                      cmd, (char *)NULL);
    free(cmd);
    if (rc != 0 || pane[0] != '%') {
        warnmsg("Failed to open pane for %s", hostname);
        remove_slave(rec);
        return;
    }
    rec->pane = xstrdup(pane);
    arrange();
}

/* ------------------------------------------------------- socket protocol */

static void handle_launcher_line(const char *line) {
    if (strncmp(line, "master ", 7) == 0) {
        /* informational: we already know our own pane from $TMUX_PANE */
    } else if (strncmp(line, "slave ", 6) == 0) {
        int id;
        char pane[64];
        /* A slave can connect and die before this report reaches us (its
         * pane is gone by then); don't resurrect it as a phantom cell. */
        if (sscanf(line + 6, "%d %63s", &id, pane) == 2 && !is_dead(id)) {
            slave_rec_t *rec = record_for(id);
            free(rec->pane);
            rec->pane = xstrdup(pane);
        }
    } else if (strcmp(line, "done") == 0) {
        M.launcher_done = true;
        arrange();
    } else if (strcmp(line, "launcher") == 0) {
        /* greeting already consumed elsewhere; ignore */
    } else {
        warnmsg("Bad launcher message [%s]", line);
    }
}

static void pending_add(conn_t *c) {
    if (M.npending == M.cappending) {
        M.cappending = M.cappending ? M.cappending * 2 : 8;
        M.pending = xrealloc(M.pending, M.cappending * sizeof(conn_t *));
    }
    M.pending[M.npending++] = c;
}

static void pending_remove(conn_t *c) {
    for (size_t i = 0; i < M.npending; i++) {
        if (M.pending[i] == c) {
            memmove(&M.pending[i], &M.pending[i + 1],
                    (M.npending - i - 1) * sizeof(conn_t *));
            M.npending--;
            return;
        }
    }
}

static void drop_conn(conn_t *c) {
    if (M.launcher == c) {
        conn_free(c);
        M.launcher = NULL;
        return;
    }
    for (size_t i = 0; i < M.npending; i++) {
        if (M.pending[i] == c) {
            pending_remove(c);
            conn_free(c);
            return;
        }
    }
    for (size_t i = 0; i < M.nslaves; i++) {
        if (M.slaves[i].conn == c) {
            /* The slave process died, so tmux has already closed its pane;
             * dropping the record here keeps our grid in step with reality
             * (unlike a macOS window, a dead pane can't be closed later). */
            bool was_zoomed = (M.zoomed_id == M.slaves[i].id);
            bool was_visible = M.slaves[i].pane && !M.slaves[i].hidden;
            mark_dead(M.slaves[i].id);
            M.slaves[i].conn = NULL;
            conn_free(c);
            remove_slave(&M.slaves[i]);
            if (was_zoomed) {
                /* the zoomed pane is gone: bring the hidden ones back */
                M.zoomed_id = -1;
                M.need_arrange = true;
            } else if (was_visible && !any_hidden()) {
                /* retile so tmux's collapsed layout goes back to the grid */
                M.need_arrange = true;
            }
            return;
        }
    }
    conn_free(c);
}

static void process_conn(conn_t *c) {
    /* pending: classify by greeting line */
    for (size_t i = 0; i < M.npending; i++) {
        if (M.pending[i] != c) continue;
        char *line = conn_take_line(c);
        if (!line) return;
        pending_remove(c);
        int id;
        char hostname[512];
        if (strcmp(line, "launcher") == 0) {
            M.launcher = c;
            M.ever_had_conn = true;
        } else if (sscanf(line, "slave %d %511s", &id, hostname) == 2) {
            slave_rec_t *rec = record_for(id);
            free(rec->hostname);
            rec->hostname = xstrdup(hostname);
            rec->conn = c;
            rec->ever_connected = true;
            M.ever_had_conn = true;
            M.need_redraw = true;
        } else {
            warnmsg("Unknown client greeting [%s]", line);
            conn_close(c);
        }
        free(line);
        break;
    }

    if (M.launcher == c) {
        char *line;
        while ((line = conn_take_line(c)) != NULL) {
            handle_launcher_line(line);
            free(line);
        }
        return;
    }

    /* connected slaves never send data after their greeting */
    c->rlen = 0;
}

/* ------------------------------------------------------------- run loop */

static bool should_continue(void) {
    /* Until the launcher has reported every pane, an early slave death is
     * not the end of the session (bounded, in case the launcher crashed). */
    if (!M.launcher_done)
        return now_s() - M.started_at < 120;
    if (M.launcher) return true;
    if (connected_count() > 0) return true;
    double now = now_s();
    for (size_t i = 0; i < M.nslaves; i++) {
        slave_rec_t *s = &M.slaves[i];
        if (!s->conn && !s->ever_connected && now - s->registered_at < 60)
            return true;
    }
    return false;
}

static void read_stdin(void) {
    unsigned char buf[4096];
    ssize_t n = read(0, buf, sizeof(buf));
    if (n <= 0) return;
    if (M.inlen + (size_t)n > M.incap) {
        M.incap = (M.inlen + (size_t)n) * 2;
        M.inbuf = xrealloc(M.inbuf, M.incap);
    }
    memcpy(M.inbuf + M.inlen, buf, (size_t)n);
    M.inlen += (size_t)n;
    parse_current();
}

int master_main(const char *selfpath) {
    memset(&M, 0, sizeof(M));
    M.selfpath = selfpath;
    M.zoomed_id = -1;
    M.started_at = now_s();
    M.auto_cols = cfg.tile_x == 0;
    M.need_redraw = true;

    if (!*cfg.sock) die("--sock sockfile is required");
    M.pane = getenv("TMUX_PANE");
    if (!M.pane || !*M.pane)
        die("--master must run inside a tmux pane");

    M.listener = net_listen_unix(cfg.sock);
    if (M.listener < 0) die("cannot listen on %s", cfg.sock);

    signal(SIGINT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGWINCH, on_winch);

    /* pane titles on borders; our own look */
    tmux_run(NULL, 0, "set-option", "-w", "-t", (char *)M.pane,
             "pane-border-status", "top", (char *)NULL);
    tmux_set_pane_title(M.pane, "csshx master");
    char *style = tmux_style(cfg.color_master_fg, cfg.color_master_bg);
    if (style) {
        tmux_set_pane_style(M.pane, style);
        free(style);
    }

    term_raw();

    while (should_continue()) {
        if (got_winch) { got_winch = 0; M.need_redraw = true; }
        if (M.need_redraw) redraw();
        update_title();

        /* build poll set */
        size_t maxfds = 2 + 1 + M.npending + M.nslaves;
        struct pollfd *fds = xmalloc(maxfds * sizeof(struct pollfd));
        conn_t **conn_of = xmalloc(maxfds * sizeof(conn_t *));
        nfds_t nf = 0;
        fds[nf].fd = 0; fds[nf].events = POLLIN; fds[nf].revents = 0;
        conn_of[nf++] = NULL;
        fds[nf].fd = M.listener; fds[nf].events = POLLIN; fds[nf].revents = 0;
        conn_of[nf++] = NULL;

        conn_t **all = xmalloc(maxfds * sizeof(conn_t *));
        size_t nall = 0;
        if (M.launcher) all[nall++] = M.launcher;
        for (size_t i = 0; i < M.npending; i++)
            all[nall++] = M.pending[i];
        for (size_t i = 0; i < M.nslaves; i++)
            if (M.slaves[i].conn) all[nall++] = M.slaves[i].conn;
        for (size_t i = 0; i < nall; i++) {
            fds[nf].fd = all[i]->fd;
            fds[nf].events = POLLIN | (all[i]->wlen ? POLLOUT : 0);
            fds[nf].revents = 0;
            conn_of[nf++] = all[i];
        }

        int n = poll(fds, nf, 1000);
        if (n > 0) {
            if (fds[0].revents & POLLIN) read_stdin();
            if (fds[1].revents & POLLIN) {
                int fd = accept(M.listener, NULL, NULL);
                if (fd >= 0) pending_add(conn_new(fd));
            }
            for (nfds_t i = 2; i < nf; i++) {
                conn_t *c = conn_of[i];
                short ev = fds[i].revents;
                if (!c || !ev) continue;
                if (ev & POLLOUT) {
                    if (!conn_flush(c)) { drop_conn(c); continue; }
                }
                if (ev & (POLLIN | POLLHUP | POLLERR)) {
                    if (conn_fill(c)) {
                        process_conn(c);
                    } else {
                        process_conn(c);
                        drop_conn(c);
                    }
                }
            }
        }
        free(fds);
        free(conn_of);
        free(all);

        /* Retile once per loop pass, after every disconnect in this batch
         * has been processed (avoids one relayout per dead slave when many
         * sessions end at once). */
        if (M.need_arrange) {
            M.need_arrange = false;
            arrange();
        }
    }

    unlink(cfg.sock);
    term_restore();
    printf("\r\n%s: session ended\r\n", CSSHX_PROG);
    return 0;
}
