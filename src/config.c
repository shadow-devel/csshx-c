#include "csshx.h"

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

config_t cfg;

void config_init(void) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.action_key = 0x01;                       /* Ctrl-A */
    cfg.color_selected_bg = xstrdup("{17990,35209,53456}");
    cfg.color_selected_fg = xstrdup("");
    cfg.color_disabled_fg = xstrdup("{37779,37779,37779}");
    cfg.color_disabled_bg = xstrdup("");
    cfg.color_master_bg = xstrdup("{38036,0,0}");
    cfg.color_master_fg = xstrdup("{65535,65535,65535}");
    cfg.master_rows = 4;
    cfg.ssh = xstrdup("ssh");
    cfg.ssh_args = xstrdup("");
    cfg.remote_command = xstrdup("");
    cfg.login = xstrdup("");
    cfg.session_max = 256;
    cfg.ping_timeout = 2;
    cfg.sock = xstrdup("");
    cfg.slavehost = xstrdup("");
}

void config_add_hostarg(const char *name, const char *command) {
    if (cfg.nhostargs == cfg.caphostargs) {
        cfg.caphostargs = cfg.caphostargs ? cfg.caphostargs * 2 : 16;
        cfg.hostargs = xrealloc(cfg.hostargs,
                                cfg.caphostargs * sizeof(hostspec_t));
    }
    cfg.hostargs[cfg.nhostargs].name = xstrdup(name);
    cfg.hostargs[cfg.nhostargs].command = command ? xstrdup(command) : NULL;
    cfg.nhostargs++;
}

const cluster_t *config_find_cluster(const char *name) {
    for (size_t i = 0; i < cfg.nclusters; i++)
        if (strcmp(cfg.clusters[i].name, name) == 0) return &cfg.clusters[i];
    return NULL;
}

static void set_cluster(const char *name, const char *hostsline) {
    cluster_t *cl = NULL;
    for (size_t i = 0; i < cfg.nclusters; i++)
        if (strcmp(cfg.clusters[i].name, name) == 0) { cl = &cfg.clusters[i]; break; }
    if (!cl) {
        if (cfg.nclusters == cfg.capclusters) {
            cfg.capclusters = cfg.capclusters ? cfg.capclusters * 2 : 8;
            cfg.clusters = xrealloc(cfg.clusters,
                                    cfg.capclusters * sizeof(cluster_t));
        }
        cl = &cfg.clusters[cfg.nclusters++];
        cl->name = xstrdup(name);
        memset(&cl->hosts, 0, sizeof(cl->hosts));
    } else {
        strlist_free(&cl->hosts);
    }
    char *copy = xstrdup(hostsline);
    for (char *tok = strtok(copy, " \t"); tok; tok = strtok(NULL, " \t"))
        strlist_push(&cl->hosts, xstrdup(tok));
    free(copy);
}

static void strip_comment(char *line) {
    char *hash = strchr(line, '#');
    if (hash) *hash = '\0';
}

int config_load_clusters(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        strip_comment(line);
        char *s = trim(line);
        char *sp = s + strcspn(s, " \t");
        if (!*s || !*sp) continue;
        *sp = '\0';
        set_cluster(s, trim(sp + 1));
    }
    free(line);
    fclose(f);
    return 0;
}

int config_load_hosts_file(const char *path) {
    FILE *f = (strcmp(path, "-") == 0) ? stdin : fopen(path, "r");
    if (!f) {
        warnmsg("Can't read [%s]", path);
        return -1;
    }
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        strip_comment(line);
        char *s = trim(line);
        if (!*s) continue;
        char *sp = s + strcspn(s, " \t");
        if (*sp) {
            *sp = '\0';
            char *cmd = trim(sp + 1);
            config_add_hostarg(s, *cmd ? cmd : NULL);
        } else {
            config_add_hostarg(s, NULL);
        }
    }
    free(line);
    if (f != stdin) fclose(f);
    return 0;
}

static int parse_key_code(const char *s, unsigned char *out) {
    if (s[0] == '\\' && strlen(s) == 4) {
        char *end;
        long v = strtol(s + 1, &end, 8);
        if (*end == '\0' && v >= 0 && v <= 255) { *out = (unsigned char)v; return 0; }
        return -1;
    }
    if (strlen(s) == 1) { *out = (unsigned char)s[0]; return 0; }
    return -1;
}

static void set_string(char **field, const char *value) {
    free(*field);
    *field = xstrdup(value);
}

