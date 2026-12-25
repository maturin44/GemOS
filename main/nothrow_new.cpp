// Replacement nothrow allocation operators.
//
// GEM OS builds with CONFIG_COMPILER_CXX_EXCEPTIONS=n. The toolchain's libstdc++ implements
// `new (std::nothrow) T` as "call the throwing operator new inside try/catch(...)". With exceptions disabled the
// throwing operator new cannot throw bad_alloc: on allocation failure it ends in __cxa_allocate_exception -> abort(),
// i.e. a PANIC reset instead of a nullptr. Every `new (std::nothrow)` guard in the firmware (RAM-pressure fallbacks in
// the cheat engine, scraper, RetroAchievements, ROM index, ...) therefore crashed the device exactly when memory was
// tight. These strong definitions replace the library ones (the standard declares them replaceable) and simply return
// nullptr when malloc fails, which is what callers already expect.
#include <cstddef>
#include <cstdlib>
#include <malloc.h>
#include <new>

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return std::malloc(size ? size : 1);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return std::malloc(size ? size : 1);
}

void* operator new(std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
    const std::size_t align = static_cast<std::size_t>(al);
    const std::size_t bytes = size ? size : 1;
    return (align <= alignof(std::max_align_t)) ? std::malloc(bytes) : ::memalign(align, bytes);
}

void* operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
    const std::size_t align = static_cast<std::size_t>(al);
    const std::size_t bytes = size ? size : 1;
    return (align <= alignof(std::max_align_t)) ? std::malloc(bytes) : ::memalign(align, bytes);
}
