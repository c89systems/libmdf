#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define WORKER_STACK (128u * 1024u)
#define EXPLICIT_STACK (2u * WORKER_STACK)
#define GUARD_FAULT 42

static void check(int condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "Worker stack: %s\n", description);
        exit(EXIT_FAILURE);
    }
}

static void guard_fault(int signal_number)
{
    (void)signal_number;
    _exit(GUARD_FAULT);
}

static void check_guard(void *base)
{
    pid_t pid;
    int status;
    volatile unsigned char *guard;

    pid = fork();
    check(pid != -1, "fork guard probe");
    if (pid == 0) {
        if (signal(SIGSEGV, guard_fault) == SIG_ERR) _exit(2);
        guard = (volatile unsigned char *)base - 1;
        *guard = 0;
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid, "wait for guard probe");
    check(WIFEXITED(status) && WEXITSTATUS(status) == GUARD_FAULT, "guard access must fault");
}

static void *check_worker(void *arg)
{
    const size_t requested = *(const size_t *)arg;
    pthread_attr_t attrs;
    void *base;
    size_t size;
    size_t guard;

    check(pthread_getattr_np(pthread_self(), &attrs) == 0, "read actual worker attributes");
    check(pthread_attr_getstack(&attrs, &base, &size) == 0, "read actual worker stack");
    check(size == requested, "worker stack size differs from the requested default or explicit size");
    check(pthread_attr_getguardsize(&attrs, &guard) == 0 && guard > 0, "worker has a guard");
    check(pthread_attr_destroy(&attrs) == 0, "destroy observed attributes");
    check_guard(base);
    return NULL;
}

static void *check_nested_worker(void *arg)
{
    pthread_t nested;

    check_worker(arg);
    check(pthread_create(&nested, NULL, check_worker, arg) == 0, "start nested default worker");
    check(pthread_join(nested, NULL) == 0, "join nested default worker");
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_attr_t attrs;
    pthread_t explicit_worker;
    pthread_t default_worker;
    size_t explicit_size = EXPLICIT_STACK;
    size_t default_size = WORKER_STACK;

    /* An exec'd child must receive the same test setup through its environment. */
    if (argc == 1) {
        execl(argv[0], argv[0], "--child", (char *)NULL);
        check(0, "exec child application");
    }
    check(pthread_attr_init(&attrs) == 0, "initialize explicit attributes");
    check(pthread_attr_setstacksize(&attrs, explicit_size) == 0, "set explicit worker stack");
    check(pthread_create(&explicit_worker, &attrs, check_worker, &explicit_size) == 0, "start explicit worker");
    check(pthread_join(explicit_worker, NULL) == 0, "join explicit worker");
    check(pthread_attr_destroy(&attrs) == 0, "destroy explicit attributes");
    /* No default-sized stack has been freed yet, so caching would reuse the larger stack. */
    check(pthread_create(&default_worker, NULL, check_nested_worker, &default_size) == 0, "start default worker");
    check(pthread_join(default_worker, NULL) == 0, "join default worker");
    return EXIT_SUCCESS;
}
