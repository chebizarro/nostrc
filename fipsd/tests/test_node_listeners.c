/* A node's local sockets end with its run (nostrc-qtpj9.9; upstream b2fbad2e
 * "End a node's local sockets with its receive loop"). Upstream held its
 * control, IPv6-status and native API accept loops in tasks that outlived a
 * stopped node, so a second node on the same runtime found the path in use.
 * Here each listener is a runtime subsystem (control, native API; the C IPv6
 * adapter has no status socket): its stop ends the accept loop, a following
 * run binds the same path, and the owner's clear removes only its own file. */
#include "control/control.h"
#include "config/config.h"
#include "test_tmpdir.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static bool connects(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0); assert(fd >= 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    assert(strlen(path) < sizeof a.sun_path); memcpy(a.sun_path, path, strlen(path) + 1);
    bool ok = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd); return ok;
}
int main(void)
{
    const char *dir = fipsd_test_tmpdir("/control.sock");
    char path[4096], yaml[4200];
    snprintf(path, sizeof path, "%s/control.sock", dir);
    snprintf(yaml, sizeof yaml, "node: {control: {socket_path: '%s'}}", path);
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(config);
    GoSwap *configs = go_swap_create(config, fipsd_config_free); assert(configs);
    fipsd_control_service services[2];
    struct stat st, first;
    for (int run = 0; run < 2; ++run) {
        fipsd_control_service *service = &services[run];
        fipsd_control_service_init(service, configs, NULL);
        fipsd_runtime_config cfg; fipsd_runtime_config_default(&cfg); cfg.handle_signals = false; cfg.workers = 2;
        fipsd_runtime *rt = fipsd_runtime_create(&cfg); assert(rt);
        /* The second run binds the path the first one held, before the first
         * owner has even been cleared. */
        assert(fipsd_runtime_register(rt, &service->subsystem) == 0 && fipsd_runtime_start(rt) == 0);
        assert(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode));
        assert(st.st_nlink == 2); /* public name and private lifetime pin */
        if (!run) {
            first = st;
        } else {
            /* The old inode is still allocated even though the original
             * name now refers to the live successor. No allocator luck. */
            assert(st.st_dev == first.st_dev && st.st_ino != first.st_ino);
            fipsd_control_service_clear(&services[0]);
            struct stat successor;
            assert(lstat(path, &successor) == 0 && S_ISSOCK(successor.st_mode));
            assert(successor.st_dev == st.st_dev && successor.st_ino == st.st_ino);
        }
        assert(connects(path));
        fipsd_runtime_drain(rt); /* no drain hook: an immediate stop */
        assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
        /* The accept loop ended with the run: nothing answers for it. */
        assert(!connects(path));
        fipsd_runtime_destroy(rt);
    }
    /* Only the successor can remove its own (now stopped) socket. */
    fipsd_control_service_clear(&services[1]);
    assert(lstat(path, &st) != 0 && errno == ENOENT);
    go_swap_free(configs); assert(rmdir(dir) == 0);
    puts("node listeners: the control socket ends with its run and rebinds on the next: ok");
    return 0;
}
