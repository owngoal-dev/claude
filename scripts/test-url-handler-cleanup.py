#!/usr/bin/env python3
"""Exercise cleanup-url-handler.sh and postinst safety boundaries on the host."""
import os
from pathlib import Path
import subprocess
import tempfile

VALID_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key>
  <string>com.anthropic.claude-code-url-handler</string>
  <key>LSBackgroundOnly</key>
  <true/>
</dict>
</plist>
"""


def make_bundle(home, target, plist_text=VALID_PLIST, link_is_file=False, extra_file=False):
    bundle = home / "Applications" / "Claude Code URL Handler.app"
    macos = bundle / "Contents" / "MacOS"
    macos.mkdir(parents=True, exist_ok=True)
    link = macos / "claude"
    if link_is_file:
        link.write_text("#!/bin/sh\n")
    else:
        link.symlink_to(target)
    if plist_text is not None:
        (bundle / "Contents" / "Info.plist").write_text(plist_text)
    if extra_file:
        (bundle / "Contents" / "user-note.txt").write_text("keep me\n")
    return bundle


root = Path(__file__).resolve().parent.parent
template = (root / "packaging/cleanup-url-handler.sh").read_text()
postinst_template = (root / "packaging/DEBIAN/postinst").read_text()

with tempfile.TemporaryDirectory(prefix="claude-url-cleanup-") as temporary:
    work = Path(temporary)
    script = work / "cleanup-url-handler.sh"
    script.write_text(template.replace("@PREFIX@", ""))
    script.chmod(0o755)
    subprocess.run(["/bin/sh", "-n", str(script)], check=True)

    for prefix in ("", "/var/jb"):
        rendered_postinst = work / f"postinst-{len(prefix)}"
        rendered_postinst.write_text(postinst_template.replace("@PREFIX@", prefix))
        subprocess.run(["/bin/sh", "-n", str(rendered_postinst)], check=True)
        assert "@PREFIX@" not in rendered_postinst.read_text()

    cases = 0

    # 1. Valid targets across rootless, RootHide, vroot, and entrypoint paths are removed.
    for idx, target in enumerate([
        "/var/jb/usr/libexec/claude/claude",
        "/private/var/containers/Bundle/Application/.jbroot-000114514191980C/usr/libexec/claude/claude",
        "/var/containers/Bundle/Application/.jbroot-ABCD/usr/libexec/claude/claude",
        "/usr/libexec/claude/claude",
        "/var/jb/usr/bin/claude",
        "/usr/bin/claude",
    ]):
        home = work / f"valid-{idx}"
        bundle = make_bundle(home, target)
        sibling = home / "Applications" / "KeepMe.app"
        sibling.mkdir(parents=True)
        (sibling / "marker").write_text("ok")
        result = subprocess.run([str(script), str(home)], check=True, capture_output=True, text=True)
        assert result.returncode == 0
        assert not bundle.exists(), f"bundle should be removed for {target}"
        assert (home / "Applications").is_dir(), "~/Applications itself must stay"
        assert (sibling / "marker").read_text() == "ok", "sibling app must not be touched"
        cases += 1

    # 2. Reject wrong symlink targets, non-symlink binaries, traversal targets, and wrong/missing Info.plist.
    for idx, kwargs in enumerate([
        {"target": "/usr/bin/true"},
        {"target": "/var/jb/usr/libexec/claude/../../bin/evil"},
        {"target": "relative/usr/libexec/claude/claude"},
        {"target": "/usr/libexec/claude/claude", "link_is_file": True},
        {"target": "/usr/libexec/claude/claude", "plist_text": None},
        {"target": "/usr/libexec/claude/claude", "plist_text": "<plist><string>com.other.app</string></plist>"},
    ]):
        home = work / f"reject-{idx}"
        bundle = make_bundle(home, **kwargs)
        subprocess.run([str(script), str(home)], check=True)
        assert bundle.exists(), f"non-matching bundle {idx} must NOT be deleted"
        cases += 1

    # 3. Extra user files inside the bundle must never be deleted (no rm -rf).
    home_extra = work / "extra-file"
    bundle_extra = make_bundle(home_extra, "/var/jb/usr/libexec/claude/claude", extra_file=True)
    subprocess.run([str(script), str(home_extra)], check=True)
    assert (bundle_extra / "Contents" / "user-note.txt").read_text() == "keep me\n"
    cases += 1

    # 4. Symlink escape attempts on ~/Applications, bundle, Contents, MacOS, or Info.plist must be refused.
    victim = work / "victim"
    victim.mkdir()
    (victim / "secret").write_text("intact")

    # 4a. ~/Applications is a symlink
    h_apps = work / "sym-apps"
    h_apps.mkdir()
    (h_apps / "Applications").symlink_to(victim)
    subprocess.run([str(script), str(h_apps)], check=True)
    assert (victim / "secret").read_text() == "intact"
    cases += 1

    # 4b. Bundle itself is a symlink
    h_bundle = work / "sym-bundle"
    (h_bundle / "Applications").mkdir(parents=True)
    real_bundle = make_bundle(work / "real-target", "/var/jb/usr/libexec/claude/claude")
    (h_bundle / "Applications" / "Claude Code URL Handler.app").symlink_to(real_bundle)
    subprocess.run([str(script), str(h_bundle)], check=True)
    assert real_bundle.exists(), "must not follow symlinked bundle"
    cases += 1

    # 4c. Info.plist is a symlink
    h_plist = work / "sym-plist"
    bundle_plist = make_bundle(h_plist, "/var/jb/usr/libexec/claude/claude", plist_text=None)
    real_plist = work / "external.plist"
    real_plist.write_text(VALID_PLIST)
    (bundle_plist / "Contents" / "Info.plist").symlink_to(real_plist)
    subprocess.run([str(script), str(h_plist)], check=True)
    assert bundle_plist.exists() and real_plist.exists()
    cases += 1

print(f"claude: {cases} URL handler cleanup cases passed (host simulation)")
