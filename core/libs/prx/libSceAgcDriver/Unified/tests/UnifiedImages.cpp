#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImageDetile.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Graphics/include/MultisampleTextureLayout.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace AgcDriver::Graphics {

std::uint64_t ReleaseTextureCaches(std::uint64_t bytes, bool newImage = false);

}

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::Images;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

class FakeSurface final : public DeviceSurface {
public:
    std::uint64_t View(const ViewKey& view, std::uint32_t kind, std::string&) override { return 0x100u + view.baseLevel + kind; }
    std::uint32_t Layout() const override { return 1u; }
};

class FakeDevice final : public SurfaceDevice {
public:
    std::uint32_t created = 0;
    bool refuse = false;
    std::shared_ptr<DeviceSurface> Create(const SurfaceKey&, std::span<const std::uint32_t, 8>, std::string& reason) override {
        if (refuse) {
            reason = "refused";
            return nullptr;
        }
        ++created;
        return std::make_shared<FakeSurface>();
    }
};

const std::array<std::uint32_t, 8> words{};

SurfaceKey Key(std::uint64_t address) {
    SurfaceKey key;
    key.address = address;
    key.bytes = 0x10000;
    key.format = 10;
    key.width = 64;
    key.height = 64;
    key.mips = 1;
    return key;
}

void testMultisampleKeys() {
    namespace G = AgcDriver::Graphics;
    G::GuestTextureResource image{};
    image.baseAddress = 0x200000000ull;
    image.width = 1920;
    image.height = 1080;
    image.format = 56;
    image.tileMode = G::TextureTileMode::kR64KBX;
    image.dimension = G::TextureDimension::k2D;
    image.mipCount = image.allocatedMipCount = 1;
    std::string reason;
    const auto single = KeyOf(image, reason);
    Expect(single && single->surface.bytes == 8847360u, "1x RGBA8 allocation changed");
    image.dimension = G::TextureDimension::k2DMsaa;
    image.samples = 4;
    const auto four = KeyOf(image, reason);
    Expect(four && four->surface.bytes == 33423360u, "4x RGBA8 needs 30 by 17 tiles");
    if (!four) return;

    image.width = 129;
    image.height = 67;
    image.pipeBankXor = 0x8100;
    const auto padded = KeyOf(image, reason);
    const G::MultisampleTextureLayout layout(image.tileMode, 4, 4, image.width, image.height, 1, image.pipeBankXor);
    const auto last = layout.Offset(128, 66, 0, 0) + 3u;
    Expect(padded && padded->surface.bytes == 0x60000u && padded->surface.bytes == layout.Bytes() &&
        last == 0x5c923u && last < padded->surface.bytes, "4x swizzled last byte and padding");

    image.width = image.height = 32;
    image.pipeBankXor = 0;
    const auto small = KeyOf(image, reason);
    image.samples = 2;
    const auto two = KeyOf(image, reason);
    image.samples = 8;
    const auto eight = KeyOf(image, reason);
    Expect(small && two && eight && small->surface.bytes == 65536u && two->surface.bytes == small->surface.bytes &&
        eight->surface.bytes == small->surface.bytes && small->surface != two->surface &&
        !SameBacking(small->surface, two->surface) && !SameBacking(small->surface, eight->surface),
        "same-size multisample records must not alias");
    image.samples = 3;
    Expect(!KeyOf(image, reason), "unsupported fragment count accepted");
    image.samples = 4;
    image.allocatedMipCount = 2;
    Expect(!KeyOf(image, reason), "multisample mip chain accepted");
}

void testBlockTexelViews() {
    SurfaceKey blocks = Key(0x2075520000ull);
    blocks.bytes = 0x4000000;
    blocks.format = 173;
    blocks.tileMode = 3;
    blocks.width = blocks.height = 8160;
    SurfaceKey texels = blocks;
    texels.format = 75;
    texels.tileMode = 27;
    texels.width = texels.height = 2040;
    Expect(SameBlockTexels(blocks, texels) && SameBlockTexels(texels, blocks), "a quarter-size view holds the blocks of a compressed texture");
    Expect(!SameBacking(blocks, texels), "a texel view needs its own record");
    Expect(!SameBlockTexels(blocks, blocks) && !SameBlockTexels(texels, texels), "two views of one kind are not block and texel views");
    auto other = texels;
    other.width = 1020;
    Expect(!SameBlockTexels(blocks, other), "another size is unrelated");
    other = texels;
    other.address += 0x10000;
    Expect(!SameBlockTexels(blocks, other), "another place is unrelated");
    other = texels;
    other.format = 62;
    Expect(!SameBlockTexels(blocks, other), "texels smaller than a block are unrelated");
    blocks.width = 8158;
    Expect(SameBlockTexels(blocks, texels), "a partly used last block counts");
}

void testSurfacesAreSharedAndQueued() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto first = table.Find(Key(0x200000000ull), words, reason);
    const auto second = table.Find(Key(0x200000000ull), words, reason);
    Expect(first.has_value() && second.has_value() && first->surface == second->surface, "one surface per key");
    Expect(!first->ready && device.created == 1u, "a new surface is pending and created once");
    auto work = table.TakeWork();
    Expect(work.size() == 1u && table.TakeWork().empty(), "a new surface is queued once");
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    const auto ready = table.Find(Key(0x200000000ull), words, reason);
    Expect(ready.has_value() && ready->ready, "a detiled surface is ready");
}

void testQueuedSurfaceIsNotQueuedAgain() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0x280000000ull);
    const auto found = table.Find(key, words, reason);
    Expect(found.has_value() && !found->ready, "a new surface waits for its contents");
    static_cast<void>(table.Seed(found->surface));
    Expect(table.TakeWork().size() == 1u, "a surface seeded while queued is queued once");
    table.MarkReady(*found->surface, shared.Serial(), gpuWrites.Serial());
    static_cast<void>(shared.Note(key.address, 0x100));
    static_cast<void>(table.Find(key, words, reason));
    table.MarkReady(*found->surface, shared.Serial(), gpuWrites.Serial());
    static_cast<void>(shared.Note(key.address, 0x100));
    static_cast<void>(table.Find(key, words, reason));
    Expect(table.TakeWork().size() == 1u, "a surface that became ready while queued is queued once");
    table.MarkReady(*found->surface, shared.Serial(), gpuWrites.Serial());
    static_cast<void>(shared.Note(key.address, 0x100));
    static_cast<void>(table.Find(key, words, reason));
    Expect(table.TakeWork().size() == 1u, "a taken surface can be queued again");
}

void testWritesMakeSurfacesStale() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0x300000000ull);
    static_cast<void>(table.Find(key, words, reason));
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    static_cast<void>(shared.Note(0x400000000ull, 0x1000));
    Expect(table.Find(key, words, reason)->ready, "a write elsewhere leaves the surface ready");
    static_cast<void>(shared.Note(key.address + 0x2000u, 0x100));
    const auto stale = table.Find(key, words, reason);
    Expect(stale.has_value() && !stale->ready && stale->surface->state == State::Stale, "a write inside the surface makes it stale");
    static_cast<void>(table.Find(key, words, reason));
    Expect(table.TakeWork().size() == 1u, "a stale surface is queued once");
    const auto counts = table.TakeCounts();
    Expect(counts.created == 1u && counts.stale == 1u && counts.detiled == 1u, "counts follow the surface");
}

void testRefusals() {
    FakeDevice device;
    device.refuse = true;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    Expect(!table.Find(Key(0x500000000ull), words, reason).has_value() && reason == "refused", "a surface the device refuses is not kept");
    Expect(table.Size() == 0u, "nothing is stored for a refusal");
    const std::array<std::uint32_t, 8> empty{};
    Expect(!KeyOf(empty, reason).has_value(), "an empty T# has no key");
}

