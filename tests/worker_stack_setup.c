#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Linked into native Debug test programs and the applications they launch. */
static void __attribute__((constructor)) configure_test_worker_stack(void)
{
    pthread_attr_t defaults;
    size_t guard;
    int error;

    if (getenv("LIBMDF_TEST_WORKER_STACK") == NULL) return;
    error = pthread_getattr_default_np(&defaults);
    if (error == 0) {
        error = pthread_attr_getguardsize(&defaults, &guard);
        if (error == 0 && guard == 0) error = pthread_attr_setguardsize(&defaults, 1);
        if (error == 0) error = pthread_attr_setstacksize(&defaults, 128u * 1024u);
        if (error == 0) error = pthread_setattr_default_np(&defaults);
        pthread_attr_destroy(&defaults);
    }
    if (error != 0) {
        fprintf(stderr, "Unable to set the glibc test worker stack: %s\n", strerror(error));
        exit(EXIT_FAILURE);
    }
}
