#include "hook.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

namespace live {
namespace {

constexpr std::size_t PATCH = 16;  // four instructions

// LDR X16, #8; BR X16; then the address
void jumpTo(uint32_t *at, void *destination) {
    at[0] = 0x58000050;
    at[1] = 0xD61F0200;
    std::memcpy(at + 2, &destination, sizeof destination);
}

// whether an instruction reads the PC (and so can't move): ADR/ADRP, B/BL,
// B.cond, CBZ/CBNZ, TBZ/TBNZ, LDR (literal)
bool pcRelative(uint32_t i) {
    return (i & 0x1F000000) == 0x10000000 || (i & 0x7C000000) == 0x14000000 ||
           (i & 0xFF000010) == 0x54000000 || (i & 0x7E000000) == 0x34000000 ||
           (i & 0x7E000000) == 0x36000000 || (i & 0x3B000000) == 0x18000000;
}

// trampolines, in one executable page written through the JIT switch
uint32_t *page = nullptr;
std::size_t used = 0;

} // namespace

std::string hook(void *target, void *replacement, void **original) {
    auto *code = static_cast<uint32_t *>(target);
    for (int k = 0; k < 4; k++) {
        if (pcRelative(code[k])) {
            char why[96];
            std::snprintf(why, sizeof why, "instruction %d (%08x) depends on where it is", k, code[k]);
            return why;
        }
    }
    std::size_t pageSize = static_cast<std::size_t>(getpagesize());
    if (page == nullptr) {
        void *p = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            return "no memory for trampolines";
        }
        page = static_cast<uint32_t *>(p);
    }
    if ((used + 8) * sizeof(uint32_t) > pageSize) {
        return "out of trampolines";
    }
    // the trampoline: the four instructions, then a jump to the fifth
    uint32_t *trampoline = page + used;
    pthread_jit_write_protect_np(false);
    std::memcpy(trampoline, code, PATCH);
    jumpTo(trampoline + 4, code + 4);
    pthread_jit_write_protect_np(true);
    sys_icache_invalidate(trampoline, 8 * sizeof(uint32_t));
    used += 8;

    // the target: writable through a private copy of its page, patched, then
    // executable again
    auto start = reinterpret_cast<uintptr_t>(target) & ~(pageSize - 1);
    std::size_t span = (reinterpret_cast<uintptr_t>(target) + PATCH > start + pageSize) ? 2 * pageSize
                                                                                        : pageSize;
    kern_return_t kr = mach_vm_protect(mach_task_self(), start, span, false,
                                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr != KERN_SUCCESS) {
        return std::string("can't write the code: ") + mach_error_string(kr);
    }
    uint32_t patch[4];
    jumpTo(patch, replacement);
    std::memcpy(code, patch, PATCH);
    kr = mach_vm_protect(mach_task_self(), start, span, false, VM_PROT_READ | VM_PROT_EXECUTE);
    if (kr != KERN_SUCCESS) {
        return std::string("can't make the code executable again: ") + mach_error_string(kr);
    }
    sys_icache_invalidate(code, PATCH);
    *original = trampoline;
    return "";
}

} // namespace live
