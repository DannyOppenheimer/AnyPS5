#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

void reportLanding(const char* what, std::uint64_t address, const char* why) {
    static std::atomic<std::uint32_t> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 32u) std::fprintf(stderr, "[recode-landings] %s at 0x%llx failed: %s\n", what, static_cast<unsigned long long>(address), why);
}

inline std::shared_ptr<LandingList> LandingList::Make() {
    std::unique_ptr<LandingList> taken;
    {
        auto& held = spare();
        std::lock_guard lock(held.mutex);
        if (!held.lists.empty()) {
            taken = std::move(held.lists.back());
            held.lists.pop_back();
        }
    }
    if (taken == nullptr) taken = std::make_unique<LandingList>();
    return {taken.release(), &giveBack};
}

inline void LandingList::giveBack(LandingList* list) {
    std::unique_ptr<LandingList> returned(list);
    returned->Clear();
    if (returned->entries.capacity() > Spare::KeptEntries) return;
    auto& held = spare();
    std::lock_guard lock(held.mutex);
    if (held.lists.size() < Spare::Most) held.lists.push_back(std::move(returned));
}

inline void LandingList::Clear() {
    for (auto& stamp : stamps) finishStamp(stamp, std::nullopt);
    entries.clear();
    payload.clear();
    stamps.clear();
    raised.clear();
    results = nullptr;
    labels = false;
    dropSamples();
}

inline void LandingList::dropSamples() {
    if (samples == nullptr) return;
    samples->landed.fetch_add(std::exchange(dumps, 0u), std::memory_order_acq_rel);
    samples.reset();
    Record::NoteLandingsDone();
}

inline void LandingList::AddLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode) {
    std::uint64_t value = 0;
    if (!bytes.empty()) std::memcpy(&value, bytes.data(), bytes.size());
    entries.push_back({address, value, static_cast<std::uint32_t>(bytes.size()), 0u, static_cast<std::uint8_t>(opcode), Kind::Label});
}

inline void LandingList::AddBytes(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode) {
    entries.push_back({address, payload.size(), static_cast<std::uint32_t>(bytes.size()), 0u, static_cast<std::uint8_t>(opcode), Kind::Bytes});
    payload.insert(payload.end(), bytes.begin(), bytes.end());
}

inline void LandingList::AddSamples(std::uint64_t address, const Record::SampleLanding& landing, std::uint32_t blocks) {
    if (samples == nullptr) {
        samples = landing.slots;
        Record::NoteLandingsAwaited();
    }
    ++dumps;
    entries.push_back({address, landing.offset, static_cast<std::uint32_t>(Pm4::SampleDumpBytes), static_cast<std::uint16_t>(blocks), 0u, Kind::Samples});
}

inline void LandingList::AddStamp(const Graphics::Context& context, std::uint64_t address, std::uint32_t bytes, std::uint32_t opcode, Stamp stamp) {
    if (results == nullptr) {
        device = context.device;
        results = context.Function<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults");
    }
    stamp.entry = entries.size();
    entries.push_back({address, 0u, bytes, 0u, static_cast<std::uint8_t>(opcode), Kind::Stamp});
    stamps.push_back(stamp);
}

inline bool LandingList::AddInterrupt(std::uint32_t queue, std::uint32_t interrupt) {
    const Raised now{interrupt, entries.size(), TickClock::now()};
    entries.push_back({queue, interrupt, 0u, 0u, 0u, Kind::Interrupt});
    const auto same = std::ranges::find(raised, interrupt, &Raised::interrupt);
    if (same == raised.end()) {
        raised.push_back(now);
        return false;
    }
    entries[same->entry].kind = Kind::Gone;
    *same = now;
    return true;
}

