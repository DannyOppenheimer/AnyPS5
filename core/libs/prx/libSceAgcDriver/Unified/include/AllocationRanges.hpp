#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ALLOCATIONRANGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ALLOCATIONRANGES_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

struct AllocationSpan {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

using AllocationLookup = std::optional<AllocationSpan> (*)(std::uint64_t address);
using AllocationChanges = bool (*)(std::uint64_t since, std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans, std::uint64_t& current);

template <AllocationLookup Lookup, AllocationChanges Changes>
class AllocationRanges {
public:
    static constexpr std::size_t Limit = 1024;
    static constexpr std::size_t ChangeLimit = 256;

    [[nodiscard]] std::optional<AllocationSpan> Find(std::uint64_t address, std::uint64_t generation) {
        if (generation != seen) refresh(generation);
        if (last < spans.size() && holds(spans[last], address)) return spans[last];
        const auto next = std::upper_bound(spans.begin(), spans.end(), address, [](std::uint64_t value, const AllocationSpan& span) { return value < span.begin; });
        if (next != spans.begin() && holds(*std::prev(next), address)) {
            last = static_cast<std::size_t>(std::prev(next) - spans.begin());
            return spans[last];
        }
        const auto found = Lookup(address);
        if (!found || !holds(*found, address)) return std::nullopt;
        if (spans.size() >= Limit) spans.clear();
        drop(found->begin, found->end, false);
        const auto at = std::lower_bound(spans.begin(), spans.end(), found->begin, [](const AllocationSpan& span, std::uint64_t value) { return span.begin < value; });
        last = static_cast<std::size_t>(spans.insert(at, *found) - spans.begin());
        return found;
    }

private:
    static bool holds(const AllocationSpan& span, std::uint64_t address) { return address >= span.begin && address < span.end; }

    void drop(std::uint64_t begin, std::uint64_t end, bool touching) {
        std::erase_if(spans, [&](const AllocationSpan& span) { return touching ? span.begin <= end && begin <= span.end : span.begin < end && begin < span.end; });
    }

    void refresh(std::uint64_t generation) {
        changes.clear();
        auto current = generation;
        if (spans.empty() || !Changes(seen, changes, current) || changes.size() > ChangeLimit) {
            spans.clear();
            seen = generation;
            return;
        }
        for (const auto& [begin, end] : changes) drop(begin, end, true);
        seen = current;
    }

    std::vector<AllocationSpan> spans;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changes;
    std::uint64_t seen = 0;
    std::size_t last = 0;
};

}

#endif
