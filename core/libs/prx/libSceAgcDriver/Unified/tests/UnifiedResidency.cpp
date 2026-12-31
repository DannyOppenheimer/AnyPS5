#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libSceAgcDriver/Unified/include/MappedPages.hpp"
#include "prx/libSceAgcDriver/Unified/include/UploadScatter.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <random>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/mman.h>
#endif
#include <cstdio>
#include <deque>
#include <stdexcept>
#include <string_view>
#include <cstring>
#include <vector>
#include <map>
#include <memory>
#include <set>
#include <utility>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

class FakeDevice final : public ResidencyDevice {
public:
    std::uint32_t poolLimit = 4;
    bool failBind = false;
    std::set<std::uint32_t> pools;
    std::map<std::uint64_t, std::uint64_t> buffers;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<std::uint32_t, std::uint32_t>> bound;
    std::uint64_t nextHandle = 1;
    std::uint64_t bindCalls = 0;

    bool CreatePool(std::uint32_t pool) override {
        if (pools.size() >= poolLimit) return false;
        pools.insert(pool);
        return true;
    }
    void DestroyPool(std::uint32_t pool) override { pools.erase(pool); }
    std::optional<DeviceBuffer> CreateBuffer(std::uint64_t bytes) override {
        const auto handle = nextHandle++;
        buffers.emplace(handle, bytes);
        return DeviceBuffer{handle, handle << 40u};
    }
    void DestroyBuffer(std::uint64_t handle) override { buffers.erase(handle); }
    bool Bind(std::uint64_t handle, std::span<const ChunkBind> binds) override {
        ++bindCalls;
        if (failBind) return false;
        for (const auto& bind : binds) {
            if (bind.bound) bound[{handle, bind.offset}] = {bind.chunk.pool, bind.chunk.index};
            else bound.erase({handle, bind.offset});
        }
        return true;
    }
};

void testAddBindsNothing() {
    FakeDevice device;
    Residency residency(device, 0);
    Expect(residency.Add(0x10008000, 0x30000), "a range is added");
    Expect(!residency.Add(0x10010000, 0x1000), "an overlapping range is refused");
    Expect(device.buffers.size() == 1 && device.buffers.begin()->second == MirrorWindowBytes, "a range below 512 GiB lies in the one mirror buffer over the window");
    Expect(device.bound.empty() && device.pools.empty(), "adding a range binds no memory");
    Expect(residency.Owns(0x10008000, 0x30000) && !residency.Owns(0x10008000, 0x30001) && !residency.Owns(0x10000000, 1), "ownership follows the added bytes");
    Expect(!residency.Translate(0x10008000, 4).has_value(), "an unbound page has no device address");
}

void testMakeResidentBindsCoveringChunks() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x10008000, 0x30000);
    const auto made = residency.MakeResident(0x1000f000, 0x2000, 1);
    Expect(made.size() == 1 && made[0].address == 0x10008000 && made[0].size == 0x18000, "the first resident span starts at the range and ends at the second chunk");
    Expect(device.bound.size() == 2 && device.pools.size() == 1, "two chunks are bound from one pool");
    const auto again = residency.MakeResident(0x10010000, 0x100, 2);
    Expect(again.empty(), "a bound chunk is not bound again");
    const auto span = residency.Translate(0x10009000, 0x10);
    Expect(span && span->offset == 0x10009000 && span->address == (std::uint64_t{1} << 40u) + 0x10009000, "a resident page translates to the mirror base plus its guest address");
    Expect(!residency.Translate(0x1001f000, 0x2000).has_value(), "a span reaching an unbound chunk does not translate");
    const auto tail = residency.MakeResident(0x10030000, 0x10000, 3);
    Expect(tail.size() == 1 && tail[0].address == 0x10030000 && tail[0].size == 0x8000, "the last span ends at the range");
    Expect(residency.Counts().boundBytes == 3 * ChunkBytes, "bound bytes are counted");
}

void testEvictionTakesTheOldestRange() {
    FakeDevice device;
    Residency residency(device, 2 * ChunkBytes);
    residency.Add(0x20000000, 2 * ChunkBytes);
    residency.Add(0x30000000, 2 * ChunkBytes);
    residency.MakeResident(0x20000000, 2 * ChunkBytes, 1);
    residency.MakeResident(0x30000000, 2 * ChunkBytes, 2);
    const auto none = residency.Evict(2);
    Expect(none.size() == 1 && none[0].address == 0x20000000 && none[0].size == 2 * ChunkBytes, "the range used least recently is evicted");
    Expect(!residency.Translate(0x20000000, 4).has_value() && residency.Translate(0x30000000, 4).has_value(), "eviction unbinds only the evicted range");
    Expect(residency.Evict(3).empty(), "nothing is evicted within the budget");
    residency.MakeResident(0x20000000, ChunkBytes, 3);
    Expect(residency.Evict(3).size() == 1 && residency.Translate(0x20000000, 4).has_value(), "a range in use this frame is kept");
    Expect(residency.Counts().evicted == 2, "evictions are counted");
}

void testEvictionKeepsVetoedRanges() {
    FakeDevice device;
    Residency residency(device, ChunkBytes);
    residency.Add(0x20000000, ChunkBytes);
    residency.Add(0x30000000, ChunkBytes);
    residency.MakeResident(0x20000000, ChunkBytes, 1);
    residency.MakeResident(0x30000000, ChunkBytes, 2);
    residency.SetKeep([](std::uint64_t address, std::uint64_t) { return address == 0x20000000; });
    const auto evicted = residency.Evict(3);
    Expect(evicted.size() == 1 && evicted[0].address == 0x30000000, "a range the veto keeps is passed over for a newer one");
    Expect(residency.Translate(0x20000000, 4).has_value(), "the vetoed range stays bound");
    residency.SetKeep([](std::uint64_t, std::uint64_t) { return true; });
    residency.MakeResident(0x30000000, ChunkBytes, 3);
    Expect(residency.Evict(4).empty() && residency.Counts().boundBytes == 2 * ChunkBytes, "nothing is evicted when every range is vetoed");
}

void testRemoveReturnsChunks() {
    FakeDevice device;
    device.poolLimit = 1;
    Residency residency(device, 0);
    residency.Add(0x40000000, PoolBytes);
    Expect(residency.MakeResident(0x40000000, PoolBytes, 1).size() == 1, "a whole pool is bound");
    residency.Add(0x60000000, ChunkBytes);
    Expect(residency.MakeResident(0x60000000, ChunkBytes, 1).empty() && residency.Counts().refused == 1, "binding past the pools is refused");
    residency.Remove(0x40000000);
    Expect(device.bound.empty() && residency.Counts().boundBytes == 0, "removing a range unbinds it");
    Expect(residency.MakeResident(0x60000000, ChunkBytes, 2).size() == 1, "removed chunks are reused");
}

void testFailedBindKeepsChunksFree() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x50000000, ChunkBytes);
    device.failBind = true;
    Expect(residency.MakeResident(0x50000000, ChunkBytes, 1).empty(), "a failed bind makes nothing resident");
    device.failBind = false;
    Expect(residency.MakeResident(0x50000000, ChunkBytes, 1).size() == 1 && residency.Counts().boundBytes == ChunkBytes, "the chunks of a failed bind are bound later");
}

struct GuestBlock {
    std::vector<std::byte> storage = std::vector<std::byte>(9 * ChunkBytes);
    std::uint64_t base = Aligned();
    std::byte* At(std::uint64_t offset) { return reinterpret_cast<std::byte*>(base + offset); }
    std::uint64_t Mirror(std::uint64_t offset) const { return base + offset - MirrorSegmentBase(base + offset); }
    std::uint64_t Aligned() const {
        const auto first = (reinterpret_cast<std::uint64_t>(storage.data()) + ChunkBytes - 1) & ~(ChunkBytes - 1);
        return MirrorSegmentBase(first) == MirrorSegmentBase(first + 4 * ChunkBytes - 1) ? first : first + 4 * ChunkBytes;
    }
};

void testRejectedEvictionKeepsBytesAndSlot() {
    FakeDevice device;
    Residency residency(device, ChunkBytes);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (auto index : {0u, 1u, 2u}) residency.Add(guest.base + index * ChunkBytes, ChunkBytes);
    std::memset(guest.At(0), 0x57, ChunkBytes);
    Expect(uploads.Prepare(guest.base, ChunkBytes, 1), "old range is prepared");
    Expect(uploads.Prepare(guest.base + ChunkBytes, ChunkBytes, 2), "current range is prepared");
    std::memset(guest.At(0), 0xa3, ChunkBytes);
    const auto before = Residency::Unbinds();
    const auto calls = device.bindCalls;
    device.failBind = true;
    Expect(uploads.Evict(2).empty(), "a rejected unbind cannot evict the oldest range");
    Expect(device.bindCalls == calls + 1 && Residency::Unbinds() == before, "eviction stops on rejection without publishing an unbind");
    Expect(residency.Counts().boundBytes == 2 * ChunkBytes && residency.Counts().evicted == 0 && uploads.Counts().evictedRanges == 0,
           "rejected eviction preserves residency accounting");
    Expect(residency.Translate(guest.base, ChunkBytes).has_value(), "rejected eviction retains the old mapping");
    device.failBind = false;
    Expect(uploads.Prepare(guest.base + 2 * ChunkBytes, ChunkBytes, 2), "new range is prepared after rejection");
    std::set<std::pair<std::uint32_t, std::uint32_t>> slots;
    for (const auto& entry : device.bound) slots.insert(entry.second);
    Expect(slots.size() == 3, "the still bound slot cannot be assigned to another guest chunk");
    const auto taken = uploads.Take();
    Expect(taken.size() == 3 && taken.front().guest == guest.base && taken.front().bytes.size() == ChunkBytes &&
           taken.front().bytes.front() == std::byte{0x57} && taken.front().bytes.back() == std::byte{0x57},
           "rejected eviction keeps the original upload snapshot");
    const auto retried = uploads.Evict(2);
    Expect(retried.size() == 1 && retried.front().address == guest.base && device.bound.size() == 2, "next eviction retries the original victim once");
}

void testRejectedRemovePreservesSharedHolder() {
    FakeDevice device;
    Residency residency(device, 0);
    constexpr std::uint64_t base = 0x30000000;
    const auto edge = base + ChunkBytes + ChunkBytes / 2;
    residency.Add(base, edge - base);
    residency.Add(edge, ChunkBytes / 2);
    residency.MakeResident(base, edge - base, 1);
    residency.MakeResident(edge, ChunkBytes / 2, 1);
    const auto before = residency.Removals();
    device.failBind = true;
    residency.Remove(base);
    Expect(residency.Removals() == before && residency.Translate(base, 2 * ChunkBytes).has_value(), "failed remove retains both holders and the private chunk");
    device.failBind = false;
    residency.Remove(edge);
    Expect(device.bound.size() == 2 && residency.Translate(base, edge - base).has_value(), "the shared chunk is still owned after the other holder leaves");
    residency.Remove(base);
    Expect(device.bound.empty() && residency.Counts().boundBytes == 0, "successful removal retires both chunks");
}

