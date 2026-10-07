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
    char *arguments[9];
    int idx;
    pid_t child_pid;
    pid_t wait_result;
    int status;
    int compiler_exit_code;

    /* Arguments for: gcc -shared -fpic -o output input
     *
     * The generated module calls sigmoid(), which is defined back in the
     * main program, not in this module. That leaves an undefined symbol
     * at link time, which is expected: it gets resolved against the
     * main program's symbol table when the module is dlopen()'d. On
     * macOS the linker refuses undefined symbols unless told otherwise;
     * on Linux, undefined symbols in a shared object are allowed by
     * default, so no extra flag is needed there.
     */
    idx = 0;
    arguments[idx++] = "gcc";
    arguments[idx++] = "-shared";
    arguments[idx++] = "-fpic";
#ifdef __APPLE__
    arguments[idx++] = "-undefined";
    arguments[idx++] = "dynamic_lookup";
#endif
    arguments[idx++] = "-o";
    arguments[idx++] = (char *)output;
    arguments[idx++] = (char *)input;
    arguments[idx++] = NULL;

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
