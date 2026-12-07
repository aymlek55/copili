/*
 * copili by Ailuxy - payload entry point.
 *
 * Starts the web UI server and tells the user (on-screen notification) which address to
 * open. All real work happens in httpd.c / job.c.
 */
#include "pkgbk.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>

int main(int argc, char **argv) {
    pk_init();
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    int port = PKGBK_HTTP_PORT;
#ifdef PKGBK_HOST
    const char *envp = getenv("PKGBK_PORT");
    if (envp)
        port = atoi(envp);
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "-p"))
            port = atoi(argv[i + 1]);
#else
    (void)argc;
    (void)argv;
#endif

    char ip[32];
    if (net_local_ip(ip, sizeof ip) != 0)
        pk_copy(ip, sizeof ip, "<console-ip>");

    int lfd = httpd_listen(port);
    if (lfd < 0) {
        pk_notify(PKGBK_NAME ": port %d is already in use. It may already be running: open http://%s:%d", port, ip,
                  port);
        return 1;
    }
    pk_notify(PKGBK_NAME " %s ready. Open http://%s:%d in a browser on your network.", PKGBK_VERSION, ip, port);
    httpd_run(lfd);
    pk_notify(PKGBK_NAME " stopped.");
    return 0;
}