void testReleaseKeepsPendingSlices() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, 3 * ChunkBytes);
    *guest.At(0) = std::byte{0x12};
    *guest.At(2 * ChunkBytes) = std::byte{0x34};
    Expect(uploads.Prepare(guest.base, 3 * ChunkBytes, 1), "three contiguous chunks are prepared");
    const std::vector<GuestSpan> middle{{guest.base + ChunkBytes, ChunkBytes}};
    std::memset(guest.At(0), 0xee, 3 * ChunkBytes);
    device.failBind = true;
    Expect(uploads.Release(middle, {}).empty() && residency.Translate(guest.base, 3 * ChunkBytes).has_value(), "failed partial release preserves the whole upload");
    device.failBind = false;
    const auto released = uploads.Release(middle, {});
    Expect(released.size() == 1 && released.front().address == middle.front().address && released.front().size == ChunkBytes, "retry releases just the middle chunk");
    const auto taken = uploads.Take();
    Expect(taken.size() == 2 && taken[0].bytes.size() == ChunkBytes && taken[1].bytes.size() == ChunkBytes &&
           taken[0].guest == guest.base && taken[1].guest == guest.base + 2 * ChunkBytes && taken[0].offset == guest.Mirror(0) &&
           taken[1].offset == guest.Mirror(2 * ChunkBytes) && taken[0].bytes.front() == std::byte{0x12} && taken[1].bytes.front() == std::byte{0x34},
           "only still bound slices retain their original guest bytes and offsets");
}

template<class Core, class Uploads>
void trackStaging(Core& core, Uploads& uploads, bool enabled) {
    if constexpr (requires { core.SetStagedHashes(enabled); uploads.TrackBusy(core); }) {
        core.SetStagedHashes(enabled);
        if (enabled) uploads.TrackBusy(core);
    }
}

void testBusyUploadReceipts() {
    GuestBlock guest;
    const auto base = guest.base;
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    auto* core = &MemoryCore::Get();
    trackStaging(*core, uploads, true);
    Expect(residency.Add(base, ChunkBytes), "the test buffer is mapped");
    Expect(uploads.Prepare(base, PageBytes, 1), "the test page is resident");
    static_cast<void>(uploads.Take());
    core->Register(base, PageBytes);
    const std::array span{std::pair{base, PageBytes}};
    const auto consume = [&] {
        core->BumpConsumeEpoch();
        const auto dirty = core->ConsumeDirtyIn(span);
        return core->WithoutGpuWritten(dirty);
    };
    const auto send = [&](const std::vector<DirtyRange>& ranges) {
        uploads.NoteDirty(ranges);
        return uploads.Take();
    };
    const auto firstByte = [&](const std::vector<PendingUpload>& pending, std::byte value) {
        for (const auto& part : pending) {
            if (part.guest == base && !part.bytes.empty() && part.bytes.front() == value) return true;
        }
        return false;
    };
    for (unsigned frame = 1; frame <= 3; ++frame) {
        core->AdvanceFrame();
        core->PrepareHostWrite(base, 1);
        *guest.At(0) = static_cast<std::byte>(frame);
        Expect(firstByte(send(consume()), static_cast<std::byte>(frame)), "a new CPU byte reaches staging during setup");
    }
    if (!core->Pages().HasBusyIn(base, PageBytes)) {
        Expect(false, "the third write made the page busy");
        core->Unregister(base, PageBytes);
        trackStaging(*core, uploads, false);
        return;
    }
    Expect(consume().empty(), "an unchanged busy page needs no upload");

    const auto whole = [&](const std::vector<PendingUpload>& parts) {
        return parts.size() == 1 && parts.front().guest == base && parts.front().bytes.size() == PageBytes &&
            std::memcmp(parts.front().bytes.data(), guest.At(0), PageBytes) == 0;
    };
    for (unsigned i = 0; i < 100; ++i) {
        const auto a = static_cast<std::byte>(i + 4);
        *guest.At(PageBytes - 1) = a;
        const auto dirty = consume();
        *guest.At(PageBytes - 1) = std::byte{0xfe};
        uploads.NoteDirty(std::array{DirtyRange{base + PageBytes, 1}});
        uploads.NoteDirty(dirty);
        *guest.At(PageBytes - 1) = a;
        const auto restored = consume();
        const auto pending = uploads.Take();
        Expect(pending.size() == 2 && pending.back().guest == base && pending.back().bytes.size() == PageBytes &&
            pending.back().bytes.back() == std::byte{0xfe}, "unaligned pending slab contains B");
        Expect(whole(send(restored)), "pending B cannot suppress restored A");
        Expect(consume().empty(), "matching staged A keeps its observation");
    }
    *guest.At(0) = std::byte{0xa3};
    const auto failed = consume();
    uploads.SetView([](std::uint64_t, std::size_t) -> const std::byte* { throw std::runtime_error("rejected snapshot"); });
    bool rejected = false;
    try {
        uploads.NoteDirty(failed);
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "rejected snapshot";
    }
    uploads.SetView(nullptr);
    Expect(rejected && uploads.Take().empty(), "failed copy queued no bytes");
    Expect(whole(send(consume())), "failed copy must not suppress another attempt");
    Expect(consume().empty(), "retried full page is settled");
    const auto before = *guest.At(0);
    *guest.At(0) = std::byte{0xf1};
    const auto partial = send({DirtyRange{base, 1}});
    *guest.At(0) = before;
    Expect(firstByte(partial, std::byte{0xf1}) && whole(send(consume())), "partial staging invalidates full page equality");
    Expect(consume().empty(), "full page after a fragment is settled");
    const auto released = uploads.Release({GuestSpan{base, ChunkBytes}}, {});
    Expect(!released.empty() && !core->WithoutGpuWritten(core->ConsumeDirtyIn(span)).empty(), "release retires the busy digest");
    core->Unregister(base, PageBytes);
    trackStaging(*core, uploads, false);
}

void testUploadsOfASharedPageMatchItsCompare() {
    GuestBlock guest;
    const auto base = guest.base;
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    auto& core = MemoryCore::Get();
    uploads.TrackBusy(core);
    Expect(residency.Add(base, ChunkBytes), "the test buffer is mapped");
    core.Register(base, PageBytes);
    static_cast<void>(core.ConsumeDirty());
    core.Pages().NoteGpuWritten(base, PageBytes);
    core.TrackGpuShared(base, PageBytes);
    std::vector<std::byte> card(ChunkBytes);
    const auto write = [&](std::uint8_t value) {
        core.PrepareHostWrite(base + 8u, 1u);
        *guest.At(8) = static_cast<std::byte>(value);
    };
    const auto draw = [&] {
        for (const auto& part : uploads.Take()) std::memcpy(card.data() + (part.guest - base), part.bytes.data(), part.bytes.size());
    };
    const auto collect = [&] {
        static_cast<void>(core.BumpCheckEpoch());
        return core.WithoutGpuWritten(core.ConsumeDirty());
    };
    write(1u);
    static_cast<void>(collect());
    write(2u);
    Expect(uploads.Prepare(base, PageBytes, 1), "the test page is resident");
    write(1u);
    draw();
    uploads.NoteDirty(collect());
    draw();
    Expect(card[8] == std::byte{1}, "a first upload that read a value between two compares is made good");
    bool same = true;
    for (unsigned frame = 0; frame < 24u; ++frame) {
        core.AdvanceFrame();
        const auto value = static_cast<std::uint8_t>(3u + frame * 2u);
        write(value);
        const auto changed = collect();
        write(static_cast<std::uint8_t>(value + 1u));
        uploads.NoteDirty(changed);
        write(value);
        draw();
        uploads.NoteDirty(collect());
        draw();
        same = same && card[8] == static_cast<std::byte>(value);
    }
    Expect(same, "a value that comes back before the next compare is what the card has");
    write(90u);
    const auto changed = collect();
    write(91u);
    *guest.At(8) = std::byte{92};
    core.NoteStoredBeside(base + 8u, 1u);
    uploads.NoteDirty(changed);
    draw();
    Expect(card[8] == std::byte{92}, "a result that landed after the compare is read from memory");
    static_cast<void>(collect());
    std::atomic<int> step{0};
    write(100u);
    std::thread first([&] {
        const auto older = collect();
        step.store(1);
        step.notify_all();
        step.wait(1);
        uploads.NoteDirty(older);
    });
    step.wait(0);
    write(101u);
    uploads.NoteDirty(collect());
    step.store(2);
    step.notify_all();
    first.join();
    draw();
    Expect(card[8] == std::byte{101}, "a collection that hands over late does not bring back what a later one has replaced");
    core.Unregister(base, PageBytes);
}

void testPagesWithoutAMirrorSettle() {
    GuestBlock guest;
    const auto base = guest.base;
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    auto& core = MemoryCore::Get();
    core.SetStagedHashes(true);
    uploads.TrackBusy(core);
    Expect(residency.Add(base, 2 * ChunkBytes), "the test buffer is mapped");
    Expect(uploads.Prepare(base + ChunkBytes, PageBytes, 1), "only the memory behind it is on the card");
    static_cast<void>(uploads.Take());
    const auto last = base + ChunkBytes - PageBytes;
    core.Register(last, 2 * PageBytes);
    const auto collect = [&] {
        core.AdvanceFrame();
        core.BumpConsumeEpoch();
        const auto ranges = core.ConsumeDirty();
        uploads.NoteDirty(ranges);
        std::uint64_t pages = 0;
        for (const auto& range : ranges) pages += range.size / PageBytes;
        return pages;
    };
    static_cast<void>(collect());
    for (unsigned frame = 1; frame <= PageTable::BusyAfterWrites; ++frame) {
        for (const auto page : {last, last + PageBytes}) core.PrepareHostWrite(page, 1);
        *guest.At(ChunkBytes - PageBytes) = *guest.At(ChunkBytes) = static_cast<std::byte>(frame);
        Expect(collect() == 2u, "both pages are reported after a write");
    }
    Expect(core.Pages().HasBusyIn(last, PageBytes) && core.Pages().HasBusyIn(last + PageBytes, PageBytes), "both stay open");
    Expect(collect() == 0u, "neither is reported again without a write, also the one without a copy on the card");
    *guest.At(ChunkBytes - 1) = std::byte{0x5a};
    Expect(collect() == 1u && collect() == 0u, "a write to the page without a copy is reported once");
    static_cast<void>(uploads.Take());
    Expect(uploads.Prepare(last, PageBytes, 2), "the page gets its copy");
    const auto taken = uploads.Take();
    Expect(std::ranges::any_of(taken, [&](const PendingUpload& part) { return part.guest <= last && last + PageBytes <= part.guest + part.bytes.size() && std::memcmp(part.bytes.data() + (last - part.guest), guest.At(ChunkBytes - PageBytes), PageBytes) == 0; }), "with its present content");
    *guest.At(ChunkBytes - 1) = std::byte{0x5b};
    Expect(collect() == 1u && !uploads.Take().empty() && collect() == 0u, "from then on its changes are uploaded");
    core.Unregister(last, 2 * PageBytes);
    core.SetStagedHashes(false);
}

