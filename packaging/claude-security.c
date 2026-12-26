// Minimal file-backed `security` CLI shim for iOS.
// Stores generic-password items under $CLAUDE_SECURESTORAGE_CONFIG_DIR/.keychain
// with mode 0700/0600, O_NOFOLLOW, and atomic writes so Claude Code's Darwin
// credential, API-key, and device-key flows work without macOS Keychain.

#include <CommonCrypto/CommonDigest.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    EXIT_OK = 0,
    EXIT_ITEM_NOT_FOUND = 44,
    EXIT_DUPLICATE_ITEM = 45,
    EXIT_NO_KEYCHAIN = 50,
    EXIT_BAD_USAGE = 2,
};

static int resolve_store_dir(char *out, size_t out_size, int create) {
    const char *base = getenv("CLAUDE_SECURESTORAGE_CONFIG_DIR");
    if (!base || base[0] != '/')
        return -1;
    struct stat st;
    if (lstat(base, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return -1;
    int written = snprintf(out, out_size, "%s/.keychain", base);
    if (written < 0 || (size_t)written >= out_size)
        return -1;
    if (lstat(out, &st) == 0) {
        if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid())
            return -1;
        return 0;
    }
    if (!create || errno != ENOENT)
        return -1;
    if (mkdir(out, 0700) != 0 && errno != EEXIST)
        return -1;
    if (lstat(out, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return -1;
    (void)chmod(out, 0700);
    return 0;
}

static int item_path(const char *store_dir, const char *service, const char *account,
                     char *out, size_t out_size) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const char *svc = service ? service : "";
    const char *acct = account ? account : "";
    CC_SHA256_Update(&ctx, svc, (CC_LONG)strlen(svc));
    CC_SHA256_Update(&ctx, "\0", 1);
    CC_SHA256_Update(&ctx, acct, (CC_LONG)strlen(acct));
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);

    static const char hex[] = "0123456789abcdef";
    char name[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        name[i * 2] = hex[digest[i] >> 4];
        name[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    name[sizeof name - 1] = '\0';
    int written = snprintf(out, out_size, "%s/%s", store_dir, name);
    return (written > 0 && (size_t)written < out_size) ? 0 : -1;
}

static int hex_nibble(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static unsigned char *decode_hex(const char *input, size_t *out_len) {
    size_t len = strlen(input);
    if (len % 2 != 0)
        return NULL;
    size_t bytes = len / 2;
    unsigned char *buf = malloc(bytes ? bytes : 1);
    if (!buf)
        return NULL;
    for (size_t i = 0; i < bytes; i++) {
        int hi = hex_nibble((unsigned char)input[i * 2]);
        int lo = hex_nibble((unsigned char)input[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            free(buf);
            return NULL;
        }
        buf[i] = (unsigned char)((hi << 4) | lo);
    }
    *out_len = bytes;
    return buf;
}

static int write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int cmd_find(int argc, char **argv) {
    const char *account = NULL;
    const char *service = NULL;
    int print_password = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0 && i + 1 < argc) account = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) service = argv[++i];
        else if (strcmp(argv[i], "-w") == 0) print_password = 1;
        else if (strcmp(argv[i], "-g") == 0) print_password = 1;
    }
    if (!service)
        return EXIT_BAD_USAGE;

    char store_dir[PATH_MAX];
    if (resolve_store_dir(store_dir, sizeof store_dir, 0) != 0)
        return EXIT_ITEM_NOT_FOUND;

    char path[PATH_MAX];
    if (item_path(store_dir, service, account, path, sizeof path) != 0)
        return EXIT_NO_KEYCHAIN;

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? EXIT_ITEM_NOT_FOUND : EXIT_NO_KEYCHAIN;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return EXIT_NO_KEYCHAIN;
    }

    if (!print_password) {
        struct tm utc;
        gmtime_r(&st.st_mtimespec.tv_sec, &utc);
        char stamp[32];
        strftime(stamp, sizeof stamp, "%Y%m%d%H%M%S", &utc);
        printf("keychain: \"%s\"\n", store_dir);
        printf("    \"mdat\"<timedate>=0x0000000000000000  \"%sZ\\000\"\n", stamp);
        fflush(stdout);
        close(fd);
        return EXIT_OK;
    }

    unsigned char buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
            close(fd);
            return EXIT_NO_KEYCHAIN;
        }
    }
    close(fd);
    if (n < 0)
        return EXIT_NO_KEYCHAIN;
    putchar('\n');
    fflush(stdout);
    return EXIT_OK;
}