static bool truthy(const char *v) {
    return strcmp(v, "1") == 0 || strcmp(v, "yes") == 0 || strcmp(v, "true") == 0;
}

static void apply_setting(const char *key, const char *value) {
    if      (!strcmp(key, "action_key")) parse_key_code(value, &cfg.action_key);
    else if (!strcmp(key, "color_selected_foreground")) set_string(&cfg.color_selected_fg, value);
    else if (!strcmp(key, "color_selected_background")) set_string(&cfg.color_selected_bg, value);
    else if (!strcmp(key, "color_disabled_foreground")) set_string(&cfg.color_disabled_fg, value);
    else if (!strcmp(key, "color_disabled_background")) set_string(&cfg.color_disabled_bg, value);
    else if (!strcmp(key, "color_master_foreground")) set_string(&cfg.color_master_fg, value);
    else if (!strcmp(key, "color_master_background")) set_string(&cfg.color_master_bg, value);
    else if (!strcmp(key, "master_rows")) cfg.master_rows = atoi(value);
    else if (!strcmp(key, "master_height")) { /* macOS pixels: ignored */ }
    else if (!strcmp(key, "tile_x")) cfg.tile_x = atoi(value);
    else if (!strcmp(key, "tile_y")) cfg.tile_y = atoi(value);
    else if (!strcmp(key, "ssh")) set_string(&cfg.ssh, value);
    else if (!strcmp(key, "ssh_args")) set_string(&cfg.ssh_args, value);
    else if (!strcmp(key, "remote_command")) set_string(&cfg.remote_command, value);
    else if (!strcmp(key, "session_max")) cfg.session_max = atoi(value);
    else if (!strcmp(key, "ping_test")) cfg.ping_test = truthy(value);
    else if (!strcmp(key, "ping_timeout")) cfg.ping_timeout = atoi(value);
    else if (!strcmp(key, "sorthosts")) cfg.sorthosts = truthy(value);
    else if (!strcmp(key, "interleave")) cfg.interleave = atoi(value);
    else if (!strcmp(key, "debug")) cfg.debug = atoi(value);
    else if (!strcmp(key, "hosts")) config_load_hosts_file(value);
    /* unknown keys ignored, like the originals */
}

int config_load_csshrc(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    strlist_t pending_clusters = {0};
    strlist_t keys = {0}, values = {0};

    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        strip_comment(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(line);
        char *value = trim(eq + 1);
        if (!*key) continue;

        if (!strcmp(key, "extra_cluster_file")) {
            char *copy = xstrdup(value);
            const char *home = getenv("HOME") ? getenv("HOME") : "";
            for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
                char *t = trim(tok);
                char *expanded;
                if (t[0] == '~')
                    expanded = xasprintf("%s%s", home, t + 1);
                else if (strncmp(t, "$HOME", 5) == 0)
                    expanded = xasprintf("%s%s", home, t + 5);
                else
                    expanded = xstrdup(t);
                config_load_clusters(expanded);
                free(expanded);
            }
            free(copy);
        } else if (!strcmp(key, "clusters")) {
            char *copy = xstrdup(value);
            for (char *tok = strtok(copy, " \t"); tok; tok = strtok(NULL, " \t"))
                strlist_push(&pending_clusters, xstrdup(tok));
            free(copy);
        } else {
            strlist_push(&keys, xstrdup(key));
            strlist_push(&values, xstrdup(value));
        }
    }
    free(line);
    fclose(f);

    /* cluster definitions consume their settings lines */
    for (size_t i = 0; i < pending_clusters.n; i++) {
        bool found = false;
        for (size_t k = 0; k < keys.n; k++) {
            if (keys.items[k] && !strcmp(keys.items[k], pending_clusters.items[i])) {
                set_cluster(pending_clusters.items[i], values.items[k]);
                free(keys.items[k]);
                keys.items[k] = NULL;
                found = true;
                break;
            }
        }
        if (!found)
            warnmsg("No hosts defined for cluster [%s] in [%s]",
                    pending_clusters.items[i], path);
    }
    for (size_t k = 0; k < keys.n; k++)
        if (keys.items[k]) apply_setting(keys.items[k], values.items[k]);

    strlist_free(&pending_clusters);
    strlist_free(&keys);
    strlist_free(&values);
    return 0;
}

/* ------------------------------------------------------- command line */