void testLargeUploadsLieInRooms() {
    constexpr std::uint64_t Pages = 2 * ChunkBytes / PageBytes;
    GuestBlock guest;
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    std::vector<std::shared_ptr<std::vector<std::byte>>> memory;
    std::size_t most = 3;
    std::size_t opened = 0;
    uploads.SetRooms([&]() -> UploadRoom {
        auto idle = std::ranges::find_if(memory, [](const auto& room) { return room.use_count() == 1; });
        if (idle == memory.end()) {
            if (memory.size() == most) return {};
            memory.push_back(std::make_shared<std::vector<std::byte>>(UploadRooms::RoomBytes));
            idle = std::prev(memory.end());
        }
        ++opened;
        return {(*idle)->data(), (*idle)->size(), static_cast<std::uint64_t>(idle - memory.begin()) + 1u, *idle};
    });
    Expect(residency.Add(guest.base, 2 * ChunkBytes) && uploads.Prepare(guest.base, 2 * ChunkBytes, 1), "the test buffer is resident");
    std::mt19937 random(9);
    std::vector<std::byte> mirror(2 * ChunkBytes);
    struct Sent {
        std::vector<FlatUpload> flat;
        std::vector<UploadRoom> rooms;
        std::vector<std::byte> image;
    };
    std::deque<Sent> sent;
    std::vector<MaskedUpload> masks;
    UploadByteSlab bytes;
    UploadByteSlab maskBytes;
    std::size_t inRooms = 0;
    std::size_t outside = 0;
    for (unsigned round = 0; round < 400; ++round) {
        for (unsigned change = 0; change < 1u + random() % 6u; ++change) {
            const auto whole = random() % 3u != 0u;
            const auto first = whole ? random() % Pages * PageBytes : random() % (Pages * PageBytes - 64u);
            const auto size = whole ? std::min<std::uint64_t>(1u + random() % 40u, Pages - first / PageBytes) * PageBytes : 1u + random() % 64u;
            std::memset(guest.At(first), static_cast<int>(random() % 256u), size);
            uploads.NoteDirty(std::array{DirtyRange{guest.base + first, size}});
        }
        most = 1u + random() % 6u;
        if (random() % 3u != 0u) {
            Sent batch;
            uploads.TakeFlat(batch.flat, bytes, masks, maskBytes, &batch.rooms);
            Expect(masks.empty(), "no page is masked without its old content");
            std::uint64_t last = 0;
            for (const auto& upload : batch.flat) {
                const bool roomed = std::ranges::any_of(batch.rooms, [&](const UploadRoom& room) { return room.Holds(upload.data); });
                ++(roomed ? inRooms : outside);
                Expect(!roomed || upload.dataSize >= UploadRooms::Smallest, "small pieces stay in plain memory");
                Expect(upload.order > last, "the order of the changes is kept");
                last = upload.order;
                std::memcpy(mirror.data() + (upload.guest - guest.base), upload.data, upload.dataSize);
            }
            batch.image.assign(guest.At(0), guest.At(0) + mirror.size());
            Expect(mirror == batch.image, "a batch taken now holds the present content");
            sent.push_back(std::move(batch));
        }
        while (sent.size() > random() % 4u) {
            for (const auto& upload : sent.front().flat) {
                if (std::ranges::none_of(sent.front().rooms, [&](const UploadRoom& room) { return room.Holds(upload.data); })) continue;
                const auto at = upload.guest - guest.base;
                const bool later = std::ranges::any_of(sent.front().flat, [&](const FlatUpload& other) { return other.order > upload.order && other.guest < upload.guest + upload.dataSize && upload.guest < other.guest + other.dataSize; });
                Expect(later || std::memcmp(sent.front().image.data() + at, upload.data, upload.dataSize) == 0, "a room keeps its bytes until its batch is done");
            }
            sent.pop_front();
        }
    }
    Expect(inRooms > 200u && outside > 200u && opened > 20u, "both kinds of memory were used");
    uploads.SetRooms({});
}

void testRangesLargerThanARoomAreDivided() {
    constexpr std::uint64_t Bytes = 4 * UploadRooms::RoomBytes;
    std::vector<std::byte> storage(2 * Bytes + ChunkBytes);
    auto base = (reinterpret_cast<std::uint64_t>(storage.data()) + ChunkBytes - 1u) & ~(ChunkBytes - 1u);
    if (MirrorSegmentBase(base) != MirrorSegmentBase(base + Bytes - 1u)) base += Bytes;
    for (std::size_t index = 0; index < Bytes; ++index) reinterpret_cast<std::byte*>(base)[index] = static_cast<std::byte>(index * 2654435761u >> 24u);
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    std::vector<std::shared_ptr<std::vector<std::byte>>> memory;
    uploads.SetRooms([&]() -> UploadRoom {
        memory.push_back(std::make_shared<std::vector<std::byte>>(UploadRooms::RoomBytes));
        return {memory.back()->data(), memory.back()->size(), memory.size(), memory.back()};
    });
    Expect(residency.Add(base, Bytes) && uploads.Prepare(base, Bytes, 1), "the large range is resident");
    static_cast<void>(uploads.Take());
    const DirtyRange dirty{base + 100u, 2u * UploadRooms::RoomBytes + UploadRooms::RoomBytes / 2u + 77u};
    uploads.NoteDirty(std::array{dirty});
    std::vector<FlatUpload> flat;
    std::vector<MaskedUpload> masks;
    std::vector<UploadRoom> rooms;
    UploadByteSlab bytes;
    UploadByteSlab maskBytes;
    uploads.TakeFlat(flat, bytes, masks, maskBytes, &rooms);
    auto at = dirty.address;
    for (const auto& upload : flat) {
        Expect(upload.guest == at && upload.dataSize <= UploadRooms::RoomBytes && std::memcmp(upload.data, reinterpret_cast<const void*>(at), upload.dataSize) == 0, "each part continues the one before with its bytes");
        Expect(upload.device - flat.front().device == at - dirty.address && upload.offset - flat.front().offset == at - dirty.address, "and goes to its place on the card");
        Expect(std::ranges::any_of(rooms, [&](const UploadRoom& room) { return room.Holds(upload.data); }), "from memory the card reads");
        at += upload.dataSize;
        Expect(at == dirty.address + dirty.size || at % PageBytes == 0u, "the parts meet at pages");
    }
    Expect(flat.size() == 3u && at == dirty.address + dirty.size, "together they are the whole range");
}

struct UploadViews {
    GuestBlock original;
    GuestBlock replacement;
    bool moving = true;
    bool omitted = false;
    bool alternate = false;

    static UploadViews* current;

    static const std::byte* Resolve(std::uint64_t address, std::size_t bytes) {
        auto& state = *current;
        const auto offset = address - state.original.base;
        if (state.moving && offset < 2 * PageBytes && offset + bytes > PageBytes) {
            state.alternate = !state.alternate;
            if (state.alternate) return state.original.At(offset);
        }
        return state.replacement.At(offset);
    }

    static std::vector<std::pair<std::uint64_t, std::uint64_t>> Committed(std::uint64_t address, std::size_t bytes, bool) {
        if (current->omitted) return {};
        return {{address, address + bytes}};
    }
};

UploadViews* UploadViews::current = nullptr;

void testSupersededUpload(bool retry) {
    FakeDevice device;
    Residency residency(device, 0);
    GpuWritten written;
    ResidentUploads uploads(residency, UploadViews::Committed, &written);
    UploadViews views;
    UploadViews::current = &views;
    uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    views.moving = false;
    std::memset(views.replacement.At(0), 0x41, ChunkBytes);
    residency.Add(base, ChunkBytes);
    uploads.Prepare(base, ChunkBytes, 1);
    views.moving = true;
    uploads.NoteDirty(std::vector<DirtyRange>{{missing, PageBytes}});
    views.moving = false;
    std::memset(views.replacement.At(PageBytes), 0x42, PageBytes);
    if (retry) {
        written.Note(missing + 256, 64, 7);
        uploads.Evict(2);
    }
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    std::vector<unsigned> visits(ChunkBytes);
    bool exact = true;
    for (const auto& upload : flat) {
        const auto offset = upload.guest - base;
        if (offset >= ChunkBytes || upload.dataSize > ChunkBytes - offset || upload.offset != views.original.Mirror(offset) || upload.data == nullptr) {
            exact = false;
            continue;
        }
        for (std::size_t i = 0; i < upload.dataSize; ++i) {
            ++visits[offset + i];
            if (upload.data[i] != *views.replacement.At(offset + i)) exact = false;
        }
    }
    for (std::size_t i = 0; i < visits.size(); ++i) {
        const bool failed = i >= PageBytes && i < 2 * PageBytes;
        const bool gpu = i >= PageBytes + 256 && i < PageBytes + 320;
        if (visits[i] != unsigned(!failed || (retry && !gpu))) exact = false;
    }
    Expect(exact, retry ? "no queued copy overwrites a GPU slice or duplicates a recovered byte" : "the old upload omits a failed page before retry");
    UploadViews::current = nullptr;
}

void testChangingUploadView(bool full) {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, UploadViews::Committed);
    UploadViews views;
    UploadViews::current = &views;
    uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    const auto first = full ? base : base + 13;
    const auto end = full ? base + ChunkBytes : base + 3 * PageBytes - 17;
    std::memset(views.original.At(0), 0x31, ChunkBytes);
    std::memset(views.replacement.At(0), 0x42, ChunkBytes);
    residency.Add(base, ChunkBytes);
    if (full) {
        Expect(uploads.Prepare(base, ChunkBytes, 1), "initial binding succeeds");
    } else {
        Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "dirty binding succeeds");
        uploads.NoteDirty(std::vector<DirtyRange>{{first, end - first}});
    }
    const auto sent = uploads.Take();
    Expect(sent.size() == 2 && sent[0].guest == first && sent[0].bytes == std::vector<std::byte>(missing - first, std::byte{0x42}) &&
               sent[1].guest == missing + PageBytes && sent[1].offset == views.original.Mirror(2 * PageBytes) &&
               sent[1].bytes == std::vector<std::byte>(end - missing - PageBytes, std::byte{0x42}),
           "a changing alias omits only the unstable page, including on first bind");
    Expect(!uploads.Pending(), "a failed read cannot spin within a frame");
    const auto due = [&] {
        return uploads.PendingOverlaps([&](auto begin, auto stop) { return begin == missing && stop == missing + PageBytes; });
    };
    views.omitted = true;
    uploads.Evict(2);
    Expect(uploads.Pending() && due(), "only the failed page becomes due");
    Expect(uploads.Take().empty() && !uploads.Pending(), "an absent page is neither uploaded nor polled again this frame");
    views.omitted = false;
    views.moving = false;
    std::memset(views.replacement.At(PageBytes), 0x59, PageBytes);
    uploads.Evict(3);
    Expect(due(), "a later commitment gap cannot erase an earlier failure");
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    Expect(flat.size() == 1 && flat[0].guest == missing && flat[0].offset == views.original.Mirror(PageBytes) && flat[0].dataSize == PageBytes &&
               std::memcmp(flat[0].data, views.replacement.At(PageBytes), PageBytes) == 0,
           "the replacement page reaches staging without another dirty note");
    uploads.Evict(4);
    Expect(!uploads.Pending() && uploads.Take().empty(), "recovered bytes are consumed once");
    UploadViews::current = nullptr;
}

#if defined(_WIN32) || defined(__linux__)
bool protectUploadPage(std::byte* page, bool close) {
#ifdef _WIN32
    DWORD previous = 0;
    return VirtualProtect(page, PageBytes, close ? PAGE_NOACCESS : PAGE_READWRITE, &previous) != 0;
#else
    return ::mprotect(page, PageBytes, close ? PROT_NONE : (PROT_READ | PROT_WRITE)) == 0;
#endif
}

