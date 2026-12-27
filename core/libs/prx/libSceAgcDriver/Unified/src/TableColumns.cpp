#include "prx/libSceAgcDriver/Unified/include/TableColumns.hpp"

namespace AgcDriver::Unified::Tables {

void OwnerRuns::Move(const OwnerRuns& from, std::span<const std::uint32_t> previous, std::vector<std::uint32_t>& scratch) {
    constexpr auto none = ~std::uint32_t{0};
    const std::size_t end = from.runs.empty() ? 0u : from.runs.back().end;
    scratch.assign(end, none);
    for (std::size_t index = 0; index < from.runs.size(); ++index) {
        if (from.runs[index].block != nullptr) scratch[from.runs[index].begin] = static_cast<std::uint32_t>(index);
    }
    std::vector<Run> moved;
    moved.reserve(from.runs.size());
    for (std::size_t position = 0; position < previous.size();) {
        const auto source = previous[position];
        const auto index = source < end ? scratch[source] : none;
        if (index == none) {
            ++position;
            continue;
        }
        const auto& run = from.runs[index];
        const std::size_t length = run.end - run.begin;
        std::size_t matched = 1;
        while (matched < length && position + matched < previous.size() && previous[position + matched] == source + matched) ++matched;
        if (matched != length) {
            ++position;
            continue;
        }
        moved.push_back({static_cast<std::uint32_t>(position), static_cast<std::uint32_t>(position + length), run.block});
        position += length;
    }
    runs = std::move(moved);
    covered = 0;
}

}
