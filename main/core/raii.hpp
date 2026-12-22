#pragma once

#include <atomic>
#include <cstdio>
#include <dirent.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// Allocation-probe scope: while alive, failed heap allocations are expected (the caller steps down to a smaller
// buffer) so the global "Alloc failed" warning and the crash-breadcrumb failure counter ignore them.
extern std::atomic<int> gemos_alloc_probe_depth;
struct AllocProbeScope {
    AllocProbeScope() { gemos_alloc_probe_depth.fetch_add(1, std::memory_order_relaxed); }
    ~AllocProbeScope() { gemos_alloc_probe_depth.fetch_sub(1, std::memory_order_relaxed); }
    AllocProbeScope(const AllocProbeScope&) = delete;
    AllocProbeScope& operator=(const AllocProbeScope&) = delete;
};

namespace gamebub::core {

// Lightweight C++20 RAII guards for C/ESP-IDF resources.
struct ScopedMutex {
    SemaphoreHandle_t mtx{nullptr};
    explicit ScopedMutex(SemaphoreHandle_t m) noexcept : mtx(m) {
        if (mtx) xSemaphoreTake(mtx, portMAX_DELAY);
    }
    ~ScopedMutex() {
        if (mtx) xSemaphoreGive(mtx);
    }
    ScopedMutex(const ScopedMutex&) = delete;
    ScopedMutex& operator=(const ScopedMutex&) = delete;
};

struct ScopedFile {
    FILE* ptr{nullptr};
    explicit ScopedFile(FILE* f = nullptr) noexcept : ptr(f) {}
    ~ScopedFile() { if (ptr) std::fclose(ptr); }
    ScopedFile(const ScopedFile&) = delete;
    ScopedFile& operator=(const ScopedFile&) = delete;
    ScopedFile(ScopedFile&& o) noexcept : ptr(o.ptr) { o.ptr = nullptr; }
    ScopedFile& operator=(ScopedFile&& o) noexcept {
        if (this != &o) { if (ptr) std::fclose(ptr); ptr = o.ptr; o.ptr = nullptr; }
        return *this;
    }
    explicit operator bool() const noexcept { return ptr != nullptr; }
    FILE* get() const noexcept { return ptr; }
    void reset(FILE* f = nullptr) noexcept {
        if (ptr) std::fclose(ptr);
        ptr = f;
    }
};

struct ScopedDir {
    DIR* ptr{nullptr};
    explicit ScopedDir(DIR* d = nullptr) noexcept : ptr(d) {}
    ~ScopedDir() { if (ptr) closedir(ptr); }
    ScopedDir(const ScopedDir&) = delete;
    ScopedDir& operator=(const ScopedDir&) = delete;
    ScopedDir(ScopedDir&& o) noexcept : ptr(o.ptr) { o.ptr = nullptr; }
    ScopedDir& operator=(ScopedDir&& o) noexcept {
        if (this != &o) { if (ptr) closedir(ptr); ptr = o.ptr; o.ptr = nullptr; }
        return *this;
    }
    explicit operator bool() const noexcept { return ptr != nullptr; }
    DIR* get() const noexcept { return ptr; }
};

struct ScopedNvs {
    nvs_handle_t handle{0};
    bool open{false};
    ScopedNvs() = default;
    ScopedNvs(const char* ns, nvs_open_mode_t mode) {
        open = (nvs_open(ns, mode, &handle) == ESP_OK);
    }
    ~ScopedNvs() { if (open) nvs_close(handle); }
    ScopedNvs(const ScopedNvs&) = delete;
    ScopedNvs& operator=(const ScopedNvs&) = delete;
    explicit operator bool() const noexcept { return open; }
};

} // namespace gamebub::core
