#include "prx/libSceAgcDriver/Unified/include/HelperMerges.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <future>
#include <mutex>
#include <spirv/unified1/spirv.hpp>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void append(std::vector<std::uint32_t>& words, spv::Op opcode, std::initializer_list<std::uint32_t> operands) {
    words.push_back((static_cast<std::uint32_t>(operands.size() + 1u) << spv::WordCountShift) | static_cast<std::uint32_t>(opcode));
    words.insert(words.end(), operands);
}

std::vector<std::uint32_t> module(std::initializer_list<std::uint32_t> controls) {
    std::vector<std::uint32_t> words{spv::MagicNumber, 0x00010400u, 0u, 100u, 0u};
    append(words, spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450});
    std::uint32_t id = 10u;
    for (const auto control : controls) {
        append(words, spv::OpFunction, {1u, id, control, 2u});
        append(words, spv::OpLabel, {id + 1u});
        append(words, spv::OpReturn, {});
        append(words, spv::OpFunctionEnd, {});
        id += 2u;
    }
    return words;
}

void testMergedClearsOnlyTheSeparateHelpers() {
    const auto separate = module({spv::FunctionControlMaskNone, spv::FunctionControlDontInlineMask, spv::FunctionControlInlineMask, spv::FunctionControlDontInlineMask | spv::FunctionControlPureMask});
    const auto merged = module({spv::FunctionControlMaskNone, spv::FunctionControlMaskNone, spv::FunctionControlInlineMask, spv::FunctionControlPureMask});
    Expect(HelperMerges::Separate(separate), "a helper kept apart is found");
    Expect(!HelperMerges::Separate(merged), "a module without helpers kept apart needs no second build");
    Expect(HelperMerges::Merged(separate) == merged, "merging clears the one flag and leaves every other word");
    Expect(HelperMerges::Merged(merged) == merged, "merging a merged module changes nothing");
}

std::vector<std::uint32_t> pointerModule(spv::StorageClass storage, bool asParameter, std::uint32_t control) {
    std::vector<std::uint32_t> words{spv::MagicNumber, 0x00010400u, 0u, 100u, 0u};
    append(words, spv::OpTypePointer, {50u, static_cast<std::uint32_t>(storage), 3u});
    append(words, spv::OpFunction, {1u, 10u, spv::FunctionControlDontInlineMask, 2u});
    append(words, spv::OpLabel, {11u});
    append(words, spv::OpReturn, {});
    append(words, spv::OpFunctionEnd, {});
    append(words, spv::OpFunction, {1u, 12u, control, 2u});
    if (asParameter) append(words, spv::OpFunctionParameter, {50u, 13u});
    append(words, spv::OpLabel, {14u});
    if (!asParameter) append(words, spv::OpConvertUToPtr, {50u, 15u, 60u});
    append(words, spv::OpReturn, {});
    append(words, spv::OpFunctionEnd, {});
    return words;
}

void testHelpersThatTouchRawMemoryAreMergedToo() {
    for (const auto storage : {spv::StorageClassPhysicalStorageBuffer, spv::StorageClassStorageBuffer}) {
        for (const bool asParameter : {false, true}) {
            const auto separate = pointerModule(storage, asParameter, spv::FunctionControlDontInlineMask);
            auto expected = pointerModule(storage, asParameter, spv::FunctionControlMaskNone);
            expected[5u + 4u + 3u] = spv::FunctionControlMaskNone;
            Expect(HelperMerges::Separate(separate), "a helper that touches memory can be merged");
            Expect(HelperMerges::Merged(separate) == expected, "no helper is left apart, whatever memory it touches");
        }
    }
}