void testUnavailableUpload(bool alias) {
    FakeDevice device;
    Residency residency(device, 0);
    GpuWritten written;
    ResidentUploads uploads(residency, UploadViews::Committed, &written);
    UploadViews views;
    UploadViews::current = &views;
    views.moving = false;
    if (alias) uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    auto* source = (alias ? views.replacement : views.original).At(0);
    residency.Add(base, ChunkBytes);
    uploads.PrepareFilled(base, ChunkBytes, 1);
    std::memset(source, 0x35, 3 * PageBytes);
    const bool closed = protectUploadPage(source + PageBytes, true);
    Expect(closed, "test page became inaccessible");
    if (!closed) return;
    uploads.NoteDirty(std::vector<DirtyRange>{{base + 7, 3 * PageBytes - 11}});
    const auto sent = uploads.Take();
    const bool restored = protectUploadPage(source + PageBytes, false);
    Expect(restored, "test page became accessible");
    if (!restored) return;
    Expect(sent.size() == 2 && sent[0].guest == base + 7 && sent[0].bytes == std::vector<std::byte>(PageBytes - 7, std::byte{0x35}) &&
               sent[1].guest == missing + PageBytes && sent[1].bytes == std::vector<std::byte>(PageBytes - 4, std::byte{0x35}),
           "an inaccessible source is excluded from direct and alias copies");
    std::memset(source + PageBytes, 0x54, PageBytes);
    written.Note(missing + 256, 64, 7);
    uploads.Evict(2);
    uploads.NoteDirty(std::vector<DirtyRange>{{missing, 32}});
    const auto retry = uploads.Take();
    Expect(retry.size() == 3 && retry[0].guest == missing && retry[0].bytes == std::vector<std::byte>(32, std::byte{0x54}) &&
               retry[1].guest == missing + 32 && retry[1].bytes == std::vector<std::byte>(224, std::byte{0x54}) &&
               retry[2].guest == missing + 320 && retry[2].bytes == std::vector<std::byte>(PageBytes - 320, std::byte{0x54}),
           "fresh CPU bytes are not retried and a GPU overwrite splits the retry");
    written.Discard(missing + 256, 64);
    uploads.Evict(3);
    Expect(!uploads.Pending(), "retired GPU bytes do not return as CPU retries");
    UploadViews::current = nullptr;
}
#endif

void testPartialUploadRelease() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, 3 * ChunkBytes);
    std::memset(guest.At(2 * ChunkBytes), 0x69, ChunkBytes);
    uploads.Prepare(guest.base, 3 * ChunkBytes, 1);
    const auto released = uploads.Release({{guest.base + ChunkBytes, ChunkBytes}}, {});
    const auto sent = uploads.Take();
    Expect(released.size() == 1 && sent.size() == 2 && sent[0].guest == guest.base && sent[0].bytes.size() == ChunkBytes &&
               sent[1].guest == guest.base + 2 * ChunkBytes && sent[1].offset == guest.Mirror(2 * ChunkBytes) &&
               sent[1].bytes == std::vector<std::byte>(ChunkBytes, std::byte{0x69}),
           "a released middle chunk splits a queued copy and preserves both surviving offsets");
}

void testUploadsFollowResidency() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (std::uint64_t at = 0; at < 3 * ChunkBytes; ++at) *guest.At(at) = static_cast<std::byte>(at * 7);
    residency.Add(guest.base, 3 * ChunkBytes);
    const std::vector<DirtyRange> early{{guest.base, 0x1000}};
    uploads.NoteDirty(early);
    Expect(uploads.Take().empty() && uploads.Counts().skippedBytes == 0x1000, "a dirty page that is not resident is not uploaded");
    Expect(uploads.Prepare(guest.base + 0x1000, 0x100, 1), "preparing a span makes it resident");
    auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(0) && taken[0].bytes.size() == ChunkBytes && std::memcmp(taken[0].bytes.data(), guest.At(0), ChunkBytes) == 0, "a newly resident chunk is uploaded in full");
    std::memset(guest.At(0x2000), 0x5a, 0x1000);
    const std::vector<DirtyRange> dirty{{guest.base + 0x2000, 0x1000}, {guest.base + ChunkBytes, 0x1000}};
    uploads.NoteDirty(dirty);
    taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(0x2000) && taken[0].bytes.size() == 0x1000 && taken[0].bytes[0] == std::byte{0x5a}, "a dirty resident page is uploaded alone");
    Expect(uploads.Prepare(guest.base, 3 * ChunkBytes, 2), "the rest of the range is made resident");
    taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(ChunkBytes) && taken[0].bytes.size() == 2 * ChunkBytes, "only the newly bound chunks are uploaded, as one span");
    Expect(!uploads.Prepare(guest.base + 2 * ChunkBytes, 2 * ChunkBytes, 2), "a span past the range is refused");
}

void testDirtyRangesAcrossRangeEdgesUploadTheirResidentPart() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base + 0x2000, 0x2000);
    Expect(uploads.Prepare(guest.base + 0x2000, 0x2000, 1), "a range inside one chunk is made resident");
    static_cast<void>(uploads.Take());
    std::memset(guest.At(0x1000), 0x11, 0x4000);
    const std::vector<DirtyRange> dirty{{guest.base + 0x1000, 0x4000}};
    uploads.NoteDirty(dirty);
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + 0x2000 && taken[0].offset == guest.Mirror(0x2000) && taken[0].bytes.size() == 0x2000 && taken[0].bytes[0] == std::byte{0x11}, "a dirty range wider than the served range uploads the served part");
    Expect(uploads.Counts().skippedBytes == 0x2000, "only the pages outside the served range are skipped");
}

void testEvictionDropsPendingUploads() {
    FakeDevice device;
    Residency residency(device, ChunkBytes);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, ChunkBytes);
    residency.Add(guest.base + 2 * ChunkBytes, ChunkBytes);
    uploads.Prepare(guest.base, ChunkBytes, 1);
    uploads.Take();
    const std::vector<DirtyRange> dirty{{guest.base, 0x1000}};
    uploads.NoteDirty(dirty);
    uploads.Prepare(guest.base + 2 * ChunkBytes, ChunkBytes, 2);
    const auto evicted = uploads.Evict(2);
    Expect(evicted.size() == 1 && evicted[0].address == guest.base, "the older range is evicted");
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + 2 * ChunkBytes, "uploads into an evicted range are dropped");
    Expect(uploads.Counts().evictedRanges == 1, "evicted ranges are counted");
}

void testServedRangeReplacesUnboundRanges() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x70010000, 0x1000);
    residency.Add(0x70030000, 0x2000);
    residency.Add(0x6fff0000, 0x20000);
    Expect(residency.RemoveUnboundInside(0x70000000, 0x100000) == 2, "unbound ranges inside are removed");
    Expect(residency.Owns(0x6fff0000, 0x20000), "a range reaching outside is kept");
    residency.Remove(0x6fff0000);
    Expect(residency.Add(0x70000000, 0x100000), "the whole range is added once the ranges inside are gone");
    residency.MakeResident(0x70000000, ChunkBytes, 1);
    residency.Add(0x80000000, ChunkBytes);
    residency.MakeResident(0x80000000, ChunkBytes, 1);
    Expect(residency.RemoveUnboundInside(0x70000000, 0x20000000) == 0, "bound ranges are kept");
    const auto base = residency.Base(0x70008000);
    Expect(base && base->offset == 0x70008000 && base->bytes == 0xf8000 && base->address == (std::uint64_t{1} << 40u) + 0x70008000, "the base of an address does not need its chunk bound");
    Expect(residency.Base(0x70020000).has_value() && !residency.Translate(0x70020000, 4).has_value(), "an unbound page has a base but no translation");
    residency.SetBudget(ChunkBytes);
    residency.Touch(0x70000000, 5);
    const auto evicted = residency.Evict(5);
    Expect(evicted.size() == 1 && evicted[0].address == 0x80000000, "a touched range is kept over an older one");
}

void testRemovedRangesKeepTheMirror() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x70010000, 0x1000);
    residency.Add(0x90000000, ChunkBytes);
    residency.MakeResident(0x90000000, ChunkBytes, 1);
    const auto before = residency.Translate(0x90000000, 4);
    Expect(residency.RemoveUnboundInside(0x70000000, 0x100000) == 1, "an unbound range inside is removed");
    residency.Remove(0x90000000);
    Expect(device.buffers.size() == 1 && device.bound.empty() && residency.Removals() == 2 && residency.Counts().segments == 1, "removed ranges unbind their memory and keep the mirror buffer");
    Expect(!residency.Translate(0x90000000, 4).has_value() && residency.MirrorAddress(0x90000000) == (std::uint64_t{1} << 40u) + 0x90000000, "a removed range has no translation, its mirror address stays");
    residency.Add(0x90000000, ChunkBytes);
    residency.MakeResident(0x90000000, ChunkBytes, 2);
    const auto after = residency.Translate(0x90000000, 4);
    Expect(before && after && before->address == after->address && before->handle == after->handle, "a range added again at an address has the device address it had");
    Expect(residency.Add(std::uint64_t{3} << MirrorSegmentBits, ChunkBytes) && device.buffers.size() == 1, "a range elsewhere below 512 GiB uses the same window buffer");
    Expect(residency.Add(MirrorWindowBytes + (std::uint64_t{3} << MirrorSegmentBits), ChunkBytes) && device.buffers.size() == 2, "a range above the window gets the buffer of its 64 GiB segment");
    Expect(!residency.Add(MirrorWindowBytes - ChunkBytes, 2 * ChunkBytes) && residency.Counts().refused == 1, "a range across the end of the window is refused");
}

void testSpansAcrossAdjacentRangesTranslate() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, ChunkBytes + 0x8000);
    residency.Add(guest.base + ChunkBytes + 0x8000, 0x8000);
    residency.Add(guest.base + 3 * ChunkBytes, ChunkBytes);
    Expect(uploads.Prepare(guest.base, ChunkBytes + 0x8000, 1), "the first range is made resident");
    static_cast<void>(uploads.Take());
    Expect(!residency.Translate(guest.base + ChunkBytes, ChunkBytes).has_value(), "a span reaching a range that is not resident does not translate");
    std::memset(guest.At(ChunkBytes + 0x8000), 0x77, 0x8000);
    Expect(uploads.Prepare(guest.base + ChunkBytes + 0x8000, 0x8000, 1), "the second range joins the chunk the first one bound");
    const auto taken = uploads.Take();
    Expect(device.bound.size() == 2 && residency.Counts().sharedChunks == 1 && residency.Counts().boundBytes == 2 * ChunkBytes, "a chunk two ranges share is bound once");
    Expect(taken.size() == 1 && taken[0].guest == guest.base + ChunkBytes + 0x8000 && taken[0].offset == guest.Mirror(ChunkBytes + 0x8000) && taken[0].bytes.size() == 0x8000 && taken[0].bytes[0] == std::byte{0x77}, "the joining range uploads its own part of the shared chunk");
    const auto span = residency.Translate(guest.base + 0x4000, 2 * ChunkBytes - 0x4000);
    Expect(span && span->offset == guest.Mirror(0x4000) && span->bytes == 2 * ChunkBytes - 0x4000, "a span over two adjacent resident ranges is one device range");
    uploads.Prepare(guest.base + 3 * ChunkBytes, ChunkBytes, 1);
    Expect(!residency.Translate(guest.base + ChunkBytes, 3 * ChunkBytes).has_value(), "a span over a gap between ranges does not translate");
    residency.Remove(guest.base);
    Expect(device.bound.size() == 2 && residency.Translate(guest.base + ChunkBytes + 0x8000, 0x8000).has_value(), "removing one holder keeps the shared chunk bound for the other");
    residency.Remove(guest.base + ChunkBytes + 0x8000);
    Expect(device.bound.size() == 1, "the shared chunk is unbound with its last holder");
}

