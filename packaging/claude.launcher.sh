#!@PREFIX@/bin/sh

case "${1:-}" in
install | update | upgrade)
    echo "claude is package-managed on iOS; update it with your jailbreak package manager" >&2
    exit 1
    ;;
esac
DISABLE_AUTOUPDATER=1
export DISABLE_AUTOUPDATER

# Bun AOT code outside __TEXT only executes after s.dylib's constructor has
# remapped it (shim/execseg.c). Dopamine/RootHide run injected tweak
# constructors before that; a tweak that hooks or allocates then reaches
# Bun's interposed allocator, which calls into a not-yet-remapped __TEXT.N
# page and dies with SIGBUS. Skip tweak injection for this process only:
# shim/tweaks.c removes the variable again so subprocesses keep their tweaks.
if [ -z "${DISABLE_TWEAKS+set}" ]; then
    DISABLE_TWEAKS=1
    CLAUDE_IOS_RESTORE_TWEAKS=1
    export DISABLE_TWEAKS CLAUDE_IOS_RESTORE_TWEAKS
fi

# The payload uses libSystem directly. Export physical bootstrap paths so
# subprocess lookup and TLS work outside the parent's RootHide filesystem view.
_og_prefix="@PREFIX@"
if [ -z "$_og_prefix" ]; then
    _og_prefix="$(jbroot /)" || {
        echo "claude: cannot resolve RootHide bootstrap with jbroot" >&2
        exit 127
    }
    case "$_og_prefix" in
        /*) ;;
        *) echo "claude: jbroot returned an invalid path" >&2; exit 127 ;;
    esac
    _og_prefix=${_og_prefix%/}
fi

# Credentials belong to this bootstrap, never the macOS keychain. The package
# provides a sticky parent; each invoking user owns a private child directory.
_og_uid="$(id -u)" || exit 1
case "$_og_uid" in ''|*[!0-9]*) echo "claude: invalid user id" >&2; exit 1 ;; esac
CLAUDE_SECURESTORAGE_CONFIG_DIR="$_og_prefix/var/lib/claude/$_og_uid"
if [ -L "$CLAUDE_SECURESTORAGE_CONFIG_DIR" ]; then
    echo "claude: credential directory must not be a symlink" >&2
    exit 1
fi
if [ ! -d "$CLAUDE_SECURESTORAGE_CONFIG_DIR" ]; then
    mkdir -m 700 "$CLAUDE_SECURESTORAGE_CONFIG_DIR" || exit 1
fi
if [ ! -O "$CLAUDE_SECURESTORAGE_CONFIG_DIR" ]; then
    echo "claude: credential directory belongs to another user" >&2
    exit 1
fi
chmod 700 "$CLAUDE_SECURESTORAGE_CONFIG_DIR" || exit 1
export CLAUDE_SECURESTORAGE_CONFIG_DIR

CLAUDE_IOS_SH="$_og_prefix/bin/sh"
export CLAUDE_IOS_SH

if [ -n "${HOME:-}" ] && [ -x "$_og_prefix/usr/libexec/claude/cleanup-url-handler.sh" ]; then
    "$_og_prefix/usr/libexec/claude/cleanup-url-handler.sh" "$HOME" 2>/dev/null || true
fi

PATH="$_og_prefix/usr/local/bin:$_og_prefix/usr/bin:$_og_prefix/bin:$_og_prefix/usr/sbin:$_og_prefix/sbin${PATH:+:$PATH}:$_og_prefix/usr/libexec/claude/bin"

# Only translate bootstrap shell paths; a physical or custom SHELL stays intact.
case "${SHELL:-}" in
    /bin/*|/usr/bin/*) SHELL="$_og_prefix$SHELL" ;;
esac
if [ -z "${SHELL:-}" ]; then
    for _og_shell in /bin/zsh /usr/bin/zsh /bin/bash /usr/bin/bash /bin/sh /usr/bin/sh; do
        if [ -x "@PREFIX@$_og_shell" ]; then
            SHELL="$_og_prefix$_og_shell"
            break
        fi
    done
fi
export PATH SHELL

# Preserve explicit user CA settings. Test in the shell's view, then pass the
# physical path to the payload (which cannot open RootHide's virtual /etc).
if [ -z "${SSL_CERT_FILE:-}" ]; then
    for _og_ca in /etc/ssl/cert.pem /etc/ssl/certs/ca-certificates.crt; do
        if [ -r "@PREFIX@$_og_ca" ]; then
            SSL_CERT_FILE="$_og_prefix$_og_ca"
            export SSL_CERT_FILE
            break
        fi
    done
fi
if [ -z "${BROWSER:-}" ] && [ -x "@PREFIX@/usr/bin/uiopen" ]; then
    BROWSER="$_og_prefix/usr/bin/uiopen"
    export BROWSER
fi
unset _og_prefix _og_shell _og_ca _og_uid

exec @PREFIX@/usr/libexec/claude/claude "$@"
