#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::uint64_t DynamicWordsRange = 65536u;
constexpr std::uint32_t DynamicLayoutBit = 0x80000000u;
constexpr std::uint32_t PushLayoutBit = 0x40000000u;

constexpr std::uint32_t StaticPoolBuffers = 16384;

inline bool DrawRecorder::pushDescriptorsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_PUSH_DESCRIPTORS");
        return value == nullptr || value[0] == '\0' || value[0] != '0';
    }();
    return enabled;
}

inline bool DrawRecorder::usesComputePushDescriptors(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set) {
    if (!context.pushDescriptors || !pushDescriptorsEnabled() || set != 0u) return false;
    if (draw.stages.size() != 1u || draw.stages[0].program.stage != ShaderRecompiler::ShaderStage::Compute) return false;
    std::uint32_t count = 0u;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        if (binding.count != 1u || ++count > 8u) return false;
    }
    return true;
}

inline std::vector<std::uint32_t> DrawRecorder::layoutKeyFor(const Resolve::ResolvedDraw& draw, std::uint32_t set, bool push) {
    auto key = draw.layout.keys[set];
    std::size_t pos = 0;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        if (pos + 2u < key.size()) {
            if (push) key[pos + 2u] |= PushLayoutBit;
            else if (isDynamicWordsBinding(binding)) key[pos + 2u] |= DynamicLayoutBit;
        }
        pos += 3u;
    }
    return key;
}

inline VkDescriptorSetLayout DrawRecorder::setLayout(const Context& context, const Resolve::ResolvedDraw& draw, std::uint32_t set) {
    std::lock_guard layoutLock(layoutMutex);
    const bool push = usesComputePushDescriptors(context, draw, set);
    const auto key = layoutKeyFor(draw, set, push);
    if (const auto found = layouts.find(key); found != layouts.end()) return found->second;
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        VkShaderStageFlags stages = 0;
        for (const auto& stage : draw.stages) {
            if ((binding.stages & Bindings::StageBit(stage.program.stage)) != 0u) stages |= Graphics::VulkanStage(stage.program.stage);
        }
        const VkDescriptorType type = (!push && isDynamicWordsBinding(binding)) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings.push_back({binding.binding, type, binding.count, stages, nullptr});
    }
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if (push) info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    info.bindingCount = static_cast<std::uint32_t>(bindings.size());
    info.pBindings = bindings.data();
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &layout), "vkCreateDescriptorSetLayout recode draw");
    layouts.emplace(key, layout);
    return layout;
}

inline VkDescriptorPool DrawRecorder::createPool(const Context& context, std::uint32_t maxSets, std::uint32_t maxBuffers) {
    const std::array<VkDescriptorPoolSize, 2> sizes{{
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, maxBuffers},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, maxSets * 4u},
    }};
    VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    info.maxSets = maxSets;
    info.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
    info.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &info, nullptr, &pool), "vkCreateDescriptorPool recode draw");
    totals.pools++;
    return pool;
}

inline void DrawRecorder::drainRetiredTableMapPools(const Context& context, std::uint64_t serial, std::uint64_t completed) {
    while (!retiredTableMapPools.empty() && retiredTableMapPools.front().second < serial && retiredTableMapPools.front().second <= completed) {
        CommandEncoder::ResetCompletedDescriptorPool(context.device, retiredTableMapPools.front().first, 0, context.Function<PFN_vkResetDescriptorPool>("vkResetDescriptorPool"));
        spareTableMapPools.push_back(retiredTableMapPools.front().first);
        retiredTableMapPools.pop_front();
    }
}

inline void DrawRecorder::rotateTableMapStaticPools(const Context& context, std::uint64_t serial, std::uint64_t completed) {
    for (const auto pool : tableMapStaticPools) {
        if (pool != VK_NULL_HANDLE) retiredTableMapPools.emplace_back(pool, serial);
    }
    tableMapStaticPools.clear();
    cachedTableMapSets.clear();
    tableMapStaticSets = 0;
    tableMapPoolEpoch = mapRetireEpoch;
    ++tableMapStaticEpoch;
    drainRetiredTableMapPools(context, serial, completed);
}

