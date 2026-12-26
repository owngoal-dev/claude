#!@PREFIX@/bin/sh
# Safely remove the macOS-only "~/Applications/Claude Code URL Handler.app"
# bundle created by earlier Claude Code runs on iOS. Never follows symlinks,
# never removes unrelated bundles or files, and never deletes ~/Applications.

for _home in "$@"; do
    case "$_home" in
        /*) ;;
        *) continue ;;
    esac
    _home="${_home%/}"
    [ -n "$_home" ] || continue

    _apps="$_home/Applications"
    _bundle="$_apps/Claude Code URL Handler.app"
    _contents="$_bundle/Contents"
    _macos="$_contents/MacOS"
    _link="$_macos/claude"
    _plist="$_contents/Info.plist"

    [ ! -L "$_apps" ] && [ -d "$_apps" ] || continue
    [ ! -L "$_bundle" ] && [ -d "$_bundle" ] || continue
    [ ! -L "$_contents" ] && [ -d "$_contents" ] || continue
    [ ! -L "$_macos" ] && [ -d "$_macos" ] || continue
    [ -L "$_link" ] || continue
    [ ! -L "$_plist" ] && [ -f "$_plist" ] || continue

    _target="$(readlink "$_link" 2>/dev/null)" || continue
    case "$_target" in
        /*) ;;
        *) continue ;;
    esac
    case "$_target" in
        */../*|*/..|../*|..) continue ;;
        /usr/libexec/claude/claude|/*/usr/libexec/claude/claude|/usr/bin/claude|/*/usr/bin/claude) ;;
        *) continue ;;
    esac

    grep -Fq '<string>com.anthropic.claude-code-url-handler</string>' "$_plist" 2>/dev/null || continue

    rm -f "$_link" "$_plist" 2>/dev/null || continue
    rmdir "$_macos" "$_contents" "$_bundle" 2>/dev/null || true
done
exit 0