void testCoverFillsTheGapsBetweenRanges() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x60010000, 0x8000);
    residency.Add(0x60030000, 0x10000);
    residency.MakeResident(0x60010000, 0x8000, 1);
    Expect(!residency.Add(0x60014000, 0x30000), "a span that partly overlaps a bound range is not added as one range");
    Expect(residency.Covering(0x60014000, 0x30000).empty(), "a span with gaps between ranges is not covered");
    Expect(residency.Cover(0x60014000, 0x30000), "the gaps of a span become ranges");
    const auto pieces = residency.Covering(0x60014000, 0x30000);
    Expect(pieces.size() == 4 && pieces[0].address == 0x60014000 && pieces[0].size == 0x4000 && pieces[1].address == 0x60018000 && pieces[1].size == 0x18000 && pieces[2].address == 0x60030000 && pieces[2].size == 0x10000 && pieces[3].address == 0x60040000 && pieces[3].size == 0x4000, "a covered span lists its part of each range in order");
    Expect(residency.Counts().ranges == 4 && residency.Counts().gapRanges == 2, "two gap ranges join the two ranges that were there");
    Expect(residency.Owns(0x60010000, 0x8000) && residency.Owns(0x60030000, 0x10000) && residency.Translate(0x60010000, 0x8000).has_value(), "the ranges that were there keep their bytes and their memory");
    Expect(residency.Cover(0x60014000, 0x30000) && residency.Counts().gapRanges == 2, "covering a covered span adds nothing");
    Expect(!residency.Cover(MirrorWindowBytes - ChunkBytes, 2 * ChunkBytes), "a span across the end of the window is not covered");
}

void testSpansOverSeveralRangesAreMadeResidentTogether() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (std::uint64_t at = 0; at < 4 * ChunkBytes; ++at) *guest.At(at) = static_cast<std::byte>(at * 13 + (at >> 16u));
    residency.Add(guest.base, ChunkBytes + 0x4000);
    Expect(uploads.Prepare(guest.base, ChunkBytes + 0x4000, 1), "the first range is made resident");
    static_cast<void>(uploads.Take());
    Expect(!uploads.Prepare(guest.base + 0x8000, 3 * ChunkBytes, 1), "a span reaching past its range is refused until it is covered");
    Expect(residency.Cover(guest.base + 0x8000, 3 * ChunkBytes), "the rest of the span becomes a range");
    Expect(uploads.Prepare(guest.base + 0x8000, 3 * ChunkBytes, 2), "a span over two ranges is made resident");
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + ChunkBytes + 0x4000 && taken[0].bytes.size() == 2 * ChunkBytes + 0x4000 && std::memcmp(taken[0].bytes.data(), guest.At(ChunkBytes + 0x4000), 2 * ChunkBytes + 0x4000) == 0, "only the bytes of the new range are uploaded");
    const auto span = residency.Translate(guest.base + 0x8000, 3 * ChunkBytes);
    Expect(span && span->offset == guest.Mirror(0x8000) && span->bytes == 3 * ChunkBytes, "the span is one device range");
    Expect(device.bound.size() == 4 && residency.Counts().sharedChunks == 1, "the chunk both ranges share is bound once");
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> committedHalf(std::uint64_t address, std::size_t bytes, bool) {
    return {{address, address + bytes / 2}};
}

void testFullUploadsReadCommittedPagesOnly() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, committedHalf);
    GuestBlock guest;
    std::memset(guest.At(0), 0x33, ChunkBytes);
    residency.Add(guest.base, ChunkBytes);
    uploads.Prepare(guest.base, ChunkBytes, 1);
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].bytes[0] == std::byte{0x33} && taken[0].bytes[ChunkBytes / 2] == std::byte{0}, "uncommitted pages of a full upload read as zeros");
}

void testDirtyUploadsSkipUnreadablePages() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, committedHalf);
    GuestBlock guest;
    residency.Add(guest.base, ChunkBytes);
    uploads.Prepare(guest.base, ChunkBytes, 1);
    static_cast<void>(uploads.Take());
    std::memset(guest.At(0), 0x44, ChunkBytes / 2);
    const std::vector<DirtyRange> dirty{{guest.base, ChunkBytes}};
    uploads.NoteDirty(dirty);
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base && taken[0].offset == guest.Mirror(0) && taken[0].bytes.size() == ChunkBytes / 2 && taken[0].bytes[0] == std::byte{0x44}, "a dirty range uploads only its readable pages");
    Expect(uploads.Counts().skippedBytes == ChunkBytes / 2, "the unreadable pages of a dirty range are skipped, not zeroed");
}

}

void testHeldPrefixStopsAtTheFirstUnboundChunk() {
    FakeDevice device;
    Residency residency(device, 0);
    const std::uint64_t base = 0x40000000ull;
    Expect(residency.Add(base, 8 * ChunkBytes) && residency.Add(base + 8 * ChunkBytes, 4 * ChunkBytes), "two adjacent ranges are added");
    Expect(residency.HeldPrefix(base, ChunkBytes) == 0u, "nothing is held before a range is made resident");
    static_cast<void>(residency.MakeResident(base, 3 * ChunkBytes, 1));
    Expect(residency.HeldPrefix(base + 0x100, 8 * ChunkBytes) == 3 * ChunkBytes - 0x100, "the prefix ends at the first chunk that is not held");
    Expect(residency.HeldPrefix(base + 0x100, 0x800) == 0x800 && residency.HeldPrefix(base + 3 * ChunkBytes, 0x10) == 0u, "a span inside held chunks is whole and one outside is empty");
    static_cast<void>(residency.MakeResident(base + 3 * ChunkBytes, 5 * ChunkBytes, 1));
    static_cast<void>(residency.MakeResident(base + 8 * ChunkBytes, 2 * ChunkBytes, 1));
    Expect(residency.HeldPrefix(base, 12 * ChunkBytes) == 10 * ChunkBytes, "the prefix runs on into the adjacent range");
    Expect(residency.HeldPrefix(base + 9 * ChunkBytes, 4 * ChunkBytes) == ChunkBytes && residency.HeldPrefix(base + 12 * ChunkBytes, ChunkBytes) == 0u && residency.HeldPrefix(base, 0) == 0u, "the prefix stops at an unbound chunk, past the ranges and for an empty span");
}

void testReleasedChunksAreUploadedAgainWhenNeeded() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (std::uint64_t at = 0; at < 4 * ChunkBytes; ++at) *guest.At(at) = static_cast<std::byte>(at * 5);
    residency.Add(guest.base, 4 * ChunkBytes);
    Expect(uploads.Prepare(guest.base, 4 * ChunkBytes, 1), "the range is made resident");
    uploads.Take();
    const auto unbindsBefore = Residency::Unbinds();
    const std::vector<DirtyRange> dirty{{guest.base + ChunkBytes, 0x1000}, {guest.base + 3 * ChunkBytes, 0x1000}};
    uploads.NoteDirty(dirty);
    const std::vector<GuestSpan> spans{{guest.base + 0x8000, 2 * ChunkBytes + 0x8000}};
    const auto released = uploads.Release(spans, {});
    Expect(released.size() == 1 && released[0].address == guest.base + ChunkBytes && released[0].size == 2 * ChunkBytes, "only the chunks wholly inside the span are released");
    Expect(residency.Counts().boundBytes == 2 * ChunkBytes && device.bound.size() == 2, "the released chunks are unbound");
    Expect(Residency::Unbinds() == unbindsBefore + 1, "a release is counted as one unbind");
    Expect(residency.Translate(guest.base, 0x100).has_value() && !residency.Translate(guest.base + ChunkBytes, 0x100).has_value() && residency.Translate(guest.base + 3 * ChunkBytes, 0x100).has_value(), "the chunks around the release stay resident");
    auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + 3 * ChunkBytes, "a pending upload into a released chunk is dropped, the others stay");
    Expect(uploads.Prepare(guest.base + ChunkBytes, 2 * ChunkBytes, 2), "the released span is made resident again");
    taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(ChunkBytes) && taken[0].bytes.size() == 2 * ChunkBytes && std::memcmp(taken[0].bytes.data(), guest.At(ChunkBytes), 2 * ChunkBytes) == 0, "chunks bound again are uploaded in full");
    Expect(uploads.Release(std::vector<GuestSpan>{{guest.base, ChunkBytes - 1}}, {}).empty() && Residency::Unbinds() == unbindsBefore + 1, "a span smaller than a chunk releases nothing");
}

void testReleaseKeepsExcludedAndSharedChunks() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, 2 * ChunkBytes + 0x8000);
    residency.Add(guest.base + 2 * ChunkBytes + 0x8000, ChunkBytes + 0x8000);
    Expect(uploads.Prepare(guest.base, 2 * ChunkBytes + 0x8000, 1) && uploads.Prepare(guest.base + 2 * ChunkBytes + 0x8000, ChunkBytes + 0x8000, 1), "both ranges are made resident");
    uploads.Take();
    const std::vector<GuestSpan> excluded{{guest.base + ChunkBytes + 0x100, 0x10}};
    const auto released = uploads.Release(std::vector<GuestSpan>{{guest.base, 4 * ChunkBytes}}, excluded);
    Expect(released.size() == 2 && released[0].address == guest.base && released[0].size == ChunkBytes && released[1].address == guest.base + 3 * ChunkBytes, "a chunk that overlaps an excluded span and a chunk two ranges share stay bound");
    Expect(residency.Translate(guest.base + ChunkBytes, 0x8000 + ChunkBytes).has_value() && residency.Translate(guest.base + 2 * ChunkBytes + 0x8000, 0x8000).has_value(), "the kept chunks still translate");
}

void testGuardedDirtyUploadSkipsNewerGpuWrite() {
    auto& core = MemoryCore::Get();
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, nullptr, &core.Written());
    GuestBlock guest;
    const auto base = guest.base;
    residency.Add(base, ChunkBytes);
    Expect(uploads.Prepare(base, PageBytes, 1), "guarded upload test page is resident");
    static_cast<void>(uploads.Take());
    core.Written().Discard(base, PageBytes);
    const auto beforeSeq = core.Written().Capture(0u).sequence;
    static_cast<void>(core.Written().Note(base + 0x100, 0x80, 10));
    uploads.NoteDirtyUnlessWrittenAfter(std::array{DirtyRange{base, PageBytes}}, beforeSeq);
    std::vector<FlatUpload> flat;
    UploadByteSlab slab;
    uploads.TakeFlat(flat, slab);
    core.Written().Discard(base, PageBytes);
    Expect(flat.size() == 2u &&
           flat[0].guest == base && flat[0].dataSize == 0x100 &&
           flat[1].guest == base + 0x180 && flat[1].dataSize == PageBytes - 0x180,
           "guarded dirty upload carves out ranges written by the GPU after capture sequence");
    Expect(flat.size() == 2u && flat[0].device != 0u && flat[1].device == flat[0].device + 0x180u && flat[1].offset == flat[0].offset + 0x180u, "every piece knows its device address");
    const auto beforeDispatchSeq = core.Written().Capture(0u).sequence;
    uploads.NoteDirtyUnlessWrittenAfter(std::array{DirtyRange{base, PageBytes}}, beforeDispatchSeq);
    static_cast<void>(core.Written().Note(base, PageBytes, 11));
    uploads.TakeFlat(flat, slab);
    core.Written().Discard(base, PageBytes);
    Expect(flat.size() == 1u && flat[0].guest == base && flat[0].dataSize == PageBytes,
           "already-queued guarded CPU upload is preserved when a later dispatch notes a GPU write before RecordUploads");
}

