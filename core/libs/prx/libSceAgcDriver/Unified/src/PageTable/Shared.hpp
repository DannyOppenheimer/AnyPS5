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
    const auto sorted = std::is_sorted_until(pages.begin(), pages.end());
    std::sort(sorted, pages.end());
    std::inplace_merge(pages.begin(), sorted, pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
}

FastTlsScalar& wakingAhead() {
    static FastTlsScalar ahead;
    return ahead;
}

}

}

#endif
