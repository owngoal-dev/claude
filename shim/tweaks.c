#include <stdlib.h>

// The launcher sets DISABLE_TWEAKS so the jailbreak's systemhook skips tweak
// injection for this process: injected constructors run before ours and could
// otherwise execute Bun AOT code in __TEXT.N before shim/execseg.c remaps it.
// systemhook has already made its decision by the time any constructor of
// this image runs, so drop the variable here and subprocesses (shells, hooks,
// statusLine) start with tweaks as usual. A DISABLE_TWEAKS the user set
// themselves is left alone: the launcher only adds the marker when it set it.
__attribute__((constructor)) static void restore_tweaks_for_children(void) {
    if (!getenv("CLAUDE_IOS_RESTORE_TWEAKS"))
        return;
    unsetenv("DISABLE_TWEAKS");
    unsetenv("CLAUDE_IOS_RESTORE_TWEAKS");
}