void testScatterDescribesEveryByte() {
    std::mt19937 random(11u);
    constexpr std::uint64_t Device = 0x7000000000u;
    std::vector<std::uint32_t> target(1u << 20u);
    std::vector<std::uint32_t> expected(target.size());
    std::vector<std::uint32_t> words(target.size());
    for (auto& word : words) word = static_cast<std::uint32_t>(random());
    std::vector<FlatUpload> uploads;
    std::uint32_t blocks = 0;
    std::size_t gathered = 0;
    for (std::size_t at = 3; at < target.size() - 5000u; at += random() % 700u) {
        const auto count = 1u + random() % (uploads.size() % 3u == 0u ? 4000u : 60u);
        uploads.push_back({1u, at * 4u, 0u, reinterpret_cast<const std::byte*>(words.data() + at), count * 4u, Device + at * 4u});
        std::copy_n(words.begin() + static_cast<std::ptrdiff_t>(at), count, expected.begin() + static_cast<std::ptrdiff_t>(at));
        blocks += UploadScatter::BlocksOf(uploads.back());
        gathered += uploads.back().dataSize;
        at += count;
    }
    Expect(std::ranges::all_of(uploads, UploadScatter::Fits) && UploadScatter::Holds(gathered, blocks), "small aligned pieces are spread");
    std::vector<std::uint32_t> source(gathered / 4u);
    std::vector<UploadScatter::Block> table(blocks);
    auto* next = table.data();
    std::size_t at = 0;
    for (const auto& upload : uploads) {
        std::memcpy(source.data() + at / 4u, upload.data, upload.dataSize);
        next = UploadScatter::Describe(next, at, upload);
        at += upload.dataSize;
    }
    Expect(next == table.data() + table.size(), "every piece takes as many blocks as counted");
    for (const auto& block : table) {
        Expect(block.words != 0u && block.words <= UploadScatter::BlockBytes / 4u && block.source + block.words <= source.size(), "a block stays inside the gathered bytes");
        std::copy_n(source.begin() + block.source, block.words, target.begin() + static_cast<std::ptrdiff_t>((block.target - Device) / 4u));
    }
    Expect(target == expected, "the blocks write every piece and nothing else");
    Expect(!UploadScatter::Fits({1u, 2u, 0u, uploads.front().data, 4u, Device + 2u}) && !UploadScatter::Fits({1u, 0u, 0u, uploads.front().data, 6u, Device}) && !UploadScatter::Fits({1u, 0u, 0u, uploads.front().data, UploadScatter::LargestPiece + 4u, Device}) && !UploadScatter::Fits({1u, 0u, 0u, uploads.front().data, 4u, 0u}), "uneven, large and unplaced pieces are copied");
}

void testManyChangesOfAPageGoAsOne() {
    constexpr auto Word = sizeof(std::uint32_t);
    GuestBlock guest;
    const auto base = guest.base;
    std::mt19937 random(5u);
    const auto fill = [&](std::uint64_t at, std::size_t bytes) {
        for (std::size_t index = 0; index < bytes; ++index) *guest.At(at + index) = static_cast<std::byte>(random());
    };
    fill(0u, 8u * PageBytes);
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    residency.Add(base, 2 * ChunkBytes);
    Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "the chunk of the masked pages is resident");
    std::vector<std::byte> mirror(8u * PageBytes);
    std::memcpy(mirror.data(), guest.At(0), mirror.size());
    const auto change = [&](std::vector<DirtyRange> runs) {
        for (const auto& run : runs) fill(run.address - base, static_cast<std::size_t>(run.size));
        uploads.NoteDirty(runs);
    };
    const auto runsOf = [&](std::uint64_t page, std::uint64_t first, std::uint64_t step, std::uint64_t bytes, std::uint32_t count) {
        std::vector<DirtyRange> runs;
        for (std::uint32_t index = 0; index < count; ++index) runs.push_back({base + page * PageBytes + first + index * step, bytes});
        return runs;
    };
    const auto land = [&](std::vector<FlatUpload>& pieces) {
        for (const auto& piece : pieces) std::memcpy(mirror.data() + (piece.guest - base), piece.data, piece.dataSize);
    };
    const auto same = [&] { return std::memcmp(mirror.data(), guest.At(0), mirror.size()) == 0; };
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    std::vector<MaskedUpload> masks;
    UploadByteSlab maskBytes;
    auto both = runsOf(1u, 16u, 48u, 8u, 80u);
    const auto third = runsOf(3u, 0u, 1024u, 4u, 4u);
    both.insert(both.end(), third.begin(), third.end());
    change(both);
    Expect(uploads.Pending(), "masked pages are pending");
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> inside{{{base + PageBytes + 100u, base + PageBytes + 104u}}};
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> beside{{{base + 2u * PageBytes, base + 3u * PageBytes}}};
    Expect(uploads.PendingOverlapsRanges(inside) && !uploads.PendingOverlapsRanges(beside), "a masked page holds the memory from its first to its last change");
    uploads.TakeFlat(flat, bytes, masks, maskBytes);
    Expect(flat.empty() && masks.size() == 2u && !uploads.Pending() && !uploads.PendingOverlapsRanges(inside), "many changed words of a page become one masked page");
    std::size_t words = 0;
    bool right = true;
    for (const auto& entry : masks) {
        for (std::size_t word = 0; word < MaskedUpload::Words; ++word) {
            const auto address = entry.guest + word * Word;
            const bool changed = std::ranges::any_of(both, [&](const DirtyRange& run) { return run.address <= address && address < run.address + run.size; });
            const bool marked = (entry.mask[word / 32u] >> (word % 32u) & 1u) != 0u;
            right = right && marked == changed && (!marked || std::memcmp(entry.data + word * Word, guest.At(address - base), Word) == 0);
            words += marked ? 1u : 0u;
        }
    }
    Expect(right && words == 80u * 2u + 4u, "its mask names exactly the changed words, with their new values");
    Expect(UploadScatter::BlocksOf(masks[0]) == 4u && UploadScatter::BlocksOf(masks[1]) == 4u, "every kilobyte with a changed word is one block");
    ResidentUploads::Flatten(flat, masks);
    land(flat);
    Expect(masks.empty() && same(), "a masked page can be taken apart again");
    const auto landMasks = [&] {
        for (const auto& entry : masks) {
            for (std::size_t word = 0; word < MaskedUpload::Words; ++word) {
                if ((entry.mask[word / 32u] >> (word % 32u) & 1u) != 0u) std::memcpy(mirror.data() + (entry.guest - base) + word * Word, entry.data + word * Word, Word);
            }
        }
    };
    const auto meets = [&] {
        return std::ranges::any_of(flat, [&](const FlatUpload& piece) {
            return std::ranges::any_of(masks, [&](const MaskedUpload& entry) { return piece.device < entry.device + PageBytes && entry.device < piece.device + piece.dataSize; });
        });
    };
    change(runsOf(1u, 0u, 48u, 8u, 80u));
    change(runsOf(1u, 24u, 48u, 8u, 2u));
    uploads.TakeFlat(flat, bytes, masks, maskBytes);
    Expect(flat.empty() && masks.size() == 1u, "a masked page takes every later change of the same page");
    landMasks();
    Expect(same(), "and holds the newest bytes");
    std::uint32_t met = 0;
    for (std::uint32_t round = 0; round < 400u; ++round) {
        for (std::uint32_t step = 0; step < 1u + random() % 5u; ++step) {
            const auto page = random() % 3u;
            const auto count = 1u + random() % 12u;
            change(runsOf(page, Word * (random() % 40u), Word * (8u + random() % 60u), Word * (1u + random() % 8u), count));
            if (random() % 4u == 0u) change({{base + Word * (random() % 2900u), Word * (1u + random() % 300u)}});
            if (round % 8u == 5u) change({{base + random() % 11000u, 1u + random() % 40u}});
        }
        if (round % 2u == 0u) {
            uploads.TakeFlat(flat, bytes);
        } else {
            uploads.TakeFlat(flat, bytes, masks, maskBytes);
            const auto taken = masks.size();
            const bool words = std::ranges::all_of(flat, [&](const FlatUpload& piece) { return (piece.device | piece.dataSize) % Word == 0u; });
            met += meets() ? 1u : 0u;
            ResidentUploads::Settle(flat, masks);
            Expect(!meets(), "no piece is left on a masked page");
            Expect(!words || masks.size() == taken, "pieces of whole words take no masked page apart");
            if (round % 4u == 1u) landMasks();
        }
        land(flat);
        if (round % 4u == 3u) landMasks();
        if (same()) continue;
        Expect(false, "pieces and masked pages in one list leave the newest bytes");
        break;
    }
    Expect(met > 50u, "pieces on masked pages were met");
    change(runsOf(1u, 1u, 48u, 8u, 40u));
    uploads.TakeFlat(flat, bytes, masks, maskBytes);
    Expect(masks.empty() && flat.size() == 40u, "changes that are no whole words stay pieces");
    land(flat);
    Expect(same(), "and reach the card all the same");
}

void testNewestPieceWins() {
    std::mt19937 random(12u);
    constexpr std::uint64_t Device = 0x7000000000u;
    constexpr std::size_t Bytes = 1u << 18u;
    std::vector<std::byte> data(1u << 20u);
    for (auto& byte : data) byte = static_cast<std::byte>(random());
    bool exact = true;
    bool apart = true;
    std::uint32_t changed = 0;
    for (std::uint32_t round = 0; round < 400u; ++round) {
        std::vector<FlatUpload> uploads;
        const auto count = 1u + random() % 120u;
        const auto spread = round % 4u == 0u ? 4096u : Bytes;
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto size = 4u * (1u + random() % (round % 3u == 0u ? 1000u : 40u));
            const auto at = 4u * (random() % ((spread - 4000u) / 4u));
            const auto source = random() % (data.size() - size);
            if (index != 0u && random() % 5u == 0u) uploads.push_back({uploads.back().handle, uploads.back().offset, uploads.back().guest, data.data() + source % (data.size() - uploads.back().dataSize), uploads.back().dataSize, uploads.back().device});
            else uploads.push_back({9u, 0x100u + at, 0x1000u + at, data.data() + source, size, Device + at});
        }
        std::vector<std::byte> expected(Bytes);
        for (const auto& upload : uploads) std::memcpy(expected.data() + (upload.device - Device), upload.data, upload.dataSize);
        changed += UploadScatter::KeepNewest(uploads) ? 1u : 0u;
        std::vector<std::byte> got(Bytes);
        std::vector<unsigned char> written(Bytes);
        for (const auto& upload : uploads) {
            const auto at = upload.device - Device;
            if (upload.dataSize == 0u || upload.handle != 9u || upload.offset != 0x100u + at || upload.guest != 0x1000u + at) exact = false;
            std::memcpy(got.data() + at, upload.data, upload.dataSize);
            for (std::size_t byte = 0; byte < upload.dataSize; ++byte) apart = apart && written[at + byte]++ == 0u;
        }
        exact = exact && got == expected;
    }
    Expect(changed > 100u, "lists that name memory twice are found");
    Expect(exact, "the newest piece wins everywhere and nothing is lost");
    Expect(apart, "no byte is written twice");
    std::vector<FlatUpload> touching{{1u, 0u, 0u, data.data(), 64u, Device + 64u}, {1u, 0u, 0u, data.data(), 64u, Device}, {1u, 0u, 0u, data.data(), 4u, Device + 128u}};
    Expect(!UploadScatter::KeepNewest(touching) && touching.size() == 3u, "pieces that only touch stay as they are");
    std::vector<FlatUpload> chained;
    for (std::uint32_t index = 0; index < 300000u; ++index) chained.push_back({1u, 0u, 0u, data.data() + index % 4096u, 4096u, Device + (index * 7919ull % 300000u) * 8u});
    Expect(UploadScatter::KeepNewest(chained) && chained.size() < 600000u, "a long chain of overlapping pieces is settled in one sweep");
    std::uint64_t end = Device;
    const bool whole = std::ranges::all_of(chained, [&](const FlatUpload& upload) { return upload.dataSize != 0u && upload.device == std::exchange(end, upload.device + upload.dataSize); });
    Expect(whole && end == Device + 299999u * 8u + 4096u, "the chain is covered without a hole");
}

