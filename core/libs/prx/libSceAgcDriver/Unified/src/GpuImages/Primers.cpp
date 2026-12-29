#include "prx/libSceAgcDriver/Unified/src/GpuImages/Shared.hpp"

namespace AgcDriver::Unified::GpuImages {

FormTotals FormCounts() {
    const auto& tally = formTally();
    FormTotals totals;
    totals.sets = tally.sets.load(std::memory_order_relaxed);
    totals.memoHits = tally.memoHits.load(std::memory_order_relaxed);
    totals.tables = tally.tables.load(std::memory_order_relaxed);
    totals.keys = tally.keys.load(std::memory_order_relaxed);
    for (std::size_t reason = 0; reason < TableSkips; ++reason) totals.skipped[reason] = tally.skipped[reason].load(std::memory_order_relaxed);
    return totals;
}

std::size_t Primer::WordsHash::operator()(const std::array<std::uint32_t, 8>& words) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : words) hash = (hash ^ word) * 0x100000001b3ull;
    return static_cast<std::size_t>(hash);
}

void Primer::Note(const std::array<std::uint32_t, 8>& words) {
    if (Heap::NullImageWords(words)) return;
    struct CacheSlot {
        const Primer* owner = nullptr;
        std::array<std::uint32_t, 8> words{};
    };
    static FastTls<std::array<CacheSlot, 256>> cacheTls;
    auto& cache = cacheTls.Get();
    const auto slot = static_cast<std::size_t>(((words[0] ^ words[1] ^ words[2] ^ words[3] ^ words[4] ^ words[5] ^ words[6] ^ words[7]) * 0x9e3779b1u) >> 24u) & 255u;
    auto& cached = cache[slot];
    if (cached.owner == this && cached.words == words) return;
    cached.owner = this;
    cached.words = words;
    std::array<std::uint32_t, 8> masked{};
    for (std::uint32_t word = 0; word < masked.size(); ++word) masked[word] = Bindless::MaskedDescriptorWord(word, words[word]);
    std::lock_guard lock(mutex);
    if (!seen.insert(masked).second) return;
    log.push_back(masked);
    while (log.size() > bound) {
        seen.erase(log.front());
        log.pop_front();
        ++first;
    }
    endCount.store(first + log.size(), std::memory_order_release);
}

std::uint64_t Primer::End() const {
    return endCount.load(std::memory_order_acquire);
}

std::uint64_t Primer::Begin() const {
    std::lock_guard lock(mutex);
    return first;
}

std::vector<std::array<std::uint32_t, 8>> Primer::Since(std::uint64_t from, std::size_t limit, std::uint64_t& next) const {
    std::lock_guard lock(mutex);
    std::vector<std::array<std::uint32_t, 8>> out;
    auto at = std::max(from, first);
    const auto end = first + log.size();
    while (at < end && out.size() < limit) out.push_back(log[static_cast<std::size_t>(at++ - first)]);
    next = at;
    return out;
}

Primer& SharedPrimer() {
    static Primer primer;
    return primer;
}

void NoteDescriptor(const std::array<std::uint32_t, 8>& words) {
    if (!Current().enabled) return;
    SharedPrimer().Note(words);
}

}
