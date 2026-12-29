#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#if defined(ANYPS5_UNIFIED)
#include "prx/libSceAgcDriver/Unified/include/SampleFold.hpp"

namespace AgcDriver {

struct VulkanDeviceTestAccess {
    static Graphics::Context ContextOf(const VulkanDevice& device) { return device.graphicsContext(); }
};

}

namespace {

using namespace AgcDriver::Graphics;
using AgcDriver::Unified::SampleFold;

constexpr std::uint32_t Segments = 1024;
constexpr std::uint32_t Dumps = 1024;
constexpr std::size_t HeaderWords = 4;
constexpr std::size_t ListOffset = HeaderWords * sizeof(std::uint32_t) + Segments * sizeof(std::uint64_t);
constexpr std::size_t QueryBytes = 288;
constexpr std::uint64_t Untouched = 0xa5a5a5a5a5a5a5a5ull;
constexpr VkBufferUsageFlags Usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

struct Group {
    std::uint32_t dumps = 0;
    std::uint32_t lastSegment = 0;
};

void testAgainstModel(const Context& context, const SampleFold& fold, std::uint32_t dumps, std::uint32_t segments, std::uint32_t groups, std::uint32_t seed) {
    std::mt19937_64 random(seed);
    Buffer counter(context, ListOffset + Dumps * 4u * sizeof(std::uint32_t), Usage);
    Buffer targets(context, (Dumps / 2u + 1u) * QueryBytes, Usage);
    auto* const results = reinterpret_cast<std::uint64_t*>(targets.Bytes().data());
    const auto slots = targets.Bytes().size() / sizeof(std::uint64_t);
    std::fill_n(results, slots, Untouched);
    std::vector<std::uint64_t> expected(slots, Untouched);
    const std::uint64_t before = random() & 0xffffffffffull;
    std::memcpy(counter.Bytes().data(), &before, sizeof(before));
    std::vector<std::uint64_t> passed(segments);
    for (auto& samples : passed) samples = random() % 5u == 0u ? 0u : random() % 7u == 0u ? 0xffffffffull - random() % 3u : random() % 9000000u;
    if (!passed.empty()) std::memcpy(counter.Bytes().data() + HeaderWords * sizeof(std::uint32_t), passed.data(), passed.size() * sizeof(std::uint64_t));
    std::vector<std::uint32_t> places(dumps);
    for (std::uint32_t at = 0; at < dumps; ++at) places[at] = at;
    std::ranges::shuffle(places, random);
    std::vector<std::uint32_t> ends(dumps);
    for (auto& end : ends) end = segments == 0u ? 0u : static_cast<std::uint32_t>(random() % (segments + 1u));
    std::ranges::sort(ends);
    auto* const list = reinterpret_cast<std::uint32_t*>(counter.Bytes().data() + ListOffset);
    std::vector<std::uint64_t> written;
    std::uint64_t total = before;
    std::uint32_t added = 0;
    for (std::uint32_t at = 0; at < dumps; ++at) {
        const auto slot = places[at] / 2u * (QueryBytes / sizeof(std::uint64_t)) + places[at] % 2u;
        const auto target = targets.DeviceAddress() + slot * sizeof(std::uint64_t);
        const auto blocks = random() % 3u == 0u ? static_cast<std::uint32_t>(1u + random() % 0xffffu) : 0xffffu;
        const std::uint32_t entry[4]{static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(target >> 32u), ends[at], blocks};
        std::memcpy(list + at * 4u, entry, sizeof(entry));
        written.push_back(target);
        for (; added < ends[at]; ++added) total += passed[added];
        for (std::uint32_t block = 0; block < 16u; ++block) {
            if ((blocks >> block & 1u) == 0u) continue;
            expected[slot + block * 2u] = (block == static_cast<std::uint32_t>(std::countr_zero(blocks)) ? total : 0u) | 1ull << 63u;
        }
    }
    Require(SampleFold::SlotsApart(written), "sample fold: queries beside each other are called overlapping");
    for (; added < segments; ++added) total += passed[added];
    {
        CommandBatch batch(context);
        std::uint32_t dump = 0, segment = 0;
        for (std::uint32_t group = 0; group < groups; ++group) {
            const auto until = group + 1u == groups ? dumps : dumps * (group + 1u) / groups;
            const auto last = group + 1u == groups ? segments : until == 0u ? 0u : ends[until - 1u];
            RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            fold.Record(batch.Handle(), {counter.DeviceAddress(), counter.DeviceAddress() + ListOffset, dump, until - dump, segment, last});
            dump = until;
            segment = last;
        }
        RecordMemoryBarrier(context, batch.Handle(), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        batch.SubmitAndWait();
    }
    const auto what = std::to_string(dumps) + " dumps over " + std::to_string(segments) + " segments in " + std::to_string(groups) + " groups";
    std::uint64_t after = 0;
    std::memcpy(&after, counter.Bytes().data(), sizeof(after));
    Require(after == total, "sample fold: the total after " + what + " is " + std::to_string(after) + ", not " + std::to_string(total));
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if (results[slot] == expected[slot]) continue;
        Require(false, "sample fold: slot " + std::to_string(slot) + " after " + what + " is " + std::to_string(results[slot]) + ", not " + std::to_string(expected[slot]));
    }
    std::printf("%s: every slot right\n", what.c_str());
}

}

int main() {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        {
            const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(*device);
            const auto fold = SampleFold::Make(context);
            Require(fold != nullptr, "sample fold: no pipeline");
            testAgainstModel(context, *fold, 0u, 0u, 1u, 1u);
            testAgainstModel(context, *fold, 0u, 700u, 1u, 2u);
            testAgainstModel(context, *fold, 1u, 0u, 1u, 3u);
            testAgainstModel(context, *fold, 2u, 1u, 1u, 4u);
            testAgainstModel(context, *fold, 65u, 63u, 1u, 5u);
            testAgainstModel(context, *fold, 1024u, 1024u, 1u, 6u);
            testAgainstModel(context, *fold, 1024u, 1000u, 3u, 7u);
            for (std::uint32_t seed = 8u; seed < 24u; ++seed) testAgainstModel(context, *fold, (seed * 131u) % (Dumps + 1u), (seed * 197u) % (Segments + 1u), 1u + seed % 5u, seed);
            device->WaitIdle();
        }
        device.reset();
        std::puts("sample fold tests passed");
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
