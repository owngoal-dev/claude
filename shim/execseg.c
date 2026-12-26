#include "signals.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/vm_page_size.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// iOS TXM enforces CodeDirectory.execSegLimit == __TEXT.filesize, so pages in
// additional PROT_EXEC segments (__TEXT.1, __TEXT.2, __BUN_CODE in Bun AOT
// builds) fault with CODESIGNING/Invalid Page when executed directly from the
// vnode mapping. Remap those segments as PROT_NONE anonymous memory and
// demand-page each 16 KB page on fault into RW -> pread -> RX memory.

enum { MAX_EXEC_SEGMENTS = 16 };
enum { PAGE_UNLOADED = 0, PAGE_LOADING = 1, PAGE_READY = 2 };

struct exec_segment {
    uintptr_t start;
    uintptr_t end;
    off_t file_offset;
    size_t file_size;
    _Atomic uint8_t *state;
};

static struct exec_segment segments[MAX_EXEC_SEGMENTS];
static _Atomic int segment_count;
static int exec_fd = -1;
static void *(*system_mmap)(void *, size_t, int, int, int, off_t);
static int (*system_mprotect)(void *, size_t, int);

static int segment_has_instructions(const struct segment_command_64 *segment) {
    const struct section_64 *section = (const struct section_64 *)(segment + 1);
    for (uint32_t i = 0; i < segment->nsects; i++)
        if (section[i].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))
            return 1;
    return 0;
}

static int pread_all(int fd, void *buffer, size_t length, off_t offset) {
    uint8_t *cursor = (uint8_t *)buffer;
    size_t done = 0;
    while (done < length) {
        ssize_t count = pread(fd, cursor + done, length - done, offset + (off_t)done);
        if (count <= 0) {
            if (count < 0 && errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)count;
    }
    return 0;
}

static struct exec_segment *segment_containing(uintptr_t address) {
    int count = atomic_load_explicit(&segment_count, memory_order_acquire);
    for (int i = 0; i < count; i++)
        if (address >= segments[i].start && address < segments[i].end)
            return &segments[i];
    return NULL;
}

static int on_exec_fault(siginfo_t *information, ucontext_t *context) {
    (void)information;
    _STRUCT_MCONTEXT64 *machine = context->uc_mcontext;
    uintptr_t address = (uintptr_t)machine->__es.__far;
    struct exec_segment *segment = segment_containing(address);
    if (!segment) {
        address = (uintptr_t)machine->__ss.__pc;
        segment = segment_containing(address);
        if (!segment)
            return 0;
    }
    uint32_t syndrome = machine->__es.__esr;
    unsigned class = syndrome >> 26;
    if ((class == 0x24 || class == 0x25) && (syndrome & 0x40))
        return 0;

    uintptr_t page = address & ~(uintptr_t)vm_page_mask;
    size_t index = (page - segment->start) >> vm_page_shift;
    _Atomic uint8_t *cell = &segment->state[index];
    uint8_t expected = PAGE_UNLOADED;
    if (atomic_compare_exchange_strong_explicit(cell, &expected, PAGE_LOADING,
                                                memory_order_acq_rel, memory_order_acquire)) {
        if (system_mprotect((void *)page, vm_page_size, PROT_READ | PROT_WRITE) != 0) {
            atomic_store_explicit(cell, PAGE_UNLOADED, memory_order_release);
            return 0;
        }
        size_t offset_in_segment = page - segment->start;
        if (offset_in_segment < segment->file_size) {
            size_t available = segment->file_size - offset_in_segment;
            size_t to_read = available < vm_page_size ? available : vm_page_size;
            if (pread_all(exec_fd, (void *)page, to_read, segment->file_offset + (off_t)offset_in_segment) != 0) {
                system_mprotect((void *)page, vm_page_size, PROT_NONE);
                atomic_store_explicit(cell, PAGE_UNLOADED, memory_order_release);
                return 0;
            }
        }
        if (system_mprotect((void *)page, vm_page_size, PROT_READ | PROT_EXEC) != 0) {
            atomic_store_explicit(cell, PAGE_UNLOADED, memory_order_release);
            return 0;
        }
        sys_icache_invalidate((void *)page, vm_page_size);
        atomic_store_explicit(cell, PAGE_READY, memory_order_release);
        return 1;
    }
    while (atomic_load_explicit(cell, memory_order_acquire) == PAGE_LOADING)
        sched_yield();
    return atomic_load_explicit(cell, memory_order_acquire) == PAGE_READY;
}

__attribute__((constructor(101))) static void remap_extra_exec_segments(void) {
    system_mmap = dlsym(RTLD_NEXT, "mmap");
    system_mprotect = dlsym(RTLD_NEXT, "mprotect");
    if (!system_mmap || !system_mprotect)
        return;

    const struct mach_header_64 *header = NULL;
    intptr_t slide = 0;
    uint32_t images = _dyld_image_count();
    for (uint32_t i = 0; i < images; i++) {
        const struct mach_header_64 *candidate = (const struct mach_header_64 *)_dyld_get_image_header(i);
        if (candidate && candidate->magic == MH_MAGIC_64 && candidate->filetype == MH_EXECUTE) {
            header = candidate;
            slide = _dyld_get_image_vmaddr_slide(i);
            break;
        }
    }
    if (!header)
        return;

    struct {
        uintptr_t start;
        size_t vmsize;
        off_t file_offset;
        size_t file_size;
    } found[MAX_EXEC_SEGMENTS];
    int count = 0;

    const uint8_t *cursor = (const uint8_t *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct load_command *command = (const struct load_command *)cursor;
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *)command;
            if ((segment->initprot & VM_PROT_EXECUTE) && segment->vmsize > 0 &&
                strncmp(segment->segname, "__TEXT", 16) != 0 &&
                segment_has_instructions(segment) && count < MAX_EXEC_SEGMENTS) {
                found[count].start = (uintptr_t)segment->vmaddr + (uintptr_t)slide;
                found[count].vmsize = (size_t)segment->vmsize;
                found[count].file_offset = (off_t)segment->fileoff;
                found[count].file_size = (size_t)segment->filesize;
                count++;
            }
        }
        cursor += command->cmdsize;
    }
    if (count == 0)
        return;

    uint32_t path_size = 0;
    _NSGetExecutablePath(NULL, &path_size);
    char *path = malloc(path_size + 1);
    if (!path || _NSGetExecutablePath(path, &path_size) != 0) {
        free(path);
        return;
    }
    exec_fd = open(path, O_RDONLY | O_CLOEXEC);
    free(path);
    if (exec_fd < 0)
        return;

    if (shim_claim_signal(SIGBUS, on_exec_fault) != 0 ||
        shim_claim_signal(SIGSEGV, on_exec_fault) != 0) {
        close(exec_fd);
        exec_fd = -1;
        return;
    }

    int installed = 0;
    for (int i = 0; i < count; i++) {
        size_t pages = (found[i].vmsize + vm_page_mask) >> vm_page_shift;
        size_t span = pages << vm_page_shift;
        _Atomic uint8_t *state = system_mmap(NULL, pages, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANON, -1, 0);
        if (state == MAP_FAILED)
            continue;
        void *mapped = system_mmap((void *)found[i].start, span, PROT_NONE,
                                   MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapped == MAP_FAILED) {
            munmap(state, pages);
            continue;
        }
        segments[installed] = (struct exec_segment){
            .start = found[i].start,
            .end = found[i].start + span,
            .file_offset = found[i].file_offset,
            .file_size = found[i].file_size,
            .state = state,
        };
        installed++;
    }
    atomic_store_explicit(&segment_count, installed, memory_order_release);
}