void testGpuWrittenSurfacesAreLeftToTheExistingCache() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0x600000000ull);
    static_cast<void>(gpuWrites.Note(key.address, 0x1000));
    const auto found = table.Find(key, words, reason);
    Expect(found.has_value() && found->gpuWritten && found->surface == nullptr && device.created == 0u, "a GPU-written surface is not created");
    Expect(table.TakeCounts().gpuWritten == 1u, "the GPU-written lookup is counted");
}

void testImageSetNotesAreNotGpuWrites() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0x700000000ull);
    static_cast<void>(shared.Note(key.address, 0x1000, Events::ImageSetOwner));
    const auto found = table.Find(key, words, reason);
    Expect(found.has_value() && !found->gpuWritten && found->surface != nullptr && device.created == 1u, "an image-set note alone does not make a surface GPU-written");
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    static_cast<void>(shared.Note(key.address, 0x1000, Events::ImageSetOwner));
    Expect(table.Find(key, words, reason)->ready, "an image-set note leaves a detiled surface ready");
    static_cast<void>(shared.Note(key.address + 0x1000u, 0x100));
    Expect(!table.Find(key, words, reason)->ready, "a store after an image-set note makes the surface stale");
    work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    static_cast<void>(gpuWrites.Note(key.address, 0x100, 8u));
    const auto written = table.Find(key, words, reason);
    Expect(written.has_value() && written->gpuWritten && !written->ready, "a GPU write hands a detiled surface back to the existing cache");
}

void testOwnGpuWritesKeepTheSurface() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0x900000000ull);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    const auto owner = OwnerOf(*created->surface);
    static_cast<void>(gpuWrites.Note(key.address, key.bytes, owner));
    static_cast<void>(shared.Note(key.address, key.bytes, owner));
    table.MarkGpuWritten(*created->surface);
    const auto served = table.Find(key, words, reason);
    Expect(served.has_value() && served->ready && !served->gpuWritten && served->surface == created->surface, "a surface's own GPU write keeps it served");
    Expect(served->surface->gpuNewer && table.TakeWork().empty(), "an own write needs no detile");
    static_cast<void>(gpuWrites.Note(key.address, key.bytes, owner));
    static_cast<void>(shared.Note(key.address, key.bytes, owner));
    table.MarkGpuWritten(*created->surface);
    Expect(table.Find(key, words, reason)->ready, "repeated own writes keep it served");
    const auto counts = table.TakeCounts();
    Expect(counts.ownWrites == 2u && counts.ownServed == 2u && counts.gpuWritten == 0u, "own writes and serves are counted");
}

void testMemoryUnderRecordsStaysAwake() {
    constexpr std::uint64_t Address = 0x900000000ull;
    constexpr std::uint64_t Beside = Address + 0x200000ull;
    PageTable pages;
    pages.SetSleeping(true);
    std::vector<ProtectionChange> changes;
    const PageTable::WriteCheck written = [](std::uint64_t, bool) { return true; };
    static_cast<void>(pages.Register(Address, 0x10000u));
    static_cast<void>(pages.Register(Beside, 0x10000u));
    static_cast<void>(pages.ConsumeDirty(changes, written));
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    shared.AskAbout(&pages);
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(Address);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    table.MarkGpuWritten(*created->surface);
    for (std::uint32_t frame = 0; frame < PageTable::UnreadFrames * 4u; ++frame) {
        pages.AdvanceFrame();
        for (const auto address : {Address, Beside}) {
            changes.clear();
            if (pages.StateOf(address) == PageState::CpuClean) static_cast<void>(pages.HandleWrite(address, changes));
        }
        changes.clear();
        static_cast<void>(pages.ConsumeDirty(changes, written));
    }
    Expect(pages.SleepingIn(Beside, PageBytes), "memory nobody reads falls asleep");
    Expect(!pages.SleepingIn(key.address, key.bytes), "memory under an image record never does");
    const auto served = table.Find(key, words, reason);
    Expect(served.has_value() && served->ready && served->surface == created->surface && served->surface->gpuNewer, "a drawn record beside sleeping memory stays served");
}

void testForeignWritesHandTheSurfaceBack() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0xa00000000ull);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    const auto owner = OwnerOf(*created->surface);
    static_cast<void>(gpuWrites.Note(key.address, key.bytes, owner));
    table.MarkGpuWritten(*created->surface);
    static_cast<void>(shared.Note(key.address + 0x100u, 0x10));
    const auto stored = table.Find(key, words, reason);
    Expect(stored.has_value() && stored->gpuWritten && stored->surface == nullptr && created->surface->gpuNewer, "a store over a GPU-newer surface hands it back");
    static_cast<void>(gpuWrites.Note(key.address, 0x10, 8u));
    Expect(table.Find(key, words, reason)->gpuWritten, "another GPU writer hands it back");
}

void testFindDoesNotClearGpuNewerForFutureWrites() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0xa10000000ull);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    auto record = created->surface;
    table.MarkGpuWritten(*record);
    Expect(record->gpuNewer && record->mirrorStale, "GPU write marks record newer and mirror stale");
    static_cast<void>(gpuWrites.Note(key.address, key.bytes, Events::TargetOwner));
    const auto first = table.Find(key, words, reason);
    const auto second = table.Find(key, words, reason);
    Expect(first.has_value() && first->gpuWritten && first->surface == nullptr, "first speculative lookup defers to record thread");
    Expect(second.has_value() && second->gpuWritten && second->surface == nullptr, "second speculative lookup defers to record thread");
    Expect(record->gpuNewer && record->mirrorStale && table.TakeWork().empty(), "speculative lookups keep gpuNewer and mirrorStale intact without queueing detile");
    Expect(!table.RefreshIfChanged(record) && table.TakeWork().empty(), "refresh refuses mirror-stale and gpu-newer record");
}

void testCpuReuseMakesARecordStale() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0xb00000000ull);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    const auto owner = OwnerOf(*created->surface);
    static_cast<void>(gpuWrites.Note(key.address, key.bytes, owner));
    static_cast<void>(shared.Note(key.address, key.bytes, owner));
    table.MarkGpuWritten(*created->surface);
    Expect(!table.ChangedSinceWrite(*created->surface), "a record's own write leaves it current");
    static_cast<void>(shared.Note(key.address + 0x8000u, 0x40));
    Expect(table.ChangedSinceWrite(*created->surface), "a CPU store into the record's memory after its GPU write makes it stale");
}

void testRetiredRecordLeavesTheTable() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0xc00000000ull);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    table.MarkGpuWritten(*created->surface);
    Expect(table.Holds(key.address, key.bytes), "a record holds its range");
    table.Retire(created->surface);
    Expect(created->surface->retired && !created->surface->gpuNewer, "a retired record is no longer newer than memory");
    Expect(table.Overlapping(key.address, key.bytes).empty() && table.Size() == 0u, "a retired record leaves the table");
    Expect(!table.Holds(key.address, key.bytes), "its range is free for another shape");
    Expect(table.TakeCounts().retired == 1u, "the retirement is counted");
}

void testStaleMirrorIndex() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto key = Key(0xd00000000ull);
    const auto created = table.Find(key, words, reason);
    auto work = table.TakeWork();
    table.MarkReady(*work.front(), shared.Serial(), gpuWrites.Serial());
    Expect(table.StaleOverlapping(key.address, key.bytes).empty(), "a record no GPU work wrote leaves the mirror current");
    table.MarkGpuWritten(*created->surface);
    Expect(table.StaleOverlapping(key.address + 0x100u, 4u).size() == 1u, "a buffer read inside a GPU-written record finds it");
    Expect(table.StaleOverlapping(key.address + key.bytes, 4u).empty() && table.StaleOverlapping(key.address - 4u, 4u).empty(), "reads next to it do not");
    table.MarkWrittenBack(*created->surface);
    Expect(table.StaleOverlapping(key.address, key.bytes).empty(), "a written-back record leaves the index");
    table.MarkGpuWritten(*created->surface);
    Expect(table.StaleOverlapping(key.address, 4u).size() == 1u, "the next GPU write makes it stale again");
    table.Retire(created->surface);
    Expect(table.StaleOverlapping(key.address, key.bytes).empty(), "a retired record leaves the index");
}