inline VkDescriptorSet DrawRecorder::allocateStaticSet(const Context& context, VkDescriptorSetLayout layout, bool hasTableMap, std::uint64_t serial, std::uint64_t completed, bool& cached) {
    cached = true;
    const auto allocateFn = allocateDescriptorSetsFn != nullptr ? allocateDescriptorSetsFn : context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
    constexpr std::uint32_t Batch = 16u;
    if (hasTableMap) {
        if (tableMapPoolEpoch != mapRetireEpoch || tableMapStaticSets >= MaxTableMapStaticSets) {
            rotateTableMapStaticPools(context, serial, completed);
        } else {
            drainRetiredTableMapPools(context, serial, completed);
        }
        auto& bucket = cachedTableMapSets[layout];
        if (!bucket.empty()) {
            const auto set = bucket.back();
            bucket.pop_back();
            ++tableMapStaticSets;
            return set;
        }
        const auto takePool = [&] {
            if (!spareTableMapPools.empty()) {
                const auto pool = spareTableMapPools.back();
                spareTableMapPools.pop_back();
                tableMapStaticPools.push_back(pool);
            } else {
                tableMapStaticPools.push_back(createPool(context, StaticPoolSets, StaticPoolBuffers));
            }
        };
        if (tableMapStaticPools.empty()) takePool();
        std::array<VkDescriptorSetLayout, Batch> batchLayouts;
        batchLayouts.fill(layout);
        std::array<VkDescriptorSet, Batch> batchSets{};
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorSetCount = Batch;
        info.pSetLayouts = batchLayouts.data();
        info.descriptorPool = tableMapStaticPools.back();
        VkResult result = allocateFn(context.device, &info, batchSets.data());
        if (result != VK_SUCCESS) {
            takePool();
            info.descriptorPool = tableMapStaticPools.back();
            result = allocateFn(context.device, &info, batchSets.data());
        }
        if (result == VK_SUCCESS) {
            bucket.insert(bucket.end(), batchSets.begin() + 1, batchSets.end());
            ++tableMapStaticSets;
            return batchSets[0];
        }
        VkDescriptorSet set = VK_NULL_HANDLE;
        info.descriptorSetCount = 1u;
        info.pSetLayouts = &layout;
        info.descriptorPool = tableMapStaticPools.back();
        Graphics::Check(allocateFn(context.device, &info, &set), "vkAllocateDescriptorSets recode static table map");
        ++tableMapStaticSets;
        return set;
    }
    auto& bucket = cachedStaticSets[layout];
    if (!bucket.empty()) {
        const auto set = bucket.back();
        bucket.pop_back();
        return set;
    }
    if (staticSetsAllocated >= MaxStaticSets) {
        cached = false;
        return allocateSet(context, layout, serial, completed);
    }
    if (staticPools.empty()) staticPools.push_back(createPool(context, StaticPoolSets, StaticPoolBuffers));
    std::array<VkDescriptorSetLayout, Batch> batchLayouts;
    batchLayouts.fill(layout);
    std::array<VkDescriptorSet, Batch> batchSets{};
    VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    info.descriptorSetCount = Batch;
    info.pSetLayouts = batchLayouts.data();
    info.descriptorPool = staticPools.back();
    VkResult result = allocateFn(context.device, &info, batchSets.data());
    if (result != VK_SUCCESS) {
        staticPools.push_back(createPool(context, StaticPoolSets, StaticPoolBuffers));
        info.descriptorPool = staticPools.back();
        result = allocateFn(context.device, &info, batchSets.data());
    }
    if (result == VK_SUCCESS) {
        staticSetsAllocated += Batch;
        bucket.insert(bucket.end(), batchSets.begin() + 1, batchSets.end());
        return batchSets[0];
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    info.descriptorSetCount = 1u;
    info.pSetLayouts = &layout;
    info.descriptorPool = staticPools.back();
    Graphics::Check(allocateFn(context.device, &info, &set), "vkAllocateDescriptorSets recode static");
    ++staticSetsAllocated;
    return set;
}

inline VkDescriptorPool DrawRecorder::poolFor(const Context& context, std::uint64_t serial, std::uint64_t completed, bool fresh) {
    while (!pools.empty() && pools.front().second < serial && pools.front().second <= completed) {
        CommandEncoder::ResetCompletedDescriptorPool(context.device, pools.front().first, 0, context.Function<PFN_vkResetDescriptorPool>("vkResetDescriptorPool"));
        spare.push_back(pools.front().first);
        pools.pop_front();
    }
    if (!fresh && !pools.empty() && pools.back().second == serial) return pools.back().first;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (!spare.empty()) {
        pool = spare.back();
        spare.pop_back();
    } else {
        pool = createPool(context);
    }
    pools.emplace_back(pool, serial);
    return pool;
}

inline VkDescriptorSet DrawRecorder::allocateSet(const Context& context, VkDescriptorSetLayout layout, std::uint64_t serial, std::uint64_t completed) {
    if (cachedSetSerial != serial) {
        cachedSets.clear();
        cachedSetSerial = serial;
    }
    auto& bucket = cachedSets[layout];
    if (!bucket.empty()) {
        const auto set = bucket.back();
        bucket.pop_back();
        return set;
    }
    constexpr std::uint32_t Batch = 16u;
    std::array<VkDescriptorSetLayout, Batch> batchLayouts;
    batchLayouts.fill(layout);
    std::array<VkDescriptorSet, Batch> batchSets{};
    VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    info.descriptorSetCount = Batch;
    info.pSetLayouts = batchLayouts.data();
    const auto allocateFn = allocateDescriptorSetsFn != nullptr ? allocateDescriptorSetsFn : context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets");
    info.descriptorPool = poolFor(context, serial, completed, false);
    VkResult result = allocateFn(context.device, &info, batchSets.data());
    if (result != VK_SUCCESS) {
        info.descriptorPool = poolFor(context, serial, completed, true);
        result = allocateFn(context.device, &info, batchSets.data());
    }
    if (result == VK_SUCCESS) {
        bucket.insert(bucket.end(), batchSets.begin() + 1, batchSets.end());
        return batchSets[0];
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    info.descriptorSetCount = 1;
    info.pSetLayouts = &layout;
    info.descriptorPool = poolFor(context, serial, completed, true);
    Graphics::Check(allocateFn(context.device, &info, &set), "vkAllocateDescriptorSets recode draw");
    return set;
}

inline std::uint8_t DrawRecorder::staticSetFlags(const Resolve::ResolvedDraw& draw, std::uint32_t set) {
    std::uint8_t flags = 0;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        if (binding.source == Bindings::Source::PageTable) flags |= RecordPlans::SetPageTable;
        else if (binding.source == Bindings::Source::Fault) flags |= RecordPlans::SetFault;
        else if (binding.source == Bindings::Source::TableMap) flags |= RecordPlans::SetTableMap;
    }
    return flags;
}

inline VkBuffer DrawRecorder::staticSetTableMapHandle(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed) {
    VkBuffer found = VK_NULL_HANDLE;
    for (const auto& binding : work.layout.bindings) {
        if (binding.set != set || binding.source != Bindings::Source::TableMap) continue;
        if (found != VK_NULL_HANDLE || binding.stage >= stages.size()) return VK_NULL_HANDLE;
        const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
        if (mirror == nullptr) return VK_NULL_HANDLE;
        found = mapBuffer(context, *mirror, serial, completed);
    }
    return found;
}

inline RecordPlans::LearnedSet DrawRecorder::staticSetNow(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint8_t flags, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle) {
    RecordPlans::LearnedSet now;
    now.flags = flags;
    now.ring = ring != nullptr ? handleBits(ring->Handle()) : 0u;
    now.epoch = ResidencyService::Get().Detaches();
    if ((flags & RecordPlans::SetPageTable) != 0u) {
        if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
        now.pageTable = handleBits(pageTableHandle);
    }
    if ((flags & RecordPlans::SetFault) != 0u) now.fault = handleBits(faultFor(context, serial, completed));
    if ((flags & RecordPlans::SetTableMap) != 0u) {
        const auto buf = staticSetTableMapHandle(context, work, stages, set, serial, completed);
        now.tableMapBuffer = handleBits(buf);
        now.tableMapEpoch = mapRetireEpoch;
    }
    return now;
}

inline bool DrawRecorder::emitStaticSet(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkDescriptorSet& out) {
    if (!planned.emitting || planned.plan == nullptr || set >= planned.plan->learnedSets.size()) return false;
    const auto& learned = planned.plan->learnedSets[set];
    if (learned.set == 0u || (learned.flags & RecordPlans::SetTableMap) != 0u) return false;
    if (!RecordPlans::LearnedSetCurrent(learned, staticSetNow(context, work, stages, set, learned.flags, serial, completed, pageTableHandle))) return false;
    out = handleFrom<VkDescriptorSet>(learned.set);
    return true;
}

inline void DrawRecorder::rememberStaticSet(const Context& context, const Resolve::ResolvedDraw& work, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkDescriptorSet value, bool isStatic) {
    if (planned.plan == nullptr || !planned.tape || set >= planned.plan->learnedSets.size()) return;
    auto& learned = planned.plan->learnedSets[set];
    const auto flags = staticSetFlags(work, set);
    if (!isStatic || value == VK_NULL_HANDLE || (flags & RecordPlans::SetTableMap) != 0u) {
        if (learned.set != 0u) emitFallback(RecordPlans::EmitMiss::StaticSet);
        learned = {};
        return;
    }
    learned = staticSetNow(context, work, stages, set, flags, serial, completed, pageTableHandle);
    learned.set = handleBits(value);
}

inline bool DrawRecorder::tryReuseStaticSet(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, VkDescriptorSetLayout layout, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, VkBuffer& faultHandle, VkDescriptorSet& outSet, StaticSetEntry*& outSlot, StaticSetEntry& outKey, std::array<const Bindings::Binding*, 8>* outDynamic, std::uint32_t* outDynamicCount) {
    outSlot = nullptr;
    if (outDynamicCount != nullptr) *outDynamicCount = 0u;
    std::uint32_t count = 0;
    std::array<VkBuffer, 8> buffers{};
    bool hasTableMap = false;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        if (count >= buffers.size()) return false;
        VkBuffer buffer = VK_NULL_HANDLE;
        switch (binding.source) {
            case Bindings::Source::Words:
                if (!isDynamicWordsBinding(binding)) return false;
                if (outDynamic != nullptr && outDynamicCount != nullptr && *outDynamicCount < outDynamic->size()) (*outDynamic)[(*outDynamicCount)++] = &binding;
                buffer = ring->Handle();
                break;
            case Bindings::Source::PageTable:
                if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
                if (pageTableHandle == VK_NULL_HANDLE) return false;
                buffer = pageTableHandle;
                break;
            case Bindings::Source::Fault:
                if (faultHandle == VK_NULL_HANDLE) faultHandle = faultFor(context, serial, completed);
                buffer = faultHandle;
                break;
            case Bindings::Source::TableMap: {
                const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
                if (mirror == nullptr) return false;
                buffer = mapBuffer(context, *mirror, serial, completed);
                hasTableMap = true;
                break;
            }
            default: return false;
        }
        buffers[count++] = buffer;
    }
    if (hasTableMap && tableMapPoolEpoch != mapRetireEpoch) {
        rotateTableMapStaticPools(context, serial, completed);
    }
    if (staticSetCache.empty()) {
        staticSetCache.resize(StaticSetBuckets);
        staticSetVictim.assign(StaticSetBuckets, 0u);
    }
    std::uint64_t hash = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(layout));
    for (std::uint32_t index = 0; index < count; ++index) {
        hash ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(buffers[index])) * 0x9e3779b97f4a7c15ull;
        hash *= 0x100000001b3ull;
    }
    const std::size_t bucketIndex = static_cast<std::size_t>((hash ^ (hash >> 16u)) & (StaticSetBuckets - 1u));
    auto& ways = staticSetCache[bucketIndex];
    StaticSetEntry* emptyOrStale = nullptr;
    for (auto& slot : ways) {
        if (slot.set == VK_NULL_HANDLE || (slot.hasTableMap && slot.mapRetireEpoch != tableMapStaticEpoch)) {
            if (emptyOrStale == nullptr) emptyOrStale = &slot;
            continue;
        }
        if (slot.layout == layout && slot.count == count && slot.buffers == buffers) {
            outSet = slot.set;
            return true;
        }
    }
    StaticSetEntry* targetSlot = emptyOrStale;
    if (targetSlot == nullptr) {
        const std::uint8_t victim = staticSetVictim[bucketIndex]++ & 3u;
        targetSlot = &ways[victim];
    }
    outKey = {layout, count, buffers, hasTableMap ? tableMapStaticEpoch : 0u, hasTableMap, VK_NULL_HANDLE};
    outSlot = targetSlot;
    return false;
}

