#!/usr/bin/env python3
"""Exercise the file-backed iOS security CLI shim on the host."""
import os
from pathlib import Path
import re
import subprocess
import tempfile


def run(binary, args, env, stdin=None):
    return subprocess.run(
        [str(binary), *args],
        env=env,
        input=stdin,
        text=True,
        capture_output=True,
        check=False,
    )


root = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory(prefix='claude-security-shim-') as temporary:
    work = Path(temporary)
    binary = work / 'security'
    subprocess.run(
        ['cc', '-Wall', '-Wextra', '-Werror', str(root / 'packaging/claude-security.c'), '-o', str(binary)],
        check=True,
    )
    cred_dir = work / 'creds'
    cred_dir.mkdir(mode=0o700)
    env = {'CLAUDE_SECURESTORAGE_CONFIG_DIR': str(cred_dir)}

    # Missing item returns errSecItemNotFound (44).
    assert run(binary, ['find-generic-password', '-a', 'alice', '-w', '-s', 'Claude Code-credentials'], env).returncode == 44
    assert run(binary, ['delete-generic-password', '-a', 'alice', '-s', 'Claude Code-credentials'], env).returncode == 44

    # Plaintext -w add, duplicate rejection without -U, and -w read.
    assert run(binary, ['add-generic-password', '-a', 'alice', '-s', 'Claude Code-credentials', '-w', 'secret-1'], env).returncode == 0
    assert run(binary, ['add-generic-password', '-a', 'alice', '-s', 'Claude Code-credentials', '-w', 'secret-2'], env).returncode == 45
    assert run(binary, ['add-generic-password', '-U', '-a', 'alice', '-s', 'Claude Code-credentials', '-w', 'secret-2'], env).returncode == 0
    found = run(binary, ['find-generic-password', '-a', 'alice', '-w', '-s', 'Claude Code-credentials'], env)
    assert found.returncode == 0 and found.stdout == 'secret-2\n', found

    # Metadata lookup (no -w) matches Claude Code's keychain/mdat regexes.
    meta = run(binary, ['find-generic-password', '-a', 'alice', '-s', 'Claude Code-credentials'], env)
    assert meta.returncode == 0, meta
    assert re.search(r'^keychain: "(/[^"\\\n]+)"(?:\n|$)', meta.stdout), meta.stdout
    assert re.search(r'^ +"mdat"<timedate>=\S+ +"(\d{14})Z', meta.stdout, re.M), meta.stdout

    # Permissions: 0700 directory, 0600 files.
    keychain_dir = cred_dir / '.keychain'
    assert keychain_dir.stat().st_mode & 0o777 == 0o700
    items = list(keychain_dir.iterdir())
    assert len(items) == 1 and (items[0].stat().st_mode & 0o777) == 0o600

    # Interactive batch mode (-i) with hex payload (-X), quoted spaces, and large value.
    payload = '{"claudeAiOauth":{"accessToken":"' + ('x' * 6000) + '"}}'
    hex_payload = payload.encode('utf-8').hex()
    batch = f'add-generic-password -U -a "alice" -s "Claude Code-credentials" -X "{hex_payload}"\n'
    assert run(binary, ['-i'], env, stdin=batch).returncode == 0
    found = run(binary, ['find-generic-password', '-a', 'alice', '-w', '-s', 'Claude Code-credentials'], env)
    assert found.returncode == 0 and found.stdout == payload + '\n'

    # show-keychain-info reports unlocked (exit 0, not 36).
    info = run(binary, ['show-keychain-info'], env)
    assert info.returncode == 0 and 'Keychain' in info.stdout

    # Path traversal names stay inside .keychain and cannot escape.
    assert run(binary, ['add-generic-password', '-U', '-a', '../escape', '-s', '../../svc', '-w', 'ok'], env).returncode == 0
    assert run(binary, ['find-generic-password', '-a', '../escape', '-w', '-s', '../../svc'], env).stdout == 'ok\n'

    # Symlink refusal (O_NOFOLLOW).
    target = work / 'outside'
    target.write_text('do-not-read')
    item_file = next(p for p in keychain_dir.iterdir() if p.is_file())
    item_file.unlink()
    item_file.symlink_to(target)
    # Any lookup hitting that symlinked slot must fail with 50, not return outside content.
    symlink_rc = [
        run(binary, ['find-generic-password', '-a', 'alice', '-w', '-s', 'Claude Code-credentials'], env).returncode,
        run(binary, ['find-generic-password', '-a', '../escape', '-w', '-s', '../../svc'], env).returncode,
    ]
    assert 50 in symlink_rc, symlink_rc

    # Delete works and subsequent lookup returns 44.
    assert run(binary, ['add-generic-password', '-U', '-a', 'bob', '-s', 'svc', '-w', 'v'], env).returncode == 0
    assert run(binary, ['delete-generic-password', '-a', 'bob', '-s', 'svc'], env).returncode == 0
    assert run(binary, ['find-generic-password', '-a', 'bob', '-w', '-s', 'svc'], env).returncode == 44

    # Missing CLAUDE_SECURESTORAGE_CONFIG_DIR fails cleanly without touching host keychain.
    assert run(binary, ['add-generic-password', '-U', '-a', 'bob', '-s', 'svc', '-w', 'v'], {}).returncode == 50
    assert run(binary, ['find-generic-password', '-a', 'bob', '-w', '-s', 'svc'], {}).returncode == 44

print('claude: security shim tests passed (host simulation)')