enum {
    OPT_SOCK = 1000, OPT_SLAVEHOST, OPT_SLAVEID, OPT_PING, OPT_PING_TIMEOUT,
    OPT_SSH, OPT_SSH_ARGS, OPT_REMOTE_COMMAND, OPT_SESSION_MAX, OPT_HOSTS,
    OPT_SORTHOSTS, OPT_DEBUG, OPT_LIST_CLUSTERS, OPT_BASH_ENV, OPT_MASTER,
    OPT_SLAVE, OPT_MASTER_ROWS,
};

static const struct option longopts[] = {
    {"login", required_argument, NULL, 'l'},
    {"config", required_argument, NULL, 'c'},
    {"master", no_argument, NULL, OPT_MASTER},
    {"slave", no_argument, NULL, OPT_SLAVE},
    {"sock", required_argument, NULL, OPT_SOCK},
    {"slavehost", required_argument, NULL, OPT_SLAVEHOST},
    {"slaveid", required_argument, NULL, OPT_SLAVEID},
    {"tile_x", required_argument, NULL, 'x'},
    {"tile_y", required_argument, NULL, 'y'},
    {"ping_test", no_argument, NULL, OPT_PING},
    {"ping", no_argument, NULL, OPT_PING},
    {"ping_timeout", required_argument, NULL, OPT_PING_TIMEOUT},
    {"ssh", required_argument, NULL, OPT_SSH},
    {"ssh_args", required_argument, NULL, OPT_SSH_ARGS},
    {"remote_command", required_argument, NULL, OPT_REMOTE_COMMAND},
    {"session_max", required_argument, NULL, OPT_SESSION_MAX},
    {"hosts", required_argument, NULL, OPT_HOSTS},
    {"interleave", required_argument, NULL, 'i'},
    {"sorthosts", no_argument, NULL, OPT_SORTHOSTS},
    {"master_rows", required_argument, NULL, OPT_MASTER_ROWS},
    {"debug", optional_argument, NULL, OPT_DEBUG},
    {"help", no_argument, NULL, 'h'},
    {"man", no_argument, NULL, 'm'},
    {"version", no_argument, NULL, 'v'},
    {"list_clusters", no_argument, NULL, OPT_LIST_CLUSTERS},
    {"bash_env", no_argument, NULL, OPT_BASH_ENV},
    {NULL, 0, NULL, 0},
};

int config_load(int argc, char **argv) {
    config_init();
    config_load_clusters("/etc/clusters");
    config_load_csshrc("/etc/csshrc");
    const char *home = getenv("HOME");
    if (home) {
        char *rc = xasprintf("%s/.csshrc", home);
        config_load_csshrc(rc);
        free(rc);
    }

    strlist_t hosts_files = {0};

    int c;
    opterr = 1;
    while ((c = getopt_long(argc, argv, "l:c:x:y:i:hmv", longopts, NULL)) != -1) {
        switch (c) {
        case 'l': set_string(&cfg.login, optarg); break;
        case 'c': strlist_push(&cfg.config_files, xstrdup(optarg)); break;
        case 'x': cfg.tile_x = atoi(optarg); break;
        case 'y': cfg.tile_y = atoi(optarg); break;
        case 'i': cfg.interleave = atoi(optarg); break;
        case 'h': cfg.help = true; break;
        case 'm': cfg.man = true; break;
        case 'v': cfg.version = true; break;
        case OPT_MASTER: cfg.master = true; break;
        case OPT_SLAVE: cfg.slave = true; break;
        case OPT_SOCK: set_string(&cfg.sock, optarg); break;
        case OPT_SLAVEHOST: set_string(&cfg.slavehost, optarg); break;
        case OPT_SLAVEID: cfg.slaveid = atoi(optarg); break;
        case OPT_PING: cfg.ping_test = true; break;
        case OPT_PING_TIMEOUT: cfg.ping_timeout = atoi(optarg); break;
        case OPT_SSH: set_string(&cfg.ssh, optarg); break;
        case OPT_SSH_ARGS: set_string(&cfg.ssh_args, optarg); break;
        case OPT_REMOTE_COMMAND: set_string(&cfg.remote_command, optarg); break;
        case OPT_SESSION_MAX: cfg.session_max = atoi(optarg); break;
        case OPT_HOSTS: strlist_push(&hosts_files, xstrdup(optarg)); break;
        case OPT_SORTHOSTS: cfg.sorthosts = true; break;
        case OPT_MASTER_ROWS: cfg.master_rows = atoi(optarg); break;
        case OPT_DEBUG:
            cfg.debug = optarg ? atoi(optarg) : cfg.debug + 1;
            break;
        case OPT_LIST_CLUSTERS: cfg.list_clusters = true; break;
        case OPT_BASH_ENV: cfg.bash_env = true; break;
        default:
            return -1;                           /* getopt printed the error */
        }
    }
    for (int i = optind; i < argc; i++)
        config_add_hostarg(argv[i], NULL);

    for (size_t i = 0; i < hosts_files.n; i++)
        config_load_hosts_file(hosts_files.items[i]);
    strlist_free(&hosts_files);

    for (size_t i = 0; i < cfg.config_files.n; i++)
        config_load_csshrc(cfg.config_files.items[i]);

    return 0;
}

