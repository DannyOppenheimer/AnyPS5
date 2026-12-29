#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TOUCHES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TOUCHES_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace AgcDriver::Unified::Resolve {
struct ResolvedDraw;
}

namespace AgcDriver::Unified::DrawPacks {
struct Pack;
}

namespace AgcDriver::Unified::Touches {

class List {
public:
    static constexpr std::size_t Limit = 62;
    static constexpr std::uint64_t Line = 64;

    void Clear() { count = 0; }
    void Add(std::uint64_t address, std::uint64_t bytes, std::uint64_t most);
    [[nodiscard]] std::span<const std::uint64_t> Lines() const { return std::span(lines).first(count); }

private:
    std::array<std::uint64_t, Limit> lines{};
    std::uint32_t count = 0;
};

struct Upcoming {
    const void* item = nullptr;
    const Resolve::ResolvedDraw* draw = nullptr;
    const Resolve::ResolvedDraw* listed = nullptr;
    const DrawPacks::Pack* pack = nullptr;
    const DrawPacks::Pack* asked = nullptr;
};

[[nodiscard]] bool Enabled();
void Collect(Resolve::ResolvedDraw& draw);
void Prefetch(const Upcoming& upcoming);

}

#endif