inline void LandingList::ReadStamps() {
    if (stamps.empty()) return;
    try {
        std::vector<std::uint64_t> ticks;
        for (std::size_t at = 0; at < stamps.size();) {
            const auto first = stamps[at];
            auto end = at + 1u;
            while (end < stamps.size() && stamps[end].pool == first.pool && stamps[end].query == first.query + (end - at)) ++end;
            ticks.resize(end - at);
            Graphics::Check(results(device, first.pool, first.query, static_cast<std::uint32_t>(ticks.size()), ticks.size() * sizeof(std::uint64_t), ticks.data(), sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT), "vkGetQueryPoolResults timestamps");
            for (; at < end; ++at) {
                entries[stamps[at].entry].value = Graphics::GpuClock::ToGuest(stamps[at].clock, ticks[stamps[at].query - first.query]);
                stamps[at].read = true;
            }
        }
    } catch (const std::exception& error) {
        reportLanding("reading the GPU clock stamps of a batch", entries[stamps.front().entry].address, error.what());
    }
}

inline std::span<const std::byte> LandingList::bytesOf(const Entry& entry) const {
    if (entry.kind == Kind::Bytes) return std::span<const std::byte>(payload).subspan(static_cast<std::size_t>(entry.value), entry.length);
    return std::as_bytes(std::span(&entry.value, 1u)).first(entry.length);
}

inline void LandingList::put(const Entry& entry) {
    if (entry.kind == Kind::Bytes) {
        joined.Put(entry.address, bytesOf(entry));
        return;
    }
    const auto dump = std::span<const std::byte>(samples->buffer->Bytes()).subspan(static_cast<std::size_t>(entry.value), entry.length);
    for (std::uint32_t blocks = entry.blocks; blocks != 0u; blocks &= blocks - 1u) {
        const auto at = static_cast<std::size_t>(std::countr_zero(blocks)) * Pm4::SampleDumpStride;
        joined.Put(entry.address + at, dump.subspan(at, Pm4::SampleDumpBlockBytes));
    }
}

inline bool LandingList::fits(const Entry& entry) const {
    if (pieces.empty()) return true;
    const auto pageOf = [](std::uint64_t address) { return address / WindowPage; };
    const auto end = std::max(entry.address + entry.length, entry.address + 1u);
    return pageOf(end - 1u) + 1u >= pageOf(window.first) && pageOf(entry.address) <= pageOf(window.last - 1u) + 1u && std::max(end, window.last) - std::min(entry.address, window.first) <= WindowBytes;
}

inline void LandingList::addPiece(std::uint64_t address, std::span<const std::byte> bytes, bool asStore) {
    window.first = pieces.empty() ? address : std::min(window.first, address);
    window.last = pieces.empty() ? address + bytes.size() : std::max(window.last, address + bytes.size());
    window.stores = window.stores || asStore;
    pieces.push_back({address, gathered.size(), bytes.size()});
    gathered.insert(gathered.end(), bytes.begin(), bytes.end());
}

inline std::size_t LandingList::joinData(std::size_t from) {
    joined.Begin(entries[from].address);
    auto end = from;
    bool stored = false;
    for (; end < entries.size() && entries[end].IsData() && joined.Takes(entries[end].address, entries[end].length); ++end) {
        put(entries[end]);
        stored = stored || entries[end].kind == Kind::Bytes;
    }
    if (end == from) {
        addPiece(entries[from].address, bytesOf(entries[from]), true);
        return from + 1u;
    }
    joined.ForEachRun([&](std::uint64_t address, std::span<const std::byte> bytes) { addPiece(address, bytes, stored); });
    return end;
}

inline void LandingList::landWindow(std::size_t end) {
    if (!pieces.empty()) {
        const auto bytesAt = [&](const Piece& piece) { return std::span<const std::byte>(gathered).subspan(piece.at, piece.bytes); };
        try {
            if (window.stores) {
                stores.clear();
                for (const auto& piece : pieces) stores.push_back({piece.address, bytesAt(piece)});
                GuestMemory::WriteTogether(stores);
            } else {
                for (const auto& piece : pieces) MemoryCore::Get().LandGpuWrite(piece.address, bytesAt(piece));
            }
        } catch (const std::exception&) {
            for (const auto& piece : pieces) landAlone(piece.address, bytesAt(piece));
        }
    }
    for (auto at = window.from; at < end; ++at) finishStore(entries[at]);
    pieces.clear();
    gathered.clear();
    window = {};
    window.from = end;
}

inline void LandingList::landAlone(std::uint64_t address, std::span<const std::byte> bytes) {
    try {
        GuestMemory::Write(address, bytes, 1);
    } catch (const std::exception& error) {
        reportLanding("a store", address, error.what());
    }
}

