#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <random>
#include <utility>
#include <vector>

using namespace AgcDriver;

namespace {

constexpr std::uint64_t TargetBytes = 0x3c0000u;
constexpr std::uint64_t CmaskBytes = 0x4000u;

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

VkResult VKAPI_CALL acceptCall() {
    return VK_SUCCESS;
}

PFN_vkVoidFunction VKAPI_CALL resolveCall(VkDevice, const char*) {
    return reinterpret_cast<PFN_vkVoidFunction>(&acceptCall);
}

Graphics::Context fakeContext() {
    Graphics::Context context{};
    context.deviceProc = &resolveCall;
    return context;
}

Graphics::ColorTarget cmaskTarget(std::uint64_t address, std::uint64_t cmask) {
    Graphics::ColorTarget color{};
    color.address = address;
    color.bytes = TargetBytes;
    color.cmaskAddress = cmask;
    color.cmaskBytes = CmaskBytes;
    color.cmaskFastClear = true;
    return color;
}

Graphics::ColorTarget dccTarget(std::uint64_t address, std::uint64_t dcc) {
    Graphics::ColorTarget color{};
    color.address = address;
    color.bytes = TargetBytes;
    color.dccAddress = dcc;
    return color;
}

void testClearBeforeTheTargetIsKnown() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "a clear written before its target is known is pending on it");
}

void testClearOverAnAbandonedTarget() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270520000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "a clear first matched to an abandoned target moves to the target that takes its CMASK");
    Expect(!clears.Pending(0x4270520000u, TargetBytes), "the abandoned target keeps no pending clear");
}

void testClearsUnderOneAbandonedDccSpan() {
    Unified::Images::MetadataClears clears(fakeContext());
    auto abandoned = dccTarget(0x4260000000u, 0x4270940000u);
    abandoned.bytes = TargetBytes * 8u;
    clears.NoteTarget(abandoned);
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteWrite(0x4270950000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    clears.NoteTarget(cmaskTarget(0x4271000000u, 0x4270950000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "the first clear under an abandoned DCC span reaches its target");
    Expect(clears.Pending(0x4271000000u, TargetBytes), "the second clear under an abandoned DCC span reaches its target");
}

void testClearSurvivesANewLayoutOfTheSameTarget() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    auto larger = cmaskTarget(0x4270580000u, 0x4270940000u);
    larger.bytes = TargetBytes * 2u;
    clears.NoteTarget(larger);
    Expect(clears.Pending(0x4270580000u, TargetBytes * 2u), "a pending clear survives a new size of its target");
}

void testUnclearedMemoryIsNotPending() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270520000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.NoteTarget(cmaskTarget(0x4271000000u, 0x4270a40000u));
    Expect(!clears.Pending(0x4271000000u, TargetBytes), "a target whose CMASK nobody wrote has no pending clear");
    Expect(clears.Pending(0x4270520000u, TargetBytes), "a clear stays with its own target while that target holds the memory");
}

void testWritesFindExactlyTheRangesTheyTouch() {
    constexpr std::uint64_t Slots = 96u;
    constexpr std::uint64_t SlotBytes = 0x10000u;
    constexpr std::uint64_t MetadataBase = 0x4300000000u;
    std::mt19937 random(11u);
    bool exact = true;
    for (int round = 0; round < 40; ++round) {
        Unified::Images::MetadataClears clears(fakeContext());
        struct Slot {
            std::uint64_t target = 0;
            std::uint64_t metadata = 0;
            bool live = false;
            bool pending = false;
            bool written = false;
        };
        std::vector<Slot> slots(Slots);
        for (std::uint64_t index = 0; index < Slots; ++index) slots[index] = {0x4400000000u + index * 0x1000000u, MetadataBase + index * SlotBytes + (random() % 4u) * 0x1000u, false, false, false};
        for (int step = 0; step < 60; ++step) {
            auto& slot = slots[random() % Slots];
            if (!slot.live && !slot.written) {
                clears.NoteTarget(cmaskTarget(slot.target, slot.metadata));
                slot.live = true;
            } else if (slot.live && !slot.pending && random() % 3u == 0u) {
                clears.Forget(slot.target);
                slot.live = false;
            }
            if (step % 6 != 5) continue;
            const auto begin = MetadataBase + (random() % (Slots * 16u)) * 0x1000u;
            const auto end = begin + (1u + random() % 40u) * 0x1000u;
            clears.NoteWrite(begin, end - begin);
            for (auto& touched : slots) {
                if (touched.metadata >= end || touched.metadata + CmaskBytes <= begin) continue;
                touched.written = true;
                touched.pending = touched.pending || touched.live;
            }
            for (const auto& each : slots) exact = exact && clears.Pending(each.target, TargetBytes) == each.pending;
        }
    }
    Expect(exact, "a write leaves a clear pending on every target whose metadata it touches and on no other");
}