void testRunsOfOnePageUploadLikeSingleRanges() {
    auto& core = MemoryCore::Get();
    GuestBlock guest;
    const auto base = guest.base;
    for (std::size_t i = 0; i < 2 * ChunkBytes; ++i) *guest.At(i) = static_cast<std::byte>((i * 37u) ^ (i >> 8u));
    std::vector<DirtyRange> runs;
    for (std::uint64_t page = 0; page < 6; ++page) {
        for (std::uint64_t at = page; at + 5 < PageBytes; at += 61 + page) runs.push_back({base + page * PageBytes + at, 1 + at % 5});
    }
    runs.push_back({base + 7 * PageBytes - 8, 16});
    runs.push_back({base + 7 * PageBytes + 32, 4});
    runs.push_back({base + 8 * PageBytes, 2 * PageBytes});
    runs.push_back({base + ChunkBytes + 16, 4});
    runs.push_back({base + ChunkBytes + 64, 4});
    Expect(SamePageRuns(runs) > 1u && SamePageRuns(std::span(runs).last(3)) == 1u && SamePageRuns(std::span(runs).last(2)) == 2u, "runs of one page are counted");
    Expect(SamePageRuns(std::array{DirtyRange{base + 64, 8}, DirtyRange{base + 32, 8}}) == 1u, "runs out of order are not grouped");
    core.Written().Discard(base, 2 * ChunkBytes);
    const auto before = core.Written().Capture(0u).sequence;
    static_cast<void>(core.Written().Note(base + 2 * PageBytes + 0x100, 0x80, 10));
    struct Result {
        std::vector<FlatUpload> flat;
        UploadByteSlab bytes;
        UploadCounts counts;
    };
    const auto take = [&](bool together, bool guarded) {
        FakeDevice device;
        Residency residency(device, 0);
        ResidentUploads uploads(residency, nullptr, &core.Written());
        residency.Add(base, 2 * ChunkBytes);
        Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "run test chunk is resident");
        const auto note = [&](std::span<const DirtyRange> part) {
            if (guarded) uploads.NoteDirtyUnlessWrittenAfter(part, before);
            else uploads.NoteDirty(part);
        };
        if (together) note(runs);
        else for (const auto& run : runs) note({&run, 1u});
        Result result;
        result.counts = uploads.Counts();
        uploads.TakeFlat(result.flat, result.bytes);
        return result;
    };
    for (const bool guarded : {false, true}) {
        const auto single = take(false, guarded);
        const auto grouped = take(true, guarded);
        bool same = single.flat.size() == grouped.flat.size() && !single.flat.empty() && single.counts.dirtyUploads == grouped.counts.dirtyUploads &&
                    single.counts.dirtyBytes == grouped.counts.dirtyBytes && single.counts.skippedBytes == grouped.counts.skippedBytes;
        for (std::size_t i = 0; same && i < single.flat.size(); ++i) {
            const auto& left = single.flat[i];
            const auto& right = grouped.flat[i];
            same = left.guest == right.guest && left.offset == right.offset && left.dataSize == right.dataSize &&
                   std::memcmp(left.data, right.data, left.dataSize) == 0 &&
                   std::memcmp(guest.At(left.guest - base), right.data, left.dataSize) == 0;
        }
        Expect(same, "runs of one page queue the same uploads together as one at a time");
    }
    std::vector<DirtyRange> single;
    for (const auto& run : runs) {
        for (const auto& kept : core.WithoutGpuWritten({&run, 1u})) single.push_back(kept);
    }
    const auto grouped = core.WithoutGpuWritten(runs);
    core.Written().Discard(base, 2 * ChunkBytes);
    Expect(std::ranges::equal(single, grouped, [](const DirtyRange& left, const DirtyRange& right) { return left.address == right.address && left.size == right.size; }),
           "runs of one page lose the same GPU-written bytes together as one at a time");
}

void testUploadBytesStayWhereTheyWereWritten() {
    UploadByteSlab slab;
    std::vector<std::pair<std::byte*, std::size_t>> parts;
    constexpr std::array<std::size_t, 6> sizes{5u, PageBytes, 3u * ChunkBytes, 7u, UploadByteSlab::BlockBytes + ChunkBytes, UploadByteSlab::BlockBytes - 100u};
    for (std::size_t round = 0; round < 3u; ++round) {
        parts.clear();
        for (std::size_t i = 0; i < 24u; ++i) {
            const auto bytes = sizes[(i * 5u + round) % sizes.size()];
            auto* at = slab.Allocate(bytes);
            std::memset(at, static_cast<int>(i + 1u), bytes);
            parts.emplace_back(at, bytes);
        }
        bool intact = true;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto [at, bytes] = parts[i];
            intact = intact && std::all_of(at, at + bytes, [&](std::byte value) { return value == static_cast<std::byte>(i + 1u); });
        }
        Expect(intact, "later upload bytes neither move nor overwrite earlier ones");
        const auto [last, lastBytes] = parts[10];
        slab.TruncateAfter(last + lastBytes);
        auto* next = slab.Allocate(sizes[1]);
        std::memset(next, 0x77, sizes[1]);
        for (std::size_t i = 0; i <= 10u; ++i) {
            const auto [at, bytes] = parts[i];
            intact = intact && std::all_of(at, at + bytes, [&](std::byte value) { return value == static_cast<std::byte>(i + 1u); });
        }
        Expect(intact, "bytes added after a truncation leave the kept ones alone");
        slab.Clear();
        Expect(slab.Held() != 0u && slab.Held() <= UploadByteSlab::RetainedBytes, "cleared blocks are kept up to the limit");
    }
    const auto held = slab.Held();
    static_cast<void>(slab.Allocate(PageBytes));
    slab.Clear();
    Expect(slab.Held() == held, "a small use keeps the blocks of the busy frames");
    for (std::uint32_t i = 0; i < 2u * UploadByteSlab::RetainedClears; ++i) slab.Clear();
    Expect(slab.Held() == 0u, "blocks nothing used for a long time are given back");
    static_cast<void>(slab.Allocate(PageBytes));
    slab.Clear(0);
    Expect(slab.Held() == 0u, "a clear that keeps nothing gives every block back");
}

void testUnrelatedAllocationDoesNotDeferUpload() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    const auto base = guest.base;
    struct UnrelatedBump {
        static const std::byte* Resolve(std::uint64_t address, std::size_t) {
            static bool bump = false;
            bump = !bump;
            if (bump) GuestAllocations::GuestAllocationsInvalidate_nid_postfix(0x10000000ull, PageBytes);
            return reinterpret_cast<const std::byte*>(address);
        }
    };
    uploads.SetView(UnrelatedBump::Resolve);
    std::memset(guest.At(0), 0x6a, PageBytes);
    residency.Add(base, ChunkBytes);
    Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "unrelated bump chunk bound");
    uploads.NoteDirty(std::array{DirtyRange{base, PageBytes}});
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    Expect(flat.size() == 1u && flat[0].guest == base && flat[0].dataSize == PageBytes &&
               flat[0].data[0] == std::byte{0x6a},
           "unrelated allocation or mapping bump does not defer a dirty page upload");
}

void testPromoteDeferredWithoutEvict() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, UploadViews::Committed);
    UploadViews views;
    UploadViews::current = &views;
    uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    std::memset(views.original.At(0), 0x21, ChunkBytes);
    std::memset(views.replacement.At(0), 0x73, ChunkBytes);
    residency.Add(base, ChunkBytes);
    Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "deferred promote chunk bound");
    uploads.NoteDirty(std::array{DirtyRange{missing, PageBytes}});
    Expect(uploads.Take().empty() && !uploads.Pending(), "failed read defers without spinning in frame");
    views.moving = false;
    std::memset(views.replacement.At(PageBytes), 0x74, PageBytes);
    uploads.PromoteDeferred();
    Expect(uploads.Pending(), "PromoteDeferred makes deferred pages due without Evict");
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    Expect(flat.size() == 1u && flat[0].guest == missing && flat[0].dataSize == PageBytes &&
               flat[0].data[0] == std::byte{0x74},
           "PromoteDeferred uploads the deferred page on the next TakeFlat");
    UploadViews::current = nullptr;
}

