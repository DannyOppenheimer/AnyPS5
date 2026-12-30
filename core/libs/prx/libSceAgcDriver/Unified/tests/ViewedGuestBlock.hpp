#pragma once

#if defined(__linux__) || defined(_WIN32)
#include "prx/libc/include/GuestArena.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ViewedGuestBlock {

struct Range {
    std::uintptr_t begin = 0;
    std::size_t bytes = 0;
    std::uint8_t* view = nullptr;
};

inline std::array<Range, 256> Ranges{};
inline std::atomic<std::size_t> RangeCount{0};

inline std::uint8_t* Resolve(std::uintptr_t address, std::size_t bytes) {
    const auto count = RangeCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        const auto& range = Ranges[index];
        if (address >= range.begin && address - range.begin <= range.bytes && bytes <= range.bytes - (address - range.begin)) return range.view + (address - range.begin);
    }
    return nullptr;
}

#ifdef _WIN32
inline std::uint8_t* Allocate(std::size_t bytes) {
    constexpr std::size_t Alignment = 65536;
    const auto slot = RangeCount.load(std::memory_order_relaxed);
    if (bytes == 0 || slot == Ranges.size()) return nullptr;
    const auto span = (bytes + Alignment - 1u) & ~(Alignment - 1u);
    const auto section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, static_cast<DWORD>(span >> 32u), static_cast<DWORD>(span), nullptr);
    if (section == nullptr) return nullptr;
    auto* view = static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, span));
    auto* block = view == nullptr ? nullptr : static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(span + Alignment, Alignment));
    if (block == nullptr) {
        if (view != nullptr) UnmapViewOfFile(view);
        CloseHandle(section);
        return nullptr;
    }
    GuestArena::GuestArenaMap_nid_postfix(block, span, section, 0, PAGE_READWRITE);
    Ranges[slot] = {reinterpret_cast<std::uintptr_t>(block), span, view};
    RangeCount.store(slot + 1u, std::memory_order_release);
    GuestArena::GuestArenaSetViewResolver_nid_no_patch(&Resolve);
    return block;
}
#else
inline std::uint8_t* Allocate(std::size_t bytes) {
    constexpr std::uintptr_t Alignment = 65536;
    constexpr std::uintptr_t Window = std::uintptr_t{1} << 32u;
    constexpr std::uintptr_t Limit = std::uintptr_t{1} << 39u;
    static std::uintptr_t next = 2u * Window;
    const auto slot = RangeCount.load(std::memory_order_relaxed);
    if (bytes == 0 || slot == Ranges.size()) return nullptr;
    const auto span = (bytes + Alignment - 1u) & ~(Alignment - 1u);
    const int file = memfd_create("anyps5-test-guest-block", MFD_CLOEXEC);
    if (file < 0) return nullptr;
    void* view = ftruncate(file, static_cast<off_t>(span)) == 0 ? mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0) : MAP_FAILED;
    std::uint8_t* block = nullptr;
    while (view != MAP_FAILED && block == nullptr && next < Limit) {
        const auto at = next;
        void* mapped = mmap(reinterpret_cast<void*>(at), span, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, file, 0);
        next = at + span + Alignment;
        if (mapped == reinterpret_cast<void*>(at)) {
            block = static_cast<std::uint8_t*>(mapped);
        } else {
            if (mapped != MAP_FAILED) munmap(mapped, span);
            next = (at + Window) & ~(Window - 1u);
        }
    }
    close(file);
    if (block == nullptr) {
        if (view != MAP_FAILED) munmap(view, span);
        return nullptr;
    }
    Ranges[slot] = {reinterpret_cast<std::uintptr_t>(block), span, static_cast<std::uint8_t*>(view)};
    RangeCount.store(slot + 1u, std::memory_order_release);
    GuestArena::GuestArenaSetViewResolver_nid_no_patch(&Resolve);
    return block;
}
#endif

}
#endif
