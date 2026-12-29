#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

MetadataClears::MetadataClears(const Graphics::Context& context) : context(context), detiler(std::make_unique<Graphics::TextureDetiler>(context)) {
    poolCache = std::make_shared<PoolCache>();
    poolCache->device = context.device;
    poolCache->destroyPool = context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
    poolCache->resetPool = context.Function<PFN_vkResetDescriptorPool>("vkResetDescriptorPool");
    optPoolCache = std::make_shared<PoolCache>();
    optPoolCache->device = context.device;
    optPoolCache->destroyPool = poolCache->destroyPool;
    optPoolCache->resetPool = poolCache->resetPool;
}

MetadataClears::~MetadataClears() {
    if (poolCache != nullptr) poolCache->Close();
    if (optPoolCache != nullptr) optPoolCache->Close();
    resultRing.reset();
    const auto destroyPipeline = context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline");
    const auto destroyRenderPass = context.Function<PFN_vkDestroyRenderPass>("vkDestroyRenderPass");
    const auto destroyShaderModule = context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule");
    const auto destroyPipelineLayout = context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout");
    const auto destroySetLayout = context.Function<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout");
    for (auto& [format, pass] : optimalPasses) {
        if (pass.dcc != VK_NULL_HANDLE) destroyPipeline(context.device, pass.dcc, nullptr);
        if (pass.cmask != VK_NULL_HANDLE) destroyPipeline(context.device, pass.cmask, nullptr);
        if (pass.renderPass != VK_NULL_HANDLE) destroyRenderPass(context.device, pass.renderPass, nullptr);
    }
    if (dccScanPipeline != VK_NULL_HANDLE) destroyPipeline(context.device, dccScanPipeline, nullptr);
    if (dccOptVert != VK_NULL_HANDLE) destroyShaderModule(context.device, dccOptVert, nullptr);
    for (auto& mod : dccOptFrags) {
        if (mod != VK_NULL_HANDLE) destroyShaderModule(context.device, mod, nullptr);
    }
    if (cmaskOptVert != VK_NULL_HANDLE) destroyShaderModule(context.device, cmaskOptVert, nullptr);
    for (auto& mod : cmaskOptFrags) {
        if (mod != VK_NULL_HANDLE) destroyShaderModule(context.device, mod, nullptr);
    }
    if (dccScanLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, dccScanLayout, nullptr);
    if (dccOptClearLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, dccOptClearLayout, nullptr);
    if (cmaskOptClearLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, cmaskOptClearLayout, nullptr);
    if (dccOptSetLayout != VK_NULL_HANDLE) destroySetLayout(context.device, dccOptSetLayout, nullptr);
    if (cmaskOptSetLayout != VK_NULL_HANDLE) destroySetLayout(context.device, cmaskOptSetLayout, nullptr);
    if (pipeline != VK_NULL_HANDLE) destroyPipeline(context.device, pipeline, nullptr);
    if (volumePipeline != VK_NULL_HANDLE) destroyPipeline(context.device, volumePipeline, nullptr);
    if (pipelineLayout != VK_NULL_HANDLE) destroyPipelineLayout(context.device, pipelineLayout, nullptr);
    if (setLayout != VK_NULL_HANDLE) destroySetLayout(context.device, setLayout, nullptr);
}

void MetadataClears::Forget(std::uint64_t target) {
    std::lock_guard lock(mutex);
    forgetLocked(target);
}

void MetadataClears::forgetLocked(std::uint64_t address) {
    const auto found = targets.find(address);
    if (found == targets.end()) return;
    dropPlaceLocked(address);
    auto& target = found->second;
    carryPendingLocked(target);
    bool erased = false;
    if (target.dcc != 0u) {
        if (eraseSpanLocked(target.dcc, address * 2u)) erased = true;
    }
    if (target.cmask != 0u) {
        if (eraseSpanLocked(target.cmask, address * 2u + 1u)) erased = true;
    }
    setPending(address, target, false, false);
    targets.erase(found);
    if (erased) noteSpanErasedLocked();
}

