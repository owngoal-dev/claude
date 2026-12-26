#!/usr/bin/env python3
"""Exercise shim/iospaths.c URL-handler blocking and /bin/sh spawn redirection on the host."""
import os
from pathlib import Path
import subprocess
import tempfile

HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int wait_child(pid_t pid) {
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const char *work = argv[1];
    const char *fake_sh = argv[2];

    char path[1024];
    char other[1024];

    // 1. Direct mkdir on ~/Applications/Claude Code URL Handler.app and subpaths returns EACCES.
    snprintf(path, sizeof path, "%s/Applications/Claude Code URL Handler.app", work);
    errno = 0;
    assert(mkdir(path, 0755) == -1 && errno == EACCES);

    snprintf(path, sizeof path, "%s/Applications/Claude Code URL Handler.app/Contents/MacOS", work);
    errno = 0;
    assert(mkdir(path, 0755) == -1 && errno == EACCES);

    // 2. Unrelated apps under ~/Applications still work normally.
    snprintf(other, sizeof other, "%s/Applications", work);
    assert(mkdir(other, 0755) == 0);
    snprintf(other, sizeof other, "%s/Applications/Other.app", work);
    assert(mkdir(other, 0755) == 0);

    // 3. Relative mkdirat / openat / symlink / symlinkat targeting the URL Handler bundle return EACCES.
    int apps_fd = open(work, O_RDONLY | O_DIRECTORY);
    assert(apps_fd >= 0);
    errno = 0;
    assert(mkdirat(apps_fd, "Applications/Claude Code URL Handler.app", 0755) == -1 && errno == EACCES);

    snprintf(path, sizeof path, "%s/Applications/Claude Code URL Handler.app/Contents/Info.plist", work);
    errno = 0;
    assert(open(path, O_CREAT | O_WRONLY, 0644) == -1 && errno == EACCES);
    errno = 0;
    assert(openat(apps_fd, "Applications/Claude Code URL Handler.app/Contents/Info.plist", O_CREAT | O_WRONLY, 0644) == -1 && errno == EACCES);
    errno = 0;
    assert(symlink("/usr/libexec/claude/claude", path) == -1 && errno == EACCES);
    errno = 0;
    assert(symlinkat("/usr/libexec/claude/claude", apps_fd, "Applications/Claude Code URL Handler.app/Contents/MacOS/claude") == -1 && errno == EACCES);

    // Unrelated file creation still works.
    int ok_fd = openat(apps_fd, "Applications/Other.app/ok.txt", O_CREAT | O_WRONLY, 0644);
    assert(ok_fd >= 0);
    assert(write(ok_fd, "hi", 2) == 2);
    close(ok_fd);
    close(apps_fd);

    // 4. posix_spawn and posix_spawnp redirect "/bin/sh" to CLAUDE_IOS_SH when configured.
    assert(setenv("CLAUDE_IOS_SH", fake_sh, 1) == 0);
    char marker[1024];
    snprintf(marker, sizeof marker, "%s/spawned.txt", work);
    assert(setenv("TEST_MARKER", marker, 1) == 0);

    pid_t pid = 0;
    char *sh_argv[] = {"/bin/sh", "-c", "hello from statusLine", NULL};
    assert(posix_spawn(&pid, "/bin/sh", NULL, NULL, sh_argv, environ) == 0);
    assert(wait_child(pid) == 42);

    FILE *f = fopen(marker, "r");
    assert(f != NULL);
    char line[256] = {0};
    assert(fgets(line, sizeof line, f) != NULL);
    fclose(f);
    assert(strcmp(line, "FAKE_SH:-c:hello from statusLine\n") == 0);

    unlink(marker);
    assert(posix_spawnp(&pid, "/bin/sh", NULL, NULL, sh_argv, environ) == 0);
    assert(wait_child(pid) == 42);
    assert(access(marker, F_OK) == 0);

    // 5. execve redirects "/bin/sh" to CLAUDE_IOS_SH as well.
    unlink(marker);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        execve("/bin/sh", sh_argv, environ);
        _exit(127);
    }
    assert(wait_child(child) == 42);
    assert(access(marker, F_OK) == 0);

    // 6. Non-/bin/sh paths are not redirected.
    char *true_argv[] = {"/usr/bin/true", NULL};
    assert(posix_spawn(&pid, "/usr/bin/true", NULL, NULL, true_argv, environ) == 0);
    assert(wait_child(pid) == 0);

    puts("iospaths-ok");
    return 0;
}
"""

root = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory(prefix="claude-iospaths-test-") as temporary:
    work = Path(temporary)
    dylib = work / "libiospaths.dylib"
    harness_src = work / "harness.c"
    harness_bin = work / "harness"
    harness_src.write_text(HARNESS_C)

    subprocess.run(
        [
            "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-dynamiclib", str(root / "shim/iospaths.c"),
            "-Wl,-install_name,@rpath/libiospaths.dylib",
            "-o", str(dylib),
        ],
        check=True,
    )
    subprocess.run(
        [
            "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            str(harness_src), str(dylib),
            "-Wl,-rpath," + str(work),
            "-o", str(harness_bin),
        ],
        check=True,
    )

    fake_sh = work / "fake-sh"
    fake_sh.write_text('#!/bin/sh\nprintf "FAKE_SH:%s:%s\\n" "$1" "$2" > "$TEST_MARKER"\nexit 42\n')
    fake_sh.chmod(0o755)

    test_home = work / "home"
    test_home.mkdir()
    result = subprocess.run([str(harness_bin), str(test_home), str(fake_sh)], capture_output=True, text=True)
    assert result.returncode == 0 and result.stdout.strip() == "iospaths-ok", (result.returncode, result.stdout, result.stderr)
    assert not (test_home / "Applications" / "Claude Code URL Handler.app").exists()

print("claude: iospaths shim tests passed (host simulation)")
