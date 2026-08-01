/* Unit tests for the pure logic: ranges, config parsing, colors, layout. */
#include "csshx.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
        checks++; \
        if (!(cond)) { \
            failures++; \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

#define CHECK_STR(a, b) do { \
        checks++; \
        if (strcmp((a), (b)) != 0) { \
            failures++; \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", \
                    __FILE__, __LINE__, (a), (b)); \
        } \
    } while (0)

/* recursively expand nested ranges, preserving order */
static void expand_all(const char *pat, strlist_t *out) {
    strlist_t exp = {0};
    if (range_expand(pat, &exp) > 0) {
        for (size_t i = 0; i < exp.n; i++)
            expand_all(exp.items[i], out);
    } else {
        strlist_push(out, xstrdup(pat));
    }
    strlist_free(&exp);
}

static void test_ranges(void) {
    strlist_t out = {0};
    expand_all("host[1-3]", &out);
    CHECK(out.n == 3);
    CHECK_STR(out.items[0], "host1");
    CHECK_STR(out.items[2], "host3");
    strlist_free(&out);

    expand_all("h[08-11]", &out);
    CHECK(out.n == 4);
    CHECK_STR(out.items[0], "h08");
    CHECK_STR(out.items[3], "h11");
    strlist_free(&out);

    expand_all("web-[a-c]", &out);
    CHECK(out.n == 3);
    CHECK_STR(out.items[0], "web-a");
    CHECK_STR(out.items[2], "web-c");
    strlist_free(&out);

    expand_all("h[1,5,9]", &out);
    CHECK(out.n == 3);
    CHECK_STR(out.items[1], "h5");
    strlist_free(&out);

    expand_all("r[1-2]c[1-2]", &out);
    CHECK(out.n == 4);
    strlist_free(&out);

    expand_all("localhost+3", &out);
    CHECK(out.n == 3);
    CHECK_STR(out.items[0], "localhost");
    strlist_free(&out);

    expand_all("root@h[1-2]:2222", &out);
    CHECK(out.n == 2);
    CHECK_STR(out.items[0], "root@h1:2222");
    CHECK_STR(out.items[1], "root@h2:2222");
    strlist_free(&out);

    expand_all("host:[2200-2202]", &out);
    CHECK(out.n == 3);
    CHECK_STR(out.items[0], "host:2200");
    strlist_free(&out);

    expand_all("192.168.1.0/30", &out);
    CHECK(out.n == 4);
    CHECK_STR(out.items[0], "192.168.1.0");
    CHECK_STR(out.items[3], "192.168.1.3");
    strlist_free(&out);

    expand_all("plainhost", &out);
    CHECK(out.n == 1);
    CHECK_STR(out.items[0], "plainhost");
    strlist_free(&out);

    expand_all("user@host:22", &out);
    CHECK(out.n == 1);
    strlist_free(&out);
}

static void test_uhp(void) {
    char *u, *h, *p;
    CHECK(parse_user_host_port("alice@db1:2201", &u, &h, &p) == 0);
    CHECK_STR(u, "alice");
    CHECK_STR(h, "db1");
    CHECK_STR(p, "2201");
    free(u); free(h); free(p);

    CHECK(parse_user_host_port("db1", &u, &h, &p) == 0);
    CHECK(u == NULL);
    CHECK_STR(h, "db1");
    CHECK(p == NULL);
    free(h);
}

static void test_colors(void) {
    unsigned rgb[3];
    CHECK(parse_color("{65535,0,0}", rgb) == 0);
    CHECK(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0);
    CHECK(parse_color("FF8000", rgb) == 0);
    CHECK(rgb[0] == 255 && rgb[1] == 128 && rgb[2] == 0);
    CHECK(parse_color("nope", rgb) != 0);

    char *style = tmux_style("{65535,65535,65535}", "{38036,0,0}");
    CHECK(style != NULL);
    CHECK_STR(style, "fg=#ffffff,bg=#940000");
    free(style);
}

static void test_shell(void) {
    char *q = shell_quote("it's");
    CHECK_STR(q, "'it'\\''s'");
    free(q);
    q = shell_quote("simple");
    CHECK_STR(q, "simple");
    free(q);

    strlist_t words = {0};
    shell_words("-o 'Strict Checking=no' -p 22", &words);
    CHECK(words.n == 4);
    CHECK_STR(words.items[1], "Strict Checking=no");
    strlist_free(&words);
}

static void test_grid(void) {
    CHECK(grid_columns(9, 0, 0) == 3);
    CHECK(grid_columns(16, 0, 0) == 4);
    CHECK(grid_columns(6, 0, 0) == 3);
    CHECK(grid_columns(8, 0, 0) == 2);
    CHECK(grid_columns(10, 5, 0) == 5);
    CHECK(grid_columns(10, 0, 2) == 5);
}

static void test_layout(void) {
    int ids[4] = {1, 2, 3, 4};
    int lc[4], lr[4];
    char *s = tmux_layout_string(208, 50, 0, 4, ids, 4, 2, lc, lr);
    CHECK(s != NULL);
    /* checksum prefix + master strip + two rows of two panes */
    CHECK(strchr(s, ',') != NULL);
    CHECK(strstr(s, "[208x4,0,0,0,") != NULL);
    CHECK(lc[0] == 0 && lr[0] == 0);
    CHECK(lc[1] == 1 && lr[1] == 0);
    CHECK(lc[2] == 0 && lr[2] == 1);
    CHECK(lc[3] == 1 && lr[3] == 1);
    free(s);

    /* single slave */
    s = tmux_layout_string(100, 30, 0, 4, ids, 1, 1, lc, lr);
    CHECK(s != NULL);
    free(s);
}

static void test_config_files(void) {
    char path[] = "/tmp/csshxc-test-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    const char *content =
        "clusters = farm\n"
        "farm = f1 f2\n"
        "tile_x = 4\n"
        "color_master_background = FF0000\n"
        "action_key = \\032\n"
        "ssh_args = -o StrictHostKeyChecking=no\n";
    write(fd, content, strlen(content));
    close(fd);

    config_init();
    config_load_csshrc(path);
    unlink(path);

    const cluster_t *cl = config_find_cluster("farm");
    CHECK(cl != NULL);
    CHECK(cl->hosts.n == 2);
    CHECK_STR(cl->hosts.items[0], "f1");
    CHECK(cfg.tile_x == 4);
    CHECK_STR(cfg.color_master_bg, "FF0000");
    CHECK(cfg.action_key == 0x1A);
    CHECK_STR(cfg.ssh_args, "-o StrictHostKeyChecking=no");
}

static void test_cli(void) {
    config_init();
    char *argv[] = {"csshx-c", "-l", "root", "--tile_x", "3", "--ping",
                    "host1", "host2", NULL};
    optind = 1;
    CHECK(config_load(8, argv) == 0);
    CHECK_STR(cfg.login, "root");
    CHECK(cfg.tile_x == 3);
    CHECK(cfg.ping_test == true);
    CHECK(cfg.nhostargs == 2);
    CHECK_STR(cfg.hostargs[0].name, "host1");
}

int main(void) {
    test_ranges();
    test_uhp();
    test_colors();
    test_shell();
    test_grid();
    test_layout();
    test_config_files();
    test_cli();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