bool MetadataClears::detachOthersLocked(std::uint64_t owner, std::uint64_t begin, std::uint64_t bytes) {
    if (begin == 0u || bytes == 0u) return false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> stale;
    for (const auto& span : spansNearLocked(begin, begin + bytes)) {
        if (span.end > begin && span.owner / 2u != owner) stale.emplace_back(span.begin, span.owner);
    }
    for (const auto& key : stale) {
        eraseSpanLocked(key.first, key.second);
        const auto found = targets.find(key.second / 2u);
        if (found == targets.end()) continue;
        dropPlaceLocked(found->first);
        auto& other = found->second;
        carryPendingLocked(other);
        if ((key.second & 1u) != 0u) {
            other.cmask = 0u;
            other.cmaskBytes = 0u;
            setPending(found->first, other, other.dccPending, false);
        } else {
            other.dcc = 0u;
            other.dccKeys = 0u;
            setPending(found->first, other, false, other.cmaskPending);
        }
    }
    return !stale.empty();
}

void MetadataClears::NoteTarget(const Graphics::ColorTarget& color) {
    if (color.dccAddress == 0u && (color.cmaskAddress == 0u || !color.cmaskFastClear)) {
        Forget(color.address);
        return;
    }
    const auto dccKeys = color.dccAddress != 0u ? Graphics::DccKeyBytes(color.bytes) : 0u;
    const auto cmask = color.cmaskFastClear ? color.cmaskAddress : 0u;
    const auto cmaskBytes = color.cmaskFastClear ? color.cmaskBytes : 0u;
    std::lock_guard lock(mutex);
    if (const auto existing = targets.find(color.address); existing != targets.end()) {
        auto& current = existing->second;
        if (current.bytes == color.bytes && current.dcc == color.dccAddress && current.dccKeys == dccKeys && current.cmask == cmask && current.cmaskBytes == cmaskBytes) {
            current.format = color.format;
            current.elementBytes = color.elementBytes;
            current.alphaOnMsb = color.dccAlphaOnMsb;
            current.clearWords = color.clearWords;
            return;
        }
    }
    dropPlaceLocked(color.address);
    bool erasedSpan = false;
    if (detachOthersLocked(color.address, color.dccAddress, dccKeys)) erasedSpan = true;
    if (color.cmaskFastClear && detachOthersLocked(color.address, color.cmaskAddress, cmaskBytes)) erasedSpan = true;
    auto& target = targets[color.address];
    carryPendingLocked(target);
    if (target.dcc != 0u) {
        if (eraseSpanLocked(target.dcc, color.address * 2u)) erasedSpan = true;
    }
    if (target.cmask != 0u) {
        if (eraseSpanLocked(target.cmask, color.address * 2u + 1u)) erasedSpan = true;
    }
    if (target.bytes != color.bytes || target.dcc != color.dccAddress) setPending(color.address, target, false, target.cmaskPending);
    if (target.bytes != color.bytes || target.cmask != cmask) setPending(color.address, target, target.dccPending, false);
    target.bytes = color.bytes;
    target.dcc = color.dccAddress;
    target.dccKeys = dccKeys;
    target.cmask = cmask;
    target.cmaskBytes = cmaskBytes;
    target.format = color.format;
    target.elementBytes = color.elementBytes;
    target.alphaOnMsb = color.dccAlphaOnMsb;
    target.clearWords = color.clearWords;
    static_cast<void>(consumeEarlyLocked(color.address, target));
    if (target.dcc != 0u) putSpanLocked(target.dcc, target.dccKeys, color.address * 2u, target);
    if (target.cmask != 0u) putSpanLocked(target.cmask, target.cmaskBytes, color.address * 2u + 1u, target);
    publishSpansLocked(target, erasedSpan);
}