void testAClearSkipsRawComputeResults() {
    using Unified::Images::ClearIsStale;
    using Unified::Images::MetadataAccess;
    using Unified::Images::MetadataAccessOf;
    std::array<std::uint32_t, 8> descriptor{};
    Expect(MetadataAccessOf(descriptor) == MetadataAccess::Raw, "a descriptor without compression ignores the metadata");
    descriptor[6] = 1u << 21u;
    Expect(MetadataAccessOf(descriptor) == MetadataAccess::Compressed, "a descriptor with compression reads the metadata");
    Expect(ClearIsStale(true, MetadataAccess::Raw), "a clear does not cover results written without compression");
    Expect(!ClearIsStale(false, MetadataAccess::Raw), "a clear covers a surface last drawn as a target");
    Expect(!ClearIsStale(true, MetadataAccess::Target), "a clear applies when the surface is a target again");
    Expect(!ClearIsStale(true, MetadataAccess::Compressed), "a clear applies to a read through the metadata");
}

void testASkippedClearReachesTheNextTarget() {
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    clears.NoteWrite(0x4270940000u, CmaskBytes);
    clears.Forget(0x4270580000u);
    Expect(!clears.Pending(0x4270580000u, TargetBytes), "a skipped clear is not pending on the rewritten surface");
    clears.NoteTarget(cmaskTarget(0x4270580000u, 0x4270940000u));
    Expect(clears.Pending(0x4270580000u, TargetBytes), "a skipped clear is pending again when the surface becomes a target");
}

void testAShadersDescriptorMovesTheMetadata() {
    constexpr std::uint64_t Target = 0x4270580000u;
    constexpr std::uint64_t First = 0x4270940000u;
    constexpr std::uint64_t Second = 0x4270a40000u;
    constexpr std::uint64_t KeyBytes = TargetBytes / 256u;
    for (const auto& [known, place] : {std::pair{First, Second}, std::pair{Second, First}}) {
        Unified::Images::MetadataClears clears(fakeContext());
        Expect(!clears.NotePlace(Target, TargetBytes, known), "a surface that was never a target has no clear");
        clears.NoteTarget(dccTarget(Target, known));
        Expect(!clears.NotePlace(Target, TargetBytes, known), "a descriptor that names the known place changes nothing");
        clears.NoteWrite(place, KeyBytes);
        Expect(!clears.Pending(Target, TargetBytes), "a clear at a new place is not known to be the target's");
        Expect(!clears.NotePlace(Target, TargetBytes * 2u, place), "a descriptor of another size leaves the target alone");
        Expect(clears.NotePlace(Target, TargetBytes, place), "a descriptor that names the new place finds the clear written there");
        Expect(clears.Pending(Target, TargetBytes), "the clear is pending before the shader runs");
        Expect(!clears.NotePlace(Target, TargetBytes, place), "the same descriptor again finds nothing new");
        clears.NoteTarget(dccTarget(Target, place));
        Expect(clears.Pending(Target, TargetBytes), "drawing to the target at the same place keeps the clear pending");
        clears.NoteTarget(dccTarget(Target, known));
        Expect(!clears.Pending(Target, TargetBytes), "a draw with other metadata takes the clear off the target");
        Expect(clears.NotePlace(Target, TargetBytes, place), "the clear is still found when a descriptor names its place again");
    }
}