void testOverlapQuery() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto first = table.Find(Key(0xb00000000ull), words, reason);
    const auto second = table.Find(Key(0xb00010000ull), words, reason);
    Expect(table.Overlapping(0xb00008000ull, 0x10).size() == 1u && table.Overlapping(0xb00008000ull, 0x10).front() == first->surface, "a range inside one surface finds it");
    Expect(table.Overlapping(0xb0000ff00ull, 0x200).size() == 2u, "a range across both finds both");
    Expect(table.Overlapping(0xb00020000ull, 0x1000).empty(), "a range past both finds none");
    static_cast<void>(second);
}

void testBudgetDropsLeastRecentlyUsed() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites, 0x30000);
    std::string reason;
    const auto first = table.Find(Key(0x800000000ull), words, reason);
    static_cast<void>(table.Find(Key(0x810000000ull), words, reason));
    static_cast<void>(table.Find(Key(0x820000000ull), words, reason));
    Expect(table.Size() == 3u && table.HeldBytes() == 0x30000u, "surfaces within the budget are all kept");
    static_cast<void>(table.Find(Key(0x800000000ull), words, reason));
    static_cast<void>(table.Find(Key(0x830000000ull), words, reason));
    Expect(table.Size() == 2u && table.HeldBytes() == 0x20000u, "going over the budget drops down to seven eighths of it");
    Expect(table.TakeCounts().evicted == 2u, "the drops are counted");
    Expect(table.HasEvicted(), "evicted surfaces wait for GPU hand-off");
    const auto evicted = table.TakeEvicted();
    Expect(evicted.size() == 2u && !table.HasEvicted(), "TakeEvicted returns the evicted surfaces and clears the queue");
    Expect(table.Find(Key(0x800000000ull), words, reason)->surface == first->surface, "the surface used last before the new one stays");
    const auto work = table.TakeWork();
    Expect(work.size() == 2u, "dropped surfaces leave the work queue");
    for (const auto& surface : work) Expect(!surface->retired, "queued work is only live surfaces");
    Expect(first->surface->device != nullptr, "a dropped surface stays alive while a draw holds it");
    const auto created = device.created;
    static_cast<void>(table.Find(Key(0x810000000ull), words, reason));
    Expect(device.created == created + 1u, "a dropped surface is created again on its next lookup");
    const auto heldDevice = first->surface->device;
    static_cast<void>(table.Find(Key(0x840000000ull), words, reason));
    Expect(table.Size() == 2u && table.Find(Key(0x800000000ull), words, reason)->surface == first->surface,
           "externally referenced surfaces are kept during budget eviction");
    const auto heldSecond = table.Find(Key(0x840000000ull), words, reason)->surface->device;
    const auto heldThird = table.Find(Key(0x850000000ull), words, reason)->surface->device;
    static_cast<void>(table.TakeCounts());
    static_cast<void>(table.Find(Key(0x860000000ull), words, reason));
    Expect(table.TakeCounts().evictionsKept == 3u && table.HeldBytes() == 0x30000u, "pinned surfaces above target arm eviction cooldown");
    static_cast<void>(table.Find(Key(0x870000000ull), words, reason));
    Expect(table.TakeCounts().evictionsKept == 0u && table.Size() == 4u, "eviction cooldown skips repeated scans until held bytes grow");
    static_cast<void>(heldDevice);
    static_cast<void>(heldSecond);
    static_cast<void>(heldThird);
}

}

void testRecordsHoldTheirRangesAndRefusalsAreCounted() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    Expect(!table.Holds(0xc00000000ull, 0x10000), "an empty table holds no range");
    const auto record = table.Seed(table.Create(Key(0xc00000000ull), words, reason));
    Expect(record != nullptr && record->seeded && table.TakeWork().size() == 1u, "a seeded record is queued once for its first content");
    static_cast<void>(table.Seed(record));
    Expect(table.TakeWork().empty(), "seeding it again queues nothing");
    Expect(table.Holds(0xc00000000ull, 0x10000) && table.Holds(0xc0000ff00ull, 0x200), "a range touching a record is held");
    Expect(!table.Holds(0xc00010000ull, 0x10000), "the neighbouring range is not held");
    table.NoteRefused("storage: another shape");
    table.NoteRefused("storage: another shape");
    table.NoteRefused("sampled: multisampled image");
    const auto line = table.OwnersLine();
    Expect(line.find("image records: 1 ") != std::string::npos, "the owners line counts the records");
    Expect(line.find("refused 3") != std::string::npos && line.find("[storage: another shape 2]") != std::string::npos && line.find("[sampled: multisampled image 1]") != std::string::npos, "the owners line counts refusals by reason");
}

void testWaitersHearOfNewAndSeededRecords() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    std::uint64_t cursor = table.Creations();
    std::vector<SurfaceKey> shapes;
    const auto record = table.Create(Key(0xc00080000ull), words, reason);
    Expect(record != nullptr && table.CreatedSince(cursor, shapes) && shapes == std::vector<SurfaceKey>{Key(0xc00080000ull)}, "a new record is told to waiting table elements");
    shapes.clear();
    Expect(!table.HoldsSeededBacking(Key(0xc00080000ull)), "a record without content does not back an element yet");
    static_cast<void>(table.Seed(record));
    Expect(table.HoldsSeededBacking(Key(0xc00080000ull)) && table.CreatedSince(cursor, shapes) && shapes == std::vector<SurfaceKey>{Key(0xc00080000ull)}, "a record that starts to back an element is told again");
    shapes.clear();
    static_cast<void>(table.Seed(record));
    Expect(table.CreatedSince(cursor, shapes) && shapes.empty(), "seeding it again tells nobody");
}

void testARecordMadeAheadIsCheckedAtItsFirstUse() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    for (const bool changes : {false, true}) {
        const auto key = Key(changes ? 0xc00100000ull : 0xc00200000ull);
        const auto ahead = table.Find(key, words, reason);
        Expect(ahead.has_value() && ahead->surface != nullptr && !ahead->surface->seeded && table.TakeWork().size() == 1u, "a lookup makes the record ahead and queues its first content");
        const auto record = ahead->surface;
        table.MarkReady(*record, shared.Serial(), gpuWrites.Serial());
        if (changes) static_cast<void>(shared.Note(key.address + 0x1000u, 0x100));
        static_cast<void>(table.Seed(record));
        Expect(table.TakeWork().size() == (changes ? 1u : 0u), "a record made ahead is filled again at its first use only if its memory changed");
    }
}

void testWhichRecordMayServeAWaitingShape() {
    const auto asked = Key(0xc00080000ull);
    auto made = asked;
    Expect(MayServe(made, asked), "a record serves its own shape");
    made.depth = 6u;
    made.bytes *= 6u;
    Expect(MayServe(made, asked), "a record with more layers may hold the shape as one of them");
    made = asked;
    made.width *= 2u;
    Expect(!MayServe(made, asked), "a record of another size can't serve the shape");
    made = asked;
    made.address += 0x10000u;
    Expect(!MayServe(made, asked), "a record elsewhere can't serve the shape");
}

void testCpuWrittenRecordIsDetiledAgain() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto record = table.Seed(table.Create(Key(0xc00040000ull), words, reason));
    Expect(record != nullptr && table.TakeWork().size() == 1u, "a new record is queued for its first content");
    table.MarkReady(*record, shared.Serial(), gpuWrites.Serial());
    Expect(!table.RefreshIfChanged(record), "an unchanged record is not detiled again");
    static_cast<void>(shared.Note(0xc00041000ull, 0x100));
    Expect(table.RefreshIfChanged(record) && table.TakeWork().size() == 1u, "a CPU write under the record queues it again");
    Expect(!table.RefreshIfChanged(record), "a queued record is not queued twice");
    table.MarkReady(*record, shared.Serial(), gpuWrites.Serial());
    table.MarkGpuWritten(*record);
    static_cast<void>(shared.Note(0xc00041000ull, 0x100));
    Expect(!table.RefreshIfChanged(record), "a GPU-written record keeps its content");
}

