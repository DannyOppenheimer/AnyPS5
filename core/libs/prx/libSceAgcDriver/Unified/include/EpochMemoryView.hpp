#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_EPOCHMEMORYVIEW_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_EPOCHMEMORYVIEW_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace AgcDriver::Unified::EpochView {

inline constexpr std::uint64_t BlockShift = 16u;
inline constexpr std::uint64_t BlockBytes = std::uint64_t{1} << BlockShift;
inline constexpr std::uint64_t RegionBlocks = 64u;
inline constexpr std::uint64_t RegionShift = BlockShift + 6u;
inline constexpr std::uint64_t RegionBytes = std::uint64_t{1} << RegionShift;
inline constexpr std::size_t DirectorySlots = 16384u;
inline constexpr std::uint16_t NoRegion = 0xffffu;

[[nodiscard]] inline bool Enabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_EPOCH_PLANNER");
        return value == nullptr || value[0] == '\0' || value[0] != '0';
    }();
    return enabled;
}

class AttentionMap {
public:
    AttentionMap() {
        directory.fill(NoRegion);
        words.reserve(128u);
        touchedDirs.reserve(128u);
    }

    void Clear() noexcept {
        for (const auto slot : touchedDirs) directory[slot] = NoRegion;
        touchedDirs.clear();
        words.clear();
        any = false;
    }

    [[nodiscard]] bool Empty() const noexcept { return !any; }

    void Mark(std::uint64_t begin, std::uint64_t end) {
        if (end <= begin) return;
        const std::uint64_t firstBlock = begin >> BlockShift;
        const std::uint64_t lastBlock = (end - 1u) >> BlockShift;
        const std::uint64_t firstRegion = firstBlock >> 6u;
        const std::uint64_t lastRegion = lastBlock >> 6u;
        any = true;
        for (std::uint64_t region = firstRegion; region <= lastRegion; ++region) {
            const std::size_t slot = static_cast<std::size_t>(region & (DirectorySlots - 1u));
            std::uint16_t idx = directory[slot];
            if (idx == NoRegion) {
                if (words.size() >= NoRegion) return;
                idx = static_cast<std::uint16_t>(words.size());
                directory[slot] = idx;
                touchedDirs.push_back(static_cast<std::uint16_t>(slot));
                words.push_back(0u);
            }
            const std::uint32_t lo = region == firstRegion ? static_cast<std::uint32_t>(firstBlock & 63u) : 0u;
            const std::uint32_t hi = region == lastRegion ? static_cast<std::uint32_t>(lastBlock & 63u) : 63u;
            const std::uint32_t count = hi - lo + 1u;
            const std::uint64_t mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << lo;
            words[idx] |= mask;
        }
    }

    [[nodiscard]] bool MayOverlap(std::uint64_t begin, std::uint64_t end) const noexcept {
        if (!any || end <= begin) return false;
        const std::uint64_t firstBlock = begin >> BlockShift;
        const std::uint64_t lastBlock = (end - 1u) >> BlockShift;
        const std::uint64_t firstRegion = firstBlock >> 6u;
        const std::uint64_t lastRegion = lastBlock >> 6u;
        for (std::uint64_t region = firstRegion; region <= lastRegion; ++region) {
            const std::uint16_t idx = directory[static_cast<std::size_t>(region & (DirectorySlots - 1u))];
            if (idx == NoRegion) continue;
            const std::uint32_t lo = region == firstRegion ? static_cast<std::uint32_t>(firstBlock & 63u) : 0u;
            const std::uint32_t hi = region == lastRegion ? static_cast<std::uint32_t>(lastBlock & 63u) : 63u;
            const std::uint32_t count = hi - lo + 1u;
            const std::uint64_t mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << lo;
            if ((words[idx] & mask) != 0u) return true;
        }
        return false;
    }

    [[nodiscard]] std::size_t TouchedRegions() const noexcept { return words.size(); }

private:
    std::array<std::uint16_t, DirectorySlots> directory;
    std::vector<std::uint16_t> touchedDirs;
    std::vector<std::uint64_t> words;
    bool any = false;
};

struct RegionBits {
    std::uint64_t regionBase = 0;
    std::uint64_t mapped64k = 0;
    std::uint64_t gpuWritten = 0;
    std::uint64_t sharedPage = 0;
    std::uint64_t hostReadable = 0;
};

struct ImmutableEpochView {
    std::uint64_t epochId = 0;
    std::uint64_t windowBase = 0;
    std::uint64_t windowEnd = 0;
    std::uint64_t windowDeviceAddr = 0;
    std::uint64_t windowHandle = 0;
    std::array<std::uint16_t, DirectorySlots> dirIndex{};
    std::vector<RegionBits> regions;

    ImmutableEpochView() {
        dirIndex.fill(NoRegion);
    }

