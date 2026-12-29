#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

constexpr std::uint32_t Image1DShape = 0u;
constexpr std::uint32_t Image1DArrayShape = 1u;
constexpr std::uint32_t Image2DShape = 2u;
constexpr std::uint32_t Image2DArrayShape = 3u;

constexpr std::uint32_t Image3DShape = 6u;

bool recordStorageShape(std::uint32_t shape) {
    return shape == Image1DShape || shape == Image1DArrayShape || shape == Image2DShape || shape == Image2DArrayShape || shape == Image3DShape;
}

bool recordStorageAtomics(const Heap::SlotRequest& request) {
    namespace Flag = Heap::RequestFlag;
    if ((request.flags & Flag::Atomic64) == 0u) return true;
    constexpr auto wide2D = Heap::LastSampledKind + 1u + 3u * StorageShapes + Image2DShape;
    if (request.resource == Heap::NoSlot || request.kind != wide2D ||
        request.flags != (Flag::Storage | Flag::Written | Flag::Atomic64)) return false;
    const auto decoded = Graphics::TryDecodeTextureResource(request.words);
    return !decoded.rejection && Images::Atomic64Resource(decoded.resource);
}

Images::StorageShape storageShapeOf(std::uint32_t shape) {
    if (shape == Image1DShape) return Images::StorageShape::Line;
    if (shape == Image1DArrayShape) return Images::StorageShape::LineArray;
    return shape == Image3DShape ? Images::StorageShape::Volume : shape == Image2DArrayShape ? Images::StorageShape::Array : Images::StorageShape::Flat;
}

inline SurfaceAccess Resolver::TrySurfaces() {
    std::unique_lock hold(attachmentMutex, std::try_to_lock);
    if (!hold) return {};
    return {std::move(hold), SurfaceTableOf(), attached};
}

inline std::optional<Heap::Span> Resolver::decodedSpanCached(const std::array<std::uint32_t, 8>& words) {
    static FastTls<std::array<DecodedSpanEntry, 512>> cacheTls;
    auto& cache = cacheTls.Get();
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (const auto w : words) h = (h ^ w) * 0x100000001b3ull;
    auto& entry = cache[(h ^ (h >> 32u)) & (cache.size() - 1u)];
    if (entry.valid && entry.words == words) return entry.span;
    try {
        const auto resource = Graphics::DecodeTextureResource(words);
        const Heap::Span span{resource.baseAddress, Graphics::SurfaceGuestBytes(resource)};
        entry = {words, span, true};
        return span;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

inline std::optional<Heap::Span> Resolver::storageWrittenRead(const Heap::SlotRequest& request) {
    if ((request.flags & Heap::RequestFlag::Storage) != 0u) return std::nullopt;
    if (surfaces != nullptr) return decodedSpanCached(request.words);
    if (storageWrittenVersion.load(std::memory_order_acquire) == 0u) return std::nullopt;
    const auto span = decodedSpanCached(request.words);
    if (!span.has_value() || span->bytes == 0u) return std::nullopt;
    const auto begin = span->address;
    const auto end = begin + span->bytes;
    std::shared_lock lock(storageWrittenMutex);
    auto it = storageWritten.upper_bound(begin);
    if (it != storageWritten.begin() && std::prev(it)->second > begin) return span;
    if (it != storageWritten.end() && it->first < end) return span;
    return std::nullopt;
}

inline std::shared_ptr<Images::Surface> Resolver::BindDeferredRecord(const Heap::SlotRequest& request, std::uint32_t& slot) {
    if (table == nullptr || (request.flags & Heap::RequestFlag::Atomic64) != 0u) return nullptr;
    auto record = storageRecordFor(request);
    if (record == nullptr) return nullptr;
    return BindRecordSlot(request, std::move(record), slot);
}

inline bool Resolver::StorageRecordShape(const Heap::SlotRequest& request) {
    if (!recordStorageAtomics(request)) return false;
    return recordStorageShape((request.kind - Heap::LastSampledKind - 1u) % StorageShapes);
}

inline std::shared_ptr<Images::Surface> Resolver::BindRecordSlot(const Heap::SlotRequest& request, std::shared_ptr<Images::Surface> record, std::uint32_t& slot, std::uint32_t layer, std::uint32_t reserveSlots, bool* heapFull) {
    if (heapFull != nullptr) *heapFull = false;
    if (table == nullptr || record == nullptr) return nullptr;
    auto* vulkan = dynamic_cast<Images::VulkanSurface*>(record->device.get());
    if (vulkan == nullptr) return noteRecordRefusal("storage surface without a Vulkan image");
    std::string why;
    try {
        const auto shape = (request.kind - Heap::LastSampledKind - 1u) % StorageShapes;
        const auto resource = Graphics::DecodeTextureResource(request.words);
        const auto mip = std::min(request.flags >> Heap::RequestFlag::MipShift, std::max(resource.mipCount, 1u) - 1u);
        const bool wide = (request.flags & Heap::RequestFlag::Atomic64) != 0u;
        if (wide && (!StorageRecordShape(request) || layer != 0u || record->retired || !record->seeded || record->state != Images::State::Ready)) return noteRecordRefusal("unprepared 64-bit atomic storage");
        const auto view = vulkan->ShapedStorageView(mip, storageShapeOf(shape), (request.flags & Heap::RequestFlag::UintView) != 0u, (request.flags & Heap::RequestFlag::Atomic) != 0u, why, layer + resource.baseArray, resource.format, wide);
        if (view == VK_NULL_HANDLE) return noteRecordRefusal(why);
        auto slotOwner = record->StorageSlotOwner();
        if (slotOwner == nullptr) return noteRecordRefusal("retired storage surface");
        slot = table->ImageSlot(request.kind, {reinterpret_cast<std::uint64_t>(view), static_cast<std::uint32_t>(VK_IMAGE_LAYOUT_GENERAL), std::move(slotOwner), record->device}, reserveSlots);
        if (slot == Heap::NoSlot) {
            if (heapFull != nullptr) {
                *heapFull = true;
                return nullptr;
            }
            return noteRecordRefusal("image heap full");
        }
    } catch (const std::exception& error) {
        return noteRecordRefusal(std::string("storage record: ") + error.what());
    }
    std::lock_guard lock(recordMutex);
    storageRecords++;
    return record;
}

inline bool Resolver::StorageHeapPressure() const noexcept {
    const auto* current = publishedTable.load(std::memory_order_acquire);
    return current != nullptr && current->StoragePressure();
}

inline bool Resolver::SampledHeapPressure() const noexcept {
    const auto* current = publishedTable.load(std::memory_order_acquire);
    return current != nullptr && current->SampledPressure();
}

inline std::size_t Resolver::SweepStorageHeap() {
    auto* current = publishedTable.load(std::memory_order_acquire);
    return current != nullptr ? current->SweepStorage() : 0u;
}

inline bool Resolver::BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner) {
    if (table == nullptr || view == 0u || owner == nullptr) return false;
    slot = table->ImageSlot(request.kind, {view, layout, std::move(owner), std::move(viewOwner)});
    return slot != Heap::NoSlot;
}

inline bool Resolver::BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
    if (table == nullptr) return false;
    const auto resolved = image(request);
    if (!resolved.has_value() || resolved->deferred || resolved->image.owner == nullptr) return false;
    slot = table->ImageSlot(request.kind, resolved->image);
    owner = resolved->image.owner;
    return slot != Heap::NoSlot;
}

