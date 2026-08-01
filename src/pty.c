#include "csshx.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#if defined(__linux__)
#include <pty.h>
#elif defined(__APPLE__)
#include <util.h>
#else
#include <libutil.h>            /* BSDs */
#endif

pid_t pty_spawn(char *const argv[], int *amaster,
                unsigned short rows, unsigned short cols) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = rows;
    ws.ws_col = cols;

    pid_t pid = forkpty(amaster, NULL, NULL, &ws);
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, CSSHX_PROG ": exec %s: %s\r\n",
                argv[0], strerror(errno));
        _exit(127);
    }
    return pid;
}
