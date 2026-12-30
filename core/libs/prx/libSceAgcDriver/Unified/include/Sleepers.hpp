#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SLEEPERS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SLEEPERS_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

class GpuWritten;

namespace Resolve {
struct ResolvedDraw;
}

namespace Sleepers {

inline constexpr std::uint64_t MostScannedBytes = 64ull << 10u;

using Reads = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

class PointerSearch {
public:
    void Begin(const Resolve::ResolvedDraw& operation);
    void In(const PageTable& pages, std::span<const std::byte> bytes);
    void InWords(const PageTable& pages);
    [[nodiscard]] std::span<const std::uint64_t> Halves() const { return halves; }

private:
    [[nodiscard]] bool startsABuffer(std::uint64_t address);

    const Resolve::ResolvedDraw* asked = nullptr;
    bool knowsStarts = false;
    std::vector<std::uint64_t> starts;
    std::vector<std::uint64_t> halves;
};

[[nodiscard]] bool ReadsThroughAddresses(const Resolve::ResolvedDraw& operation);
[[nodiscard]] bool PointsToNone(const PageTable& pages, const GpuWritten& written, const Resolve::ResolvedDraw& operation, PointerSearch& search, Reads& left);

}

}

#endif
