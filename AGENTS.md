# Claude iOS packaging invariants

- Treat the npm integrity as the pinned upstream input. Patches are generic: they validate the Mach-O and standalone-graph layout structurally instead of pinning per-release counts, and stop instead of guessing when a layout or source shape is not recognised.
- Patch the large Bun Mach-O in place. Do not use `vtool` or `install_name_tool` to rewrite it: their LINKEDIT rebuild does not preserve this standalone executable.
- Keep the executable and `s.dylib` adjacent and load the shim through `@executable_path`; neither payload may contain a rootless or RootHide physical path.
- When source text changes (legacy `__BUN/__bun` standalone graphs), disable the paired application bytecode and clear its stored source hashes. Editing the displayed source alone does not change executed JSC bytecode.
- Bun AOT (`BUNAOT01`, introduced in 2.1.339) ships precompiled ARM64 code across multiple executable segments (`__TEXT`, `__TEXT.1`, `__TEXT.2`, `__BUN_CODE`) with empty JS module sources. `scripts/patch-binary.mjs` validates both AOT and legacy standalone-graph layouts structurally. Sign payloads with `/usr/bin/codesign --force --sign - --pagesize 16384` (not 4 KB dual-hash `ldid`) so the CodeSignature stays below iOS TXM's 4 MB limit and keeps `execSegLimit == __TEXT.filesize`. Include `com.apple.developer.kernel.extended-virtual-addressing` in `packaging/claude.entitlements` for Bun AOT's heap reservation.
- Because iOS TXM rejects file-backed execution outside `execSegLimit`, `shim/execseg.c` generically discovers every additional instruction-bearing `PROT_EXEC` segment in `MH_EXECUTE` (other than `__TEXT`), remaps it as `PROT_NONE` anonymous memory, and demand-pages 16 KB pages into RW -> `pread` -> RX on `SIGBUS`/`SIGSEGV` using per-page atomic states. `shim/signals.c` chains multiple fault handlers per signal so `execseg.c` and `jit.c` share `SIGBUS`.
- Until that constructor runs, nothing may execute code outside `__TEXT`. dyld runs inserted libraries' initializers (Dopamine/RootHide `systemhook` -> tweak loader -> every tweak's constructor) before those of the executable's own dependencies, and Bun's allocator, which the executable interposes, calls through stubs in `__TEXT.N`. A tweak that hooks a function or allocates in its constructor therefore dies with `SIGBUS` (`KERN_PROTECTION_FAILURE`, PC in `__TEXT.N`, `MSHookFunction` on the stack). The launcher exports `DISABLE_TWEAKS=1`, which `systemhook` honours, unless the user has already set it. Do not strip it for subprocesses: Claude re-executes this same binary for built-in tools (embedded ugrep/ripgrep, e.g. `ARGV0=ugrep <payload>`), and those children crash the same way without it.
- Processors older than the A13 lack four ARMv8.4 extensions the macOS build uses (LRCPC2, DotProd, SHA3, SHA512). `shim/illegal.c` emulates them from SIGILL with `shim/armv84.c`, which `scripts/test-armv84.sh` compares against the real instructions, and `scripts/patch-ordered-loads.mjs` rewrites the hottest `ldapur` loads across `__TEXT` and `__TEXT.*` into the free space after the load commands so they do not trap: `add`, `ldapr`, branch back, with the destination register holding the address. The shim owns SIGILL, SIGBUS, and SIGSEGV (`shim/signals.c`); the program's handlers for them are recorded and called only for faults the shim does not handle. Everything reached from those handlers must be async-signal-safe.
- The JIT runs on memory the shim provides (`shim/jit.c`). This process gets no `MAP_JIT` and no per-thread write protection on iOS, but one signed with `com.apple.private.cs.debugger` may execute pages it wrote once they are no longer writable. The shim answers `mmap(MAP_JIT)` with a read-execute mapping and `pthread_jit_write_protect_np` by opening, from the write fault, only the pages a writing thread touches and closing them when it finishes; a thread that executes a page while it is open waits in the SIGBUS handler. A forked child checks at start-up that written code runs; where it does not, `MAP_JIT` fails as before and JavaScriptCore stays in the interpreter. `BUN_JSC_useJIT` is the user's switch: do not set it in the launcher. `tests/jit/stress.c` is the device test (link it against the built `s.dylib`, sign it with the package's entitlements, run it from the bootstrap's program area).
- The iOS runtime removes `SharedArrayBuffer`, so `scripts/patch-source.mjs` renames every whole `SharedArrayBuffer` token to a padded `ArrayBuffer` and rewrites every remaining `Atomics.wait` call. The threaded log writer introduced in 2.1.305 uses real cross-thread completion state: replace its structurally validated backend with its existing `NO_THREAD` failure so the caller uses upstream's synchronous-write fallback. Never turn that wait into a sleep. Outside that removed backend, fail on a declaration or assignment of `SharedArrayBuffer` and on any wait call that is not the zero-valued sleep shape. Extend the rules and `scripts/test-patch-source.mjs` together; never loosen a rejection to make a release pass.
- RootHide processes spawned by this unlinked Mach-O need physical bootstrap paths. Derive them with `jbroot` in the launcher; rootless uses `/var/jb`. The launcher also exports `CLAUDE_IOS_SH` (`<prefix>/bin/sh`) so `shim/iospaths.c` transparently redirects hardcoded `posix_spawn`/`exec*` calls targeting `"/bin/sh"` (used by `statusLine` and hooks) to the physical bootstrap shell.
- macOS deep-link registration (`~/Applications/Claude Code URL Handler.app`) is blocked generically in `shim/iospaths.c` (`EACCES` on `mkdir`/`open`/`symlink` under that bundle path), and `packaging/cleanup-url-handler.sh` (invoked from `DEBIAN/postinst` and `claude.launcher.sh`) safely removes previously generated bundles only after verifying non-symlink paths, a symlink `Contents/MacOS/claude` pointing to this package, and `com.anthropic.claude-code-url-handler` in `Contents/Info.plist`.
- `/usr/bin/claude` is a native entrypoint that resolves its installed physical path and explicitly executes the bootstrap shell with `usr/libexec/claude/launcher.sh`. Keep this boundary: on iOS a direct shebang spawn can silently exit 127 from fish. Sign the entrypoint with the same container-access entitlements as the payload, and test argument forwarding and exit status.
- Claude's updater must remain disabled because it would replace the patched, signed package payload with a macOS build.
- macOS keychain access stays disabled. For Bun AOT binaries (where no JS source
  exists to rewrite), `packaging/claude-security.c` is installed at
  `usr/libexec/claude/bin/security` and appended to `PATH` by the launcher,
  implementing the `security` CLI generic-password operations against
  `$CLAUDE_SECURESTORAGE_CONFIG_DIR/.keychain/` with modes 0700/0600,
  `O_NOFOLLOW`, SHA-256 item keys, and atomic writes (`scripts/test-security-shim.py`).
  For legacy standalone-graph binaries, `scripts/patch-credentials.mjs` selects
  file storage for OAuth, API keys and device keys and guards residual security
  commands. Credentials live in the launcher's physical bootstrap
  `var/lib/claude/<uid>` directory, with modes 0700/0600. Do not globally spoof
  Linux. Host smoke tests use only the repository download and disposable files;
  never run an installed Claude or read its existing login to validate a patch.
