#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#if defined(ANYPS5_UNIFIED)
#include "prx/libSceAgcDriver/Unified/include/UploadScatter.hpp"

namespace AgcDriver {

struct VulkanDeviceTestAccess {
    static Graphics::Context ContextOf(const VulkanDevice& device) { return device.graphicsContext(); }
};

}

namespace {

using namespace AgcDriver::Graphics;
using AgcDriver::Unified::FlatUpload;
using AgcDriver::Unified::UploadScatter;

constexpr std::size_t TargetBytes = std::size_t{48} << 20u;
constexpr VkBufferUsageFlags TargetUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

struct Pieces {
    std::vector<std::byte> bytes;
    std::vector<FlatUpload> uploads;
};

std::unique_ptr<Pieces> makePieces(std::uint64_t target, std::size_t most, std::size_t largest, std::size_t gap, std::mt19937& random) {
    auto pieces = std::make_unique<Pieces>();
    std::vector<std::pair<std::size_t, std::size_t>> spans;
    std::size_t total = 0;
    for (std::size_t at = 4u * (random() % 64u); spans.size() < most;) {
        const auto size = std::min<std::size_t>(4u * (1u + random() % (largest / 4u)), UploadScatter::LargestPiece);
        if (at + size > TargetBytes) break;
        spans.emplace_back(at, size);
        total += size;
        at += size + 4u * (random() % (gap / 4u + 1u));
    }
    std::ranges::shuffle(spans, random);
    pieces->bytes.resize(total);
    for (auto& byte : pieces->bytes) byte = static_cast<std::byte>(random());
    std::size_t read = 0;
    for (const auto& [offset, size] : spans) {
        pieces->uploads.push_back({0u, offset, 0u, pieces->bytes.data() + read, size, target + offset});
        read += size;
    }
    return pieces;
}

struct Staged {
    std::unique_ptr<Buffer> buffer;
    std::size_t gathered = 0;
    std::uint32_t blocks = 0;
};

Staged stage(const Context& context, const Pieces& pieces) {
    Staged staged;
    for (const auto& upload : pieces.uploads) {
        Require(UploadScatter::Fits(upload), "upload scatter: a small aligned piece is refused");
        staged.gathered += upload.dataSize;
        staged.blocks += UploadScatter::BlocksOf(upload);
    }
    Require(UploadScatter::Holds(staged.gathered, staged.blocks), "upload scatter: the pieces do not fit the scratch buffer");
    const auto table = UploadScatter::TableOffset(staged.gathered);
    staged.buffer = std::make_unique<Buffer>(context, table + staged.blocks * sizeof(UploadScatter::Block), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    auto* block = reinterpret_cast<UploadScatter::Block*>(staged.buffer->Bytes().data() + table);
    std::size_t at = 0;
    for (const auto& upload : pieces.uploads) {
        std::memcpy(staged.buffer->Bytes().data() + at, upload.data, upload.dataSize);
        block = UploadScatter::Describe(block, at, upload);
        at += upload.dataSize;
    }
    return staged;
}

class Clock {
public:
    explicit Clock(const Context& context) : context(context) {
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        Check(context.Function<PFN_vkCreateQueryPool>("vkCreateQueryPool")(context.device, &info, nullptr, &pool), "vkCreateQueryPool upload scatter test");
    }
    ~Clock() { context.Function<PFN_vkDestroyQueryPool>("vkDestroyQueryPool")(context.device, pool, nullptr); }
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;

    void Start(VkCommandBuffer commands) {
        context.Function<PFN_vkCmdResetQueryPool>("vkCmdResetQueryPool")(commands, pool, 0, 2);
        stamp(commands, 0);
    }
    void Stop(VkCommandBuffer commands) { stamp(commands, 1); }
    double Microseconds() const {
        std::array<std::uint64_t, 2> ticks{};
        Check(context.Function<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults")(context.device, pool, 0, 2, sizeof(ticks), ticks.data(), sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults upload scatter test");
        return static_cast<double>(ticks[1] - ticks[0]) * context.limits.timestampPeriod / 1000.0;
    }

private:
    void stamp(VkCommandBuffer commands, std::uint32_t index) { context.Function<PFN_vkCmdWriteTimestamp>("vkCmdWriteTimestamp")(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, index); }

    const Context context;
    VkQueryPool pool = VK_NULL_HANDLE;
};

void readBack(const Context& context, VkCommandBuffer commands, const Buffer& target, const Buffer& result) {
    RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    CopyBuffer(context, commands, target.Handle(), 0, result.Handle(), 0, TargetBytes);
    RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
}

void testEveryByteLands(const Context& context, UploadScatter& scatter, const Buffer& target, Buffer& result, std::size_t most, std::size_t largest, std::size_t gap, std::uint32_t lists, std::uint32_t seed) {
    std::mt19937 random(seed);
    std::vector<std::byte> expected(TargetBytes, std::byte{0x5a});
    CommandBatch batch(context);
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(batch.Handle(), target.Handle(), 0, TargetBytes, 0x5a5a5a5au);
    std::vector<std::unique_ptr<Pieces>> held;
    std::vector<Staged> staged;
    std::size_t count = 0;
    scatter.Begin();
    for (std::uint32_t list = 0; list < lists; ++list) {
        held.push_back(makePieces(target.DeviceAddress(), most, largest, gap, random));
        Require(!UploadScatter::KeepNewest(held.back()->uploads), "upload scatter: pieces that lie apart are called overlapping");
        staged.push_back(stage(context, *held.back()));
        for (const auto& upload : held.back()->uploads) std::memcpy(expected.data() + upload.offset, upload.data, upload.dataSize);
        count += held.back()->uploads.size();
        RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        scatter.Record(batch.Handle(), staged.back().buffer->Handle(), 0, staged.back().gathered, staged.back().blocks);
    }
    readBack(context, batch.Handle(), target, result);
    batch.SubmitAndWait();
    const auto got = result.Bytes();
    if (std::memcmp(got.data(), expected.data(), TargetBytes) != 0) {
        const auto at = std::ranges::mismatch(got, expected).in1 - got.begin();
        Require(false, "upload scatter: byte " + std::to_string(at) + " is " + std::to_string(std::to_integer<int>(got[static_cast<std::size_t>(at)])) + ", expected " + std::to_string(std::to_integer<int>(expected[static_cast<std::size_t>(at)])));
    }
    std::printf("%zu pieces of up to %zu bytes in %u lists: every byte right\n", count, largest, lists);
}

void testMaskedWordsLand(const Context& context, UploadScatter& scatter, const Buffer& target, Buffer& result, std::size_t pages, std::uint32_t oneIn, std::uint32_t seed) {
    using AgcDriver::Unified::MaskedUpload;
    constexpr std::size_t Page = MaskedUpload::Words * sizeof(std::uint32_t);
    std::mt19937 random(seed);
    std::vector<std::byte> expected(TargetBytes, std::byte{0x5a});
    std::vector<std::byte> bytes(pages * Page);
    for (auto& byte : bytes) byte = static_cast<std::byte>(random());
    std::vector<MaskedUpload> masks(pages);
    std::size_t words = 0;
    std::uint32_t blocks = 0;
    for (std::size_t index = 0; index < pages; ++index) {
        auto& entry = masks[index];
        const auto at = index * 3u * Page;
        Require(at + 2u * Page <= TargetBytes, "upload scatter: too many masked pages for the test");
        entry.data = bytes.data() + index * Page;
        entry.device = target.DeviceAddress() + at;
        for (std::size_t word = 0; word < MaskedUpload::Words; ++word) {
            if (random() % oneIn != 0u) continue;
            entry.Mark(entry.guest + word * sizeof(std::uint32_t), sizeof(std::uint32_t));
            std::memcpy(expected.data() + at + word * sizeof(std::uint32_t), entry.data + word * sizeof(std::uint32_t), sizeof(std::uint32_t));
            ++words;
        }
        blocks += UploadScatter::BlocksOf(entry);
    }
    std::vector<FlatUpload> pieces;
    std::size_t gathered = 0;
    for (std::size_t index = 0; index < pages; ++index) {
        for (std::size_t word = random() % 16u; word + 8u < MaskedUpload::Words; word += 16u + random() % 64u) {
            const auto at = (index * 3u + 1u) * Page + word * sizeof(std::uint32_t);
            const auto size = (1u + random() % 8u) * sizeof(std::uint32_t);
            pieces.push_back({0u, 0u, 0u, bytes.data() + index * Page + word * sizeof(std::uint32_t), size, target.DeviceAddress() + at});
            std::memcpy(expected.data() + at, pieces.back().data, size);
            gathered += size;
            blocks += UploadScatter::BlocksOf(pieces.back());
        }
    }
    const auto pieceBytes = gathered;
    gathered += (blocks - pieces.size()) * UploadScatter::MaskedBytes;
    const auto table = UploadScatter::TableOffset(gathered);
    Buffer staged(context, table + blocks * sizeof(UploadScatter::Block), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    auto* const first = reinterpret_cast<UploadScatter::Block*>(staged.Bytes().data() + table);
    auto* block = first;
    std::size_t packed = 0;
    for (const auto& piece : pieces) {
        std::memcpy(staged.Bytes().data() + packed, piece.data, piece.dataSize);
        block = UploadScatter::Describe(block, packed, piece);
        packed += piece.dataSize;
    }
    block = UploadScatter::Describe(block, staged.Bytes().data(), pieceBytes, masks);
    Require(static_cast<std::uint32_t>(block - first) == blocks, "upload scatter: masked blocks are counted wrong");
    CommandBatch batch(context);
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(batch.Handle(), target.Handle(), 0, TargetBytes, 0x5a5a5a5au);
    RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    scatter.Begin();
    scatter.Record(batch.Handle(), staged.Handle(), 0, gathered, blocks);
    readBack(context, batch.Handle(), target, result);
    batch.SubmitAndWait();
    Require(std::memcmp(result.Bytes().data(), expected.data(), TargetBytes) == 0, "upload scatter: a masked page wrote other words than its own");
    std::printf("%zu masked pages with %zu words: every byte right\n", pages, words);
}

void compareTimes(const Context& context, UploadScatter& scatter, const Buffer& target, std::size_t most, std::size_t largest, std::size_t gap) {
    std::mt19937 random(7u);
    const auto pieces = makePieces(target.DeviceAddress(), most, largest, gap, random);
    const auto staged = stage(context, *pieces);
    std::vector<VkBufferCopy> regions;
    std::size_t at = 0;
    for (const auto& upload : pieces->uploads) {
        regions.push_back({at, upload.offset, upload.dataSize});
        at += upload.dataSize;
    }
    std::array<double, 2> best{1e9, 1e9};
    for (std::uint32_t round = 0; round < 6u; ++round) {
        for (const bool spread : {false, true}) {
            Clock clock(context);
            CommandBatch batch(context);
            clock.Start(batch.Handle());
            scatter.Begin();
            if (spread) scatter.Record(batch.Handle(), staged.buffer->Handle(), 0, staged.gathered, staged.blocks);
            else context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(batch.Handle(), staged.buffer->Handle(), target.Handle(), static_cast<std::uint32_t>(regions.size()), regions.data());
            RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            clock.Stop(batch.Handle());
            batch.SubmitAndWait();
            best[spread ? 1u : 0u] = std::min(best[spread ? 1u : 0u], clock.Microseconds());
        }
    }
    std::printf("%zu pieces, %.1f MiB: copied one by one %.0f us, spread by a compute job %.0f us\n", pieces->uploads.size(), static_cast<double>(staged.gathered) / 1048576.0, best[0], best[1]);
}

}

int main() {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        {
            const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(*device);
            const auto scatter = UploadScatter::Make(context);
            Require(scatter != nullptr, "upload scatter: no pipeline");
            const Buffer target(context, TargetBytes, TargetUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            Buffer result(context, TargetBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            testEveryByteLands(context, *scatter, target, result, 200u, 64u, 256u, 1u, 1u);
            testEveryByteLands(context, *scatter, target, result, 9000u, 2048u, 4096u, 1u, 2u);
            testEveryByteLands(context, *scatter, target, result, 100000u, 16u, 64u, 1u, 3u);
            testEveryByteLands(context, *scatter, target, result, 1500u, UploadScatter::LargestPiece, 8192u, 5u, 4u);
            testMaskedWordsLand(context, *scatter, target, result, 1u, 2u, 5u);
            testMaskedWordsLand(context, *scatter, target, result, 900u, 3u, 6u);
            testMaskedWordsLand(context, *scatter, target, result, 900u, 400u, 7u);
            compareTimes(context, *scatter, target, 24u, 4096u, 8192u);
            compareTimes(context, *scatter, target, 100u, 8192u, 8192u);
            compareTimes(context, *scatter, target, 1000u, 2048u, 4096u);
            compareTimes(context, *scatter, target, 8000u, 2048u, 4096u);
            compareTimes(context, *scatter, target, 1000u, UploadScatter::LargestPiece, 8192u);
            device->WaitIdle();
        }
        device.reset();
        std::puts("upload scatter tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
