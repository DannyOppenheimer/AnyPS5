#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PENDINGFILTER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PENDINGFILTER_HPP

#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <utility>

namespace AgcDriver::Unified {

class PendingFilter {
public:
    static constexpr unsigned GranuleShift = 14;
    static constexpr std::uint64_t Granules = std::uint64_t{1} << 17u;

    void Add(std::uint64_t begin, std::uint64_t end);
    void Clear();
    [[nodiscard]] bool Any() const { return any.load(std::memory_order_acquire); }
    [[nodiscard]] bool MayOverlap(std::uint64_t begin, std::uint64_t end) const;
    [[nodiscard]] bool MayOverlap(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;

private:
    static constexpr std::size_t Words = Granules / 64u;

    std::atomic<bool> any{false};
    std::array<std::atomic<std::uint64_t>, Words> words{};
    std::array<std::uint64_t, Words / 64u> touched{};
};

}

#endif
