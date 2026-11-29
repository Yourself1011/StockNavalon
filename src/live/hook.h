#pragma once

// An inline hook on arm64 (docs/live.md): a function's first four
// instructions become a jump to a replacement, and the original stays
// callable through a trampoline (the four instructions, then a jump back).
// Only for functions whose first four instructions don't depend on where
// they are (no PC-relative ones): what il2cpp's prologues look like.

#include <string>

namespace live {

// Hooks target; on success *original is the trampoline. Returns "" or why
// it can't (the instructions, the memory).
std::string hook(void *target, void *replacement, void **original);

} // namespace live