void testReclaimEvictsIdleReadySurfaces() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto oldest = table.Create(Key(0xd00000000ull), words, reason);
    const auto gpuWritten = table.Create(Key(0xd00010000ull), words, reason);
    const auto heldExternally = table.Create(Key(0xd00020000ull), words, reason);
    const auto newest = table.Create(Key(0xd00030000ull), words, reason);
    table.MarkReady(*oldest, shared.Serial(), gpuWrites.Serial());
    table.MarkReady(*gpuWritten, shared.Serial(), gpuWrites.Serial());
    table.MarkGpuWritten(*gpuWritten);
    table.MarkReady(*heldExternally, shared.Serial(), gpuWrites.Serial());
    table.MarkReady(*newest, shared.Serial(), gpuWrites.Serial());
    auto pinDevice = heldExternally->device;
    Expect(table.Size() == 4u && table.HeldBytes() == 0x40000u, "all four test surfaces start in the table");

    const auto reclaimed = table.Reclaim(0x10000u);
    Expect(reclaimed == 0x10000u, "Reclaim evicts one idle ready surface when parked is empty");
    Expect(oldest->retired && !gpuWritten->retired && !heldExternally->retired && !newest->retired, "Reclaim evicts only the oldest unpinned non-gpuNewer surface");
    Expect(table.Size() == 3u && table.HeldBytes() == 0x30000u, "table size and held bytes reflect the evicted surface");

    const auto externalFreed = AgcDriver::Graphics::ReleaseTextureCaches(0x20000u);
    Expect(externalFreed == 0x10000u, "ReleaseTextureCaches evicts the remaining eligible surface via the external reclaimer");
    Expect(newest->retired && !gpuWritten->retired && !heldExternally->retired, "ReleaseTextureCaches leaves gpuNewer and externally pinned surfaces alive");
    Expect(table.Size() == 2u && table.HeldBytes() == 0x20000u, "two non-evictable surfaces remain in the table");
    static_cast<void>(pinDevice);
}

void testReliefKeepsImagesUntilTheGpuIsDone() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto oldest = table.Create(Key(0xd10000000ull), words, reason);
    const auto gpuWritten = table.Create(Key(0xd10010000ull), words, reason);
    const auto newest = table.Create(Key(0xd10020000ull), words, reason);
    for (const auto& surface : {oldest, gpuWritten, newest}) table.MarkReady(*surface, shared.Serial(), gpuWrites.Serial());
    table.MarkGpuWritten(*gpuWritten);
    const auto start = std::chrono::steady_clock::now();
    Expect(table.Relieve(0x10000u, false, start) == 0u && !oldest->retired, "an image in use a moment ago stays while the card has room");
    static_cast<void>(table.Create(Key(0xd10020000ull), words, reason));
    Expect(table.Relieve(0x100000u, false, start + RecentImageTime) == 0x10000u && oldest->retired && !newest->retired, "relief takes only what was not used lately");
    Expect(table.HasEvicted(), "an image given up for memory waits for the batches that may read it");
    const auto held = table.TakeEvicted();
    Expect(held.size() == 1u && held.front() == oldest, "the recorder gets the image given up");
    static_cast<void>(table.Relieve(0x100000u, true, start + RecentImageTime));
    Expect(!gpuWritten->retired, "relief never takes an image only the GPU holds");
}

void testIdleReliefTakesOnlyImagesUnusedForLong() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto start = std::chrono::steady_clock::now();
    const auto idle = table.Create(Key(0xd20000000ull), words, reason);
    const auto idleWritten = table.Create(Key(0xd20010000ull), words, reason);
    const auto busy = table.Create(Key(0xd20020000ull), words, reason);
    for (const auto& surface : {idle, idleWritten, busy}) table.MarkReady(*surface, shared.Serial(), gpuWrites.Serial());
    table.MarkGpuWritten(*idleWritten);
    Expect(table.RelieveIdle(0x1000000u, start) == 0u, "nothing is known to be idle at the first look");
    static_cast<void>(table.Create(Key(0xd20020000ull), words, reason));
    Expect(table.RelieveIdle(0x1000000u, start + IdleImageTime / 2) == 0u && !idle->retired, "an image unused for a short time stays");
    static_cast<void>(table.RelieveIdle(0x1000000u, start + IdleImageTime));
    Expect(!busy->retired, "an image used since the mark stays");
    static_cast<void>(table.Create(Key(0xd20020000ull), words, reason));
    static_cast<void>(table.RelieveIdle(0x1000000u, start + IdleImageTime + IdleImageTime / 2));
    Expect(idle->retired && !busy->retired && !idleWritten->retired, "only the idle image that memory can restore is taken");
    Expect(table.HasEvicted(), "an idle image waits for the batches that may read it");
}

void testScratchIsReusedOnlyAfterRelease() {
    constexpr std::uint64_t MiB = std::uint64_t{1} << 20u;
    ScratchReuse scratch(16u * MiB);
    Expect(!scratch.Full(32u * MiB) && !scratch.Take(8u * MiB), "one image larger than the limit is still unpacked");
    scratch.Add(8u * MiB);
    scratch.Add(4u * MiB);
    Expect(!scratch.Full(4u * MiB) && scratch.Full(8u * MiB), "the limit counts the buffers in use");
    Expect(!scratch.Take(1u * MiB), "a buffer in use is not handed out again");
    scratch.Release();
    const auto small = scratch.Take(3u * MiB);
    const auto large = scratch.Take(3u * MiB);
    Expect(small == std::optional<std::size_t>{1u} && large == std::optional<std::size_t>{0u} && !scratch.Take(1u), "after the barrier each buffer is used once, the smallest that fits first");
    scratch.Clear();
    Expect(!scratch.Take(1u) && !scratch.Full(16u * MiB), "a new batch starts without buffers");
    ScratchReuse unlimited(0u);
    unlimited.Add(64u * MiB);
    Expect(!unlimited.Full(64u * MiB), "no limit when switched off");
}

void testSmallCardsKeepOneGigabyteFree() {
    constexpr VkDeviceSize GiB = VkDeviceSize{1} << 30u;
    constexpr VkDeviceSize MiB = VkDeviceSize{1} << 20u;
    Expect(VideoLimitFor(16u * GiB, DefaultVideoLimitBytes) == DefaultVideoLimitBytes, "a 16 GB card keeps the PS5's limit");
    Expect(VideoLimitFor(11990u * MiB, DefaultVideoLimitBytes) == DefaultVideoLimitBytes, "a 12 GB card reports a little less and keeps the rule too");
    Expect(VideoLimitFor(10u * GiB, DefaultVideoLimitBytes) == 9u * GiB && VideoLimitFor(8u * GiB, DefaultVideoLimitBytes) == 7u * GiB, "a smaller card is used up to 1 GB below its size");
    Expect(VideoLimitFor(GiB, DefaultVideoLimitBytes) == GiB / 2u, "a very small heap keeps half");
    Expect(VideoLimitFor(8u * GiB, 4u * GiB) == 4u * GiB && VideoLimitFor(8u * GiB, 0u) == 0u, "a lower limit or none stays as set");
}

void testPressure() {
    constexpr VkDeviceSize GiB = VkDeviceSize{1} << 30u;
    Expect(PressureOf(15u * GiB, 14u * GiB, 0u) == VideoPressure::None, "no pressure without a limit");
    Expect(PressureOf(15u * GiB, 7u * GiB, 12u * GiB) == VideoPressure::None, "no pressure far below the limit");
    Expect(PressureOf(15u * GiB, 8u * GiB, 12u * GiB) == VideoPressure::Raised, "idle images go from two thirds of the limit");
    Expect(PressureOf(15u * GiB, 12u * GiB, 12u * GiB) == VideoPressure::High, "at the limit the pressure is high");
}