void testOnlyKnownGoodDriversMergeByDefault() {
    constexpr std::uint32_t Nvidia = 0x10de;
    constexpr std::uint32_t Amd = 0x1002;
    const auto nvidiaVersion = [](std::uint32_t major, std::uint32_t minor) { return major << 22u | minor << 14u; };
    Expect(HelperMerges::MergesByDefault(Nvidia, nvidiaVersion(617u, 42u)), "NVIDIA 617.42 merges");
    Expect(HelperMerges::MergesByDefault(Nvidia, nvidiaVersion(620u, 0u)), "a newer NVIDIA driver merges");
    Expect(!HelperMerges::MergesByDefault(Nvidia, nvidiaVersion(610u, 74u)), "an NVIDIA driver that hung on merged raw reads does not merge");
    Expect(!HelperMerges::MergesByDefault(Nvidia, 26u << 22u), "Mesa's driver for NVIDIA does not merge");
    Expect(!HelperMerges::MergesByDefault(Amd, 0xffffffffu), "another vendor does not merge");
}

void testBrokenModulesStayAsTheyAre() {
    auto truncated = module({spv::FunctionControlDontInlineMask, spv::FunctionControlDontInlineMask});
    truncated.pop_back();
    truncated.back() = 0x00050000u | static_cast<std::uint32_t>(spv::OpFunction);
    Expect(!HelperMerges::Separate(truncated), "a truncated module is not merged");
    Expect(HelperMerges::Merged(truncated) == truncated, "a truncated module keeps its words");
    Expect(!HelperMerges::Separate({}) && HelperMerges::Merged({}).empty(), "an empty module is not merged");
    auto other = module({spv::FunctionControlDontInlineMask});
    other[0] = 0u;
    Expect(!HelperMerges::Separate(other) && HelperMerges::Merged(other) == other, "words without the magic number are not merged");
}

void testTheCheapestJobRunsFirst() {
    HelperMerges::Queue queue;
    std::promise<void> started;
    std::promise<void> open;
    auto gate = open.get_future().share();
    std::mutex mutex;
    std::vector<int> order;
    std::promise<void> finished;
    const auto note = [&](int which) {
        std::lock_guard lock(mutex);
        order.push_back(which);
        if (order.size() == 3u) finished.set_value();
    };
    queue.Push(1u, 1u, [&] {
        started.set_value();
        gate.wait();
    });
    started.get_future().wait();
    queue.Push(30u, 1u, [&] { note(30); });
    queue.Push(10u, 1u, [&] { note(10); });
    queue.Push(20u, 1u, [&] { note(20); });
    Expect(queue.Waiting() == 4u, "the running job and the queued ones are counted");
    open.set_value();
    finished.get_future().wait();
    std::lock_guard lock(mutex);
    Expect(order == std::vector<int>({10, 20, 30}), "the cheapest waiting job runs first");
}

void testDropForgetsWaitingJobsAndWaitsForTheRunningOne() {
    HelperMerges::Queue queue;
    std::promise<void> started;
    std::promise<void> open;
    auto gate = open.get_future().share();
    std::atomic<int> ran{0};
    queue.Push(1u, 1u, [&] {
        started.set_value();
        gate.wait();
        ++ran;
    });
    started.get_future().wait();
    queue.Push(2u, 1u, [&] { ran += 100; });
    auto dropped = std::async(std::launch::async, [&] { queue.Drop(); });
    while (queue.Waiting() != 1u) std::this_thread::yield();
    open.set_value();
    dropped.wait();
    Expect(ran == 1, "the running job ends and the waiting one never starts");
    Expect(queue.Waiting() == 0u, "nothing is left after a drop");
}

}

int main() {
    testMergedClearsOnlyTheSeparateHelpers();
    testHelpersThatTouchRawMemoryAreMergedToo();
    testOnlyKnownGoodDriversMergeByDefault();
    testBrokenModulesStayAsTheyAre();
    testTheCheapestJobRunsFirst();
    testDropForgetsWaitingJobsAndWaitsForTheRunningOne();
    if (failures == 0) std::puts("unified helper merges: all checks passed");
    return failures == 0 ? 0 : 1;
}