void testATargetThatLostItsPlaceTakesANewOne() {
    constexpr std::uint64_t First = 0x4270580000u;
    constexpr std::uint64_t Second = 0x4271000000u;
    constexpr std::uint64_t Place = 0x4270940000u;
    constexpr std::uint64_t Other = 0x4270a40000u;
    Unified::Images::MetadataClears clears(fakeContext());
    clears.NoteTarget(dccTarget(First, Place));
    clears.NoteTarget(dccTarget(Second, Place));
    clears.NoteWrite(Other, TargetBytes / 256u);
    Expect(clears.NotePlace(First, TargetBytes, Other), "a target whose place another target took finds its clear at the new place");
    Expect(clears.Pending(First, TargetBytes) && !clears.Pending(Second, TargetBytes), "only the target named by the descriptor is cleared");
    clears.NoteWrite(Place, TargetBytes / 256u);
    Expect(clears.Pending(Second, TargetBytes), "the other target keeps its own place");
    Expect(clears.NotePlace(First, TargetBytes, Place), "a pending clear follows its place to the target that takes it");
    Expect(!clears.Pending(Second, TargetBytes), "the target that lost the place has no pending clear");
}

void testADescriptorFindsTheClearOfAPictureNeverDrawnTo() {
    constexpr std::uint64_t Picture = 0x4270580000u;
    constexpr std::uint64_t Place = 0x4270940000u;
    constexpr std::uint64_t Elsewhere = 0x4270a40000u;
    constexpr std::uint64_t KeyBytes = TargetBytes / 256u;
    const Unified::Images::MetadataShape shape{VK_FORMAT_R16G16B16A16_SFLOAT, 8u, true};
    Unified::Images::MetadataClears clears(fakeContext());
    Expect(!clears.NotePlace(Picture, TargetBytes, Place, shape), "a picture whose metadata nothing wrote has no clear");
    Expect(clears.PlaceIsSettled(Picture, TargetBytes, Place), "the picture is not asked about again until something is written");
    clears.NoteWrite(Elsewhere, KeyBytes);
    Expect(!clears.PlaceIsSettled(Picture, TargetBytes, Place), "a new write makes the descriptor count again");
    Expect(!clears.NotePlace(Picture, TargetBytes, Place, shape), "a write elsewhere clears nothing");
    clears.NoteWrite(Place, KeyBytes);
    Expect(!clears.NotePlace(Picture, TargetBytes, Place), "a picture of unknown shape is left alone");
    clears.NoteWrite(Elsewhere, KeyBytes);
    Expect(clears.NotePlace(Picture, TargetBytes, Place, shape), "a descriptor finds the clear of a picture never drawn to");
    Expect(clears.Pending(Picture, TargetBytes), "the clear is pending before the shader reads the picture");
    Expect(!clears.NotePlace(Picture, TargetBytes, Place, shape), "the same descriptor again finds nothing new");
    clears.NoteTarget(dccTarget(Picture, Place));
    Expect(clears.Pending(Picture, TargetBytes), "a first draw to the picture keeps the clear pending");
}

