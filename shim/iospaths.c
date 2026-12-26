#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Generic iOS runtime path shims:
// 1. Block creation of the macOS-only "~/Applications/Claude Code URL Handler.app"
//    bundle (returns EACCES so Claude Code cleanly skips deep-link registration).
// 2. Redirect hardcoded "/bin/sh" spawns/execs (used by statusLine and hooks) to
//    the physical bootstrap shell exported by launcher.sh ($CLAUDE_IOS_SH).

static const char URL_HANDLER_SUFFIX[] = "/Applications/Claude Code URL Handler.app";
static const char URL_HANDLER_NAME[] = "Claude Code URL Handler.app";

static int (*real_mkdir)(const char *, mode_t);
static int (*real_mkdirat)(int, const char *, mode_t);
static int (*real_open)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static int (*real_symlink)(const char *, const char *);
static int (*real_symlinkat)(const char *, int, const char *);
static int (*real_posix_spawn)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                               const posix_spawnattr_t *, char *const[], char *const[]);
static int (*real_posix_spawnp)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                                const posix_spawnattr_t *, char *const[], char *const[]);
static int (*real_execv)(const char *, char *const[]);
static int (*real_execve)(const char *, char *const[], char *const[]);
static int (*real_execvp)(const char *, char *const[]);
static pthread_once_t resolved = PTHREAD_ONCE_INIT;

static void resolve_symbols(void) {
    real_mkdir = dlsym(RTLD_NEXT, "mkdir");
    real_mkdirat = dlsym(RTLD_NEXT, "mkdirat");
    real_open = dlsym(RTLD_NEXT, "open");
    real_openat = dlsym(RTLD_NEXT, "openat");
    real_symlink = dlsym(RTLD_NEXT, "symlink");
    real_symlinkat = dlsym(RTLD_NEXT, "symlinkat");
    real_posix_spawn = dlsym(RTLD_NEXT, "posix_spawn");
    real_posix_spawnp = dlsym(RTLD_NEXT, "posix_spawnp");
    real_execv = dlsym(RTLD_NEXT, "execv");
    real_execve = dlsym(RTLD_NEXT, "execve");
    real_execvp = dlsym(RTLD_NEXT, "execvp");
}

static int path_matches_url_handler(const char *path) {
    if (!path)
        return 0;
    size_t suffix_len = sizeof(URL_HANDLER_SUFFIX) - 1;
    const char *match = strstr(path, URL_HANDLER_SUFFIX);
    while (match) {
        char next = match[suffix_len];
        if (next == '\0' || next == '/')
            return 1;
        match = strstr(match + 1, URL_HANDLER_SUFFIX);
    }
    return 0;
}

static int is_url_handler_target(int dirfd, const char *path) {
    if (!path || !*path)
        return 0;
    if (path_matches_url_handler(path))
        return 1;
    if (path[0] == '/')
        return 0;

    char base[PATH_MAX];
    if (dirfd == AT_FDCWD) {
        if (!strstr(path, URL_HANDLER_NAME) && !strstr(path, "Applications"))
            return 0;
        if (!getcwd(base, sizeof base))
            return 0;
    } else {
        if (fcntl(dirfd, F_GETPATH, base) != 0)
            return 0;
    }

    char combined[PATH_MAX * 2];
    size_t base_len = strlen(base);
    size_t path_len = strlen(path);
    if (base_len + 1 + path_len + 1 > sizeof combined)
        return 0;
    memcpy(combined, base, base_len);
    combined[base_len] = '/';
    memcpy(combined + base_len + 1, path, path_len + 1);
    return path_matches_url_handler(combined);
}

static const char *resolve_sh_path(const char *path) {
    if (!path || strcmp(path, "/bin/sh") != 0)
        return path;
    const char *configured = getenv("CLAUDE_IOS_SH");
    if (configured && configured[0] == '/' && access(configured, X_OK) == 0)
        return configured;
    if (access("/bin/sh", X_OK) != 0 && access("/var/jb/bin/sh", X_OK) == 0)
        return "/var/jb/bin/sh";
    return path;
}