bool MetadataClears::consumeEarlyLocked(std::uint64_t address, Target& target) {
    if (earlyWrites.empty()) return false;
    const auto covers = [](const auto& write, std::uint64_t begin, std::uint64_t bytes) { return begin != 0u && bytes != 0u && write.first < begin + bytes && begin < write.second; };
    const auto covered = [&](std::uint64_t begin, std::uint64_t bytes) { return std::ranges::any_of(earlyWrites, [&](const auto& write) { return covers(write, begin, bytes); }); };
    bool claimed = false;
    if (!target.dccPending && covered(target.dcc, target.dccKeys)) {
        setPending(address, target, true, target.cmaskPending);
        counts.pendingDcc++;
        counts.earlyWrites++;
        claimed = true;
    }
    if (!target.cmaskPending && covered(target.cmask, target.cmaskBytes)) {
        setPending(address, target, target.dccPending, true);
        counts.pendingCmask++;
        counts.earlyWrites++;
        claimed = true;
    }
    const auto erased = std::erase_if(earlyWrites, [&](const auto& write) {
        if (!covers(write, target.dcc, target.dccKeys) && !covers(write, target.cmask, target.cmaskBytes)) return false;
        addPendingWrite(target, write.first, write.second);
        return true;
    });
    if (erased != 0u) publishLastEarlyLocked(0u, 0u);
    earlyNext = std::min(earlyNext, earlyWrites.size());
    return claimed;
}

void MetadataClears::publishSpansLocked(const Target& target, bool erasedSpan) {
    if (erasedSpan && (spans.empty() || ++spanFilterStaleCount >= 64u)) {
        rebuildSpanFilterLocked();
        return;
    }
    if (target.dcc != 0u && target.dccKeys != 0u) addSpanToFilterLocked(target.dcc, target.dcc + target.dccKeys);
    if (target.cmask != 0u && target.cmaskBytes != 0u) addSpanToFilterLocked(target.cmask, target.cmask + target.cmaskBytes);
}

bool MetadataClears::PlaceIsSettled(std::uint64_t address, std::uint64_t bytes, std::uint64_t metadata) const noexcept {
    if (metadata == 0u) return true;
    const auto tag = placeTag(address, bytes, metadata);
    const auto held = knownPlaces[placeSlot(address)].load(std::memory_order_acquire);
    return held == tag || held == waitingTag(tag, earlyWriteSerial.load(std::memory_order_acquire));
}

bool MetadataClears::NotePlace(std::uint64_t address, std::uint64_t bytes, std::uint64_t metadata, const MetadataShape& shape) {
    if (PlaceIsSettled(address, bytes, metadata)) return false;
    const auto slot = placeSlot(address);
    const auto tag = placeTag(address, bytes, metadata);
    std::lock_guard lock(mutex);
    auto found = targets.find(address);
    if (found == targets.end()) {
        const auto keys = Graphics::DccKeyBytes(bytes);
        const bool cleared = shape.format != VK_FORMAT_UNDEFINED && std::ranges::any_of(earlyWrites, [&](const auto& write) { return write.first < metadata + keys && metadata < write.second; });
        if (!cleared) {
            knownPlaces[slot].store(waitingTag(tag, earlyWriteSerial.load(std::memory_order_relaxed)), std::memory_order_release);
            return false;
        }
        found = targets.try_emplace(address).first;
        found->second.bytes = bytes;
        found->second.format = shape.format;
        found->second.elementBytes = shape.elementBytes;
        found->second.alphaOnMsb = shape.alphaOnMsb;
        counts.foundPlaces++;
    }
    if (found == targets.end() || found->second.bytes != bytes || found->second.cmask != 0u || found->second.dcc == metadata) {
        knownPlaces[slot].store(tag, std::memory_order_release);
        return false;
    }
    auto& target = found->second;
    const auto keys = Graphics::DccKeyBytes(bytes);
    bool erasedSpan = detachOthersLocked(address, metadata, keys);
    carryPendingLocked(target);
    if (target.dcc != 0u && eraseSpanLocked(target.dcc, address * 2u)) erasedSpan = true;
    setPending(address, target, false, false);
    target.dcc = metadata;
    target.dccKeys = keys;
    const bool claimed = consumeEarlyLocked(address, target);
    putSpanLocked(target.dcc, target.dccKeys, address * 2u, target);
    publishSpansLocked(target, erasedSpan);
    counts.movedPlaces++;
    if (claimed) counts.movedPlaceClears++;
    knownPlaces[slot].store(tag, std::memory_order_release);
    return claimed;
}

void MetadataClears::publishLastEarlyLocked(std::uint64_t begin, std::uint64_t end) noexcept {
    const auto seq = lastEarlySeq.load(std::memory_order_relaxed);
    lastEarlySeq.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    lastEarlyBegin.store(begin, std::memory_order_relaxed);
    lastEarlyEnd.store(end, std::memory_order_relaxed);
    lastEarlySeq.store(seq + 2u, std::memory_order_release);
}