    void Reset(std::uint64_t nextEpoch) noexcept {
        for (const auto& r : regions) dirIndex[static_cast<std::size_t>((r.regionBase >> RegionShift) & (DirectorySlots - 1u))] = NoRegion;
        regions.clear();
        epochId = nextEpoch;
    }

    void MarkMapped(std::uint64_t begin, std::uint64_t end) {
        markField(begin, end, &RegionBits::mapped64k);
    }

    void MarkGpuWritten(std::uint64_t begin, std::uint64_t end) {
        markField(begin, end, &RegionBits::gpuWritten);
    }

    void MarkHostReadable(std::uint64_t begin, std::uint64_t end) {
        markField(begin, end, &RegionBits::hostReadable);
    }

    [[nodiscard]] bool AllMapped(std::uint64_t begin, std::uint64_t end) const noexcept {
        if (end <= begin || windowDeviceAddr == 0u || begin < windowBase || end > windowEnd) return false;
        const std::uint64_t firstBlock = begin >> BlockShift;
        const std::uint64_t lastBlock = (end - 1u) >> BlockShift;
        const std::uint64_t firstRegion = firstBlock >> 6u;
        const std::uint64_t lastRegion = lastBlock >> 6u;
        for (std::uint64_t region = firstRegion; region <= lastRegion; ++region) {
            const std::uint16_t idx = dirIndex[static_cast<std::size_t>(region & (DirectorySlots - 1u))];
            if (idx == NoRegion) return false;
            const auto& bits = regions[idx];
            if (bits.regionBase != (region << RegionShift)) return false;
            const std::uint32_t lo = region == firstRegion ? static_cast<std::uint32_t>(firstBlock & 63u) : 0u;
            const std::uint32_t hi = region == lastRegion ? static_cast<std::uint32_t>(lastBlock & 63u) : 63u;
            const std::uint32_t count = hi - lo + 1u;
            const std::uint64_t mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << lo;
            if ((bits.mapped64k & mask) != mask) return false;
        }
        return true;
    }

    [[nodiscard]] bool AnyGpuWritten(std::uint64_t begin, std::uint64_t end) const noexcept {
        if (end <= begin) return false;
        const std::uint64_t firstBlock = begin >> BlockShift;
        const std::uint64_t lastBlock = (end - 1u) >> BlockShift;
        const std::uint64_t firstRegion = firstBlock >> 6u;
        const std::uint64_t lastRegion = lastBlock >> 6u;
        for (std::uint64_t region = firstRegion; region <= lastRegion; ++region) {
            const std::uint16_t idx = dirIndex[static_cast<std::size_t>(region & (DirectorySlots - 1u))];
            if (idx == NoRegion) continue;
            const auto& bits = regions[idx];
            if (bits.regionBase != (region << RegionShift)) return true;
            const std::uint32_t lo = region == firstRegion ? static_cast<std::uint32_t>(firstBlock & 63u) : 0u;
            const std::uint32_t hi = region == lastRegion ? static_cast<std::uint32_t>(lastBlock & 63u) : 63u;
            const std::uint32_t count = hi - lo + 1u;
            const std::uint64_t mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << lo;
            if ((bits.gpuWritten & mask) != 0u) return true;
        }
        return false;
    }

private:
    void markField(std::uint64_t begin, std::uint64_t end, std::uint64_t RegionBits::*field) {
        if (end <= begin) return;
        const std::uint64_t firstBlock = begin >> BlockShift;
        const std::uint64_t lastBlock = (end - 1u) >> BlockShift;
        const std::uint64_t firstRegion = firstBlock >> 6u;
        const std::uint64_t lastRegion = lastBlock >> 6u;
        for (std::uint64_t region = firstRegion; region <= lastRegion; ++region) {
            const std::size_t slot = static_cast<std::size_t>(region & (DirectorySlots - 1u));
            const std::uint64_t base = region << RegionShift;
            std::uint16_t idx = dirIndex[slot];
            if (idx == NoRegion) {
                if (regions.size() >= NoRegion) return;
                idx = static_cast<std::uint16_t>(regions.size());
                dirIndex[slot] = idx;
                regions.push_back(RegionBits{base, 0u, 0u, 0u, 0u});
            } else if (regions[idx].regionBase != base) {
                continue;
            }
            const std::uint32_t lo = region == firstRegion ? static_cast<std::uint32_t>(firstBlock & 63u) : 0u;
            const std::uint32_t hi = region == lastRegion ? static_cast<std::uint32_t>(lastBlock & 63u) : 63u;
            const std::uint32_t count = hi - lo + 1u;
            const std::uint64_t mask = (count == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1u)) << lo;
            regions[idx].*field |= mask;
        }
    }
};

}

#endif
