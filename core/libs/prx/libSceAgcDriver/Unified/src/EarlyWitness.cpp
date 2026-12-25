#include "prx/libSceAgcDriver/Unified/include/EarlyResolve.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <shared_mutex>

namespace AgcDriver::Unified::EarlyResolve {

Witness Witness::Unknown() {
    Witness unknown;
    unknown.unsure = true;
    return unknown;
}

Witness Witness::Take(std::vector<Range> ranges, const Access& access) {
    Witness taken;
    std::erase_if(ranges, [](const Range& range) { return range.first == 0u || range.second == 0u; });
    std::ranges::sort(ranges);
    const auto repeated = std::ranges::unique(ranges);
    ranges.erase(repeated.begin(), repeated.end());
    taken.ranges = std::move(ranges);
    taken.drops = access.tableDrops();
    for (const auto& [address, size] : taken.ranges) {
        const auto follow = access.followed(address, size);
        if (follow == Follow::All) {
            taken.follows = true;
            continue;
        }
        const auto from = taken.bytes.size();
        if (follow == Follow::Part || size > MaxBytes - from) {
            taken.unsure = true;
            return taken;
        }
        taken.bytes.resize(from + static_cast<std::size_t>(size));
        if (!access.copy(address, std::span(taken.bytes).subspan(from)) || access.gpuWritten(address, size)) {
            taken.unsure = true;
            return taken;
        }
        taken.held.emplace_back(address, size);
    }
    return taken;
}

bool Witness::Covers(std::span<const Range> read) const {
    return std::ranges::all_of(read, [&](const Range& range) { return range.first == 0u || range.second == 0u || std::ranges::binary_search(ranges, range); });
}

Verdict Witness::Check(const Access& access) const {
    if (unsure) return Verdict::Unsure;
    if (follows && access.tableDrops() != drops) return Verdict::TableDropped;
    std::array<std::byte, 1024> live;
    std::size_t from = 0;
    for (const auto& [address, size] : held) {
        if (access.gpuWritten(address, size)) return Verdict::GpuWritten;
        for (std::uint64_t at = 0; at < size;) {
            const auto part = static_cast<std::size_t>(std::min<std::uint64_t>(live.size(), size - at));
            if (!access.copy(address + at, std::span(live).first(part)) || std::memcmp(live.data(), bytes.data() + from, part) != 0) return Verdict::Changed;
            from += part;
            at += part;
        }
    }
    return Verdict::Holds;
}

bool TurnKeepers::Add(std::uint64_t program) {
    std::lock_guard lock(mutex);
    if (std::ranges::find(programs, program) != programs.end() || programs.size() >= MaxPrograms) return false;
    programs.push_back(program);
    count.store(programs.size(), std::memory_order_release);
    return true;
}

bool TurnKeepers::Keeps(std::uint64_t program) const {
    if (count.load(std::memory_order_acquire) == 0u) return false;
    std::shared_lock lock(mutex);
    return programs.size() >= MaxPrograms || std::ranges::find(programs, program) != programs.end();
}

}
