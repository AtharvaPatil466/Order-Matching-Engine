/* A disk that stops answering: loaded into OrderEngine by the chaos suite
 * (LD_PRELOAD, DYLD_INSERT_LIBRARIES), it holds every sync for as long as the
 * file named by CHAOS_DISK_STALL exists, then lets it through. The engine is not
 * changed and cannot tell. io_uring's syncs are held where they are submitted. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>

extern "C" {

static void hold(void) {
    const int saved = errno;
    const char* file = getenv("CHAOS_DISK_STALL");
    while (file && access(file, F_OK) == 0) usleep(2000);
    errno = saved;
}

#ifdef __APPLE__
static int slow_fsync(int fd) {
    hold();
    return fsync(fd);
}
static int slow_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (cmd == F_FULLFSYNC) hold();
    return fcntl(fd, cmd, arg);
}
__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void* mine;
    const void* theirs;
} kInterpose[] = {{reinterpret_cast<const void*>(slow_fsync), reinterpret_cast<const void*>(fsync)},
                  {reinterpret_cast<const void*>(slow_fcntl), reinterpret_cast<const void*>(fcntl)}};
#else
static int next(const char* name, int fd) {
    int (*real)(int) = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, name));
    hold();
    return real(fd);
}
int fsync(int fd) { return next("fsync", fd); }
int fdatasync(int fd) { return next("fdatasync", fd); }
struct io_uring;
int io_uring_submit(struct io_uring* ring) {
    int (*real)(struct io_uring*) =
        reinterpret_cast<int (*)(struct io_uring*)>(dlsym(RTLD_NEXT, "io_uring_submit"));
    hold();
    if (!real) return -ENOSYS;
    return real(ring);
}
#endif

}
