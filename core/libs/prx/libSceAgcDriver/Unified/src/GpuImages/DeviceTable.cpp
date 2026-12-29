#include "prx/libSceAgcDriver/Unified/src/GpuImages/Shared.hpp"

namespace AgcDriver::Unified::GpuImages {

namespace {

constexpr VkBufferUsageFlags DeviceUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
constexpr VkMemoryPropertyFlags MappedProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
constexpr std::size_t UpdateBufferBytes = 65536u;
constexpr std::uint32_t MinSeenSlots = 4096u;

std::size_t ringWords(std::uint32_t capacity) {
    return Abi::RingRecordsWord + static_cast<std::size_t>(capacity) * Abi::RecordWords;
}

}

DeviceTable::DeviceTable(const Graphics::Context& context, std::uint32_t ringCapacity) : context(context), ringCapacity(ringCapacity), rings(std::make_shared<Rings>()), coalesce(true), frameRing(true), prepareOnce(true) {
    if (!context.bufferDeviceAddress) throw std::runtime_error("the device image table needs buffer device addresses");
    if (ringCapacity == 0u || ringCapacity > (1u << 20u)) throw std::runtime_error("the device image miss ring capacity must be 1 to 1048576 records");
    seenSlots = std::max<std::uint32_t>(MinSeenSlots, std::bit_ceil(ringCapacity * 4u));
    rings->capacity = ringCapacity;
    if (Current().keys) {
        try {
            header = std::make_shared<Graphics::Buffer>(context, Abi::HeaderWords * sizeof(std::uint32_t), DeviceUsage, MappedProperties);
            mapped = true;
        } catch (const std::exception&) {
            header.reset();
            mapped = false;
            Downgrades::Note(0u, Downgrades::Kind::GpuImageStreamTable, 0u, "no device-local host-visible memory: GPU image table inserts go through the command stream");
        }
    }
    if (header == nullptr) header = std::make_shared<Graphics::Buffer>(context, Abi::HeaderWords * sizeof(std::uint32_t), DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    seen = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(seenSlots) * sizeof(std::uint32_t), DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

std::shared_ptr<Graphics::Buffer> DeviceTable::tableBuffer(std::size_t bytes) const {
    return std::make_shared<Graphics::Buffer>(context, bytes, DeviceUsage, mapped ? MappedProperties : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

void DeviceTable::writeBucket(std::uint32_t bucket) {
    const auto words = directory.Keys().Words();
    const auto* from = words.data() + static_cast<std::size_t>(bucket) * Abi::BucketWords;
    auto* to = reinterpret_cast<std::uint32_t*>(table->Bytes().data()) + static_cast<std::size_t>(bucket) * Abi::BucketWords;
    std::memcpy(to, from, Abi::StateWord * sizeof(std::uint32_t));
    std::memcpy(to + Abi::SlotWord, from + Abi::SlotWord, (Abi::BucketWords - Abi::SlotWord) * sizeof(std::uint32_t));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::atomic_ref<std::uint32_t>(to[Abi::StateWord]).store(from[Abi::StateWord], std::memory_order_release);
}

void DeviceTable::writeHeader(std::uint32_t first, std::span<const std::uint32_t> fields) {
    auto* to = reinterpret_cast<std::uint32_t*>(header->Bytes().data()) + first;
    for (std::size_t word = 0; word < fields.size(); ++word) std::atomic_ref<std::uint32_t>(to[word]).store(fields[word], std::memory_order_release);
}

DeviceTable::~DeviceTable() {
    if (installed().load(std::memory_order_acquire) == this) installed().store(nullptr, std::memory_order_release);
}

std::uint64_t DeviceTable::HeaderBuffer() const {
    return reinterpret_cast<std::uint64_t>(header->Handle());
}

std::uint64_t DeviceTable::HeaderBytes() const {
    return Abi::HeaderWords * sizeof(std::uint32_t);
}

void DeviceTable::Register(std::span<const Use> uses) {
    std::lock_guard lock(mutex);
    directory.Register(uses);
}

void DeviceTable::Served() {
    served.fetch_add(1u, std::memory_order_relaxed);
}

void DeviceTable::NoteEligible(bool readList, bool plan) {
    if (readList) readLists.fetch_add(1u, std::memory_order_relaxed);
    if (plan) plans.fetch_add(1u, std::memory_order_relaxed);
}

bool DeviceTable::Prepare(Graphics::Recorder& recorder, const Directory::Binder& binder, std::span<const OrderedKeys> ordered, std::span<const void* const> changed, bool changedOverflowed, PrepareNotes& notes, std::string& reason, std::uint64_t unsourcedStamp, const void* heapTag, std::span<const ReadyImage> ready) {
    std::unique_lock lock(mutex);
    try {
        const auto open = recorder.OpenSerial();
        const auto frame = ResidencyService::Get().Frame();
        const auto events = Events::Shared().SettledSerial();
        const bool passOpen = recorder.RenderPassOpen();
        const bool heapChanged = heapTag != nullptr && (!heapTagSeen || heapTag != checkedHeapTag);
        const bool ringReady = ring != nullptr && (frameRing ? !ringNeedsSwap(frame) : (ringBatch == open));
        const bool readsReady = directory.ReadsAny(ready);
        if (prepareOnce && headerReady && !republish && ringReady && frame == preparedFrame && !pendingCheck && !pendingUnsourced && unsourcedStamp == checkedUnsourcedStamp && !heapChanged && !pendingClear && !pendingUsedReady && !readsReady && changed.empty() && !changedOverflowed && (passOpen || pendingChanged.empty()) && !rings->pending.load(std::memory_order_acquire) && directory.Wanted() == 0u && directory.Pending() == 0u) {
            bool allCurrent = true;
            for (const auto& stage : ordered) {
                if (stage.keys != nullptr && !directory.SetCurrent(*stage.keys, events)) {
                    allCurrent = false;
                    break;
                }
            }
            if (allCurrent) {
                if (keptBatch != open) {
                    recorder.Keep(table);
                    recorder.Keep(ring);
                    recorder.Keep(used);
                    keptBatch = open;
                }
                preparedBatch.store(open, std::memory_order_release);
                ++directory.Mutable().prepareFast;
                notes = {};
                return true;
            }
        }
        const bool held = (mapped || coalesce) && passOpen;
        auto& counts = directory.Mutable();
        directory.Advance(frame, open);
        directory.Release(recorder.CompletedThrough());
        std::vector<Graphics::DeviceImageMiss> misses;
        if (rings->pending.load(std::memory_order_acquire)) {
            std::lock_guard ringLock(rings->mutex);
            misses = Graphics::DistinctDeviceImageMisses(std::exchange(rings->misses, {}));
            if (std::exchange(rings->usedReady, false)) {
                pendingUsed = std::exchange(rings->used, {});
                pendingUsedLayout = rings->usedLayout;
                pendingUsedReady = true;
            }
            rings->pending.store(rings->clearSeen, std::memory_order_release);
        }
        const auto before = directory.Totals();
        if (pendingUsedReady && !held) {
            pendingUsedReady = false;
            static_cast<void>(directory.NoteUsed(std::exchange(pendingUsed, {}), pendingUsedLayout));
        }
        if (!misses.empty()) {
            missesSeen.fetch_add(misses.size(), std::memory_order_relaxed);
            directory.NoteMisses(misses);
        }
        static_cast<void>(directory.Prime(SharedPrimer(), PrimeBudget));
        if (!changed.empty() || changedOverflowed || heapChanged) directory.NoteRecordChanges();
        if (heapChanged) {
            checkedHeapTag = heapTag;
            heapTagSeen = true;
            pendingCheck = true;
            pendingOverflow = true;
        }
        if (changedOverflowed) {
            pendingCheck = true;
            pendingOverflow = true;
        }
        if (unsourcedStamp != checkedUnsourcedStamp) pendingUnsourced = true;
        if (pendingCheck && !held) {
            pendingCheck = false;
            pendingUnsourced = false;
            const bool overflow = std::exchange(pendingOverflow, false);
            checkedUnsourcedStamp = unsourcedStamp;
            static_cast<void>(directory.Check(open, binder, overflow));
            if (!pendingChanged.empty() || !changed.empty()) {
                pendingChanged.insert(pendingChanged.end(), changed.begin(), changed.end());
                static_cast<void>(directory.CheckChanged(pendingChanged, open, binder));
                pendingChanged.clear();
            }
        } else if (!held) {
            if (pendingUnsourced) {
                pendingUnsourced = false;
                checkedUnsourcedStamp = unsourcedStamp;
                static_cast<void>(directory.CheckUnsourced(open, binder));
            }
            if (!pendingChanged.empty() || !changed.empty()) {
                pendingChanged.insert(pendingChanged.end(), changed.begin(), changed.end());
                static_cast<void>(directory.CheckChanged(pendingChanged, open, binder));
                pendingChanged.clear();
            }
        } else if (held && !changed.empty()) {
            if (coalesce) {
                if (pendingChanged.size() + changed.size() > 4096u) {
                    pendingChanged.clear();
                    pendingOverflow = true;
                    pendingCheck = true;
                } else {
                    pendingChanged.insert(pendingChanged.end(), changed.begin(), changed.end());
                }
            } else {
                static_cast<void>(directory.CheckChanged(changed, open, binder));
            }
        }
        if (pendingCheck) ++counts.deferred;
        if (readsReady) static_cast<void>(directory.BindReady(ready, binder, open));
        for (const auto& stage : ordered) {
            if (stage.keys != nullptr) static_cast<void>(directory.BindInOrder(*stage.keys, stage.binder, open, events));
        }
        if (!held) {
            static_cast<void>(directory.Evict());
            static_cast<void>(directory.Compact());
        }
        if (!held || !coalesce) static_cast<void>(directory.Bind(binder, BindBudget));
        const auto& after = directory.Totals();
        notes.refused = after.refusals - before.refusals;
        notes.unbound = after.unbound - before.unbound;
        notes.full = after.full - before.full;
        notes.refreshed = directory.TakeRefreshed();
        if (!publish(recorder, notes.published)) {
            reason = "device image table publish failed";
            return false;
        }
        preparedFrame = frame;
    } catch (const std::exception& error) {
        reason = std::string("device image table: ") + error.what();
        return false;
    }
    lock.unlock();
    MaybeReport();
    return true;
}

bool DeviceTable::ringHasMisses() const {
    if (ring == nullptr) return true;
    const auto* words = reinterpret_cast<const std::uint32_t*>(ring->Bytes().data());
    return std::atomic_ref<const std::uint32_t>(words[Abi::RingCountWord]).load(std::memory_order_acquire) != 0u;
}

bool DeviceTable::ringNeedsSwap(std::uint64_t frame) const {
    if (ring == nullptr || ringFrame == ~std::uint64_t{0}) return true;
    if (frame == ringFrame) return false;
    if (ringHasMisses()) return true;
    return frame >= ringFrame && frame - ringFrame >= 64u;
}

std::array<std::uint32_t, 3> DeviceTable::assignRing(Graphics::Recorder& recorder, std::uint64_t batch, std::uint64_t frame) {
    std::shared_ptr<Graphics::Buffer> retiring;
    if (frameRing) retiring = std::move(ring);
    {
        std::lock_guard ringLock(rings->mutex);
        if (!rings->free.empty()) {
            ring = std::move(rings->free.back());
            rings->free.pop_back();
        } else {
            ring = std::make_shared<Graphics::Buffer>(context, ringWords(ringCapacity) * sizeof(std::uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        }
    }
    std::memset(ring->Bytes().data(), 0, Abi::RingRecordsWord * sizeof(std::uint32_t));
    ringBatch = batch;
    ringFrame = frame;
    ringStampFrame = frame;
    keptBatch = batch;
    preparedBatch.store(batch, std::memory_order_release);
    if (frameRing) {
        if (retiring != nullptr) {
            recorder.OnComplete([shared = rings, held = std::move(retiring)] { drain(shared, held); });
            recorder.OweHostRead();
        }
    } else {
        recorder.OnComplete([shared = rings, held = ring] { drain(shared, held); });
        recorder.OweHostRead();
    }
    if (discardBatch != batch) {
        recorder.OnDiscard([this] {
            std::lock_guard discardLock(mutex);
            republish = true;
            ringFrame = ~std::uint64_t{0};
            ringStampFrame = ~std::uint64_t{0};
            keptBatch = 0;
            preparedBatch.store(0u, std::memory_order_release);
        });
        discardBatch = batch;
    }
    const auto ringAddress = ring->DeviceAddress();
    return {static_cast<std::uint32_t>(ringAddress), static_cast<std::uint32_t>(ringAddress >> 32u), ringCapacity};
}

void DeviceTable::recordTableBarrier(void* commands, bool before) const {
    auto commandBuffer = static_cast<VkCommandBuffer>(commands);
    if (before) {
        const auto srcStage = coalesce ? (GuestShaderStages(context) | VK_PIPELINE_STAGE_TRANSFER_BIT) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        Graphics::RecordMemoryBarrier(context, commandBuffer, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        return;
    }
    const auto dstStage = coalesce ? GuestShaderStages(context) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    Graphics::RecordMemoryBarrier(context, commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
}

void DeviceTable::PrepareBatch(Graphics::Recorder& recorder) {
    if (!coalesce || recorder.RenderPassOpen()) return;
    const auto batch = recorder.OpenSerial();
    if (preparedBatch.load(std::memory_order_acquire) == batch) return;
    std::lock_guard lock(mutex);
    if (!headerReady || republish || recorder.RenderPassOpen()) return;
    const auto frame = ResidencyService::Get().Frame();
    if (frameRing ? !ringNeedsSwap(frame) : (ringBatch == batch)) {
        if (frameRing && frame != ringStampFrame) {
            const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
            if (mapped) writeHeader(Abi::HeaderFrameStamp, stamp);
            ringStampFrame = frame;
        }
        if (keptBatch != batch) {
            recorder.Keep(table);
            recorder.Keep(ring);
            recorder.Keep(used);
            keptBatch = batch;
        }
        preparedBatch.store(batch, std::memory_order_release);
        return;
    }
    const auto ringFields = assignRing(recorder, batch, frame);
    const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
    const bool inFlight = recorder.CompletedThrough() + 1u < batch;
    if (!inFlight && mapped) {
        writeHeader(Abi::HeaderRingLow, ringFields);
        writeHeader(Abi::HeaderFrameStamp, stamp);
    } else {
        auto commands = recorder.Commands();
        recordTableBarrier(commands, true);
        context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), Abi::HeaderRingLow * sizeof(std::uint32_t), sizeof(ringFields), ringFields.data());
        ++directory.Mutable().streamedRings;
        if (mapped) writeHeader(Abi::HeaderFrameStamp, stamp);
        else context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), Abi::HeaderFrameStamp * sizeof(std::uint32_t), sizeof(stamp), stamp.data());
        recordTableBarrier(commands, false);
    }
    recorder.Keep(table);
    recorder.Keep(ring);
    recorder.Keep(used);
}

bool DeviceTable::publish(Graphics::Recorder& recorder, bool& published) {
    published = false;
    auto& keys = directory.Keys();
    const auto batch = recorder.OpenSerial();
    const auto frame = directory.Now();
    const bool discarded = std::exchange(republish, false);
    const bool assign = discarded || ring == nullptr || (frameRing ? ringNeedsSwap(frame) : ringBatch != batch);
    const bool grown = table == nullptr || keys.Buckets() != tableBuckets;
    const bool rebuilt = grown || discarded || keys.Rebuilt() || keys.Layout() != tableLayout;
    auto changed = keys.TakeChanged();
    auto inserted = directory.TakeInserted();
    const auto causes = directory.TakeCauses();
    bool clear = directory.TakeClearSeen() || std::exchange(pendingClear, false);
    {
        std::lock_guard ringLock(rings->mutex);
        clear = std::exchange(rings->clearSeen, false) || clear;
    }
    auto& counts = directory.Mutable();
    ++counts.publications;
    const bool passOpen = recorder.RenderPassOpen();
    if (!assign && keptBatch != batch) {
        recorder.Keep(table);
        recorder.Keep(ring);
        recorder.Keep(used);
        keptBatch = batch;
    }
    const bool publishUsed = directory.Live() * 4u >= directory.Capacity() * 3u;
    if (mapped && !rebuilt && publishUsed == usedPublished) {
        bool streamRing = false;
        const bool inFlight = recorder.CompletedThrough() + 1u < batch;
        std::array<std::uint32_t, 3> ringFields{};
        std::ranges::sort(inserted);
        std::vector<std::uint32_t> streamed;
        for (const auto bucket : changed) {
            if (!inFlight && std::ranges::binary_search(inserted, bucket)) {
                writeBucket(bucket);
                ++counts.directBuckets;
            } else {
                streamed.push_back(bucket);
            }
        }
        changed = std::move(streamed);
        if (assign) {
            ringFields = assignRing(recorder, batch, frame);
            streamRing = inFlight;
            if (!streamRing) writeHeader(Abi::HeaderRingLow, ringFields);
            const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
            writeHeader(Abi::HeaderFrameStamp, stamp);
            recorder.Keep(table);
            recorder.Keep(ring);
            recorder.Keep(used);
        } else if (frameRing && frame != ringStampFrame) {
            const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
            writeHeader(Abi::HeaderFrameStamp, stamp);
            ringStampFrame = frame;
        }
        const bool readback = usedPublished && used != nullptr && frame >= usedCopyFrame + UsedReadFrames;
        if (passOpen && (clear || readback)) {
            pendingClear = pendingClear || clear;
            clear = false;
        }
        const bool copyUsed = readback && !passOpen;
        if (changed.empty() && !clear && !copyUsed && !streamRing) return true;
        published = true;
        if (passOpen) {
            ++counts.passBreaks;
            const auto cause = !changed.empty() ? ((causes & causeBit(PassCause::SlotChange)) != 0u ? PassCause::SlotChange : (causes & causeBit(PassCause::Check)) != 0u ? PassCause::Check : (causes & causeBit(PassCause::Evict)) != 0u ? PassCause::Evict : PassCause::Miss) : streamRing ? PassCause::Batch : clear ? PassCause::Clear : PassCause::Readback;
            ++counts.passBreakCauses[static_cast<std::size_t>(cause)];
        }
        VkCommandBuffer commands = recorder.Commands();
        recordTableBarrier(commands, true);
        if (streamRing) {
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), Abi::HeaderRingLow * sizeof(std::uint32_t), sizeof(ringFields), ringFields.data());
            ++counts.streamedRings;
        }
        if (copyUsed) {
            auto readbackBuffer = std::make_shared<Graphics::Buffer>(context, used->Size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            const VkBufferCopy region{0, 0, used->Size()};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, used->Handle(), readbackBuffer->Handle(), 1, &region);
            recorder.OnComplete([shared = rings, readbackBuffer, layout = keys.Layout()] { readUsed(shared, readbackBuffer, layout); });
            recorder.OweHostRead();
            usedCopyFrame = frame;
        }
        if (clear) {
            context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, seen->Handle(), 0, VK_WHOLE_SIZE, 0u);
            ++counts.seenClears;
        }
        const auto words = keys.Words();
        for (std::size_t first = 0; first < changed.size();) {
            auto last = first;
            while (last + 1u < changed.size() && changed[last + 1u] == changed[last] + 1u && (last + 2u - first) * Abi::BucketBytes <= UpdateBufferBytes) ++last;
            const auto offset = static_cast<VkDeviceSize>(changed[first]) * Abi::BucketBytes;
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, table->Handle(), offset, static_cast<VkDeviceSize>(last + 1u - first) * Abi::BucketBytes, words.data() + static_cast<std::size_t>(changed[first]) * Abi::BucketWords);
            counts.bucketUpdates += last + 1u - first;
            first = last + 1u;
        }
        recorder.Keep(table);
        recorder.Keep(ring);
        recorder.Keep(used);
        recordTableBarrier(commands, false);
        return true;
    }
    if (!assign && !rebuilt && changed.empty() && !clear) return true;
    published = true;
    if (recorder.RenderPassOpen()) {
        ++counts.passBreaks;
        const auto cause = rebuilt ? PassCause::Rebuild : !inserted.empty() ? PassCause::Insert : !changed.empty() ? ((causes & causeBit(PassCause::SlotChange)) != 0u ? PassCause::SlotChange : (causes & causeBit(PassCause::Check)) != 0u ? PassCause::Check : (causes & causeBit(PassCause::Evict)) != 0u ? PassCause::Evict : PassCause::Miss) : clear ? PassCause::Clear : PassCause::Batch;
        ++counts.passBreakCauses[static_cast<std::size_t>(cause)];
    }
    VkCommandBuffer commands = recorder.Commands();
    if (discardBatch != batch) {
        recorder.OnDiscard([this] {
            std::lock_guard discardLock(mutex);
            republish = true;
            preparedBatch.store(0u, std::memory_order_release);
        });
        discardBatch = batch;
    }
    recordTableBarrier(commands, true);
    if (assign && !rebuilt && used != nullptr && frame >= usedCopyFrame + UsedReadFrames) {
        auto readback = std::make_shared<Graphics::Buffer>(context, used->Size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const VkBufferCopy region{0, 0, used->Size()};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, used->Handle(), readback->Handle(), 1, &region);
        recorder.OnComplete([shared = rings, readback, layout = keys.Layout()] { readUsed(shared, readback, layout); });
        recorder.OweHostRead();
        usedCopyFrame = frame;
    }
    if (clear || discarded || ring == nullptr) {
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, seen->Handle(), 0, VK_WHOLE_SIZE, 0u);
        ++counts.seenClears;
    }
    const auto words = keys.Words();
    const auto bytes = words.size() * sizeof(std::uint32_t);
    if (grown || (mapped && rebuilt)) {
        if (table != nullptr) recorder.Keep(table);
        table = tableBuffer(bytes);
        tableBuckets = keys.Buckets();
    }
    if (grown) {
        if (used != nullptr) recorder.Keep(used);
        used = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(keys.Buckets()) * sizeof(std::uint32_t), DeviceUsage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (rebuilt) {
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, used->Handle(), 0, VK_WHOLE_SIZE, 0u);
        if (mapped) {
            std::memcpy(table->Bytes().data(), words.data(), bytes);
        } else {
            auto staging = std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            std::memcpy(staging->Bytes().data(), words.data(), bytes);
            const VkBufferCopy region{0, 0, bytes};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, staging->Handle(), table->Handle(), 1, &region);
            recorder.Keep(std::move(staging));
        }
        tableLayout = keys.Layout();
        ++counts.uploads;
    } else {
        for (std::size_t first = 0; first < changed.size();) {
            auto last = first;
            while (last + 1u < changed.size() && changed[last + 1u] == changed[last] + 1u && (last + 2u - first) * Abi::BucketBytes <= UpdateBufferBytes) ++last;
            const auto offset = static_cast<VkDeviceSize>(changed[first]) * Abi::BucketBytes;
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, table->Handle(), offset, static_cast<VkDeviceSize>(last + 1u - first) * Abi::BucketBytes, words.data() + static_cast<std::size_t>(changed[first]) * Abi::BucketWords);
            counts.bucketUpdates += last + 1u - first;
            first = last + 1u;
        }
    }
    if (assign || grown || (mapped && rebuilt) || publishUsed != usedPublished) {
        if (assign) {
            static_cast<void>(assignRing(recorder, batch, frame));
        }
        std::array<std::uint32_t, Abi::HeaderWords> fields{};
        const auto tableAddress = table->DeviceAddress();
        const auto ringAddress = ring->DeviceAddress();
        const auto seenAddress = seen->DeviceAddress();
        const auto usedAddress = publishUsed ? used->DeviceAddress() : std::uint64_t{0};
        usedPublished = publishUsed;
        fields[Abi::HeaderVersion] = Abi::Version;
        fields[Abi::HeaderTableLow] = static_cast<std::uint32_t>(tableAddress);
        fields[Abi::HeaderTableHigh] = static_cast<std::uint32_t>(tableAddress >> 32u);
        fields[Abi::HeaderMask] = keys.Buckets() - 1u;
        fields[Abi::HeaderRingLow] = static_cast<std::uint32_t>(ringAddress);
        fields[Abi::HeaderRingHigh] = static_cast<std::uint32_t>(ringAddress >> 32u);
        fields[Abi::HeaderRingCapacity] = ringCapacity;
        fields[Abi::HeaderSeenLow] = static_cast<std::uint32_t>(seenAddress);
        fields[Abi::HeaderSeenHigh] = static_cast<std::uint32_t>(seenAddress >> 32u);
        fields[Abi::HeaderSeenSlots] = seenSlots;
        fields[Abi::HeaderUsedLow] = static_cast<std::uint32_t>(usedAddress);
        fields[Abi::HeaderUsedHigh] = static_cast<std::uint32_t>(usedAddress >> 32u);
        fields[Abi::HeaderFrameStamp] = Abi::FrameStamp(frame);
        if (mapped && !headerReady) {
            writeHeader(0u, fields);
            headerReady = true;
        } else {
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), 0, sizeof(fields), fields.data());
        }
    }
    recorder.Keep(table);
    recorder.Keep(ring);
    recorder.Keep(used);
    recordTableBarrier(commands, false);
    return true;
}

