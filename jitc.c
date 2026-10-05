/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * jitc.c
 */

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dlfcn.h>
#include "system.h"
#include "jitc.h"

/**
 * Needs:
 *   fork()
 *   execv()
 *   waitpid()
 *   WIFEXITED()
 *   WEXITSTATUS()
 *   dlopen()
 *   dlclose()
 *   dlsym()
 */

/* research the above Needed API and design accordingly */

struct jitc {
	void *handle; /* handle returned by dlopen() */
};

int
jitc_compile(const char *input, const char *output)
{
    char *arguments[7];
    pid_t child_pid;
    pid_t wait_result;
    int status;
    int compiler_exit_code;

    /* Arguments for: gcc -shared -fpic -o output input */
    arguments[0] = "gcc";
    arguments[1] = "-shared";
    arguments[2] = "-fpic";
    arguments[3] = "-o";
    arguments[4] = (char *)output;
    arguments[5] = (char *)input;
    arguments[6] = NULL;

    child_pid = fork();

    if (child_pid < 0) {
        TRACE("fork()");
        return -1;
    }

    if (child_pid == 0) {
        /* Child process: become GCC. */
        execv("/usr/bin/gcc", arguments);

        /* Reached only if starting GCC failed. */
        TRACE("execv()");
        exit(-1);
    }

    /* Parent process: wait for GCC. */
    wait_result = waitpid(child_pid, &status, 0);

    if (wait_result < 0) {
        TRACE("waitpid()");
        return -1;
    }

    if (WIFEXITED(status) == 0) {
        TRACE("gcc did not exit normally");
        return -1;
    }

    compiler_exit_code = WEXITSTATUS(status);

    if (compiler_exit_code != 0) {
        TRACE("gcc failed");
        return -1;
    }

    return 0;
}

struct jitc *
jitc_open(const char *pathname)
{
	struct jitc *jitc;

    jitc = malloc(sizeof(struct jitc));
		/* malloc allocates enough memory for one struct jitc, returns address, store in jitc */
    if (jitc == NULL) {
        TRACE("out of memory");
        return NULL;
    }

    jitc->handle = dlopen(pathname, RTLD_NOW);

    if (jitc->handle == NULL) {
        TRACE(dlerror());
        free(jitc);
        return NULL;
    }

    return jitc;
}

void
jitc_close(struct jitc *jitc)
{
    if (jitc != NULL) {
        dlclose(jitc->handle);
        free(jitc);
    }
}

long
jitc_lookup(struct jitc *jitc, const char *symbol)
{
    void *addr;

    addr = dlsym(jitc->handle, symbol);

    if (addr == NULL) {
        TRACE(dlerror());
        return 0;
    }

    return (long)addr;
}
