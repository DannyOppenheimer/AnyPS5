#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LANDINGBYTES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LANDINGBYTES_HPP

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace AgcDriver::Unified::Loop {

class LandingBytes {
public:
    static constexpr std::size_t Room = 4096;
    static constexpr std::size_t WordBytes = 4;

    void Begin(std::uint64_t address) {
        first = address;
        last = address;
        covered = {};
    }

    [[nodiscard]] bool Takes(std::uint64_t address, std::uint64_t bytes) const {
        return address % WordBytes == 0u && bytes % WordBytes == 0u && bytes <= Room && address >= first && address <= last && address - first <= Room - bytes;
    }

    void Put(std::uint64_t address, std::span<const std::byte> source) {
        const auto at = static_cast<std::size_t>(address - first);
        std::memcpy(held.data() + at, source.data(), source.size());
        mark(at / WordBytes, source.size() / WordBytes);
        last = std::max(last, address + source.size());
    }

    template <typename Visit>
    void ForEachRun(const Visit& visit) const {
        const auto words = static_cast<std::size_t>(last - first) / WordBytes;
        for (auto word = next(0u, words, true); word < words;) {
            const auto end = next(word, words, false);
            visit(first + word * WordBytes, std::span<const std::byte>(held).subspan(word * WordBytes, (end - word) * WordBytes));
            word = next(end, words, true);
        }
    }

private:
    static constexpr std::size_t Words = Room / WordBytes;

    void mark(std::size_t word, std::size_t count) {
        while (count != 0u) {
            const auto bit = word % 64u;
            const auto many = std::min(count, 64u - bit);
            covered[word / 64u] |= (many == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << many) - 1u) << bit;
            word += many;
            count -= many;
        }
    }

    [[nodiscard]] std::size_t next(std::size_t word, std::size_t end, bool set) const {
        while (word < end) {
            const auto bits = (set ? covered[word / 64u] : ~covered[word / 64u]) >> (word % 64u);
            if (bits != 0u) return std::min(word + static_cast<std::size_t>(std::countr_zero(bits)), end);
            word = (word / 64u + 1u) * 64u;
        }
        return end;
    }

    std::uint64_t first = 0;
    std::uint64_t last = 0;
    std::array<std::uint64_t, Words / 64u> covered{};
    std::array<std::byte, Room> held{};
};

}

#endif
