#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

int ftruncate(int fd, off_t length) {
    // The pin's transparent parent uses a one-pixel shared buffer.
    const char *trigger = getenv("SHOTLINE_TEST_FAIL_PIN");
    if (length == 4 && trigger && unlink(trigger) == 0) {
        errno = ENOSPC;
        return -1;
    }
    int (*real_ftruncate)(int, off_t);
    *(void **)(&real_ftruncate) = dlsym(RTLD_NEXT, "ftruncate");
    return real_ftruncate(fd, length);
}