namespace {

using Ranges = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

void testMappedPagesKnowPartsOfAChunk() {
    constexpr std::uint64_t Base = 0x2000000000ull;
    constexpr std::uint64_t Count = 64u * MappedPages::PagesEach;
    MappedPages cache;
    Expect(!cache.Holds(Base, 4u), "a cache without a window holds nothing");
    cache.Open(0u, Base + 32u * ChunkBytes);
    std::mt19937 random(31u);
    std::vector<bool> held(Count);
    const auto heldPrefix = [&](std::uint64_t address, std::uint64_t size) {
        const auto end = address + size;
        auto at = address;
        while (at < end && held[(at - Base) / PageBytes]) at = std::min(end, (at / PageBytes + 1u) * PageBytes);
        return at - address;
    };
    const auto allHeld = [&](std::uint64_t address, std::uint64_t size) { return heldPrefix(address, size) == size; };
    Expect(!cache.Holds(Base, 4u) && !cache.HoldsWhole(Base), "an empty cache holds nothing");
    std::uint32_t found = 0;
    std::uint32_t partial = 0;
    for (std::uint32_t round = 0; round < 200u; ++round) {
        for (std::uint64_t at = 0; at < Count;) {
            const auto run = std::min<std::uint64_t>(Count - at, 1u + random() % 40u);
            const bool mapped = random() % 3u != 0u;
            for (const auto end = at + run; at < end; ++at) held[at] = mapped;
        }
        cache.Clear();
        for (std::uint32_t look = 0; look < 200u; ++look) {
            const auto address = Base + random() % (Count * PageBytes - 1u);
            const auto size = std::min<std::uint64_t>(1u + random() % (look % 4u == 0u ? 5u * ChunkBytes : 3u * PageBytes), Base + Count * PageBytes - address);
            const bool known = cache.Holds(address, size);
            Expect(!known || allHeld(address, size), "nothing is taken for mapped that is not");
            for (auto chunk = address & ~(ChunkBytes - 1u); chunk < address + size; chunk += ChunkBytes) {
                Expect(cache.Learn(chunk, heldPrefix) == allHeld(chunk, ChunkBytes) && cache.HoldsWhole(chunk) == allHeld(chunk, ChunkBytes), "a piece counts as whole only if every page is mapped");
                partial += !cache.HoldsWhole(chunk) && cache.Holds(address, 1u) ? 1u : 0u;
            }
            Expect(cache.Holds(address, size) == allHeld(address, size), "after one look every mapped page is found");
            found += known ? 1u : 0u;
        }
    }
    Expect(found > 1000u && partial > 1000u, "mapped memory is found again, also in pieces that are mapped in part");
    cache.Clear();
    cache.LearnSpan(Base + 0x140u, 64u);
    Expect(cache.Holds(Base + 0x140u, 64u) && !cache.Holds(Base + 0x140u, 68u) && !cache.Holds(Base + 0x144u, 60u) && !cache.Holds(Base + 0x180u, 64u), "a span inside a page is found as it was noted, and nothing beside it");
    cache.LearnSpan(Base + 0x201u, 64u);
    Expect(!cache.Holds(Base + 0x201u, 64u) && !cache.Holds(Base + 0x200u, 64u), "uneven spans are not noted");
    cache.Clear();
    Expect(!cache.Holds(Base + 0x140u, 64u), "and forgotten with the rest");
}

void testPendingFilterNeverMissesAnOverlap() {
    PendingFilter filter;
    std::mt19937_64 random(7);
    constexpr std::uint64_t Base = 0x100000000ull;
    constexpr std::uint64_t Reach = std::uint64_t{6} << 30u;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> held;
    std::size_t missed = 0;
    std::size_t refused = 0;
    std::size_t asked = 0;
    for (int round = 0; round < 40; ++round) {
        for (int add = 0; add < 30; ++add) {
            const auto begin = Base + random() % Reach;
            const auto bytes = 1u + random() % (add == 0 ? std::uint64_t{8} << 20u : 0x9000u);
            filter.Add(begin, begin + bytes);
            held.emplace_back(begin, begin + bytes);
        }
        for (int ask = 0; ask < 400; ++ask) {
            const auto& other = held[random() % held.size()];
            const auto begin = ask % 2 == 0 ? Base + random() % Reach : other.first - std::min<std::uint64_t>(random() % 0x20000u, other.first - Base);
            const auto end = begin + 1u + random() % 0x20000u;
            const bool overlaps = std::ranges::any_of(held, [&](const auto& range) { return range.first < end && begin < range.second; });
            const bool may = filter.MayOverlap(begin, end);
            missed += overlaps && !may ? 1u : 0u;
            refused += may ? 0u : 1u;
            ++asked;
        }
        if (round % 10 == 9) {
            filter.Clear();
            held.clear();
            Expect(!filter.MayOverlap(Base, Base + Reach), "a cleared filter names nothing");
            filter.Add(Base, Base + 1u);
            held.emplace_back(Base, Base + 1u);
        }
    }
    Expect(missed == 0u, "the filter names every range that overlaps a pending one");
    Expect(refused * 4u > asked, "the filter answers most other questions");
    Expect(!filter.MayOverlap(Base, Base) && !filter.MayOverlap(Ranges{}), "an empty range overlaps nothing");
    filter.Clear();
    filter.Add(Base, Base + (PendingFilter::Granules << PendingFilter::GranuleShift) * 3u);
    Expect(filter.MayOverlap(Base - 1u, Base) && filter.MayOverlap(Base + (std::uint64_t{40} << 30u), Base + (std::uint64_t{40} << 30u) + 1u), "a range longer than the filter fills it");
}

void testPendingFilterFollowsUploads() {
    constexpr std::uint64_t PageSize = 0x4000u;
    static std::array<std::byte, 0x90000> room{};
    const auto base = (reinterpret_cast<std::uintptr_t>(room.data()) + 0xffffu) & ~std::uintptr_t{0xffffu};
    const std::span guest(reinterpret_cast<std::byte*>(base), std::size_t{0x80000});
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(base, guest.size());
    ResidentUploads uploads(residency);
    Expect(uploads.Prepare(base, 0x20000u, 1), "memory is prepared before the filter is attached");
    PendingFilter filter;
    uploads.TrackPending(filter);
    const auto agrees = [&](const char* what) {
        for (std::uint64_t at = 0; at < guest.size(); at += PageSize) {
            const Ranges range{{base + at, base + at + PageSize}};
            if (uploads.PendingOverlapsRanges(range)) Expect(filter.MayOverlap(range), what);
        }
    };
    agrees("the filter knows what was pending when it was attached");
    std::vector<FlatUpload> taken;
    UploadByteSlab bytes;
    uploads.TakeFlat(taken, bytes);
    Expect(!taken.empty() && !filter.MayOverlap(base, base + guest.size()), "taking the uploads empties the filter");
    const std::array<DirtyRange, 1> dirty{{{base + PageSize, 0x100u}}};
    uploads.NoteDirty(dirty);
    Expect(filter.MayOverlap(base + PageSize, base + PageSize + 1u) && !filter.MayOverlap(base + 4u * PageSize, base + 5u * PageSize), "a dirty range is named and its neighbours are not");
    agrees("the filter follows a dirty range");
    Expect(uploads.Prepare(base + 0x40000u, 0x10000u, 2), "more memory is prepared");
    agrees("the filter follows memory made resident");
    static_cast<void>(uploads.Take());
    Expect(!filter.MayOverlap(base, base + guest.size()), "taking copies empties the filter too");
}

struct Announced {
    PendingFilter filter;
    std::uint32_t reads = 0;
    std::uint32_t silentReads = 0;
};

Announced& announced() {
    static Announced state;
    return state;
}

void testUploadsAreAnnouncedBeforeAnyoneCanPassThem() {
    GuestBlock guest;
    const auto base = guest.base;
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(base, ChunkBytes);
    ResidentUploads uploads(residency);
    auto& state = announced();
    uploads.TrackPending(state.filter);
    uploads.SetView([](std::uint64_t address, std::size_t bytes) {
        auto& seen = announced();
        ++seen.reads;
        if (!seen.filter.Any() || !seen.filter.MayOverlap(address, address + bytes)) ++seen.silentReads;
        return reinterpret_cast<const std::byte*>(address);
    });
    const std::array<DirtyRange, 1> unbound{{{base, PageBytes}}};
    uploads.NoteDirtyUnlessWrittenAfter(unbound, 0u);
    Expect(!state.filter.Any() && !uploads.Pending(), "a collected change of memory the card doesn't have leaves nothing announced");
    uploads.NoteDirty(unbound);
    Expect(!state.filter.Any() && !uploads.Pending(), "nor does a store of the driver there");
    Expect(uploads.Prepare(base, ChunkBytes, 1) && state.reads != 0u && state.filter.Any() && uploads.Pending(), "memory made resident is announced");
    static_cast<void>(uploads.Take());
    Expect(!state.filter.Any(), "taken uploads aren't announced any more");
    const auto fullReads = std::exchange(state.reads, 0u);
    const std::array<DirtyRange, 6> dirty{{{base + 8, 4}, {base + 64, 4}, {base + 128, 4}, {base + 256, 4}, {base + 512, 4}, {base + 3 * PageBytes, PageBytes}}};
    uploads.NoteDirtyUnlessWrittenAfter(dirty, 0u);
    uploads.NoteDirty(dirty);
    Expect(state.filter.Any() && uploads.Pending(), "changes of resident memory are announced");
    Expect(fullReads != 0u && state.reads != 0u && state.silentReads == 0u, "the bytes of an upload are read only after it is announced");
    Expect(uploads.Prepare(base, ChunkBytes, 2), "nothing new becomes resident");
    Expect(state.filter.Any(), "an announcement stays while its uploads wait");
    static_cast<void>(uploads.Take());
    Expect(!state.filter.Any(), "the announcement goes with the uploads");
}

void testPendingFilterKeepsARangeWhileOthersCome() {
    PendingFilter filter;
    constexpr std::uint64_t Kept = 0x200000000ull;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> lost{0};
    filter.Add(Kept, Kept + 0x4000u);
    std::thread reader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            if (!filter.MayOverlap(Kept + 0x1000u, Kept + 0x2000u)) lost.fetch_add(1u);
        }
    });
    for (std::uint64_t at = 0; at < 200000u; ++at) filter.Add(Kept + (at % 64u) * 0x4000u, Kept + (at % 64u) * 0x4000u + 0x8000u);
    stop.store(true, std::memory_order_release);
    reader.join();
    Expect(lost.load() == 0u, "a pending range stays named while other ranges are added");
}

void testDiscardDropsPendingAndSplitsNeighbors() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    std::memset(guest.At(0), 0x11, 3 * PageBytes);
    residency.Add(guest.base, ChunkBytes);
    Expect(uploads.PrepareFilled(guest.base, ChunkBytes, 1), "range is bound without initial copy");
    uploads.NoteDirty(std::vector<DirtyRange>{{guest.base, 3 * PageBytes}});
    uploads.Discard(guest.base + PageBytes, PageBytes);
    const auto taken = uploads.Take();
    Expect(taken.size() == 2 && taken[0].guest == guest.base && taken[0].bytes.size() == PageBytes &&
               taken[1].guest == guest.base + 2 * PageBytes && taken[1].bytes.size() == PageBytes,
           "discard removes the remapped middle page from pending uploads while preserving both surviving neighbors");
    std::memset(guest.At(PageBytes), 0x77, PageBytes);
    uploads.NoteDirty(std::vector<DirtyRange>{{guest.base + PageBytes, PageBytes}});
    const auto remapped = uploads.Take();
    Expect(remapped.size() == 1 && remapped[0].guest == guest.base + PageBytes && remapped[0].bytes.size() == PageBytes &&
               remapped[0].bytes[0] == std::byte{0x77},
           "a subsequent dirty note after discard uploads fresh bytes into the already-bound mirror chunk");
}

}

int main() {
    testMappedPagesKnowPartsOfAChunk();
    testPendingFilterNeverMissesAnOverlap();
    testPendingFilterFollowsUploads();
    testUploadsAreAnnouncedBeforeAnyoneCanPassThem();
    testPendingFilterKeepsARangeWhileOthersCome();
    testUploadBytesStayWhereTheyWereWritten();
    testUnrelatedAllocationDoesNotDeferUpload();
    testPromoteDeferredWithoutEvict();
    testRejectedEvictionKeepsBytesAndSlot();
    testRejectedRemovePreservesSharedHolder();
    testReleaseKeepsPendingSlices();
    testBusyUploadReceipts();
    testUploadsOfASharedPageMatchItsCompare();
    testPagesWithoutAMirrorSettle();
    testLargeUploadsLieInRooms();
    testRangesLargerThanARoomAreDivided();
    testGuardedDirtyUploadSkipsNewerGpuWrite();
    testRunsOfOnePageUploadLikeSingleRanges();
    testScatterDescribesEveryByte();
    testManyChangesOfAPageGoAsOne();
    testNewestPieceWins();
    testSupersededUpload(false);
    testSupersededUpload(true);
    testChangingUploadView(true);
    testChangingUploadView(false);
    testPartialUploadRelease();
#if defined(_WIN32) || defined(__linux__)
    testUnavailableUpload(false);
    testUnavailableUpload(true);
#endif
    testReleasedChunksAreUploadedAgainWhenNeeded();
    testReleaseKeepsExcludedAndSharedChunks();
    testHeldPrefixStopsAtTheFirstUnboundChunk();
    testServedRangeReplacesUnboundRanges();
    testFullUploadsReadCommittedPagesOnly();
    testDirtyUploadsSkipUnreadablePages();
    testUploadsFollowResidency();
    testDirtyRangesAcrossRangeEdgesUploadTheirResidentPart();
    testEvictionDropsPendingUploads();
    testAddBindsNothing();
    testMakeResidentBindsCoveringChunks();
    testEvictionTakesTheOldestRange();
    testEvictionKeepsVetoedRanges();
    testRemoveReturnsChunks();
    testFailedBindKeepsChunksFree();
    testRemovedRangesKeepTheMirror();
    testSpansAcrossAdjacentRangesTranslate();
    testCoverFillsTheGapsBetweenRanges();
    testSpansOverSeveralRangesAreMadeResidentTogether();
    testDiscardDropsPendingAndSplitsNeighbors();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified residency tests passed\n");
    return 0;
}