/* -------------------------------------------------- host list resolution */

static int cmp_hostspec(const void *a, const void *b) {
    return strcmp(((const hostspec_t *)a)->name, ((const hostspec_t *)b)->name);
}

int config_all_hosts(hostspec_t **out) {
    /* work queue of hostspecs */
    hostspec_t *queue = xmalloc(cfg.nhostargs * sizeof(hostspec_t));
    size_t qn = cfg.nhostargs, qcap = cfg.nhostargs ? cfg.nhostargs : 1;
    for (size_t i = 0; i < cfg.nhostargs; i++) {
        queue[i].name = xstrdup(cfg.hostargs[i].name);
        queue[i].command = cfg.hostargs[i].command ?
            xstrdup(cfg.hostargs[i].command) : NULL;
    }

    hostspec_t *result = NULL;
    size_t rn = 0, rcap = 0;
    size_t guard = 0;

    size_t head = 0;
    while (head < qn) {
        hostspec_t spec = queue[head++];
        if (++guard > 1000000) die("Host expansion did not terminate");

        const cluster_t *cl = spec.command ? NULL : config_find_cluster(spec.name);
        strlist_t expanded = {0};

        if (cl) {
            if (cfg.debug) fprintf(stderr, "Expand cluster: %s\n", spec.name);
            /* push cluster hosts at back of queue */
            for (size_t i = 0; i < cl->hosts.n; i++) {
                if (qn == qcap) {
                    qcap *= 2;
                    queue = xrealloc(queue, qcap * sizeof(hostspec_t));
                }
                queue[qn].name = xstrdup(cl->hosts.items[i]);
                queue[qn].command = NULL;
                qn++;
            }
            free(spec.name);
            free(spec.command);
        } else if (range_expand(spec.name, &expanded) > 0) {
            if (cfg.debug) fprintf(stderr, "Expand host range: %s\n", spec.name);
            for (size_t i = 0; i < expanded.n; i++) {
                if (qn == qcap) {
                    qcap = qcap ? qcap * 2 : 8;
                    queue = xrealloc(queue, qcap * sizeof(hostspec_t));
                }
                queue[qn].name = xstrdup(expanded.items[i]);
                queue[qn].command = spec.command ? xstrdup(spec.command) : NULL;
                qn++;
            }
            free(spec.name);
            free(spec.command);
        } else {
            if (rn == rcap) {
                rcap = rcap ? rcap * 2 : 16;
                result = xrealloc(result, rcap * sizeof(hostspec_t));
            }
            result[rn++] = spec;                 /* transfer ownership */
            if (!cfg.ping_test && (int)rn > cfg.session_max)
                die("Too many hosts. Use --session_max if you need more, "
                    "or --ping_test to only connect to ones that are up");
        }
        strlist_free(&expanded);
    }
    free(queue);

    if (cfg.ping_test) {
        rn = ping_filter(result, rn, cfg.ping_timeout, cfg.debug > 0);
        if ((int)rn > cfg.session_max)
            die("Too many hosts. Use --session_max if you need more");
    }

    if (rn == 0)
        die("Need at least one hostname or clustername (see --help)");

    if (cfg.sorthosts)
        qsort(result, rn, sizeof(hostspec_t), cmp_hostspec);

    if (cfg.interleave > 1) {
        hostspec_t *ordered = xmalloc(rn * sizeof(hostspec_t));
        size_t cur = 0, wrap = 0;
        for (size_t i = 0; i < rn; i++) {
            ordered[i] = result[cur];
            cur += (size_t)cfg.interleave;
            if (cur > rn - 1) cur = ++wrap;
        }
        free(result);
        result = ordered;
    }

    *out = result;
    return (int)rn;
}
