#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEMIRROR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEMIRROR_HPP

#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableColumns.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUploads.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Tables {

inline constexpr std::size_t MirrorCacheBound = 4096;
inline constexpr std::size_t ShapePredecessorsPerKey = 4;
inline constexpr std::size_t MirrorPruneFloor = 16;
inline constexpr std::size_t TableUseSpans = 64;
inline constexpr std::uint32_t NoSpan = ~0u;

struct Mirror {
    std::uint64_t id = 0;
    std::uint64_t lineage = 0;
    std::uint64_t previous = 0;
    bool samePositions = false;
    std::vector<std::uint32_t> changed;
    std::vector<std::uint32_t> map;
    std::vector<std::shared_ptr<const void>> owners;
    std::uint32_t slotBase = 0;
    SharedList<Heap::DeferredImage> deferred;
    std::shared_ptr<const Mirror> source;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> overrides;
    std::shared_ptr<const std::vector<std::uint32_t>> tail;
    bool keepsTail = false;
    std::shared_ptr<const Upload> upload;
};

struct PreparedTables {
    std::uint64_t key = 0;
    std::uint64_t shape = 0;
    std::vector<std::uint32_t> map;
    std::vector<Heap::SlotRequest> requests;
    std::shared_ptr<const Upload> upload;
    std::uint64_t chain = 0;
    std::weak_ptr<const ShaderRecompiler::ResolvedImageTables> parent;
    std::size_t parentElements = 0;
    std::vector<std::uint32_t> changedElements;
    std::atomic<bool> taken{false};
};

struct MirrorCounts {
    std::uint64_t built = 0;
    std::uint64_t reused = 0;
    std::uint64_t unchanged = 0;
    std::uint64_t elements = 0;
    std::uint64_t kept = 0;
    std::uint64_t inherited = 0;
    std::uint64_t clears = 0;
    std::uint64_t dropped = 0;
    std::uint64_t inPlace = 0;
    std::uint64_t listed = 0;
    std::uint64_t indexed = 0;
};

[[nodiscard]] bool ElementRequests(const ShaderRecompiler::ResolvedImageTables& tables, std::vector<Heap::SlotRequest>& requests, std::string& reason);
[[nodiscard]] std::shared_ptr<PreparedTables> PrepareTables(const ShaderRecompiler::ResolvedImageTables& tables);
struct MapTail {
    std::vector<std::uint32_t> words;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> early;
};

void WriteMap(const Mirror& mirror, std::span<std::byte> out, bool headWritten, std::vector<std::uint32_t>& scratch);
[[nodiscard]] std::string MapDifference(const Mirror& held, const Mirror& wanted);

using MapChange = std::function<void(std::size_t position, std::span<const std::uint32_t> words)>;

void MapDelta(std::span<const std::uint32_t> words, std::span<const std::pair<std::uint32_t, std::uint32_t>> overrides, std::size_t slotBase, std::span<const std::uint32_t> held, MapTail& scratch, const MapChange& changed);
[[nodiscard]] std::vector<std::uint32_t> MirrorMap(std::span<const std::uint32_t> map, std::span<const std::uint32_t> slots);