void testAClearOlderThanThePictureIsLeftForTheNext() {
    using Unified::Images::MetadataClears;
    constexpr std::uint64_t Picture = 0x4270580000u;
    constexpr std::uint64_t Next = 0x4271000000u;
    constexpr std::uint64_t Place = 0x4270940000u;
    constexpr std::uint64_t Other = 0x4270a40000u;
    constexpr std::uint64_t KeyBytes = TargetBytes / 256u;
    MetadataClears clears(fakeContext());
    clears.NoteWrite(Place, KeyBytes * 4u);
    const auto written = MetadataClears::Clock();
    clears.NoteTarget(dccTarget(Picture, Place));
    Expect(clears.Pending(Picture, TargetBytes), "a first draw finds the clear of an earlier picture at its metadata");
    Expect(clears.PrecedesContent(Picture, written), "a picture a shader wrote after that clear is newer");
    Expect(!clears.PrecedesContent(Picture, written - 1u) && !clears.PrecedesContent(Picture, 0u), "a picture written before it, or never, is cleared");
    clears.LeaveToOthers(Picture);
    Expect(!clears.Pending(Picture, TargetBytes), "the clear no longer waits for the newer picture");
    clears.NoteTarget(dccTarget(Picture, Other));
    clears.NoteTarget(dccTarget(Picture, Place));
    Expect(!clears.Pending(Picture, TargetBytes), "and is not found again when its metadata comes back");
    clears.NoteTarget(dccTarget(Next, Place));
    Expect(clears.Pending(Next, TargetBytes) && !clears.PrecedesContent(Next, 0u), "the next picture at that place is cleared by it");
    clears.NoteTarget(dccTarget(Picture, Place));
    clears.NoteWrite(Place, KeyBytes);
    Expect(clears.Pending(Picture, TargetBytes) && !clears.PrecedesContent(Picture, written), "a clear written after the picture counts as before");
}

void testTheSameClearWrittenAgainIsNew() {
    using Unified::Images::MetadataClears;
    constexpr std::uint64_t Picture = 0x4270580000u;
    constexpr std::uint64_t Place = 0x4270940000u;
    constexpr std::uint64_t KeyBytes = TargetBytes / 256u;
    MetadataClears unknown(fakeContext());
    unknown.NoteWrite(Place, KeyBytes);
    auto written = MetadataClears::Clock();
    unknown.NoteWrite(Place, KeyBytes);
    unknown.NoteTarget(dccTarget(Picture, Place));
    Expect(unknown.Pending(Picture, TargetBytes) && !unknown.PrecedesContent(Picture, written), "a clear repeated before its target is known is newer than what was written in between");
    MetadataClears known(fakeContext());
    known.NoteTarget(dccTarget(Picture, Place));
    known.NoteWrite(Place, KeyBytes);
    written = MetadataClears::Clock();
    Expect(known.PrecedesContent(Picture, written), "a picture written over a waiting clear is newer");
    known.NoteWrite(Place, KeyBytes);
    Expect(known.Pending(Picture, TargetBytes) && !known.PrecedesContent(Picture, written), "a clear repeated on a known target is newer again");
}

void testTheMetadataPlaceOfADescriptor() {
    using Unified::Images::MetadataPlaceOf;
    std::array<std::uint32_t, 8> descriptor{0x5168c017u, 0u, 0u, 0x1bu << 20u, 0u, 0u, (1u << 21u) | (0xb0u << 24u), 0x0570a7u};
    const auto place = MetadataPlaceOf(descriptor);
    Expect(place.surface == 0x5168c00000u && place.metadata == 0x570a7b000u, "a compressed descriptor names its surface and its metadata");
    descriptor[3] = 0x18u << 20u;
    Expect(MetadataPlaceOf(descriptor).metadata == 0u, "a depth descriptor names no colour metadata");
    descriptor[3] = 0x1bu << 20u;
    descriptor[6] &= ~(1u << 21u);
    Expect(MetadataPlaceOf(descriptor).metadata == 0u, "a descriptor without compression names no metadata");
}

}

int main() {
    testAShadersDescriptorMovesTheMetadata();
    testATargetThatLostItsPlaceTakesANewOne();
    testADescriptorFindsTheClearOfAPictureNeverDrawnTo();
    testTheMetadataPlaceOfADescriptor();
    testAClearOlderThanThePictureIsLeftForTheNext();
    testTheSameClearWrittenAgainIsNew();
    testAClearSkipsRawComputeResults();
    testASkippedClearReachesTheNextTarget();
    testClearBeforeTheTargetIsKnown();
    testClearOverAnAbandonedTarget();
    testClearsUnderOneAbandonedDccSpan();
    testClearSurvivesANewLayoutOfTheSameTarget();
    testUnclearedMemoryIsNotPending();
    testWritesFindExactlyTheRangesTheyTouch();
    if (failures != 0) return 1;
    std::puts("agc_unified_metadata_clears_tests passed");
    return 0;
}
