#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "UnifiedComputeJobs.hpp"
#include <bit>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace ComputeJobs;
namespace Loop = AgcDriver::Unified::Loop;

constexpr std::uint32_t Threads = 32;
constexpr std::uint32_t RecordWords = 32;
constexpr std::uint32_t LayerWord = 1;
constexpr std::uint32_t ReferenceWord = 6;
constexpr std::uint32_t ResultWord = 8;
constexpr std::uint32_t Format16UNorm = 7;
constexpr std::uint32_t Type1D = 8;
constexpr std::uint32_t Type1DArray = 12;
constexpr std::uint32_t CompareLess = 1;
constexpr std::uint32_t Untouched = 0xdeadbeefu;
constexpr std::size_t TextureStride = 0x10000;
constexpr std::size_t RecordsBytes = Threads * RecordWords * sizeof(std::uint32_t);

struct Texture {
    const char* name;
    std::uint32_t width;
    std::uint32_t layers;
    bool array;
    bool comparesFirst;
};

constexpr std::array<Texture, 6> Textures{{
    {"1x1, sampled first", 1u, 1u, false, false},
    {"1x1, compared first", 1u, 1u, false, true},
    {"16x1, sampled first", 16u, 1u, false, false},
    {"16x1, compared first", 16u, 1u, false, true},
    {"16x1 with 3 layers, sampled first", 16u, 3u, true, false},
    {"16x1 with 3 layers, compared first", 16u, 3u, true, true},
}};
constexpr std::uint32_t Reads = 2;
constexpr std::size_t RecordsOffset = Textures.size() * TextureStride;
constexpr std::size_t BlockBytes = RecordsOffset + Textures.size() * Reads * TextureStride;

using Records = std::array<std::uint32_t, Threads * RecordWords>;
using Program = std::array<std::uint32_t, 64>;

alignas(256) constexpr Program SampleLine{
    0x34020087u, 0xe0301000u, 0x80000201u, 0xe0301018u, 0x80000801u, 0xbf8c3f70u,
    0x7e280308u, 0x7e2a0302u, 0xf09c0100u, 0x00610c15u, 0xbf8c3f70u, 0xe0701020u,
    0x80000c01u, 0xbf810000u,
};

alignas(256) constexpr Program CompareLine{
    0x34020087u, 0xe0301000u, 0x80000201u, 0xe0301018u, 0x80000801u, 0xbf8c3f70u,
    0x7e280308u, 0x7e2a0302u, 0xf0bc0100u, 0x00610c14u, 0xbf8c3f70u, 0xe0701020u,
    0x80000c01u, 0xbf810000u,
};

alignas(256) constexpr Program SampleLineArray{
    0x34020087u, 0xe0301000u, 0x80000201u, 0xe0301004u, 0x80000301u, 0xe0301018u, 0x80000801u, 0xbf8c3f70u,
    0x7e280308u, 0x7e2a0302u, 0x7e2c0303u, 0xf09c0120u, 0x00610c15u, 0xbf8c3f70u, 0xe0701020u, 0x80000c01u,
    0xbf810000u,
};

alignas(256) constexpr Program CompareLineArray{
    0x34020087u, 0xe0301000u, 0x80000201u, 0xe0301004u, 0x80000301u, 0xe0301018u, 0x80000801u, 0xbf8c3f70u,
    0x7e280308u, 0x7e2a0302u, 0x7e2c0303u, 0xf0bc0120u, 0x00610c14u, 0xbf8c3f70u, 0xe0701020u, 0x80000c01u,
    0xbf810000u,
};

alignas(64) std::atomic<std::uint32_t> Finished{0};
std::array<Header, 4> Headers{};

[[nodiscard]] std::size_t recordsAt(std::uint32_t texture, bool compares) { return RecordsOffset + (texture * Reads + (compares ? 1u : 0u)) * TextureStride; }

[[nodiscard]] std::uint32_t columnOf(const Texture& texture, std::uint32_t thread) { return (thread * 7u + 3u) % texture.width; }

[[nodiscard]] std::uint32_t layerOf(const Texture& texture, std::uint32_t thread) { return thread / 7u % texture.layers; }

[[nodiscard]] std::uint16_t texelOf(const Texture& texture, std::uint32_t layer, std::uint32_t column) { return static_cast<std::uint16_t>((layer * texture.width + column + 1u) * 1200u); }

[[nodiscard]] float texelRead(const Texture& texture, std::uint32_t thread) { return static_cast<float>(texelOf(texture, layerOf(texture, thread), columnOf(texture, thread))) / 65535.0f; }

[[nodiscard]] bool referenceIsBelow(std::uint32_t thread) { return (thread & 1u) == 0u; }

[[nodiscard]] std::array<std::uint32_t, 8> imageOf(const Texture& texture, std::uint64_t address) {
    const auto last = texture.width - 1u;
    return {Low(address >> 8u), (High(address) >> 8u) | Format16UNorm << 20u | (last & 3u) << 30u, last >> 2u, 0xfacu | (texture.array ? Type1DArray : Type1D) << 28u, texture.layers - 1u, 0u, 0u, 0u};
}