inline bool DrawRecorder::writeSet(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, VkDescriptorSet target, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, std::string& reason, bool clear, bool flush, VkBuffer* faultHandle) {
    auto& infos = writeSetInfos;
    auto& writes = writeSetWrites;
    if (clear) {
        infos.clear();
        writes.clear();
        infos.reserve(draw.layout.bindings.size());
    }
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        VkDescriptorBufferInfo info{};
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        switch (binding.source) {
            case Bindings::Source::Words: {
                if (isDynamicWordsBinding(binding)) {
                    info = {ring->Handle(), 0, DynamicWordsRange};
                    type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
                } else {
                    std::uint32_t offset = 0;
                    if (!writeWordsToRing(context, stages, binding, serial, completed, offset, reason)) return false;
                    info = {ring->Handle(), offset, writeSetBytes.size()};
                }
                break;
            }
            case Bindings::Source::PageTable:
                if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
                if (pageTableHandle == VK_NULL_HANDLE) {
                    reason = "no GPU page table";
                    return false;
                }
                info = {pageTableHandle, 0, VK_WHOLE_SIZE};
                break;
            case Bindings::Source::Fault: {
                const auto faultBuffer = (faultHandle != nullptr && *faultHandle != VK_NULL_HANDLE) ? *faultHandle : faultFor(context, serial, completed);
                if (faultHandle != nullptr && *faultHandle == VK_NULL_HANDLE) *faultHandle = faultBuffer;
                info = {faultBuffer, 0, VK_WHOLE_SIZE};
                break;
            }
            case Bindings::Source::TableMap: {
                const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
                if (mirror == nullptr) {
                    reason = "table map without a mirror";
                    return false;
                }
                info = {mapBuffer(context, *mirror, serial, completed), 0, VK_WHOLE_SIZE};
                break;
            }
            case Bindings::Source::Gds: {
                const auto gds = Pm4::GdsAddress();
                const auto memory = Gds::ForGpu(context, context.recorder);
                if (!memory) {
                    reason = "GDS not imported";
                    return false;
                }
                info = {memory->buffer, memory->offset, Pm4::GdsBytes};
                const std::array written{std::pair{gds, gds + Pm4::GdsBytes}};
                Events::NoteRanges(written, 0, "descriptor-set writes");
                if (context.recorder != nullptr) context.recorder->NotePendingWrite(gds, Pm4::GdsBytes);
                totals.gdsBindings++;
                break;
            }
            default: reason = "guest buffer binding"; return false;
        }
        infos.push_back(info);
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = target;
        write.dstBinding = binding.binding;
        write.descriptorCount = 1;
        write.descriptorType = type;
        write.pBufferInfo = &infos.back();
        writes.push_back(write);
    }
    if (flush && !writes.empty()) {
        const auto updateFn = updateDescriptorSetsFn != nullptr ? updateDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
        updateFn(context.device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0u, nullptr);
    }
    return true;
}

