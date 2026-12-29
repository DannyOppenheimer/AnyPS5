#include "prx/libSceAgcDriver/Unified/src/GpuImages/Shared.hpp"

namespace AgcDriver::Unified::GpuImages {

bool Directory::OverlapsLive(std::uint64_t begin, std::uint64_t end) const {
    if (end <= begin) return false;
    if (unboundedLiveCount != 0u) return true;
    if (largeLiveSpans.empty() && liveBuckets.empty()) return false;
    for (const auto& span : largeLiveSpans) {
        if (begin < span.end && span.begin < end) return true;
    }
    if (liveBuckets.empty()) return false;
    const std::uint64_t firstBucket = begin >> LiveBucketShift;
    const std::uint64_t lastBucket = (end - 1u) >> LiveBucketShift;
    if (lastBucket - firstBucket <= liveBuckets.size()) {
        for (std::uint64_t bucket = firstBucket; bucket <= lastBucket; ++bucket) {
            const auto found = liveBuckets.find(bucket);
            if (found == liveBuckets.end()) continue;
            for (const auto& span : found->second) {
                if (begin < span.end && span.begin < end) return true;
            }
        }
    } else {
        for (const auto& [bucket, spans] : liveBuckets) {
            if (bucket < firstBucket || bucket > lastBucket) continue;
            for (const auto& span : spans) {
                if (begin < span.end && span.begin < end) return true;
            }
        }
    }
    return false;
}

void Directory::CopyLiveSpans(std::vector<std::pair<std::uint64_t, std::uint64_t>>& out, bool& unbounded) const {
    out.clear();
    unbounded = false;
    if (entries.empty()) return;
    if (unboundedLiveCount != 0u) {
        unbounded = true;
        return;
    }
    out.reserve(entries.size());
    for (const auto& [key, entry] : entries) {
        if (entry.noBacking) continue;
        if (entry.bound.address == 0u || entry.bound.bytes == 0u) {
            unbounded = true;
            out.clear();
            return;
        }
        out.emplace_back(entry.bound.address, entry.bound.address + entry.bound.bytes);
    }
    std::ranges::sort(out);
    std::size_t write = 0;
    for (const auto& span : out) {
        if (write != 0u && span.first <= out[write - 1u].second) {
            out[write - 1u].second = std::max(out[write - 1u].second, span.second);
            continue;
        }
        out[write++] = span;
    }
    out.resize(write);
}

bool DeviceTable::OverlapsLive(std::uint64_t begin, std::uint64_t end) const {
    if (end <= begin) return false;
    std::shared_lock lock(mutex);
    return directory.OverlapsLive(begin, end);
}

void Install(DeviceTable* table) {
    installed().store(table, std::memory_order_release);
}

DeviceTable* Installed() {
    return installed().load(std::memory_order_acquire);
}

std::string CensusLine(std::uint64_t frame) {
    const auto* table = Installed();
    if (table == nullptr) return {};
    static std::mutex mutex;
    static Counts last;
    static std::uint64_t lastFrame = 0;
    std::lock_guard lock(mutex);
    const auto now = table->Totals();
    const auto frames = frame > lastFrame ? frame - lastFrame : 1u;
    const auto delta = [](std::uint64_t value, std::uint64_t before) { return static_cast<unsigned long long>(value >= before ? value - before : value); };
    char text[1536];
    std::snprintf(text, sizeof(text), "[recode-gpu-images] frame %llu: %llu stages served, %llu inserts, %llu updates, %llu refreshed in place, %llu retires (%llu re-inserted), %llu refused, %llu unbound, %llu without a record, %llu full, %llu evicted (unused %llu, pressure %llu), %llu dead in place (%llu revived, %llu compactions), %llu rechecked after record changes, used stamps read %llu (%llu readbacks, %llu stale), %llu slots live, %llu held to completion, %.1f misses a frame (%llu dropped; %llu bound by then, %llu after record changes, %llu new or evicted), %llu reads of cleared depth left at zero, %llu ring drains, %llu primed of %llu T#s (%llu skipped above half the cap), %llu publications (%llu uploads, %llu buckets, %llu seen clears, %llu pass breaks), eligible for read lists %llu, plans %llu",
        static_cast<unsigned long long>(frame), delta(now.served, last.served), delta(now.inserts, last.inserts), delta(now.updates, last.updates), delta(now.refreshes, last.refreshes), delta(now.retires, last.retires), delta(now.reinserts, last.reinserts), delta(now.refusals, last.refusals), delta(now.unbound, last.unbound), delta(now.unheld, last.unheld), delta(now.full, last.full), delta(now.evictedUnused + now.evictedPressure, last.evictedUnused + last.evictedPressure), delta(now.evictedUnused, last.evictedUnused), delta(now.evictedPressure, last.evictedPressure), static_cast<unsigned long long>(now.dead), delta(now.revived, last.revived), delta(now.compactions, last.compactions), delta(now.rechecked, last.rechecked), delta(now.stampsRead, last.stampsRead), delta(now.usedReads, last.usedReads), delta(now.staleReads, last.staleReads), static_cast<unsigned long long>(now.live), static_cast<unsigned long long>(now.pending), static_cast<double>(delta(now.misses, last.misses)) / static_cast<double>(frames), delta(now.dropped, last.dropped), delta(now.missesLive, last.missesLive), delta(now.missesChanged, last.missesChanged), delta(now.missesOther, last.missesOther), delta(now.clearedDepths, last.clearedDepths), delta(now.drains, last.drains), delta(now.primed, last.primed), static_cast<unsigned long long>(now.primerWords), delta(now.primeSkips, last.primeSkips), delta(now.publications, last.publications), delta(now.uploads, last.uploads), delta(now.bucketUpdates, last.bucketUpdates), delta(now.seenClears, last.seenClears), delta(now.passBreaks, last.passBreaks), delta(now.readLists, last.readLists), delta(now.plans, last.plans));
    std::string line = text;
    const auto cause = [&](PassCause which) { return delta(now.passBreakCauses[static_cast<std::size_t>(which)], last.passBreakCauses[static_cast<std::size_t>(which)]); };
    const auto skipped = [&](TableSkip which) { return delta(now.forming.skipped[static_cast<std::size_t>(which)], last.forming.skipped[static_cast<std::size_t>(which)]); };
    std::snprintf(text, sizeof(text), "; keys in stream order %llu checked (%llu current, %llu sets current as a whole, %llu prepare fast, %llu refreshed in place, %llu rebound to a new slot, %llu inserted, %llu unbound, %llu full, %llu record bytes refreshed), %llu key sets formed (%llu from the memo), tables read %llu (%llu keys), tables skipped: GPU-written %llu, too large %llu, shape %llu, unreadable %llu, table samplers %llu; %llu buckets written through the mapping, %llu miss ring switches in the stream (earlier batches in flight), %llu checks deferred while a pass is open; pass breaks by cause: insert %llu, batch %llu, rebuild %llu, slot change %llu, check %llu, evict %llu, miss %llu, seen clear %llu, readback %llu; misses after record changes %llu, after evictions %llu, new %llu; %llu images first written by the GPU, %llu of their keys bound before a shader read them",
        delta(now.keysChecked, last.keysChecked), delta(now.keysCurrent, last.keysCurrent), delta(now.setsCurrent, last.setsCurrent), delta(now.prepareFast, last.prepareFast), delta(now.keysRefreshed, last.keysRefreshed), delta(now.keysRebound, last.keysRebound), delta(now.keysInserted, last.keysInserted), delta(now.keysUnbound, last.keysUnbound), delta(now.keysFull, last.keysFull), delta(now.bytesRefreshed, last.bytesRefreshed), delta(now.forming.sets, last.forming.sets), delta(now.forming.memoHits, last.forming.memoHits), delta(now.forming.tables, last.forming.tables), delta(now.forming.keys, last.forming.keys), skipped(TableSkip::GpuWritten), skipped(TableSkip::TooLarge), skipped(TableSkip::Shape), skipped(TableSkip::Unreadable), skipped(TableSkip::TableSampler), delta(now.directBuckets, last.directBuckets), delta(now.streamedRings, last.streamedRings), delta(now.deferred, last.deferred), cause(PassCause::Insert), cause(PassCause::Batch), cause(PassCause::Rebuild), cause(PassCause::SlotChange), cause(PassCause::Check), cause(PassCause::Evict), cause(PassCause::Miss), cause(PassCause::Clear), cause(PassCause::Readback), delta(now.missesChanged, last.missesChanged), delta(now.missesEvicted, last.missesEvicted), delta(now.missesOther, last.missesOther), delta(now.imagesReady, last.imagesReady), delta(now.readyKeys, last.readyKeys));
    line += text;
    last = now;
    lastFrame = frame;
    return line;
}

void MaybeReport() {
    using Clock = std::chrono::steady_clock;
    static std::atomic<std::int64_t> next{0};
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
    auto due = next.load(std::memory_order_relaxed);
    if (due == 0) {
        next.compare_exchange_strong(due, now + 10);
        return;
    }
    if (now < due || !next.compare_exchange_strong(due, now + 10)) return;
    const auto line = CensusLine(ResidencyService::Get().Frame());
    if (!line.empty()) std::fprintf(stderr, "%s\n", line.c_str());
}

}
