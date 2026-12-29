#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

struct Census {
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Count::Total)> counts{};
    std::atomic<std::uint64_t> runNanoseconds{0};
    std::mutex mutex;
    std::map<std::string, std::uint64_t, std::less<>> ineligible;
    std::map<std::string, std::uint64_t, std::less<>> refused;
    std::array<std::uint64_t, static_cast<std::size_t>(Count::Total)> reported{};
    std::uint64_t reportedNanoseconds = 0;
    std::uint64_t reportedFrame = 0;
};

Census& census() {
    static auto* held = new Census();
    return *held;
}

void noteReason(std::map<std::string, std::uint64_t, std::less<>>& reasons, const char* reason) {
    const std::string_view text = reason != nullptr ? reason : "unknown";
    auto& held = census();
    std::lock_guard lock(held.mutex);
    if (const auto found = reasons.find(text); found != reasons.end()) {
        ++found->second;
        return;
    }
    if (reasons.size() < 64u) reasons.emplace(std::string(text), 1u);
}

std::string topReasons(std::map<std::string, std::uint64_t, std::less<>>& reasons) {
    std::vector<std::pair<std::uint64_t, std::string>> sorted;
    for (const auto& [reason, count] : reasons) sorted.emplace_back(count, reason);
    reasons.clear();
    std::sort(sorted.begin(), sorted.end(), [](const auto& left, const auto& right) { return left.first > right.first; });
    std::string text;
    for (std::size_t index = 0; index < sorted.size() && index < 5u; ++index) {
        text += index == 0u ? " " : ", ";
        text += sorted[index].second + " " + std::to_string(sorted[index].first);
    }
    return text.empty() ? " none" : text;
}

bool userWordsMatch(const ReadList& list, std::span<const std::uint32_t> userData) {
    if (userData.size() < list.userWords) return false;
    const auto& masks = keyMasksOf(list);
    return std::ranges::all_of(list.shape->userChecks, [&](std::uint16_t leaf) {
        const auto now = userData[leaf];
        const auto before = list.learned[leaf];
        const auto mask = masks[leaf];
        if (((now ^ before) & mask) != 0u) return false;
        return list.shape->kinds[leaf] == LeafKind::Image || ((now & ~mask) == 0u) == ((before & ~mask) == 0u);
    });
}

bool stale(const Entry& entry, std::uint64_t clock) {
    constexpr std::uint64_t StaleTouches = std::uint64_t{1} << 20u;
    return (entry.list != nullptr ? entry.list->used.Load() : entry.used) + StaleTouches < clock;
}

ReadStatus readGuestWord(void* context, std::uint64_t address, std::uint64_t learnedAddress, std::uint32_t& value) {
    auto& cache = *static_cast<GuestPageCache*>(context);
    if (cache.memo != nullptr) {
        if (const auto* known = cache.memo->Find(address); known != nullptr) {
            value = *known;
            return ReadStatus::Ok;
        }
    }
    const auto keep = [&] {
        if (cache.memo != nullptr) cache.memo->Keep(address, value);
        return ReadStatus::Ok;
    };
    if (TableUpdates::Read(address, sizeof(value), std::as_writable_bytes(std::span(&value, 1))) == TableUpdates::Cover::All) return keep();
    auto& core = MemoryCore::Get();
    const auto page = address & ~(PageBytes - 1u);
    if (page != cache.page) {
        const auto state = core.Pages().StateOf(address);
        if (state == PageState::GpuOwned) {
            if (core.TryReadUnwrittenOwned(address, &value, sizeof(value))) return keep();
            return ReadStatus::GpuOwned;
        }
        if (state == PageState::Reserved) return ReadStatus::Unreadable;
        if (state == PageState::Untracked && page != (learnedAddress & ~(PageBytes - 1u)) && !GuestMemory::Accessible(reinterpret_cast<const void*>(page), PageBytes)) return ReadStatus::Unreadable;
        cache.page = page;
    }
    if (page != cache.unwrittenPage) {
        if (auto& written = core.Written(); written.Empty() || !written.Any(page, PageBytes)) cache.unwrittenPage = page;
        else if (written.Any(address, sizeof(value))) return ReadStatus::GpuOwned;
    }
    GuestMemory::CopyGuestBytes(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return keep();
}

}