inline bool Resolver::BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
    if (table == nullptr) return false;
    const auto resolved = sampler(request);
    if (!resolved.has_value() || resolved->keep == nullptr) return false;
    slot = table->SamplerSlot(resolved->sampler, resolved->keep);
    owner = resolved->keep;
    return slot != Heap::NoSlot;
}

inline std::shared_ptr<Images::Surface> Resolver::storageRecordFor(const Heap::SlotRequest& request) {
    if (surfaces == nullptr) return nullptr;
    if (!recordStorageAtomics(request)) return noteStaticRecordRefusal(StaticRefusalAtomic, "atomic storage");
    if (!recordStorageShape((request.kind - Heap::LastSampledKind - 1u) % StorageShapes)) return noteStaticRecordRefusal(StaticRefusalShape, "storage shape");
    std::string why;
    const auto key = Images::KeyOf(request.words, why);
    if (!key.has_value()) return noteRecordRefusal("storage key: " + why);
    if ((request.flags & Heap::RequestFlag::Atomic64) != 0u && !surfaces->Holds(key->surface.address, key->surface.bytes)) return nullptr;
    const auto found = surfaces->Find(key->surface, request.words, why);
    if (!found.has_value()) return noteRecordRefusal("storage surface: " + why);
    if (found->surface == nullptr) return noteStaticRecordRefusal(StaticRefusalOtherOwner, "storage written by another owner");
    return found->surface;
}

inline std::shared_ptr<Images::Surface> Resolver::noteStaticRecordRefusal(std::size_t slot, const char* why) {
    if (staticRefusalCounts[slot].fetch_add(1, std::memory_order_relaxed) == 0u) {
        std::fprintf(stderr, "[recode-resolve] first storage record refusal: %s\n", why);
    }
    return nullptr;
}

inline std::shared_ptr<Images::Surface> Resolver::noteRecordRefusal(const std::string& why) {
    std::lock_guard lock(recordMutex);
    storageRecordRefusals++;
    if (recordRefusalReasons.size() < 24u || recordRefusalReasons.contains(why)) {
        if (recordRefusalReasons[why]++ == 0u) std::fprintf(stderr, "[recode-resolve] first storage record refusal: %s\n", why.c_str());
    }
    return nullptr;
}

}

}
