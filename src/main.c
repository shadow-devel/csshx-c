#include "csshx.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *help_text =
CSSHX_PROG " - Cluster SSH tool for Linux/macOS using tmux panes\n"
"\n"
"Usage:\n"
"  " CSSHX_PROG " [options] [user@]host1[:port] [host2 ...] [cluster ...]\n"
"  " CSSHX_PROG " { --help | --man | --version }\n"
"\n"
"A master pane broadcasts your keystrokes to every slave ssh pane.\n"
"Press Ctrl-A (configurable) in the master pane for the action menu.\n"
"Runs inside tmux: creates a new session, or a new window when already\n"
"inside tmux. Typing directly in a slave pane talks to that host alone.\n"
"\n"
"Options:\n"
"  -l, --login USER          Remote username for all hosts\n"
"  -c, --config FILE         Extra csshrc config file (repeatable)\n"
"      --hosts FILE          File of hosts (and commands); \"-\" = stdin\n"
"      --ssh CMD             Command to run instead of ssh\n"
"      --ssh_args ARGS       Extra arguments passed to ssh (quote them)\n"
"      --remote_command CMD  Command to run on each remote host\n"
"  -x, --tile_x N            Number of columns in the pane grid\n"
"  -y, --tile_y N            Number of rows in the pane grid\n"
"      --master_rows N       Height of the master pane in rows (4)\n"
"      --session_max N       Refuse to open more than N sessions (256)\n"
"      --ping_test, --ping   Skip hosts whose ssh port is unreachable\n"
"      --ping_timeout SECS   Timeout for the ping test (2)\n"
"      --sorthosts           Sort hosts by name before opening panes\n"
"  -i, --interleave N        Interleave hosts from multiple clusters\n"
"      --sock PATH           Unix socket path for IPC (default: tmpdir)\n"
"      --list_clusters       Print configured cluster names\n"
"      --bash_env            Emit shell-completion setup for clusters\n"
"      --debug [N]           Debug output\n"
"  -h, --help                This help\n"
"  -m, --man                 Help plus config file and key reference\n"
"  -v, --version             Version\n"
"\n"
"Host ranges:\n"
"  host[1-10]  host[a-f]  host[1,3,7]  192.168.0.0/24  10.0.0.[1-9]  host+4\n";

static const char *man_text =
"\n"
"Master pane keys (Ctrl-A, then):\n"
"  c        Open a pane to another host (prompts for hostname)\n"
"  Ctrl-A   Send a literal Ctrl-A to all enabled panes\n"
"  r        Retile all panes (also unhides and unzooms)\n"
"  g / G    More / fewer grid columns\n"
"  m, h     Hide all slave panes into background windows (r restores)\n"
"  t        Toggle enabled state of all panes\n"
"  n        Enable all panes\n"
"  Space    Disable current pane, enable next (when exactly one enabled)\n"
"  o        Sort menu: [h]ostname or slave [i]d order\n"
"  s        Send-text menu: [h]ostname, [c]onnection string,\n"
"           [p]ane id, [s]lave id\n"
"  e        Selection mode: move with arrows/hjkl, then [e]nable,\n"
"           [d]isable, [t]oggle, disable [o]thers, [O] zoom + others off\n"
"  x        Close all panes and exit\n"
"  Esc      Back to input mode\n"
"\n"
"Configuration files (compatible with csshX / csshx-swift):\n"
"  /etc/clusters             clustername host1 host2 ...\n"
"  /etc/csshrc, ~/.csshrc    key = value settings, plus cluster defs:\n"
"                              clusters = web db\n"
"                              web = web1 web2\n"
"                              db  = db1 db2\n"
"Recognized keys: action_key, color_master_background,\n"
"  color_master_foreground, color_disabled_background,\n"
"  color_disabled_foreground, color_selected_background,\n"
"  color_selected_foreground, master_rows, tile_x, tile_y, ssh,\n"
"  ssh_args, remote_command, hosts, session_max, ping_test,\n"
"  ping_timeout, sorthosts, interleave, debug, extra_cluster_file.\n"
"Colors are {0-65535,0-65535,0-65535} or RRGGBB hex (no leading #).\n"
"action_key is an octal escape: action_key = \\001 is Ctrl-A.\n"
"(master_height from macOS configs is ignored; use master_rows.)\n"
"\n"
"Requires tmux 2.9 or newer in PATH.\n";

static void bash_env(const char *selfpath) {
    printf(
        "# USAGE - In your ~/.bashrc add:\n"
        "#   eval \"$(%s --bash_env)\"\n"
        "\n"
        "function _complete_csshx_c () {\n"
        "   COMPREPLY=()\n"
        "   cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
        "   host_list=`%s --list_clusters`\n"
        "   COMPREPLY=( $(compgen -W \"${host_list}\" -- $cur))\n"
        "   return 0\n"
        "}\n"
        "complete -F _complete_csshx_c " CSSHX_PROG "\n",
        selfpath, selfpath);
}

static char *resolve_self_path(const char *argv0) {
    if (strchr(argv0, '/')) {
        char *rp = realpath(argv0, NULL);
        return rp ? rp : xstrdup(argv0);
    }
    const char *path = getenv("PATH");
    if (path) {
        char *copy = xstrdup(path);
        for (char *dir = strtok(copy, ":"); dir; dir = strtok(NULL, ":")) {
            char *cand = xasprintf("%s/%s", dir, argv0);
            if (access(cand, X_OK) == 0) {
                free(copy);
                return cand;
            }
            free(cand);
        }
        free(copy);
    }
    return xstrdup(argv0);
}

int main(int argc, char **argv) {
    char *selfpath = resolve_self_path(argv[0]);

    if (config_load(argc, argv) != 0) {
        fprintf(stderr, "Try '%s --help' for usage.\n", CSSHX_PROG);
        return 2;
    }

    if (cfg.help) { fputs(help_text, stdout); return 0; }
    if (cfg.man) { fputs(help_text, stdout); fputs(man_text, stdout); return 0; }
    if (cfg.version) {
        printf(CSSHX_PROG " %s (tmux port of csshx-swift/csshX)\n",
               CSSHX_VERSION);
        return 0;
    }
    if (cfg.list_clusters) {
        for (size_t i = 0; i < cfg.nclusters; i++)
            printf("%s%s", i ? " " : "", cfg.clusters[i].name);
        printf("\n");
        return 0;
    }
    if (cfg.bash_env) { bash_env(selfpath); return 0; }
    if (cfg.master) return master_main(selfpath);
    if (cfg.slave) return slave_main();
    return launcher_main(selfpath);
}
