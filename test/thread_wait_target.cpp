// Stay single-threaded until SIGUSR1, then pthread_create. Used to prove
// hookso aborts an in-flight arg wait and restores hardware breakpoints.
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <stdint.h>

static volatile sig_atomic_t go = 0;

extern "C" __attribute__((noinline)) void hookme(int x) {
    printf("hookme %d\n", x);
    fflush(stdout);
}

static void *worker(void *) {
    for (;;) {
        usleep(100000);
    }
    return NULL;
}

static void on_usr1(int) {
    go = 1;
}

int main() {
    signal(SIGUSR1, on_usr1);
    printf("READY\n");
    fflush(stdout);
    while (!go) {
        usleep(10000);
    }
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) != 0) {
        perror("pthread_create");
        return 2;
    }
    printf("THREAD_CREATED\n");
    fflush(stdout);
    int n = 0;
    for (;;) {
        usleep(50000);
        // hookme is intentionally not called while hookso is waiting.
        n++;
        (void) n;
    }
}