inline bool DrawRecorder::writeSetPush(const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, std::uint32_t set, std::uint64_t serial, std::uint64_t completed, VkBuffer& pageTableHandle, std::string& reason, std::array<VkDescriptorBufferInfo, 8>& infos, std::array<VkWriteDescriptorSet, 8>& writes, std::uint32_t& writeCount, VkBuffer* faultHandle) {
    writeCount = 0u;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.set != set) continue;
        if (writeCount >= infos.size()) {
            reason = "too many push descriptor bindings";
            return false;
        }
        VkDescriptorBufferInfo info{};
        switch (binding.source) {
            case Bindings::Source::Words: {
                std::uint32_t offset = 0;
                if (!writeWordsToRing(context, stages, binding, serial, completed, offset, reason)) return false;
                info = {ring->Handle(), offset, writeSetBytes.size()};
                break;
            }
            case Bindings::Source::PageTable:
                if (pageTableHandle == VK_NULL_HANDLE) pageTableHandle = mirrorTableHandle();
                if (pageTableHandle == VK_NULL_HANDLE) {
                    reason = "no GPU page table";
                    return false;
                }
                info = {pageTableHandle, 0, VK_WHOLE_SIZE};
                break;
            case Bindings::Source::Fault: {
                const auto faultBuffer = (faultHandle != nullptr && *faultHandle != VK_NULL_HANDLE) ? *faultHandle : faultFor(context, serial, completed);
                if (faultHandle != nullptr && *faultHandle == VK_NULL_HANDLE) *faultHandle = faultBuffer;
                info = {faultBuffer, 0, VK_WHOLE_SIZE};
                break;
            }
            case Bindings::Source::TableMap: {
                const auto& mirror = stageTableMap(binding.stage, stages[binding.stage]);
                if (mirror == nullptr) {
                    reason = "table map without a mirror";
                    return false;
                }
                info = {mapBuffer(context, *mirror, serial, completed), 0, VK_WHOLE_SIZE};
                break;
            }
            case Bindings::Source::Gds: {
                const auto gds = Pm4::GdsAddress();
                const auto memory = Gds::ForGpu(context, context.recorder);
                if (!memory) {
                    reason = "GDS not imported";
                    return false;
                }
                info = {memory->buffer, memory->offset, Pm4::GdsBytes};
                const std::array written{std::pair{gds, gds + Pm4::GdsBytes}};
                Events::NoteRanges(written, 0, "descriptor-set writes");
                if (context.recorder != nullptr) context.recorder->NotePendingWrite(gds, Pm4::GdsBytes);
                totals.gdsBindings++;
                break;
            }
            default: reason = "guest buffer binding"; return false;
        }
        const std::uint32_t idx = writeCount++;
        infos[idx] = info;
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstBinding = binding.binding;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &infos[idx];
        writes[idx] = write;
    }
    return true;
}