[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> CoalescedSpans(std::span<const Heap::ImageUse> uses);
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> BoundedSpans(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::size_t limit);
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> Outside(std::pair<std::uint64_t, std::uint64_t> span, std::vector<std::pair<std::uint64_t, std::uint64_t>> holes);

struct PlacedSpan {
    std::uint64_t begin = 0;
    std::uint32_t element = 0;
    std::uint64_t end = 0;

    [[nodiscard]] auto operator<=>(const PlacedSpan&) const = default;
};

class ElementIndex {
public:
    static constexpr std::size_t MovedLimit = 1024;

    [[nodiscard]] std::size_t Size() const { return places.size(); }
    [[nodiscard]] const Heap::Span& Memory(std::size_t position) const { return places[position]; }
    [[nodiscard]] std::size_t Bytes() const;
    void Build(std::span<const Heap::Span> memory);
    void Resize(std::size_t count) { places.Resize(count); }
    void Move(std::size_t position, const Heap::Span& memory);
    void Settle();
    void Follow(const ElementIndex& from, std::vector<std::shared_ptr<const void>>& retired);
    void Changed(const Events::ChangeLog& log, std::uint64_t stamp, std::vector<std::uint32_t>& elements) const;
    void AtAddress(std::uint64_t address, std::vector<std::uint32_t>& elements) const;

    template <typename Visit>
    void In(std::uint64_t begin, std::uint64_t end, Visit&& visit) const {
        const auto take = [&](const PlacedSpan& span) {
            if (span.end > begin && span.begin < end && holds(span)) visit(span.element);
        };
        if (order != nullptr) {
            const auto& [spans, reach] = *order;
            for (auto at = static_cast<std::size_t>(std::ranges::upper_bound(reach, begin) - reach.begin()); at < spans.size() && spans[at].begin < end; ++at) take(spans[at]);
        }
        const auto settled = std::span(moved).first(settledMoved);
        const auto from = begin > longestMoved ? begin - longestMoved : 0u;
        for (auto at = std::ranges::lower_bound(settled, from, {}, &PlacedSpan::begin); at != settled.end() && at->begin < end; ++at) take(*at);
        for (auto at = settledMoved; at < moved.size(); ++at) take(moved[at]);
    }

private:
    struct Order {
        std::vector<PlacedSpan> spans;
        std::vector<std::uint64_t> reach;
    };

    [[nodiscard]] bool holds(const PlacedSpan& span) const {
        if (span.element >= places.size()) return false;
        const auto& memory = places[span.element];
        return memory.address == span.begin && memory.bytes == span.end - span.begin;
    }
    [[nodiscard]] bool ordered(const PlacedSpan& span) const { return order != nullptr && std::ranges::binary_search(order->spans, span); }
    static std::shared_ptr<const Order> arranged(std::vector<PlacedSpan>&& spans);

    std::shared_ptr<const Order> order;
    SharedColumn<Heap::Span> places;
    std::vector<PlacedSpan> moved;
    std::size_t settledMoved = 0;
    std::uint64_t longestMoved = 0;
};

class TableMirror {
public:
    TableMirror(Heap::Refill& refill, const Events::ChangeLog& shared, const Events::ChangeLog& images) : refill(refill), shared(shared), images(images) {}
    void SetDeferredStable(bool stable) { deferredStable = stable; }

    [[nodiscard]] std::shared_ptr<const Mirror> Build(const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, std::string& reason, std::vector<Heap::ImageUse>* uses = nullptr, PreparedTables* prepared = nullptr);
    [[nodiscard]] bool Stays(const ShaderRecompiler::ResolvedImageTables& tables) const;
    [[nodiscard]] MirrorCounts Counts() const { return counts; }
    [[nodiscard]] std::size_t Size() const { return cache.size(); }
    [[nodiscard]] std::size_t Expired() const;
    [[nodiscard]] std::size_t Named() const {
        std::size_t count = predecessors.size();
        for (const auto& [shape, list] : shapePredecessors) count += list.size();
        return count;
    }

private:
    struct Cached {
        std::weak_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
        std::vector<Heap::SlotRequest> requests;
        std::vector<std::uint32_t> slots;
        std::vector<Heap::Span> memory;
        std::vector<std::shared_ptr<const void>> owners;
        std::vector<bool> placeholders;
        std::vector<bool> deferred;
        std::shared_ptr<const Mirror> mirror;
        std::uint64_t sharedStamp = 0;
        std::uint64_t imagesStamp = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
        std::vector<std::uint32_t> regions;
        std::vector<std::uint32_t> spanStarts;
        std::vector<std::uint32_t> spanElements;
        std::vector<std::uint32_t> regionStarts;
        std::vector<std::uint32_t> regionSpans;
        std::vector<std::uint32_t> pending;
        std::vector<Heap::ImageUse> uses;
        std::uint64_t chain = 0;
        std::uint32_t looseVersions = 0;
        bool opensLineage = false;
        bool complete = false;
    };

    struct SpanScan {
        std::uint64_t sharedStamp = 0;
        std::uint64_t imagesStamp = 0;
        std::vector<std::uint32_t> spans;
    };

    [[nodiscard]] SpanScan scanSpans(const Cached& cached) const;
    [[nodiscard]] bool regionsQuiet(const Cached& cached) const;
    [[nodiscard]] bool unchanged(const Cached& cached) const;
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> changedSpans(const Cached& cached) const;
    [[nodiscard]] bool fill(const Cached* base, Cached& out, std::string& reason);
    void index(Cached& out);
    [[nodiscard]] bool followUses(Cached& entry, std::span<const std::uint32_t> moved);
    [[nodiscard]] std::unordered_map<const void*, Cached>::iterator listedParent(const PreparedTables* prepared, const ShaderRecompiler::ResolvedImageTables& tables, std::vector<std::uint32_t>& differing);
    [[nodiscard]] bool refillInPlace(Cached& entry, const SpanScan& scan, std::string& reason, bool& slotsChanged, std::span<const std::uint32_t> differing = {});
    [[nodiscard]] std::shared_ptr<Mirror> makeMirror(const Cached& entry, std::span<const std::uint32_t> map, const Mirror* previous, PreparedTables* prepared, const std::vector<std::uint32_t>* touched = nullptr);
    void placeElements(const Cached& entry, const Mirror* previous, Mirror& mirror, const std::vector<std::uint32_t>* touched);
    [[nodiscard]] static bool keepsTail(const Cached& entry, const Mirror& previous, std::span<const std::uint32_t> touched);
    void placeByContent(const Cached& entry, std::span<const Heap::DeferredImage> old, std::vector<Heap::DeferredImage>& placed);
    void placeTouched(const Cached& entry, std::vector<Heap::DeferredImage>& placed, std::vector<std::uint32_t>& changed, std::span<const std::uint32_t> touched);
    [[nodiscard]] std::shared_ptr<const Mirror> publish(Cached& entry, const ShaderRecompiler::ResolvedImageTables& tables, bool slotsChanged, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared = nullptr, const std::vector<std::uint32_t>* touched = nullptr);
    [[nodiscard]] bool inherit(const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& tables, std::uint64_t key, std::uint64_t shape, std::string& reason, std::shared_ptr<const Mirror>& out, std::vector<Heap::ImageUse>* uses, PreparedTables* prepared);
    void recordShapePredecessor(std::uint64_t shape, const void* tables, const void* replaced = nullptr);
    void prune();

    Heap::Refill& refill;
    const Events::ChangeLog& shared;
    const Events::ChangeLog& images;
    std::unordered_map<const void*, Cached> cache;
    std::unordered_map<std::uint64_t, const void*> predecessors;
    std::unordered_map<std::uint64_t, std::vector<const void*>> shapePredecessors;
    std::vector<std::uint32_t> requestHashScratch;
    std::vector<std::uint32_t> matchScratch;
    std::vector<std::uint32_t> candidateMatchScratch;
    std::vector<std::uint32_t> elementAtScratch;
    std::vector<std::uint32_t> positionOfScratch;
    std::vector<std::uint32_t> missingScratch;
    std::vector<std::uint32_t> holeScratch;
    std::vector<std::uint32_t> touchedScratch;
    std::vector<std::uint32_t> movedScratch;
    std::vector<std::uint8_t> markScratch;
    std::vector<std::uint32_t> leftoverScratch;
    std::vector<std::uint32_t> chainScratch;
    bool deferredStable = false;
    std::uint64_t nextId = 1;
    std::size_t pruneAt = MirrorPruneFloor;
    MirrorCounts counts;
};

}

#endif
