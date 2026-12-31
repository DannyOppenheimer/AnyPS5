#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_PAGETABLE_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_PAGETABLE_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>

namespace AgcDriver::Unified {

namespace {

std::uint64_t firstPage(std::uint64_t address) {
    return address / PageBytes;
}

std::uint64_t endPage(std::uint64_t address, std::uint64_t size) {
    return (address + size + PageBytes - 1) / PageBytes;
}

std::size_t slotOf(std::uint64_t page) {
    return static_cast<std::size_t>(page % RegionPages);
}

[[maybe_unused]] void sortPages(std::vector<std::uint64_t>& pages) {
    if (pages.size() <= 1u) return;
    const auto sorted = std::is_sorted_until(pages.begin(), pages.end());
    if (sorted == pages.end()) {
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
        return;
    }
    const auto tailCount = static_cast<std::size_t>(pages.end() - sorted);
    static FastTls<std::vector<std::uint64_t>> scratchTls;
    auto& scratch = scratchTls.Get();
    if (tailCount >= 128u) {
        const std::uint64_t firstVal = *sorted;
        std::uint64_t diff = 0u;
        for (auto it = sorted + 1; it != pages.end(); ++it) diff |= (*it ^ firstVal);
        if (diff != 0u) {
            scratch.resize(tailCount);
            std::uint64_t* src = &*sorted;
            std::uint64_t* dst = scratch.data();
            bool inScratch = false;
            for (unsigned shift = 0u; shift < 64u; shift += 8u) {
                if (((diff >> shift) & 0xffu) == 0u) continue;
                std::array<std::uint32_t, 256> counts{};
                for (std::size_t i = 0; i < tailCount; ++i) ++counts[(src[i] >> shift) & 0xffu];
                std::uint32_t sum = 0u;
                for (auto& c : counts) {
                    const auto n = c;
                    c = sum;
                    sum += n;
                }
                for (std::size_t i = 0; i < tailCount; ++i) dst[counts[(src[i] >> shift) & 0xffu]++] = src[i];
                std::swap(src, dst);
                inScratch = !inScratch;
            }
            if (inScratch) std::memcpy(&*sorted, scratch.data(), tailCount * sizeof(std::uint64_t));
        }
    } else {
        std::sort(sorted, pages.end());
    }
    if (sorted != pages.begin()) {
        scratch.resize(pages.size());
        const auto end = std::merge(pages.begin(), sorted, sorted, pages.end(), scratch.begin());
        const auto uniqueEnd = std::unique(scratch.begin(), end);
        pages.assign(scratch.begin(), uniqueEnd);
        return;
    }
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
}

FastTlsScalar& wakingAhead() {
    static FastTlsScalar ahead;
    return ahead;
}

}

}

#endif