inline VkDescriptorSetLayout DrawRecorder::emptySetLayout(const Context& context) {
    std::lock_guard layoutLock(layoutMutex);
    if (emptyLayout != VK_NULL_HANDLE) return emptyLayout;
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &emptyLayout), "vkCreateDescriptorSetLayout recode dispatch");
    return emptyLayout;
}

inline VkDescriptorSetLayout DrawRecorder::workgroupSetLayout(const Context& context) {
    std::lock_guard layoutLock(layoutMutex);
    if (workgroupLayout != VK_NULL_HANDLE) return workgroupLayout;
    const VkDescriptorSetLayoutBinding binding{0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.bindingCount = 1u;
    info.pBindings = &binding;
    Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &info, nullptr, &workgroupLayout), "vkCreateDescriptorSetLayout recode workgroup memory");
    return workgroupLayout;
}

inline std::shared_ptr<DrawRecorder::WorkgroupMemoryBuffer> DrawRecorder::workgroupMemoryFor(const Context& context, std::uint64_t neededBytes, std::string& reason) {
    const std::uint64_t maxRange = context.limits.maxStorageBufferRange;
    if (neededBytes > maxRange) {
        reason = "workgroup memory buffer exceeds device limit";
        return nullptr;
    }
    const auto minimum = std::max<std::uint64_t>(neededBytes, 4u);
    if (workgroupMemory != nullptr && workgroupMemory->buffer != nullptr && workgroupMemory->buffer->Size() >= minimum) return workgroupMemory;
    constexpr std::uint64_t Granule = 1ull << 20u;
    const auto size = std::min<std::uint64_t>((minimum + Granule - 1u) / Granule * Granule, maxRange);
    const auto layout = workgroupSetLayout(context);
    auto made = std::make_shared<WorkgroupMemoryBuffer>();
    made->device = context.device;
    made->destroyPool = context.Function<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool");
    made->buffer = std::make_unique<Graphics::DeviceBuffer>(context, static_cast<std::size_t>(size), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1u;
    poolInfo.poolSizeCount = 1u;
    poolInfo.pPoolSizes = &poolSize;
    Graphics::Check(context.Function<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(context.device, &poolInfo, nullptr, &made->pool), "vkCreateDescriptorPool recode workgroup memory");
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = made->pool;
    allocation.descriptorSetCount = 1u;
    allocation.pSetLayouts = &layout;
    Graphics::Check(context.Function<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(context.device, &allocation, &made->set), "vkAllocateDescriptorSets recode workgroup memory");
    const VkDescriptorBufferInfo described{made->buffer->Handle(), 0u, size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = made->set;
    write.dstBinding = 0u;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &described;
    const auto updateFn = updateDescriptorSetsFn != nullptr ? updateDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::updateDescriptorSets, "vkUpdateDescriptorSets");
    updateFn(context.device, 1u, &write, 0u, nullptr);
    workgroupMemory = made;
    return made;
}

}

}