inline void LandingList::finishStore(const Entry& entry) {
    if (entry.kind == Kind::Stamp) {
        auto& stamp = stamps[nextStamp++];
        finishStamp(stamp, stamp.read ? std::optional(entry.value) : std::nullopt);
        if (!stamp.read) return;
    } else if (entry.kind == Kind::Label || entry.kind == Kind::Bytes) {
        pendingLabels().Drop(entry.address, entry.length);
    } else {
        return;
    }
    if (entry.kind != Kind::Bytes) noteLabelLanded(entry.address);
    ReadbackAhead::Released(labelFence(entry.address, bytesOf(entry), entry.opcode));
}

inline void LandingList::finishStamp(Stamp& stamp, std::optional<std::uint64_t> value) const {
    if (stamp.serial == 0u) return;
    const auto& entry = entries[stamp.entry];
    Labels::Table().FinishTimestamp(entry.address, entry.length, std::exchange(stamp.serial, 0u), value);
    pendingLabels().Drop(entry.address, entry.length);
}

inline void LandingList::landInterrupt(std::size_t at, TickClock::time_point done) const {
    const auto queue = static_cast<std::uint32_t>(entries[at].address);
    const auto interrupt = static_cast<std::uint32_t>(entries[at].value);
    const auto delivered = TickClock::now();
    if (const auto found = std::ranges::find(raised, at, &Raised::entry); found != raised.end()) {
        totals().interruptToDoneNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(done - found->stored).count()), std::memory_order_relaxed);
        totals().interruptDoneToDeliveredNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(delivered - done).count()), std::memory_order_relaxed);
        totals().interruptsTimed.fetch_add(1, std::memory_order_relaxed);
    }
    try {
        deliverInterrupt(queue, interrupt);
    } catch (const std::exception& error) {
        reportLanding("an interrupt", interrupt, error.what());
    }
    ReadbackAhead::Released({ReadbackAhead::FenceKind::Interrupt, interrupt, queue, 0});
}

inline void LandingList::Land(TickClock::time_point done) {
    if (samples != nullptr) samples->buffer->Invalidate();
    window = {};
    nextStamp = 0;
    std::size_t stamp = 0;
    for (std::size_t at = 0; at < entries.size();) {
        const auto& entry = entries[at];
        if (entry.kind == Kind::Interrupt) {
            landWindow(at);
            landInterrupt(at, done);
            ++at;
            continue;
        }
        if (entry.kind != Kind::Gone && !fits(entry)) landWindow(at);
        if (entry.IsData()) {
            at = joinData(at);
            continue;
        }
        if (entry.kind == Kind::Label || (entry.kind == Kind::Stamp && stamps[stamp++].read)) addPiece(entry.address, bytesOf(entry), true);
        ++at;
    }
    landWindow(entries.size());
    dropSamples();
    noteLabelChange();
}

inline LandingList* Runner::landingList(const Graphics::Context& context, Joining joining, std::size_t payload) {
    auto& recorder = *context.recorder;
    const auto tail = recorder.OpenCompletionTail();
    if (openList != nullptr && openListRecorder == recorder.Id() && openListTail == tail && tail.first != 0u && openList->Takes(payload)) {
        if (joining != Joining::Samples && openList->TakesFirstLabel()) recorder.NoteJoinedLabel();
        if (joining == Joining::Urgent) recorder.NoteUrgent();
        return openList.get();
    }
    openList.reset();
    auto held = LandingList::Make();
    auto land = [held] {
        held->ReadStamps();
        Record::AfterLandings([held, done = TickClock::now()] { held->Land(done); });
    };
    if (joining == Joining::Samples) recorder.OnComplete(std::move(land));
    else if (!recorder.AfterRecordedWork(std::move(land), joining == Joining::Urgent)) return nullptr;
    else static_cast<void>(held->TakesFirstLabel());
    totals().landings.fetch_add(1, std::memory_order_relaxed);
    openList = std::move(held);
    openListRecorder = recorder.Id();
    openListTail = recorder.OpenCompletionTail();
    return openList.get();
}

}

}