void testNewTexturesBuryTheOnesUnderThem() {
    const auto place = [](std::uint64_t address, std::uint64_t bytes, std::uint32_t size) {
        auto key = Key(address);
        key.bytes = bytes;
        key.width = key.height = size;
        return key;
    };
    const auto older = place(0xe00000000ull, 0x40000, 512);
    Expect(!Buries(place(0xe00000000ull, 0x80000, 1024), older), "a texture at the same address is another view of the same one");
    Expect(Buries(place(0xdfffe0000ull, 0x80000, 1024), older) && Buries(place(0xe00010000ull, 0x40000, 512), older), "one that covers most of it from elsewhere takes its memory");
    Expect(!Buries(place(0xe00030000ull, 0x40000, 512), older), "one that covers a quarter does not");
    auto layers = place(0xdfffc0000ull, 0x100000, 512);
    layers.depth = 3;
    Expect(!Buries(layers, older) && !Buries(older, layers), "a layer of an array and the array are one content");

    using namespace std::chrono_literals;
    Events::ChangeLog shared;
    Events::ChangeLog writes;
    FakeDevice device;
    SurfaceTable table(device, shared, writes);
    std::string reason;
    const auto start = std::chrono::steady_clock::now() + 1h;
    const auto ready = [&](const SurfaceKey& key) {
        const auto surface = table.Create(key, words, reason);
        table.MarkReady(*surface, shared.Serial(), writes.Serial());
        return surface;
    };
    const auto load = [&](std::uint64_t address, std::uint64_t bytes) { static_cast<void>(shared.NoteCpu(address, bytes, "a texture is loaded")); };
    const auto settle = [&](std::chrono::steady_clock::time_point at) { static_cast<void>(table.ExamineRegistrations(~std::size_t{0}, at + RegistrationDelay)); };
    const auto taken = [&](std::chrono::steady_clock::time_point at) { return table.TakeBuried(~std::uint64_t{0}, at + RegistrationDelay + BurialDelay); };
    const auto lost = ready(older);
    const auto beside = ready(place(0xe00100000ull, 0x40000, 512));
    const auto unwritten = ready(place(0xe00200000ull, 0x40000, 512));
    for (const auto& surface : {lost, beside, unwritten}) table.NoteSeen(surface, 10u, start);
    settle(start);
    load(0xe00010000ull, 0x40000);
    const auto taker = ready(place(0xe00010000ull, 0x40000, 1024));
    const auto other = ready(place(0xe00210000ull, 0x40000, 1024));
    table.NoteRegistered(taker, 10u, 11u, start + 1s);
    table.NoteRegistered(other, 10u, 11u, start + 1s);
    Expect(table.ExamineRegistrations(8u, start + 1s) == 0u, "a texture just registered is not looked at before its memory had time to change");
    settle(start + 1s);
    Expect(table.TakeBuried(~std::uint64_t{0}, start + 1s + RegistrationDelay + BurialDelay / 2).empty(), "nothing is given up before the delay is over");
    const auto first = taken(start + 1s);
    Expect(first.size() == 1u && first.front() == lost, "only the texture whose memory was written since goes");
    table.GiveUp(lost);
    Expect(lost->retired && table.HasEvicted() && table.TakeEvicted().size() == 1u && !beside->retired && !unwritten->retired && !taker->retired, "it is held until the GPU is done");

    const auto again = ready(older);
    Expect(again->registered.by == 10u, "what is known about an entry outlives its image");
    settle(start + 2s);
    Expect(taken(start + 2s).size() == 1u && !again->retired, "made again under the one that has the memory, it is given up again");

    const auto late = ready(place(0xe00000000ull - 0x10000, 0x60000, 2048));
    load(0xe00000000ull - 0x10000, 0x60000);
    table.NoteRegistered(late, 5u, 12u, start + 3s);
    settle(start + 3s);
    Expect(!taker->buried, "an entry that may be older than the other takes nothing from it");
    table.Retire(late, "test");

    table.NoteRegistered(again, 9u, 12u, start + 4s);
    Expect(again->registered.after == 0u, "a change that is already known is no new registration");
    table.NoteRegistered(again, 11u, 12u, start + 4s);
    settle(start + 4s);
    Expect(again->registered.by == 12u && taker->buried, "whoever is written into the table last has the memory");
    Expect(taken(start + 4s).size() == 1u, "the one before it is given up");

    const auto large = ready(place(0xe01000000ull, 0x100000, 1024));
    const auto inner = ready(place(0xe01010000ull, 0xc0000, 768));
    table.NoteSeen(large, 12u, start + 5s);
    table.NoteSeen(inner, 12u, start + 5s);
    settle(start + 5s);
    load(0xe01000000ull, 0x100000);
    table.NoteRegistered(inner, 13u, 14u, start + 6s);
    settle(start + 6s);
    Expect(!large->buried, "an entry known before that is copied into another place takes nothing from the texture around it");
    const auto inside = ready(place(0xe01020000ull, 0xc0000, 640));
    load(0xe01020000ull, 0xc0000);
    table.NoteRegistered(inside, 14u, 15u, start + 7s);
    settle(start + 7s);
    Expect(large->buried && inner->buried, "a new texture inside it does, once its own memory is loaded");
    table.MarkGpuWritten(*large);
    const auto drawn = taken(start + 7s);
    Expect(drawn.size() == 1u && drawn.front() == inner, "what the GPU drew is never given up");
}

void testReliefNeeded() {
    constexpr VkDeviceSize GiB = VkDeviceSize{1} << 30u;
    Expect(CardNearlyFull(15u * GiB, 14u * GiB) && !CardNearlyFull(15u * GiB, 13u * GiB) && !CardNearlyFull(0u, GiB), "images in use go only from 92 % of the card's budget");
    Expect(ReliefNeeded(0u, 20u * GiB, 12u * GiB) == 0u, "no relief without a reported budget");
    Expect(ReliefNeeded(15u * GiB, 11u * GiB, 12u * GiB) == 0u, "no relief below the limit");
    Expect(ReliefNeeded(15u * GiB, 12u * GiB - 12u * GiB / 16u, 12u * GiB) == 12u * GiB / 32u, "relief starts just below the limit, so that the limit holds");
    Expect(ReliefNeeded(15u * GiB, 13u * GiB, 0u) == 0u, "without a limit only a nearly full card is relieved");
    Expect(ReliefNeeded(15u * GiB, 14u * GiB, 0u) == 14u * GiB - 15u * GiB / 100u * 85u, "a nearly full card is relieved to 85 %");
    Expect(ReliefNeeded(8u * GiB, 7u * GiB, 12u * GiB) == 0u && ReliefNeeded(8u * GiB, 15u * GiB / 2u, 12u * GiB) == 15u * GiB / 2u - 8u * GiB / 100u * 85u, "a smaller card follows its own budget");
}

void testBucketOverlapBoundariesAndLargeQueries() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;

    auto multiBucketKey = Key(0xe0003f000ull);
    multiBucketKey.bytes = 1024u * 1024u;
    const auto multi = table.Create(multiBucketKey, words, reason);

    auto adjacentKey = Key(0xe00200000ull);
    adjacentKey.bytes = 0x10000u;
    const auto adjacent = table.Create(adjacentKey, words, reason);

    auto largeKey = Key(0xe01000000ull);
    largeKey.bytes = 8u * 1024u * 1024u;
    const auto largeSurface = table.Create(largeKey, words, reason);

    Expect(multi != nullptr && adjacent != nullptr && largeSurface != nullptr, "test surfaces created");

    const auto tailHits = table.Overlapping(0xe00040000ull, 0x100000u);
    Expect(tailHits.size() == 1u && tailHits[0] == multi, "multi-bucket surface visited once on cross-bucket query");

    const auto hugeHits = table.Overlapping(0xe00000000ull, 512ull * 1024ull * 1024ull);
    Expect(hugeHits.size() == 3u, "huge 512 MiB query returns all 3 surfaces without duplicates");

    Expect(table.Holds(0xe00080000ull, 0x1000u), "Holds hits interior bucket of multi-bucket surface");
    Expect(!table.Holds(0xe00180000ull, 0x1000u), "Holds misses gap between surfaces");

    table.MarkReady(*multi, shared.Serial(), gpuWrites.Serial());
    Expect(table.Reclaim(multiBucketKey.bytes) == multiBucketKey.bytes, "multi-bucket surface evicted");
    Expect(!table.Holds(0xe00080000ull, 0x1000u), "Holds returns false after multi-bucket eviction");
    Expect(table.Overlapping(0xe00000000ull, 512ull * 1024ull * 1024ull).size() == 2u, "huge query omits evicted multi-bucket surface");
}