bool MetadataClears::matchesLastEarlyFast(std::uint64_t begin, std::uint64_t end) const noexcept {
    const auto seq = lastEarlySeq.load(std::memory_order_acquire);
    if ((seq & 1u) != 0u || seq == 0u) return false;
    const auto cachedBegin = lastEarlyBegin.load(std::memory_order_relaxed);
    const auto cachedEnd = lastEarlyEnd.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    return lastEarlySeq.load(std::memory_order_relaxed) == seq && cachedEnd != 0u && cachedBegin == begin && cachedEnd == end;
}

void MetadataClears::addSpanToFilterLocked(std::uint64_t begin, std::uint64_t end) {
    if (end <= begin) return;
    const auto firstPage = begin >> 16u;
    const auto lastPage = (end - 1u) >> 16u;
    if (lastPage - firstPage >= 4096u) {
        for (auto& word : spanBloom) word.store(~std::uint64_t{0}, std::memory_order_release);
    } else {
        for (auto p = firstPage; p <= lastPage; ++p) {
            const auto bit1 = spanBloomBit1(p);
            auto& word1 = spanBloom[bit1 >> 6u];
            word1.store(word1.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit1 & 63u)), std::memory_order_release);
            const auto bit2 = spanBloomBit2(p);
            auto& word2 = spanBloom[bit2 >> 6u];
            word2.store(word2.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit2 & 63u)), std::memory_order_release);
        }
    }
    const auto firstRegion = begin >> 21u;
    const auto lastRegion = (end - 1u) >> 21u;
    if (lastRegion - firstRegion >= 4096u) {
        for (auto& word : regionBloom) word.store(~std::uint64_t{0}, std::memory_order_release);
    } else {
        for (auto r = firstRegion; r <= lastRegion; ++r) {
            const auto bit1 = regionBloomBit1(r);
            auto& word1 = regionBloom[bit1 >> 6u];
            word1.store(word1.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit1 & 63u)), std::memory_order_release);
            const auto bit2 = regionBloomBit2(r);
            auto& word2 = regionBloom[bit2 >> 6u];
            word2.store(word2.load(std::memory_order_relaxed) | (std::uint64_t{1} << (bit2 & 63u)), std::memory_order_release);
        }
    }
    const auto curLo = spanMin.load(std::memory_order_relaxed);
    if (begin < curLo) spanMin.store(begin, std::memory_order_release);
    const auto curHi = spanMax.load(std::memory_order_relaxed);
    if (end > curHi) spanMax.store(end, std::memory_order_release);
}

std::vector<MetadataClears::Span>::iterator MetadataClears::spanAtLocked(std::uint64_t begin, std::uint64_t owner) {
    return std::ranges::partition_point(spans, [&](const Span& span) { return span.begin != begin ? span.begin < begin : span.owner < owner; });
}

std::span<MetadataClears::Span> MetadataClears::spansNearLocked(std::uint64_t begin, std::uint64_t end) {
    const auto past = std::ranges::partition_point(spans, [&](const Span& span) { return span.begin < end; });
    auto first = past;
    while (first != spans.begin() && std::prev(first)->reach > begin) --first;
    return {first, past};
}

void MetadataClears::refreshReachLocked(std::size_t changed) {
    auto reach = changed != 0u ? spans[changed - 1u].reach : std::uint64_t{0};
    for (auto index = changed; index < spans.size(); ++index) {
        reach = std::max(reach, spans[index].end);
        if (spans[index].reach == reach) return;
        spans[index].reach = reach;
    }
}

bool MetadataClears::eraseSpanLocked(std::uint64_t begin, std::uint64_t owner) {
    const auto found = spanAtLocked(begin, owner);
    if (found == spans.end() || found->begin != begin || found->owner != owner) return false;
    const auto index = static_cast<std::size_t>(found - spans.begin());
    spans.erase(found);
    refreshReachLocked(index);
    return true;
}

void MetadataClears::putSpanLocked(std::uint64_t begin, std::uint64_t bytes, std::uint64_t owner, Target& target) {
    static_cast<void>(eraseSpanLocked(begin, owner));
    const auto added = spans.insert(spanAtLocked(begin, owner), Span{begin, begin + bytes, 0u, owner, &target});
    refreshReachLocked(static_cast<std::size_t>(added - spans.begin()));
}

