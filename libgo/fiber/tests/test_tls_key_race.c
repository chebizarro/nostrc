/* libgo's TLS keys against other libraries' first keys (nostrc-zeewl).
 *
 * winpthreads (MSYS2 14.0.0) can return the same key to concurrent first
 * pthread_key_create() calls in a process. libgo used to create its worker
 * key in gof_sched_init(), on whichever thread started the scheduler: when
 * nsync created its per-thread waiter key on another thread at that moment,
 * both got key 0, a plain thread took nsync's waiter for its worker and the
 * scheduler queued fibers into it (STATUS_HEAP_CORRUPTION). libgo now creates
 * its keys while the process (or the library holding libgo) loads.
 *
 * Only a process's first key creations race, so each round is a fresh child
 * process: RACERS threads create their first key and store a pointer to a
 * buffer that is no worker (every byte 0xff) while another thread runs
 * gof_init(). Every key must be distinct and no racer may find itself on a
 * worker (gof_in_fiber() reads the worker key's value). The parent runs
 * ROUNDS children; each wait is a thread join or a child's exit. */
#include <libgo/fiber.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

#define RACERS 4
#define ROUNDS 40

static unsigned char not_a_worker[64 * 1024];
static pthread_key_t keys[RACERS];
static atomic_int ready, go, sched_up, failures;

static void wait_for_go(void)
{
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go)) {}
}

static void *racer(void *arg)
{
    int i = (int)(intptr_t)arg;
    wait_for_go();
    if (pthread_key_create(&keys[i], NULL) != 0 || pthread_setspecific(keys[i], not_a_worker) != 0) {
        fprintf(stderr, "racer %d: no key\n", i);
        atomic_fetch_add(&failures, 1);
        return NULL;
    }
    while (!atomic_load(&sched_up)) {}
    if (gof_in_fiber()) {
        fprintf(stderr, "racer %d: key %u is libgo's worker key\n", i, (unsigned)keys[i]);
        atomic_fetch_add(&failures, 1);
    }
    return NULL;
}

static void *starter(void *arg)
{
    (void)arg;
    wait_for_go();
    gof_init(0);
    atomic_store(&sched_up, 1);
    return NULL;
}

static int child(void)
{
    memset(not_a_worker, 0xff, sizeof not_a_worker);
    pthread_t t[RACERS + 1];
    for (int i = 0; i < RACERS; ++i)
        if (pthread_create(&t[i], NULL, racer, (void *)(intptr_t)i) != 0) return 2;
    if (pthread_create(&t[RACERS], NULL, starter, NULL) != 0) return 2;
    while (atomic_load(&ready) < RACERS + 1) {}
    atomic_store(&go, 1);
    for (int i = 0; i <= RACERS; ++i) pthread_join(t[i], NULL);
    for (int i = 0; i < RACERS; ++i)
        for (int j = i + 1; j < RACERS; ++j)
            if (keys[i] == keys[j]) {
                fprintf(stderr, "racers %d and %d share key %u\n", i, j, (unsigned)keys[i]);
                atomic_fetch_add(&failures, 1);
            }
    return atomic_load(&failures) ? 1 : 0;
}

static int run_child(const char *self)
{
#if defined(_WIN32)
    /* The exit code, or -1 with errno when the child could not be run. */
    errno = 0;
    intptr_t status = _spawnl(_P_WAIT, self, self, "--child", (const char *)NULL);
    if (status == -1 && errno) {
        fprintf(stderr, "cannot run %s: %s\n", self, strerror(errno));
        return -1;
    }
    return (int)status;
#else
    char *argv[] = {(char *)self, "--child", NULL};
    pid_t pid;
    int error = posix_spawn(&pid, self, NULL, NULL, argv, environ);
    if (error) {
        fprintf(stderr, "cannot run %s: %s\n", self, strerror(error));
        return -1;
    }
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--child")) return child();
    int failed = 0;
    for (int i = 0; i < ROUNDS; ++i) {
        int r = run_child(argv[0]);
        if (r != 0) {
            fprintf(stderr, "round %d: child exited %d\n", i, r);
            ++failed;
        }
    }
    if (failed) {
        fprintf(stderr, "tls key race: %d of %d rounds failed\n", failed, ROUNDS);
        return 1;
    }
    printf("tls key race: %d rounds ok\n", ROUNDS);
    return 0;
}
