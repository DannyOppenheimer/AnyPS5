#include "prx/libSceAgcDriver/Unified/include/PendingFilter.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <string_view>

namespace AgcDriver::Unified {

namespace {

template <typename Visit>
bool anyWord(std::uint64_t begin, std::uint64_t end, const Visit& visit) {
    if (end <= begin) return false;
    const auto first = begin >> PendingFilter::GranuleShift;
    const auto last = std::min((end - 1u) >> PendingFilter::GranuleShift, first + PendingFilter::Granules - 1u);
    for (auto at = first; at <= last;) {
        const auto bit = at & 63u;
        const auto count = std::min<std::uint64_t>(64u - bit, last - at + 1u);
        const auto mask = (count == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1u) << bit;
        if (visit(static_cast<std::size_t>((at & (PendingFilter::Granules - 1u)) >> 6u), mask)) return true;
        at += count;
    }
    return false;
}

}

bool PendingFilter::Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_PENDING_FILTER");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return enabled;
}

void PendingFilter::Add(std::uint64_t begin, std::uint64_t end) {
    static_cast<void>(anyWord(begin, end, [&](std::size_t word, std::uint64_t mask) {
        const auto held = words[word].load(std::memory_order_relaxed);
        if ((held & mask) == mask) return false;
        touched[word >> 6u] |= std::uint64_t{1} << (word & 63u);
        words[word].store(held | mask, std::memory_order_release);
        return false;
    }));
}

void PendingFilter::Clear() {
    for (std::size_t group = 0; group < touched.size(); ++group) {
        for (auto left = std::exchange(touched[group], 0u); left != 0u; left &= left - 1u) {
            words[group * 64u + static_cast<std::size_t>(std::countr_zero(left))].store(0u, std::memory_order_release);
        }
    }
}

bool PendingFilter::MayOverlap(std::uint64_t begin, std::uint64_t end) const {
    return anyWord(begin, end, [&](std::size_t word, std::uint64_t mask) { return (words[word].load(std::memory_order_acquire) & mask) != 0u; });
}

bool PendingFilter::MayOverlap(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    return std::ranges::any_of(ranges, [&](const auto& range) { return MayOverlap(range.first, range.second); });
}

}