static int cmd_add(int argc, char **argv) {
    const char *account = NULL;
    const char *service = NULL;
    const char *password = NULL;
    const char *hex_password = NULL;
    int update = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-U") == 0) update = 1;
        else if (strcmp(argv[i], "-a") == 0 && i + 1 < argc) account = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) service = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) password = argv[++i];
        else if (strcmp(argv[i], "-X") == 0 && i + 1 < argc) hex_password = argv[++i];
    }
    if (!service || (!password && !hex_password))
        return EXIT_BAD_USAGE;

    char store_dir[PATH_MAX];
    if (resolve_store_dir(store_dir, sizeof store_dir, 1) != 0)
        return EXIT_NO_KEYCHAIN;

    char path[PATH_MAX];
    if (item_path(store_dir, service, account, path, sizeof path) != 0)
        return EXIT_NO_KEYCHAIN;

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (S_ISLNK(st.st_mode))
            return EXIT_NO_KEYCHAIN;
        if (!update)
            return EXIT_DUPLICATE_ITEM;
    } else if (errno != ENOENT) {
        return EXIT_NO_KEYCHAIN;
    }

    unsigned char *decoded = NULL;
    const unsigned char *data = NULL;
    size_t data_len = 0;
    if (hex_password) {
        decoded = decode_hex(hex_password, &data_len);
        if (!decoded)
            return EXIT_BAD_USAGE;
        data = decoded;
    } else {
        data = (const unsigned char *)password;
        data_len = strlen(password);
    }

    char tmp[PATH_MAX];
    int fd = -1;
    for (unsigned attempt = 0; attempt < 32; attempt++) {
        int written = snprintf(tmp, sizeof tmp, "%s/.tmp-%ld-%u",
                               store_dir, (long)getpid(), attempt);
        if (written < 0 || (size_t)written >= sizeof tmp) {
            free(decoded);
            return EXIT_NO_KEYCHAIN;
        }
        fd = open(tmp, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0)
            break;
        if (errno != EEXIST) {
            free(decoded);
            return EXIT_NO_KEYCHAIN;
        }
    }
    if (fd < 0) {
        free(decoded);
        return EXIT_NO_KEYCHAIN;
    }

    int failed = (data_len > 0 && write_all(fd, data, data_len) != 0) ||
                 fchmod(fd, 0600) != 0 || close(fd) != 0;
    free(decoded);
    if (failed || rename(tmp, path) != 0) {
        unlink(tmp);
        return EXIT_NO_KEYCHAIN;
    }
    return EXIT_OK;
}

static int cmd_delete(int argc, char **argv) {
    const char *account = NULL;
    const char *service = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0 && i + 1 < argc) account = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) service = argv[++i];
    }
    if (!service)
        return EXIT_BAD_USAGE;

    char store_dir[PATH_MAX];
    if (resolve_store_dir(store_dir, sizeof store_dir, 0) != 0)
        return EXIT_ITEM_NOT_FOUND;

    char path[PATH_MAX];
    if (item_path(store_dir, service, account, path, sizeof path) != 0)
        return EXIT_NO_KEYCHAIN;

    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? EXIT_ITEM_NOT_FOUND : EXIT_NO_KEYCHAIN;
    if (S_ISLNK(st.st_mode))
        return EXIT_NO_KEYCHAIN;
    if (unlink(path) != 0)
        return errno == ENOENT ? EXIT_ITEM_NOT_FOUND : EXIT_NO_KEYCHAIN;
    return EXIT_OK;
}

static int cmd_show_info(void) {
    char store_dir[PATH_MAX];
    if (resolve_store_dir(store_dir, sizeof store_dir, 1) != 0)
        return EXIT_NO_KEYCHAIN;
    printf("Keychain \"%s\" no-timeout\n", store_dir);
    fflush(stdout);
    return EXIT_OK;
}

static int dispatch(int argc, char **argv) {
    if (argc < 1)
        return EXIT_OK;
    if (strcmp(argv[0], "find-generic-password") == 0)
        return cmd_find(argc, argv);
    if (strcmp(argv[0], "add-generic-password") == 0)
        return cmd_add(argc, argv);
    if (strcmp(argv[0], "delete-generic-password") == 0)
        return cmd_delete(argc, argv);
    if (strcmp(argv[0], "show-keychain-info") == 0)
        return cmd_show_info();
    return EXIT_BAD_USAGE;
}

static int parse_and_run_line(char *line) {
    char *argv[64];
    int argc = 0;
    char *p = line;
    while (*p) {
        while (*p && isspace((unsigned char)*p))
            p++;
        if (!*p || *p == '#')
            break;
        if (argc >= (int)(sizeof argv / sizeof argv[0]))
            return EXIT_BAD_USAGE;
        char *dst = p;
        argv[argc++] = dst;
        while (*p && !isspace((unsigned char)*p)) {
            if (*p == '"' || *p == '\'') {
                char quote = *p++;
                while (*p && *p != quote) {
                    if (quote == '"' && *p == '\\' && p[1])
                        p++;
                    *dst++ = *p++;
                }
                if (*p == quote)
                    p++;
            } else {
                if (*p == '\\' && p[1])
                    p++;
                *dst++ = *p++;
            }
        }
        if (*p)
            p++;
        *dst = '\0';
    }
    if (argc == 0)
        return EXIT_OK;
    return dispatch(argc, argv);
}

static int run_interactive(void) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    int status = EXIT_OK;
    while ((len = getline(&line, &cap, stdin)) >= 0) {
        if (len > 0 && line[len - 1] == '\n')
            line[len - 1] = '\0';
        int rc = parse_and_run_line(line);
        if (rc != EXIT_OK)
            status = rc;
    }
    free(line);
    return status;
}

int main(int argc, char **argv) {
    if (argc < 2)
        return EXIT_BAD_USAGE;
    if (strcmp(argv[1], "-i") == 0)
        return run_interactive();
    return dispatch(argc - 1, argv + 1);
}
