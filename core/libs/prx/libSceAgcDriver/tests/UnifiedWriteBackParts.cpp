#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Unified/include/WriteBackParts.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using AgcDriver::Graphics::DescribeSurface;
using AgcDriver::Graphics::GuestTextureResource;
using AgcDriver::Graphics::TextureDimension;
using AgcDriver::Graphics::TextureTileMode;
using AgcDriver::Unified::Images::GuestSpans;
using AgcDriver::Unified::Images::SplitWriteBack;
using AgcDriver::Unified::Images::TakeAskedBlocks;
using AgcDriver::Unified::Images::WriteBackPart;

constexpr std::uint64_t Block = 0x10000;
int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void testAskedBlocksLeaveTheRest() {
    GuestSpans live{{Block * 16u, Block * 32u}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> asked{{{Block * 20u + 100u, 8u}}};
    const auto taken = TakeAskedBlocks(live, asked);
    Expect(taken == GuestSpans{{Block * 20u, Block * 21u}}, "a small read takes its block");
    Expect(live == GuestSpans{{Block * 16u, Block * 20u}, {Block * 21u, Block * 32u}}, "the other blocks stay");
    Expect(TakeAskedBlocks(live, asked).empty(), "a block is taken once");
}

void testBlocksStopAtTheLiveEdge() {
    GuestSpans live{{Block * 4u + 512u, Block * 5u + 256u}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 2> asked{{{Block * 5u + 128u, 64u}, {Block * 4u, 16u}}};
    const auto taken = TakeAskedBlocks(live, asked);
    Expect(taken == GuestSpans{{Block * 5u, Block * 5u + 256u}}, "only live bytes are taken, and a read beside them takes nothing");
    Expect(live == GuestSpans{{Block * 4u + 512u, Block * 5u}}, "the live bytes before the block stay");
}

void testRandomAsksMatchABitmap() {
    std::uint32_t state = 12345u;
    const auto next = [&](std::uint32_t limit) {
        state = state * 1664525u + 1013904223u;
        return (state >> 8u) % limit;
    };
    constexpr std::uint64_t unit = 0x1000;
    constexpr std::uint32_t units = 16u * 24u;
    for (std::uint32_t round = 0; round < 2000u; ++round) {
        std::vector<std::uint8_t> state0(units, 0u);
        GuestSpans live;
        for (std::uint32_t at = next(20u); at < units;) {
            const auto length = std::min(1u + next(60u), units - at);
            live.emplace_back(at * unit, (at + length) * unit);
            for (std::uint32_t index = at; index < at + length; ++index) state0[index] = 1u;
            at += length + 1u + next(40u);
        }
        std::vector<std::pair<std::uint64_t, std::uint64_t>> asked;
        for (std::uint32_t count = next(4u) + 1u; count != 0u; --count) {
            const auto at = next(units);
            asked.emplace_back(at * unit, std::uint64_t{next(30u)} * unit);
        }
        auto expected = state0;
        for (const auto& [address, size] : asked) {
            bool touches = false;
            for (std::uint64_t index = address / unit; index < (address + size) / unit && index < units; ++index) touches = touches || state0[index] != 0u;
            if (!touches) continue;
            const auto first = address / Block * 16u;
            const auto last = (address + size + Block - 1u) / Block * 16u;
            for (auto index = first; index < last && index < units; ++index) {
                if (expected[index] == 1u) expected[index] = 2u;
            }
        }
        const auto taken = TakeAskedBlocks(live, asked);
        std::vector<std::uint8_t> got(units, 0u);
        const auto mark = [&](const GuestSpans& spans, std::uint8_t value) {
            for (const auto& [begin, end] : spans) {
                for (auto index = begin / unit; index < end / unit; ++index) got[index] = static_cast<std::uint8_t>(got[index] + value);
            }
        };
        mark(live, 1u);
        mark(taken, 2u);
        if (got != expected) {
            Expect(false, "random asks match the bitmap");
            return;
        }
    }
}

GuestTextureResource arrayImage() {
    GuestTextureResource resource{};
    resource.baseAddress = 0x100000000ull;
    resource.width = 1024u;
    resource.height = 1024u;
    resource.depthOrLastArray = 1u;
    resource.mipCount = 11u;
    resource.lastLevel = 10u;
    resource.tileMode = TextureTileMode::kR64KBX;
    resource.dimension = TextureDimension::k2DArray;
    resource.format = 36u;
    resource.dstSelX = 4u;
    resource.dstSelY = 5u;
    resource.dstSelZ = 6u;
    resource.dstSelW = 7u;
    return resource;
}

void testPartsStayInsideTheAskedBytes() {
    const auto resource = arrayImage();
    const auto geometry = DescribeSurface(resource);
    const auto elementBytes = AgcDriver::Graphics::BytesPerElement(resource.format);
    std::vector<WriteBackPart> parts;
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> whole{{{0u, geometry.guestBytes}}};
    Expect(SplitWriteBack(geometry, resource.tileMode, elementBytes, 2u, 0u, whole, parts), "a whole image is split");
    Expect(parts.size() == geometry.mips.size() * 2u, "a whole image is one part a level and layer");
    Expect(std::ranges::all_of(parts, [](const auto& part) { return part.window.rangeEnd == 0xffffffffu && part.window.rowEnd == 0u; }), "a wholly asked level has no window");
    for (std::uint64_t at = 0; at + Block <= geometry.guestBytes; at += Block) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> one{{{at, at + Block}}};
        Expect(SplitWriteBack(geometry, resource.tileMode, elementBytes, 2u, 0u, one, parts), "one block is split");
        std::uint64_t elements = 0;
        for (const auto& part : parts) {
            const auto& mip = geometry.mips[part.level];
            const auto rows = std::min(part.window.rowEnd != 0u ? part.window.rowEnd : mip.height, mip.height) - part.window.rowBegin;
            const auto columns = std::min(part.window.columnEnd != 0u ? part.window.columnEnd : mip.width, mip.width) - part.window.columnBegin;
            if (!mip.tail) elements += static_cast<std::uint64_t>(rows) * columns;
        }
        Expect(elements * elementBytes <= Block, "one block costs no more than its own elements");
    }
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> odd{{{2u, 1026u}}};
    Expect(!SplitWriteBack(geometry, resource.tileMode, elementBytes, 2u, 0u, odd, parts), "a cut through an element is refused");
}

}

int main() {
    testAskedBlocksLeaveTheRest();
    testBlocksStopAtTheLiveEdge();
    testRandomAsksMatchABitmap();
    testPartsStayInsideTheAskedBytes();
    if (failures == 0) std::puts("unified write-back parts: ok");
    return failures == 0 ? 0 : 1;
}