namespace {

struct FakePoolDriver {
    std::atomic<std::uint64_t> nextHandle{1};
    std::atomic<std::uint64_t> allocCalls{0};
    std::atomic<std::uint64_t> freeCalls{0};
    std::atomic<bool> failNext{false};
};

FakePoolDriver& fakePoolDriver() {
    static FakePoolDriver driver;
    return driver;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeAllocateMemory(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory* memory) {
    auto& driver = fakePoolDriver();
    driver.allocCalls.fetch_add(1, std::memory_order_relaxed);
    if (driver.failNext.exchange(false, std::memory_order_acq_rel)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *memory = reinterpret_cast<VkDeviceMemory>(static_cast<std::uintptr_t>(driver.nextHandle.fetch_add(1, std::memory_order_relaxed)));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {
    fakePoolDriver().freeCalls.fetch_add(1, std::memory_order_relaxed);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL fakePoolDeviceProc(VkDevice, const char* name) {
    if (std::strcmp(name, "vkAllocateMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&fakeAllocateMemory);
    if (std::strcmp(name, "vkFreeMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&fakeFreeMemory);
    return nullptr;
}

}

void testDedicatedSpareReuseAndRelease() {
    auto& driver = fakePoolDriver();
    driver.allocCalls.store(0, std::memory_order_relaxed);
    driver.freeCalls.store(0, std::memory_order_relaxed);
    driver.failNext.store(false, std::memory_order_relaxed);

    AgcDriver::Graphics::Context context{};
    context.device = reinterpret_cast<VkDevice>(static_cast<std::uintptr_t>(0x1000u));
    context.deviceProc = &fakePoolDeviceProc;

    ImagePool pool(context);
    const VkMemoryRequirements req64{VkDeviceSize{64} << 20u, 65536u, 1u};
    const VkMemoryRequirements req32{VkDeviceSize{32} << 20u, 65536u, 1u};

    PooledMemory first{};
    Expect(pool.Allocate(req64, 0u, first) == VK_SUCCESS, "first dedicated allocation succeeds");
    Expect(first.dedicated && first.memory != VK_NULL_HANDLE, "first allocation is dedicated");
    Expect(driver.allocCalls.load() == 1u, "first dedicated allocation calls vkAllocateMemory once");

    pool.Free(first);
    auto counts = pool.Counts();
    Expect(counts.dedicated == 0u && counts.spareDedicated == 1u && counts.spareDedicatedBytes == req64.size, "freed dedicated allocation is cached as spare");

    PooledMemory second{};
    Expect(pool.Allocate(req64, 0u, second) == VK_SUCCESS, "second dedicated allocation succeeds");
    Expect(second.memory == first.memory && second.dedicated, "second dedicated allocation reuses cached VkDeviceMemory");
    Expect(driver.allocCalls.load() == 1u, "reused dedicated allocation skips vkAllocateMemory");
    counts = pool.Counts();
    Expect(counts.dedicatedReused == 1u && counts.spareDedicated == 0u && counts.spareDedicatedBytes == 0u, "dedicated reuse counters updated");

    PooledMemory diffType{};
    pool.Free(second);
    Expect(pool.Allocate(req64, 1u, diffType) == VK_SUCCESS, "different memoryType does not reuse type 0 spare");
    Expect(diffType.memory != second.memory && driver.allocCalls.load() == 2u, "different memoryType allocates fresh memory");
    pool.Free(diffType);

    const auto released = pool.ReleaseSpares();
    Expect(released == req64.size * 2u, "ReleaseSpares releases all cached dedicated bytes");
    counts = pool.Counts();
    Expect(counts.spareDedicated == 0u && counts.spareDedicatedBytes == 0u, "ReleaseSpares clears spare dedicated cache");

    PooledMemory third{};
    Expect(pool.Allocate(req32, 0u, third) == VK_SUCCESS, "32 MiB dedicated allocation succeeds");
    pool.Free(third);
    driver.failNext.store(true, std::memory_order_release);
    PooledMemory oomRetry{};
    Expect(pool.Allocate(req64, 0u, oomRetry) == VK_SUCCESS, "OOM releases dedicated spares synchronously and retries");
    Expect(pool.Counts().spareDedicated == 0u, "OOM retry emptied dedicated spares");
    pool.Free(oomRetry);
}

class ParkableSurface final : public DeviceSurface {
public:
    ParkableSurface(AgcDriver::Graphics::GuestTextureResource resource, bool storage, bool flexibleUsage) : resource(resource), storage(storage), flexibleUsage(flexibleUsage) {}

    std::uint64_t View(const ViewKey& view, std::uint32_t kind, std::string&) override { return 0x200u + view.baseLevel + kind; }
    std::uint32_t Layout() const override { return 1u; }
    bool SupportsStorage() const noexcept override { return storage; }
    bool MatchesUsage(bool requireStorage) const noexcept override { return flexibleUsage ? (!requireStorage || storage) : (requireStorage ? storage : !storage); }
    bool Matches(const AgcDriver::Graphics::GuestTextureResource& other) const override {
        return resource.baseAddress == other.baseAddress && resource.width == other.width && resource.height == other.height && resource.format == other.format && resource.dstSelX == other.dstSelX;
    }
    bool MatchesShape(const AgcDriver::Graphics::GuestTextureResource& other) const override {
        return resource.width == other.width && resource.height == other.height && resource.format == other.format;
    }
    void Rebase(const AgcDriver::Graphics::GuestTextureResource& other) override {
        resource = other;
        ++rebased;
    }
    void Recycle() override { ++recycled; }

    AgcDriver::Graphics::GuestTextureResource resource;
    bool storage = true;
    bool flexibleUsage = false;
    std::uint32_t rebased = 0;
    std::uint32_t recycled = 0;
};

class ParkableDevice final : public SurfaceDevice {
public:
    std::uint32_t created = 0;
    bool flexibleUsage = false;

    std::shared_ptr<DeviceSurface> Create(const SurfaceKey&, std::span<const std::uint32_t, 8>, std::string&) override {
        ++created;
        return std::make_shared<ParkableSurface>(AgcDriver::Graphics::GuestTextureResource{}, false, flexibleUsage);
    }

    std::shared_ptr<DeviceSurface> CreateFromResource(const SurfaceKey&, const AgcDriver::Graphics::GuestTextureResource& resource, std::string&) override {
        ++created;
        return std::make_shared<ParkableSurface>(resource, true, flexibleUsage);
    }

    std::shared_ptr<DeviceSurface> CreateFromResourceWithUsage(const SurfaceKey&, const AgcDriver::Graphics::GuestTextureResource& resource, bool requireStorage, std::string&) override {
        ++created;
        return std::make_shared<ParkableSurface>(resource, requireStorage || flexibleUsage, flexibleUsage);
    }
};

void testParkedShapeIndexUsageAndFindRevival() {
    namespace G = AgcDriver::Graphics;
    ParkableDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites, std::uint64_t{4096} << 20u);
    std::string reason;

    G::GuestTextureResource resA{};
    resA.baseAddress = 0x300000000ull;
    resA.width = 128;
    resA.height = 128;
    resA.format = 10;
    resA.mipCount = resA.allocatedMipCount = 1;
    resA.dstSelX = 4;

    auto keyA = Key(resA.baseAddress);
    keyA.width = 128;
    keyA.height = 128;

    auto first = table.CreateResource(keyA, resA, reason, true);
    Expect(first != nullptr && device.created == 1u, "first resource created");
    auto* firstDev = static_cast<ParkableSurface*>(first->device.get());
    table.Retire(first, "test retire");
    first.reset();
    Expect(table.ParkedMemory() == keyA.bytes, "retired surface is parked");

    auto resAViewDiff = resA;
    resAViewDiff.dstSelX = 5;
    auto sameKeyRevived = table.CreateResource(keyA, resAViewDiff, reason, true);
    Expect(sameKeyRevived != nullptr && sameKeyRevived->device.get() == firstDev && device.created == 1u, "same-address view-only change revives parked device");
    Expect(firstDev->rebased == 1u && firstDev->recycled == 1u, "view-only revival rebases and recycles parked device");

    table.Retire(sameKeyRevived, "test retire 2");
    sameKeyRevived.reset();

    auto resB = resA;
    resB.baseAddress = 0x310000000ull;
    auto keyB = keyA;
    keyB.address = resB.baseAddress;
    auto foundRevived = table.FindFromResource(keyB, resB, reason);
    Expect(foundRevived.has_value() && foundRevived->surface != nullptr && foundRevived->surface->device.get() == firstDev && device.created == 1u, "FindFromResource revives parked surface across addresses");
    Expect(firstDev->rebased == 2u && firstDev->recycled == 2u, "FindFromResource cross-address revival rebases and recycles");

    table.Retire(foundRevived->surface, "test retire 3");
    foundRevived.reset();
    static_cast<void>(table.TakeWork());
    Expect(table.Reclaim(keyB.bytes) == keyB.bytes && table.ParkedMemory() == 0u, "Reclaim purges parked entry from list and shape index");

    auto afterReclaim = table.CreateResource(keyB, resB, reason, true);
    Expect(afterReclaim != nullptr && device.created == 2u, "after Reclaim, CreateResource allocates fresh device");

    device.flexibleUsage = true;
    auto resC = resA;
    resC.baseAddress = 0x320000000ull;
    auto keyC = keyA;
    keyC.address = resC.baseAddress;
    keyC.format = 36;
    resC.format = 36;
    auto blockSurf = table.CreateResource(keyC, resC, reason, false);
    Expect(blockSurf != nullptr && blockSurf->device->SupportsStorage() && device.created == 3u, "flexible-usage surface created with storage flag");
    auto* blockDev = blockSurf->device.get();
    table.Retire(blockSurf, "test retire block");
    blockSurf.reset();

    auto blockRevived = table.CreateResource(keyC, resC, reason, false);
    Expect(blockRevived != nullptr && blockRevived->device.get() == blockDev && device.created == 3u, "MatchesUsage revives block-storage surface for requireStorage=false");
}

void testRetiredParkedSurfaceRecyclesHeapSlot() {
    struct FakeHeapDevice final : public Heap::HeapDevice {
        std::uint64_t writes = 0;
        void WriteImage(std::uint32_t, std::uint32_t, std::uint64_t, std::uint32_t) override { ++writes; }
        void WriteSampler(std::uint32_t, std::uint64_t) override { ++writes; }
    };
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable surfaces(device, shared, gpuWrites);
    FakeHeapDevice heapDevice;
    Heap::SlotTable slots(heapDevice, 4u, 4u, 3u);
    std::string reason;
    const auto storageKind = Heap::LastSampledKind + 1u;

    auto first = surfaces.Create(Key(0x410000000ull), words, reason, true);
    auto second = surfaces.Create(Key(0x420000000ull), words, reason, true);
    Expect(first != nullptr && second != nullptr, "created two storage surfaces for slot lease test");
    if (first == nullptr || second == nullptr) return;

    Expect(first->device.use_count() == 1, "SlotOwner does not inflate device use_count");
    auto firstBatchKeep = first->SlotOwner();
    auto secondBatchKeep = second->SlotOwner();
    Expect(firstBatchKeep != nullptr && secondBatchKeep != nullptr, "fresh surfaces provide non-null SlotOwner");
    Expect(first->device.use_count() == 1, "holding SlotOwner leaves device use_count at 1");

    const auto slot1 = slots.ImageSlot(storageKind, {0x1001u, 1u, firstBatchKeep});
    const auto slot2 = slots.ImageSlot(storageKind, {0x1002u, 1u, secondBatchKeep});
    Expect(slot1 == 1u && slot2 == 2u, "two storage surfaces fill the 2 usable storage slots");

    surfaces.Retire(first, "slot lease test retire");
    Expect(first->SlotOwner() == nullptr, "Retire releases surface SlotOwner");
    Expect(surfaces.ParkedMemory() == first->key.bytes, "retired surface device remains parked");
    first.reset();

    auto third = surfaces.Create(Key(0x430000000ull), words, reason, true);
    Expect(third != nullptr, "created third storage surface");
    if (third == nullptr) return;
    Expect(slots.ImageSlot(storageKind, {0x1003u, 1u, third->SlotOwner()}) == Heap::NoSlot, "in-flight GPU batch lease pins slot until batch finishes");

    firstBatchKeep.reset();
    Expect(surfaces.ParkedMemory() == third->key.bytes, "retired device stays parked after batch releases lease");
    const auto recycledSlot = slots.ImageSlot(storageKind, {0x1003u, 1u, third->SlotOwner()});
    Expect(recycledSlot == slot1 && slots.Counts().recycled == 1u, "releasing batch lease recycles storage slot even while device stays parked");

    auto promotedOldLease = third->RotateSlotOwner();
    Expect(promotedOldLease != nullptr && third->SlotOwner() != nullptr && third->SlotOwner() != promotedOldLease, "RotateSlotOwner issues a distinct lease");
    promotedOldLease.reset();
    const auto rewritten = slots.ImageSlot(storageKind, {0x1003u, 1u, third->SlotOwner()});
    Expect(rewritten == recycledSlot && slots.Counts().recycled == 2u, "expired rotated lease forces descriptor rewrite on same view handle");
}

void testStorageSlotOwnerIndependentOfSampled() {
    struct FakeHeapDevice : Heap::HeapDevice {
        void WriteImage(std::uint32_t, std::uint32_t, std::uint64_t, std::uint32_t) override {}
        void WriteSampler(std::uint32_t, std::uint64_t) override {}
    };
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable surfaces(device, shared, gpuWrites);
    FakeHeapDevice heapDevice;
    Heap::SlotTable slots(heapDevice, 4u, 4u, 3u);
    std::string reason;
    const auto sampledKind = Heap::FirstImageKind;
    const auto storageKind = Heap::LastSampledKind + 1u;

    auto first = surfaces.Create(Key(0x510000000ull), words, reason, true);
    auto second = surfaces.Create(Key(0x520000000ull), words, reason, true);
    auto third = surfaces.Create(Key(0x530000000ull), words, reason, true);
    Expect(first != nullptr && second != nullptr && third != nullptr, "created three live surfaces for independent storage lease test");
    if (first == nullptr || second == nullptr || third == nullptr) return;

    auto firstStorage = first->StorageSlotOwner();
    auto secondStorage = second->StorageSlotOwner();
    Expect(firstStorage != nullptr && firstStorage != first->SlotOwner(), "StorageSlotOwner is distinct from sampled SlotOwner");
    Expect(first->PeekStorageSlotOwner() == firstStorage, "PeekStorageSlotOwner observes active storage lease");
    Expect(slots.ImageSlot(sampledKind, {0x2001u, 1u, first->SlotOwner()}) == 1u, "first sampled slot binds");
    Expect(slots.ImageSlot(sampledKind, {0x2002u, 1u, second->SlotOwner()}) == 2u, "second sampled slot binds");
    const auto storageSlot1 = slots.ImageSlot(storageKind, {0x3001u, 1u, firstStorage});
    const auto storageSlot2 = slots.ImageSlot(storageKind, {0x3002u, 1u, secondStorage});
    Expect(storageSlot1 == 1u && storageSlot2 == 2u, "two live surfaces fill both usable storage slots");

    secondStorage.reset();
    surfaces.ReleaseAllStorageSlotOwners();
    Expect(first->SlotOwner() != nullptr && second->SlotOwner() != nullptr, "ReleaseAllStorageSlotOwners preserves sampled SlotOwner");
    Expect(first->PeekStorageSlotOwner() == nullptr && second->PeekStorageSlotOwner() == nullptr, "ReleaseAllStorageSlotOwners drops surface storage leases");
    Expect(slots.SweepStorage() == 1u, "SweepStorage frees idle storage slot while in-flight batch lease stays pinned");
    Expect(slots.ImageSlot(sampledKind, {0x2003u, 1u, third->SlotOwner()}) == 3u, "sampled slots of live surfaces remain intact");

    const auto recycled = slots.ImageSlot(storageKind, {0x3003u, 1u, third->StorageSlotOwner()});
    Expect(recycled == storageSlot2, "third surface reuses idle second surface storage slot while second stays live");

    first->RestoreStorageSlotOwner(firstStorage);
    Expect(first->PeekStorageSlotOwner() == firstStorage, "RestoreStorageSlotOwner reattaches preserved active-table lease");
    surfaces.Retire(first, "independent storage lease retire");
    Expect(first->SlotOwner() == nullptr && first->StorageSlotOwner() == nullptr, "Retire clears both sampled and storage slot owners");
    first->RestoreStorageSlotOwner(firstStorage);
    Expect(first->PeekStorageSlotOwner() == nullptr, "RestoreStorageSlotOwner refuses retired surface");
}

void testStaleAndNewerBloomFilterInvalidation() {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog gpuWrites;
    SurfaceTable table(device, shared, gpuWrites);
    std::string reason;
    const auto first = table.Create(Key(0x600000000ull), words, reason);
    const auto second = table.Create(Key(0x610000000ull), words, reason);
    Expect(first != nullptr && second != nullptr, "created two surfaces for bloom filter test");
    if (first == nullptr || second == nullptr) return;
    static_cast<void>(table.Seed(first));
    static_cast<void>(table.Seed(second));

    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> probeFirst{{{0x600000000ull, 0x1000ull}}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> probeSecond{{{0x610000000ull, 0x1000ull}}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> probeDisjoint{{{0x605000000ull, 0x1000ull}}};

    Expect(!table.HasStaleOverlapping(probeFirst) && !table.HasGpuNewerOverlapping(probeFirst), "clean surfaces do not trigger stale or newer filters");
    table.MarkGpuWritten(*first);
    Expect(table.HasStaleOverlapping(probeFirst) && table.StaleOverlappingIn(probeFirst).size() == 1u, "first surface hits stale filter");
    Expect(table.HasGpuNewerOverlapping(probeFirst) && table.GpuNewerOverlappingIn(probeFirst).size() == 1u, "first surface hits newer filter");
    Expect(!table.HasStaleOverlapping(probeDisjoint) && table.StaleOverlappingIn(probeDisjoint).empty(), "disjoint probe misses stale filter");
    Expect(!table.HasGpuNewerOverlapping(probeDisjoint) && table.GpuNewerOverlappingIn(probeDisjoint).empty(), "disjoint probe misses newer filter");
    Expect(!table.HasStaleOverlapping(probeSecond) && !table.HasGpuNewerOverlapping(probeSecond), "unwritten second surface misses both filters");

    table.MarkGpuWritten(*second);
    Expect(table.HasStaleOverlapping(probeSecond) && table.HasGpuNewerOverlapping(probeSecond), "adding second surface invalidates published bloom filters");

    table.MarkWrittenBack(*first);
    Expect(!table.HasStaleOverlapping(probeFirst) && table.StaleOverlappingIn(probeFirst).empty(), "MarkWrittenBack clears first surface from stale filter");
    Expect(table.HasGpuNewerOverlapping(probeFirst), "MarkWrittenBack leaves first surface in newer filter");

    table.ClearGpuNewer(*first);
    Expect(!table.HasGpuNewerOverlapping(probeFirst) && table.GpuNewerOverlappingIn(probeFirst).empty(), "ClearGpuNewer clears first surface from newer filter");
    Expect(table.HasStaleOverlapping(probeSecond) && table.HasGpuNewerOverlapping(probeSecond), "second surface remains visible after clearing first");

    table.Retire(second, "bloom retire");
    Expect(!table.HasStaleOverlapping(probeSecond) && !table.HasGpuNewerOverlapping(probeSecond), "Retire clears second surface from stale and newer filters");
}

void testImagesOverATarget() {
    SurfaceKey target;
    target.address = 0x425c9e0000;
    target.bytes = 0x3c0000;
    target.format = 36u;
    target.tileMode = 27u;
    target.dimension = 9u;
    target.width = 1280u;
    target.height = 720u;
    target.mips = 1u;
    Expect(HoldsImage(target, target), "a target is not the image that holds it");
    auto layers = target;
    layers.address -= 2u * target.bytes;
    layers.bytes = 6u * target.bytes;
    layers.dimension = 13u;
    layers.depth = 6u;
    Expect(HoldsImage(layers, target), "an array does not hold the target that is one of its layers");
    Expect(!HoldsImage(target, layers), "a layer holds its whole array");
    auto shadow = target;
    shadow.bytes = 0x200000;
    shadow.format = 7u;
    shadow.width = 1024u;
    shadow.height = 1024u;
    for (const std::uint64_t place : {0x425cd30000ull, 0x425c9e0000ull, 0x425c8e0000ull}) {
        shadow.address = place;
        Expect(!HoldsImage(shadow, target), "an older image over the memory of a target passes for the target");
    }
    auto larger = target;
    larger.address -= 0x100000;
    larger.bytes = 0x2000000;
    larger.width = 3840u;
    larger.height = 2160u;
    Expect(!HoldsImage(larger, target), "a larger image around the memory of a target passes for the target");
    auto beside = target;
    beside.address += 0x10000;
    Expect(!HoldsImage(beside, target), "an image that starts inside the target passes for the target");
}

int main() {
    testMultisampleKeys();
    testImagesOverATarget();
    testBudgetDropsLeastRecentlyUsed();
    testCpuWrittenRecordIsDetiledAgain();
    testWaitersHearOfNewAndSeededRecords();
    testARecordMadeAheadIsCheckedAtItsFirstUse();
    testWhichRecordMayServeAWaitingShape();
    testReclaimEvictsIdleReadySurfaces();
    testReliefKeepsImagesUntilTheGpuIsDone();
    testReliefNeeded();
    testNewTexturesBuryTheOnesUnderThem();
    testIdleReliefTakesOnlyImagesUnusedForLong();
    testPressure();
    testSmallCardsKeepOneGigabyteFree();
    testScratchIsReusedOnlyAfterRelease();
    testGpuWrittenSurfacesAreLeftToTheExistingCache();
    testImageSetNotesAreNotGpuWrites();
    testBlockTexelViews();
    testSurfacesAreSharedAndQueued();
    testQueuedSurfaceIsNotQueuedAgain();
    testWritesMakeSurfacesStale();
    testRefusals();
    testOwnGpuWritesKeepTheSurface();
    testMemoryUnderRecordsStaysAwake();
    testForeignWritesHandTheSurfaceBack();
    testFindDoesNotClearGpuNewerForFutureWrites();
    testCpuReuseMakesARecordStale();
    testRetiredRecordLeavesTheTable();
    testStaleMirrorIndex();
    testOverlapQuery();
    testRecordsHoldTheirRangesAndRefusalsAreCounted();
    testBucketOverlapBoundariesAndLargeQueries();
    testDedicatedSpareReuseAndRelease();
    testParkedShapeIndexUsageAndFindRevival();
    testRetiredParkedSurfaceRecyclesHeapSlot();
    testStorageSlotOwnerIndependentOfSampled();
    testStaleAndNewerBloomFilterInvalidation();
    if (failures != 0) return 1;
    std::printf("unified images tests passed\n");
    return 0;
}
