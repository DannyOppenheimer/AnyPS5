#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCORE_COMPAREDPAGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_MEMORYCORE_COMPAREDPAGES_HPP

#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace AgcDriver::Unified {

class ComparedPages {
public:
    static constexpr std::size_t Most = 64;

    struct Moment {
        std::uint64_t compares = 0;
        std::uint64_t viewWrites = 0;
        std::uint64_t allocations = 0;

        bool operator==(const Moment&) const = default;
    };

    void Begin(const Moment& now) {
        moment = now;
        count = 0;
        asked = 0;
    }
    [[nodiscard]] std::array<std::byte, PageBytes>& Slot() { return bytes[count]; }
    void Keep(std::uint64_t page) {
        for (std::size_t index = 0; index < count; ++index) {
            if (pages[index] == page) pages[index] = 0u;
        }
        if (count < Most) pages[count++] = page;
    }
    [[nodiscard]] bool HoldsAt(const Moment& now) const { return count != 0u && moment == now; }
    [[nodiscard]] const std::byte* Find(std::uint64_t page) {
        for (std::size_t step = 0; step < count; ++step) {
            const auto index = asked + step < count ? asked + step : asked + step - count;
            if (pages[index] != page) continue;
            asked = index;
            return bytes[index].data();
        }
        return nullptr;
    }

private:
    Moment moment;
    std::size_t count = 0;
    std::size_t asked = 0;
    std::array<std::uint64_t, Most> pages{};
    std::array<std::array<std::byte, PageBytes>, Most + 1u> bytes{};
};

}

#endif