- `Follow upstream` checks npm daily and validates both packages in a temporary
  tree before changing the pin. A patch failure keeps the previous pin and
  requires inspecting the new binary. The synchronous wait patch tolerates
  minified identifier renames and a fresh `new Int32Array(new
  SharedArrayBuffer(n))` buffer but still requires the zero-valued wait shape.
  Credential discovery is structural for the same reason: 2.1.300 imported a
  null-returning `diskless()?null:dir()` guard instead of the directory, and
  added a diskless guard before the device-key keychain default. Prefer
  matching a role (guards then the keychain return) over a fixed body.
- `docs/depiction.json` owns native Details. Pages uses the pinned shared
  `owngoal-packages` updater to generate Changelog from GitHub Releases, including
  after successful `Release` workflow completion. Banners are optional for CLIs.

## RootHide signing and launcher checks

RootHide's official Developer README requires both
`com.apple.private.security.storage.AppBundles` and
`com.apple.private.security.storage.AppDataContainers`, in addition to the
platform and no-sandbox entitlements. Keep these in the executable signature
and verify the extracted signature after packaging; a correct package layout
alone does not establish access to RootHide's app-container installation path.
Source: https://github.com/roothide/Developer/blob/main/README.md

For payloads that do not use vroot, the launcher exports physical bootstrap
PATH, SHELL and default CA/browser paths. Preserve explicit CA/browser settings
and already physical or custom SHELL paths. Host launcher tests simulate the
path boundary and verify argv/exit status; they do not prove that iOS loads the
binary. Test the installed package from both zsh and fish on a RootHide device.
Do not add vroot to a payload while retaining a launcher that exports physical
paths: the filesystem view must remain consistent across the boundary.