void MetadataClears::noteSpanErasedLocked() {
    if (spans.empty()) {
        for (auto& word : spanBloom) word.store(0u, std::memory_order_release);
        for (auto& word : regionBloom) word.store(0u, std::memory_order_release);
        spanMin.store(~std::uint64_t{0}, std::memory_order_release);
        spanMax.store(0u, std::memory_order_release);
        spanFilterStaleCount = 0u;
        return;
    }
    if (++spanFilterStaleCount >= 64u) rebuildSpanFilterLocked();
}

void MetadataClears::rebuildSpanFilterLocked() {
    spanFilterStaleCount = 0u;
    std::uint64_t lo = ~std::uint64_t{0};
    std::uint64_t hi = 0u;
    std::array<std::uint64_t, SpanBloomWords> bloom{};
    std::array<std::uint64_t, SpanBloomWords> regBloom{};
    for (const auto& span : spans) {
        const auto spanEnd = span.end;
        lo = std::min(lo, span.begin);
        hi = std::max(hi, spanEnd);
        const auto firstPage = span.begin >> 16u;
        const auto lastPage = (spanEnd - 1u) >> 16u;
        if (lastPage - firstPage >= 4096u) {
            bloom.fill(~std::uint64_t{0});
        } else {
            for (auto p = firstPage; p <= lastPage; ++p) {
                const auto bit1 = spanBloomBit1(p);
                bloom[bit1 >> 6u] |= std::uint64_t{1} << (bit1 & 63u);
                const auto bit2 = spanBloomBit2(p);
                bloom[bit2 >> 6u] |= std::uint64_t{1} << (bit2 & 63u);
            }
        }
        const auto firstRegion = span.begin >> 21u;
        const auto lastRegion = (spanEnd - 1u) >> 21u;
        if (lastRegion - firstRegion >= 4096u) {
            regBloom.fill(~std::uint64_t{0});
        } else {
            for (auto r = firstRegion; r <= lastRegion; ++r) {
                const auto bit1 = regionBloomBit1(r);
                regBloom[bit1 >> 6u] |= std::uint64_t{1} << (bit1 & 63u);
                const auto bit2 = regionBloomBit2(r);
                regBloom[bit2 >> 6u] |= std::uint64_t{1} << (bit2 & 63u);
            }
        }
    }
    for (std::size_t word = 0; word < bloom.size(); ++word) spanBloom[word].store(bloom[word], std::memory_order_release);
    for (std::size_t word = 0; word < regBloom.size(); ++word) regionBloom[word].store(regBloom[word], std::memory_order_release);
    spanMin.store(lo, std::memory_order_release);
    spanMax.store(hi, std::memory_order_release);
}

bool MetadataClears::mayOverlapSpans(std::uint64_t address, std::uint64_t size) const noexcept {
    const auto hi = spanMax.load(std::memory_order_acquire);
    if (hi == 0u || address >= hi) return false;
    const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
    const auto lo = spanMin.load(std::memory_order_acquire);
    if (end <= lo) return false;
    const auto firstPage = address >> 16u;
    const auto lastPage = (end - 1u) >> 16u;
    if (lastPage - firstPage >= 64u) {
        const auto firstRegion = address >> 21u;
        const auto lastRegion = (end - 1u) >> 21u;
        if (lastRegion - firstRegion >= 256u) return true;
        for (auto r = firstRegion; r <= lastRegion; ++r) {
            const auto bit1 = regionBloomBit1(r);
            if ((regionBloom[bit1 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit1 & 63u))) == 0u) continue;
            const auto bit2 = regionBloomBit2(r);
            if ((regionBloom[bit2 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit2 & 63u))) != 0u) return true;
        }
        return false;
    }
    for (auto p = firstPage; p <= lastPage; ++p) {
        const auto bit1 = spanBloomBit1(p);
        if ((spanBloom[bit1 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit1 & 63u))) == 0u) continue;
        const auto bit2 = spanBloomBit2(p);
        if ((spanBloom[bit2 >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit2 & 63u))) != 0u) return true;
    }
    return false;
}

}