std::shared_ptr<const Shape> ShapeFor(const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& plan, std::uint32_t userWords, const char*& refusal, bool gpuTables) {
    refusal = nullptr;
    if (plan == nullptr) {
        refusal = "no resource plan";
        return nullptr;
    }
    struct Slot {
        std::shared_ptr<const ShaderRecompiler::IrResourcePlan> plan;
        std::uint32_t userWords = 0;
        bool gpuTables = false;
        bool allBranches = false;
        std::shared_ptr<const Shape> shape;
        const char* refusal = nullptr;
    };
    constexpr std::size_t Slots = 256;
    struct ShapeSlotsCache {
        std::vector<Slot> slots{Slots};
    };
    static FastTls<ShapeSlotsCache> slotsTls;
    auto& slots = slotsTls.Get().slots;
    const auto key = reinterpret_cast<std::uintptr_t>(plan.get());
    const bool allBranches = AllBranches();
    auto& slot = slots[((key >> 4u) ^ (key >> 13u) ^ userWords ^ (gpuTables ? 1u : 0u)) % Slots];
    if (slot.plan == plan && slot.userWords == userWords && slot.gpuTables == gpuTables && slot.allBranches == allBranches) {
        refusal = slot.refusal;
        return slot.shape;
    }
    auto graph = GraphFromPlan(*plan, userWords, refusal, gpuTables);
    std::shared_ptr<const Shape> shape;
    if (refusal == nullptr) {
        auto built = std::const_pointer_cast<Shape>(Classify(std::move(graph), refusal));
        if (built != nullptr && !built->graph.tableEvalSources.empty()) built->plan = plan;
        shape = std::move(built);
    }
    slot = {plan, userWords, gpuTables, allBranches, shape, refusal};
    return shape;
}

const char* Ineligible(const ShaderRecompiler::ResourceSnapshot& snapshot) {
    if (!snapshot.srtPoison.empty()) return "poisoned SRT reads";
    if (snapshot.nullRootReads != 0u) return "null SRT roots";
    if (!snapshot.tables.nested.empty()) return "nested image tables";
    if (!snapshot.tables.tables.empty() || !snapshot.tables.ranges.empty()) {
        return "image tables";
    }
    if (snapshot.uniformFill.kind != ShaderRecompiler::UniformFillKind::None) return "uniform fill";
    if (snapshot.userData.size() > MaxUserWords) return "user data past 64 words";
    return nullptr;
}

Reader GuestReader(void* pageCache) {
    return {&readGuestWord, pageCache};
}

std::uint64_t StageKey::Hash() const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : words) hash = mixHash(hash, word);
    return hash ^ (hash >> 29u);
}

std::span<const std::uint32_t> KeyMasks(const ReadList& list) {
    return keyMasksOf(list);
}

void Lookup(const StageKey& key, std::span<const std::uint32_t> userData, Found& found) {
    found.lists.clear();
    found.other = false;
    found.refused = false;
    auto& held = table();
    const auto hash = key.Hash();
    const auto set = static_cast<std::size_t>(hash % Table::Sets);
    {
        std::lock_guard lock(held.stripes[set % Table::Stripes]);
        for (const auto& entry : held.sets[set]) {
            if (entry.list == nullptr || !(entry.key == key)) continue;
            if (entry.list->shape == nullptr) found.refused = true;
            else if (!userWordsMatch(*entry.list, userData)) found.other = true;
            else found.lists.emplace_back(entry.list->used.Load(), entry.list);
        }
    }
    if (found.lists.size() > 1u) std::ranges::sort(found.lists, std::ranges::greater{}, [](const auto& list) { return list.first; });
}

void Touch(const ReadList& list) {
    list.used.Store(table().clock.fetch_add(1, std::memory_order_relaxed) + 1u);
}

void Store(const StageKey& key, std::shared_ptr<const ReadList> list) {
    if (list == nullptr) return;
    auto& held = table();
    const auto hash = key.Hash();
    const auto set = static_cast<std::size_t>(hash % Table::Sets);
    std::lock_guard lock(held.stripes[set % Table::Stripes]);
    auto& ways = held.sets[set];
    Entry* target = nullptr;
    if (list->shape == nullptr) {
        for (auto& entry : ways) {
            if (entry.list != nullptr && entry.key == key && entry.list->shape != nullptr) return;
            if (entry.list != nullptr && entry.key == key && entry.list->shape == nullptr) {
                target = &entry;
                break;
            }
            if (entry.list == nullptr && target == nullptr) target = &entry;
        }
        if (target == nullptr && ways.size() < Ways) {
            ways.emplace_back();
            target = &ways.back();
        }
        if (target == nullptr) return;
    } else {
        for (auto& entry : ways) {
            if (entry.list != nullptr && entry.key == key && (entry.list->shape == nullptr || entry.list->signature == list->signature)) {
                target = &entry;
                break;
            }
        }
    }
    if (target == nullptr) {
        for (auto& entry : ways) {
            if (entry.list == nullptr) {
                target = &entry;
                break;
            }
        }
    }
    if (target == nullptr && ways.size() < Ways && std::ranges::none_of(ways, [&](const Entry& entry) { return stale(entry, held.clock.load(std::memory_order_relaxed)); })) {
        ways.emplace_back();
        target = &ways.back();
    }
    if (target == nullptr) {
        target = &ways[0];
        auto oldest = target->list != nullptr ? target->list->used.Load() : target->used;
        for (auto& entry : ways) {
            const auto entryUsed = entry.list != nullptr ? entry.list->used.Load() : entry.used;
            if (entryUsed < oldest) {
                target = &entry;
                oldest = entryUsed;
            }
        }
    }
    const auto stamp = held.clock.fetch_add(1, std::memory_order_relaxed) + 1u;
    list->used.Store(stamp);
    target->key = key;
    target->list = std::move(list);
    target->used = stamp;
}

