#include "prx/libSceAgcDriver/Unified/include/Touches.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <algorithm>
#include <cstdlib>
#include <string_view>

namespace AgcDriver::Unified::Touches {

namespace {

constexpr std::uint64_t StageBytes = 1024;
constexpr std::uint64_t ArrayBytes = 256;
constexpr std::uint64_t KnownBytes = 128;

template <typename T>
void addValues(List& list, const std::vector<T>& values, std::uint64_t most = ArrayBytes) {
    list.Add(reinterpret_cast<std::uintptr_t>(values.data()), values.size() * sizeof(T), most);
}

void prefetchObject(const void* object, std::size_t bytes) {
    if (object == nullptr) return;
    const auto* const begin = static_cast<const std::byte*>(object);
    for (std::size_t offset = 0; offset < bytes; offset += List::Line) CpuCacheProfile::PrefetchRead(begin + offset);
}

template <typename T>
void prefetchFirst(const T* values, std::size_t count) {
    if (count != 0u) prefetchObject(values, count * sizeof(T));
}

void prefetchLists(const DrawPacks::Pack& pack) {
    const auto ready = pack.ready.load(std::memory_order_acquire);
    if (ready == 0u) return;
    const auto& last = pack.draws[ready - 1u];
    prefetchFirst(pack.readBits.data(), ready);
    prefetchFirst(pack.spans.data(), last.spansEnd);
    prefetchFirst(pack.reads.data(), last.readsEnd);
    prefetchFirst(pack.pages.data(), last.pagesEnd);
    prefetchFirst(pack.constants.data(), last.constantsEnd);
}

}

void List::Add(std::uint64_t address, std::uint64_t bytes, std::uint64_t most) {
    if (address == 0u || bytes == 0u) return;
    const auto end = address + std::min(bytes, most);
    for (auto line = address & ~(Line - 1u); line < end && count < Limit; line += Line) {
        if (count != 0u && lines[count - 1u] == line) continue;
        lines[count++] = line;
    }
}

bool Enabled() {
    static const bool enabled = CpuCacheProfile::Current().prefetchDistance != 0u;
    return enabled;
}

void Collect(Resolve::ResolvedDraw& draw) {
    auto& list = draw.touches;
    list.Clear();
    addValues(list, draw.stages, StageBytes);
    addValues(list, draw.readPages.decode);
    addValues(list, draw.readPages.others);
    for (const auto& stage : draw.stages) {
        addValues(list, stage.program.vertexAttributes);
        addValues(list, stage.program.words.pushConstants);
        addValues(list, stage.program.words.bindings);
        for (const auto& [index, words] : stage.program.words.bindings) addValues(list, words);
        addValues(list, stage.knownBuffers);
        addValues(list, stage.slots);
    }
    for (const auto& stage : draw.stages) {
        for (const auto& known : stage.knownBuffers) {
            if (!known.written) list.Add(known.address, known.bytes, KnownBytes);
        }
    }
}

void Prefetch(const Upcoming& upcoming) {
    prefetchObject(upcoming.item, sizeof(Loop::Item));
    prefetchObject(upcoming.draw, sizeof(Resolve::ResolvedDraw));
    if (upcoming.pack != nullptr) prefetchObject(upcoming.pack, static_cast<std::size_t>(reinterpret_cast<const std::byte*>(upcoming.pack->calls.data()) - reinterpret_cast<const std::byte*>(upcoming.pack)));
    if (upcoming.asked != nullptr) prefetchLists(*upcoming.asked);
    if (upcoming.listed == nullptr) return;
    for (const auto line : upcoming.listed->touches.Lines()) CpuCacheProfile::PrefetchRead(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(line)));
}

}
