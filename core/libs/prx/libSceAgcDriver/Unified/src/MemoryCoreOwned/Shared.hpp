#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCOREOWNED_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCOREOWNED_SHARED_HPP

#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadbackAhead.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <utility>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace AgcDriver::Unified {

namespace {

struct ViewWriteGuard {
    std::atomic<std::uint64_t>& seq;
    std::atomic<std::uint32_t>& active;
    ViewWriteGuard(std::atomic<std::uint64_t>& s, std::atomic<std::uint32_t>& a) : seq(s), active(a) {
        active.fetch_add(1u, std::memory_order_acq_rel);
        seq.fetch_add(1u, std::memory_order_release);
    }
    ~ViewWriteGuard() {
        seq.fetch_add(1u, std::memory_order_release);
        active.fetch_sub(1u, std::memory_order_acq_rel);
    }
    ViewWriteGuard(const ViewWriteGuard&) = delete;
    ViewWriteGuard& operator=(const ViewWriteGuard&) = delete;
};

constexpr std::uint64_t pageOf(std::uint64_t address) {
    return address & ~(PageBytes - 1);
}

using DwordMask = std::array<std::uint64_t, 16>;

void setDwordBit(DwordMask& mask, std::uint32_t dword) {
    mask[(dword >> 6u) & 15u] |= std::uint64_t{1} << (dword & 63u);
}

void setDwordRange(DwordMask& mask, std::uint32_t firstDword, std::uint32_t lastDword) {
    for (std::uint32_t dword = firstDword; dword <= lastDword; ++dword) setDwordBit(mask, dword);
}

void orDwordMask(DwordMask& dst, const DwordMask& src) {
    for (std::size_t index = 0; index < dst.size(); ++index) dst[index] |= src[index];
}

bool watchedDwordsChanged(const std::byte* view, const std::byte* latest, const DwordMask& watched) {
    for (std::size_t wordIndex = 0; wordIndex < watched.size(); ++wordIndex) {
        std::uint64_t bits = watched[wordIndex];
        while (bits != 0u) {
            const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
            bits &= bits - 1u;
            const auto byteOffset = (wordIndex * 64u + bit) * 4u;
            if (std::memcmp(view + byteOffset, latest + byteOffset, 4u) != 0) return true;
        }
    }
    return false;
}

bool collectUnchangedFaultDwords(const std::byte* view, const std::byte* latest, std::span<const std::uint16_t> offsets, DwordMask& outMask) {
    outMask.fill(0u);
    bool anyUnchanged = false;
    for (const auto rawOffset : offsets) {
        const auto lineOffset = static_cast<std::uint32_t>(rawOffset & ~std::uint16_t{7});
        if (std::memcmp(view + lineOffset, latest + lineOffset, 8u) != 0) continue;
        anyUnchanged = true;
        setDwordRange(outMask, lineOffset >> 2u, (lineOffset >> 2u) + 1u);
    }
    return anyUnchanged;
}

bool timedReadMirror(MemoryHost& current, std::uint64_t address, std::span<std::byte> out) {
    const auto started = std::chrono::steady_clock::now();
    const bool read = current.ReadMirror(address, out);
    MemoryCore::ThreadReadBackNanoseconds() += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    return read;
}

bool timedReadMirrorRanges(MemoryHost& current, std::span<const DirtyRange> ranges, std::span<std::byte> out) {
    const auto started = std::chrono::steady_clock::now();
    const bool read = current.ReadMirrorRanges(ranges, out);
    MemoryCore::ThreadReadBackNanoseconds() += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    return read;
}

bool testValid(const std::array<std::uint64_t, PageBytes / 64u>& valid, std::size_t off) {
    return (valid[off / 64u] & (std::uint64_t{1} << (off % 64u))) != 0u;
}

thread_local volatile bool opensOwnedReads = false;

}

}

#endif
