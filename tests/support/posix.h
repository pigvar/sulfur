#ifndef SULFUR_TEST_POSIX_H
#define SULFUR_TEST_POSIX_H

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <string.h>
#include <sys/stat.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef near
#undef far

#define X_OK 0
#define mkdir(path, mode) _mkdir(path)

#define WRAP_ALLOCATOR(name, parameters, arguments) \
    extern void *(*__real___imp_##name) parameters; \
    void *__wrap_##name parameters; \
    void *(*__wrap___imp_##name) parameters = __wrap_##name; \
    static inline void *__real_##name parameters { return __real___imp_##name arguments; }
#define WRAP_MALLOC WRAP_ALLOCATOR(malloc, (size_t size), (size))
#define WRAP_CALLOC WRAP_ALLOCATOR(calloc, (size_t count, size_t size), (count, size))
#define WRAP_REALLOC WRAP_ALLOCATOR(realloc, (void *data, size_t size), (data, size))

static inline int mkstemp(char *path)
{
    return _mktemp_s(path, strlen(path) + 1U) == 0 ?
        _open(path, _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE) : -1;
}

static inline char *mkdtemp(char *path)
{
    return _mktemp_s(path, strlen(path) + 1U) == 0 && _mkdir(path) == 0 ? path : NULL;
}

static inline int symlink(const char *target, const char *path)
{
    char native[1024];
    const DWORD length = GetFullPathNameA(target, sizeof(native), native, NULL);
    return length != 0U && length < sizeof(native) &&
        CreateSymbolicLinkA(path, native, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) ? 0 : -1;
}

static inline int run_binary(char *const argv[], bool clear_wayland)
{
    (void)clear_wayland;
    return (int)_spawnv(_P_WAIT, argv[0], (const char *const *)argv);
}
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define WRAP_MALLOC
#define WRAP_CALLOC
#define WRAP_REALLOC

static inline int run_binary(char *const argv[], bool clear_wayland)
{
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (clear_wayland) {
            (void)setenv("WAYLAND_DISPLAY", "/nonexistent/sulfur-wayland.sock", 1);
            (void)unsetenv("WAYLAND_SOCKET");
            (void)unsetenv("DISPLAY");
        }
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif

#ifdef _WIN32
#define EXECUTABLE ".exe"
#else
#define EXECUTABLE ""
#endif

static inline bool temporary_path(char *path, size_t capacity, const char *name)
{
    const char *directory = getenv("TEST_TMPDIR");
    const int length = snprintf(path, capacity, "%s/%s", directory != NULL ? directory : "/tmp", name);
    return length > 0 && (size_t)length < capacity;
}

#endif