void Note(Count count, std::uint64_t amount) {
    census().counts[static_cast<std::size_t>(count)].fetch_add(amount, std::memory_order_relaxed);
}

void NoteIneligible(const char* reason) {
    noteReason(census().ineligible, reason);
}

void NoteCompileRefused(const char* reason) {
    Note(Count::CompileRefused);
    noteReason(census().refused, reason);
}

void NoteRun(std::uint64_t nanoseconds) {
    census().runNanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
    StageCosts::Note(StageCosts::Stage::ReadList, nanoseconds, 1u);
}

Count CountOf(Outcome outcome) {
    switch (outcome) {
        case Outcome::Hit: return Count::Hits;
        case Outcome::KeyChanged: return Count::KeyChanged;
        case Outcome::ImageMoved: return Count::ImageMoved;
        case Outcome::GpuOwned: return Count::GpuOwned;
        case Outcome::Unreadable:
        case Outcome::Unsafe:
        case Outcome::ShortUserData: return Count::Unreadable;
        default: return Count::NoList;
    }
}

std::string CensusLine(std::uint64_t frame) {
    if (CurrentMode() == Mode::Off) return {};
    auto& held = census();
    std::array<std::uint64_t, static_cast<std::size_t>(Count::Total)> spent{};
    std::uint64_t nanoseconds = 0;
    std::string ineligible;
    std::string refused;
    std::uint64_t frames = 0;
    std::uint64_t mismatchesTotal = 0;
    std::uint64_t comparedTotal = 0;
    {
        std::lock_guard lock(held.mutex);
        for (std::size_t index = 0; index < spent.size(); ++index) {
            const auto now = held.counts[index].load(std::memory_order_relaxed);
            spent[index] = now - held.reported[index];
            held.reported[index] = now;
        }
        mismatchesTotal = held.reported[static_cast<std::size_t>(Count::VerifyMismatches)];
        comparedTotal = held.reported[static_cast<std::size_t>(Count::VerifyCompared)];
        const auto runNanoseconds = held.runNanoseconds.load(std::memory_order_relaxed);
        nanoseconds = runNanoseconds - held.reportedNanoseconds;
        held.reportedNanoseconds = runNanoseconds;
        frames = frame > held.reportedFrame ? frame - held.reportedFrame : 0u;
        held.reportedFrame = frame;
        ineligible = topReasons(held.ineligible);
        refused = topReasons(held.refused);
    }
    if (spent[static_cast<std::size_t>(Count::Stages)] == 0u && spent[static_cast<std::size_t>(Count::Compiles)] == 0u) return {};
    const double per = frames == 0u ? 1.0 : static_cast<double>(frames);
    const auto at = [&](Count count) { return static_cast<double>(spent[static_cast<std::size_t>(count)]) / per; };
    const auto stages = spent[static_cast<std::size_t>(Count::Stages)];
    char text[1280];
    std::snprintf(text, sizeof(text), "[recode-read-lists] %s, a frame over %llu frames: stages %.0f, hits %.0f (new addresses %.0f); misses: no list %.0f, key word changed %.0f (guard changed %.0f), image address moved %.0f, GPU-owned read %.0f, unreadable %.0f, allocations moved %.0f, ineligible %.0f; compiles %.0f (guarded %.0f), refused %.0f; list %.2f us a stage, %.2f ms a frame; verify compared %llu, mismatches %llu (since start); ineligible:%s; refused:%s\n",
                  CurrentMode() == Mode::Verify ? "verify" : "on", static_cast<unsigned long long>(frames), at(Count::Stages), at(Count::Hits), at(Count::PatchedHits), at(Count::NoList), at(Count::KeyChanged), at(Count::GuardChanged), at(Count::ImageMoved), at(Count::GpuOwned), at(Count::Unreadable), at(Count::Allocations), at(Count::Ineligible), at(Count::Compiles), at(Count::Guarded), at(Count::CompileRefused),
                  stages == 0u ? 0.0 : static_cast<double>(nanoseconds) / static_cast<double>(stages) / 1000.0, static_cast<double>(nanoseconds) / per / 1.0e6, static_cast<unsigned long long>(comparedTotal), static_cast<unsigned long long>(mismatchesTotal), ineligible.c_str(), refused.c_str());
    return text;
}

}