void DeviceTable::drain(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& drained) {
    drained->Invalidate();
    const auto bytes = drained->Bytes();
    const auto decoded = Graphics::DecodeDeviceImageRing(std::span<const std::uint32_t>(reinterpret_cast<const std::uint32_t*>(bytes.data()), ringWords(rings->capacity)), rings->capacity);
    std::lock_guard lock(rings->mutex);
    ++rings->drained;
    if (decoded.dropped != 0u) rings->clearSeen = true;
    rings->written += decoded.written;
    rings->dropped += decoded.dropped;
    rings->misses.insert(rings->misses.end(), decoded.misses.begin(), decoded.misses.end());
    if (!rings->misses.empty() || rings->clearSeen) rings->pending.store(true, std::memory_order_release);
    rings->free.push_back(drained);
}

void DeviceTable::readUsed(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& readback, std::uint64_t layout) {
    readback->Invalidate();
    const auto bytes = readback->Bytes();
    std::vector<std::uint32_t> stamps(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(stamps.data(), bytes.data(), stamps.size() * sizeof(std::uint32_t));
    std::lock_guard lock(rings->mutex);
    rings->used = std::move(stamps);
    rings->usedLayout = layout;
    rings->usedReady = true;
    rings->pending.store(true, std::memory_order_release);
}

Counts DeviceTable::Totals() const {
    std::lock_guard lock(mutex);
    auto counts = directory.Totals();
    {
        std::lock_guard ringLock(rings->mutex);
        counts.drains = rings->drained;
        counts.dropped = rings->dropped;
    }
    counts.misses = missesSeen.load(std::memory_order_relaxed);
    counts.served = served.load(std::memory_order_relaxed);
    counts.readLists = readLists.load(std::memory_order_relaxed);
    counts.plans = plans.load(std::memory_order_relaxed);
    counts.primerWords = SharedPrimer().End();
    counts.forming = FormCounts();
    counts.live = directory.Live();
    counts.dead = directory.Dead();
    counts.pending = directory.Pending();
    return counts;
}

}
