#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMEPUBLISHES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMEPUBLISHES_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace AgcDriver::Unified::ConsumePublishes {

using GuestRanges = std::span<const std::pair<std::uint64_t, std::uint64_t>>;

class Scope {
public:
    Scope() noexcept;
    ~Scope() noexcept;
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void AnnounceEverything();
    void AnnouncePages(std::span<const std::uint64_t> pages);
    void Announce(std::span<const DirtyRange> ranges);
    void AnnounceSpans(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans);

private:
    std::uint32_t slot;
};

struct Cover {
    std::uint64_t submission = 0;
    std::uint64_t floor = 0;
};

[[nodiscard]] bool Covered(const Cover& cover) noexcept;
void NoteCovered(const Cover& cover) noexcept;
[[nodiscard]] bool ByRange();
[[nodiscard]] bool InFlight() noexcept;
void Await() noexcept;
void AwaitOver(GuestRanges ranges) noexcept;
[[nodiscard]] std::string CensusLine();

}

#endif