int mkdir(const char *path, mode_t mode) {
    pthread_once(&resolved, resolve_symbols);
    if (is_url_handler_target(AT_FDCWD, path)) {
        errno = EACCES;
        return -1;
    }
    if (!real_mkdir) {
        errno = ENOSYS;
        return -1;
    }
    return real_mkdir(path, mode);
}

int mkdirat(int dirfd, const char *path, mode_t mode) {
    pthread_once(&resolved, resolve_symbols);
    if (is_url_handler_target(dirfd, path)) {
        errno = EACCES;
        return -1;
    }
    if (!real_mkdirat) {
        errno = ENOSYS;
        return -1;
    }
    return real_mkdirat(dirfd, path, mode);
}

int open(const char *path, int oflag, ...) {
    pthread_once(&resolved, resolve_symbols);
    mode_t mode = 0;
    if (oflag & O_CREAT) {
        va_list args;
        va_start(args, oflag);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    if ((oflag & (O_CREAT | O_WRONLY | O_RDWR | O_TRUNC)) &&
        is_url_handler_target(AT_FDCWD, path)) {
        errno = EACCES;
        return -1;
    }
    if (!real_open) {
        errno = ENOSYS;
        return -1;
    }
    if (oflag & O_CREAT)
        return real_open(path, oflag, mode);
    return real_open(path, oflag);
}

int openat(int dirfd, const char *path, int oflag, ...) {
    pthread_once(&resolved, resolve_symbols);
    mode_t mode = 0;
    if (oflag & O_CREAT) {
        va_list args;
        va_start(args, oflag);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }
    if ((oflag & (O_CREAT | O_WRONLY | O_RDWR | O_TRUNC)) &&
        is_url_handler_target(dirfd, path)) {
        errno = EACCES;
        return -1;
    }
    if (!real_openat) {
        errno = ENOSYS;
        return -1;
    }
    if (oflag & O_CREAT)
        return real_openat(dirfd, path, oflag, mode);
    return real_openat(dirfd, path, oflag);
}

int symlink(const char *target, const char *linkpath) {
    pthread_once(&resolved, resolve_symbols);
    if (is_url_handler_target(AT_FDCWD, linkpath)) {
        errno = EACCES;
        return -1;
    }
    if (!real_symlink) {
        errno = ENOSYS;
        return -1;
    }
    return real_symlink(target, linkpath);
}

int symlinkat(const char *target, int dirfd, const char *linkpath) {
    pthread_once(&resolved, resolve_symbols);
    if (is_url_handler_target(dirfd, linkpath)) {
        errno = EACCES;
        return -1;
    }
    if (!real_symlinkat) {
        errno = ENOSYS;
        return -1;
    }
    return real_symlinkat(target, dirfd, linkpath);
}

int posix_spawn(pid_t *restrict pid, const char *restrict path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *restrict attrp,
                char *const argv[restrict], char *const envp[restrict]) {
    pthread_once(&resolved, resolve_symbols);
    if (!real_posix_spawn)
        return ENOSYS;
    return real_posix_spawn(pid, resolve_sh_path(path), file_actions, attrp, argv, envp);
}

int posix_spawnp(pid_t *restrict pid, const char *restrict file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *restrict attrp,
                 char *const argv[restrict], char *const envp[restrict]) {
    pthread_once(&resolved, resolve_symbols);
    if (!real_posix_spawnp)
        return ENOSYS;
    return real_posix_spawnp(pid, resolve_sh_path(file), file_actions, attrp, argv, envp);
}

int execv(const char *path, char *const argv[]) {
    pthread_once(&resolved, resolve_symbols);
    if (!real_execv) {
        errno = ENOSYS;
        return -1;
    }
    return real_execv(resolve_sh_path(path), argv);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    pthread_once(&resolved, resolve_symbols);
    if (!real_execve) {
        errno = ENOSYS;
        return -1;
    }
    return real_execve(resolve_sh_path(path), argv, envp);
}

int execvp(const char *file, char *const argv[]) {
    pthread_once(&resolved, resolve_symbols);
    if (!real_execvp) {
        errno = ENOSYS;
        return -1;
    }
    return real_execvp(resolve_sh_path(file), argv);
}