void FillTexture(const GuestBlock& block, std::uint32_t index) {
    const auto& texture = Textures[index];
    const auto offset = index * TextureStride;
    const auto geometry = AgcDriver::Graphics::DescribeSurface(AgcDriver::Graphics::DecodeTextureResource(imageOf(texture, block.Address(offset))));
    Require(geometry.guestBytes <= TextureStride, "a texture does not fit its place");
    for (std::uint32_t layer = 0; layer < texture.layers; ++layer) {
        for (std::uint32_t column = 0; column < texture.width; ++column) {
            const auto texel = texelOf(texture, layer, column);
            std::memcpy(block.Data(offset + geometry.GuestLayerOffset(layer) + geometry.mips.at(0).tiledOffset + column * sizeof(texel)), &texel, sizeof(texel));
        }
    }
}

void FillRecords(const GuestBlock& block, std::uint32_t index, bool compares) {
    const auto& texture = Textures[index];
    Records records;
    records.fill(Untouched);
    for (std::uint32_t thread = 0; thread < Threads; ++thread) {
        const auto halfStep = referenceIsBelow(thread) ? -600.0f / 65535.0f : 600.0f / 65535.0f;
        auto* record = records.data() + thread * RecordWords;
        record[0] = std::bit_cast<std::uint32_t>((static_cast<float>(columnOf(texture, thread)) + 0.5f) / static_cast<float>(texture.width));
        record[LayerWord] = std::bit_cast<std::uint32_t>(static_cast<float>(layerOf(texture, thread)));
        record[ReferenceWord] = std::bit_cast<std::uint32_t>(texelRead(texture, thread) + halfStep);
    }
    std::memcpy(block.Data(recordsAt(index, compares)), records.data(), sizeof(records));
}

void AppendRead(std::vector<std::uint32_t>& commands, const GuestBlock& block, std::uint32_t index, bool compares) {
    const auto& texture = Textures[index];
    const auto& program = texture.array ? (compares ? CompareLineArray : SampleLineArray) : (compares ? CompareLine : SampleLine);
    std::array<std::uint32_t, 16> user{};
    std::ranges::copy(DescriptorOf(block.Address(recordsAt(index, compares)), RecordsBytes), user.begin());
    std::ranges::copy(imageOf(texture, block.Address(index * TextureStride)), user.begin() + 4);
    user[12] = (compares ? CompareLess : 0u) << 12u;
    user[13] = 0xfffu << 12u;
    user[14] = 1u << 26u;
    AppendProgram(commands, AddressOf(program.data()), Threads, user);
    AppendDispatch(commands);
    AppendBarrier(commands);
}

[[nodiscard]] std::uint32_t WrongReads(const GuestBlock& block, std::uint32_t index, bool compares) {
    const auto& texture = Textures[index];
    Records records{};
    AgcDriver::GuestMemory::Read(block.Address(recordsAt(index, compares)), std::as_writable_bytes(std::span(records)), 4);
    std::uint32_t wrong = 0;
    for (std::uint32_t thread = 0; thread < Threads; ++thread) {
        const auto word = records[thread * RecordWords + ResultWord];
        const auto wanted = compares ? (referenceIsBelow(thread) ? 1.0f : 0.0f) : texelRead(texture, thread);
        const auto found = std::bit_cast<float>(word);
        if (word != Untouched && found >= wanted - 1.0f / 131072.0f && found <= wanted + 1.0f / 131072.0f) continue;
        if (wrong++ == 0u) std::printf("%s: thread %u %s %s, wanted %f\n", texture.name, thread, compares ? "compared" : "sampled", word == Untouched ? "nothing" : std::to_string(found).c_str(), static_cast<double>(wanted));
    }
    return wrong;
}

}

int main() {
    try {
        std::uint32_t header = 0;
        for (const auto* program : {&SampleLine, &CompareLine, &SampleLineArray, &CompareLineArray}) RegisterProgram(Headers[header++], *program, program->data());
        static const GuestBlock block(BlockBytes);
        std::vector<std::uint32_t> commands;
        AppendFlatGroups(commands);
        AppendBarrier(commands);
        for (std::uint32_t index = 0; index < Textures.size(); ++index) {
            FillTexture(block, index);
            for (const bool compares : {Textures[index].comparesFirst, !Textures[index].comparesFirst}) {
                FillRecords(block, index, compares);
                AppendRead(commands, block, index, compares);
            }
        }
        Submit(commands, Finished, 1u);
        AwaitFinished(Finished, 1u);
        Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
        std::uint32_t wrong = 0;
        for (std::uint32_t index = 0; index < Textures.size(); ++index) {
            for (const bool compares : {false, true}) wrong += WrongReads(block, index, compares);
        }
        const auto counts = Loop::Counts();
        AgcDriverShutdown_nid_postfix();
        std::printf("%llu dispatches, %llu refused, %u wrong reads\n", static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), wrong);
        if (wrong != 0u || counts.refused != 0u) return 1;
        std::puts("unified line compare tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}

#else
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
