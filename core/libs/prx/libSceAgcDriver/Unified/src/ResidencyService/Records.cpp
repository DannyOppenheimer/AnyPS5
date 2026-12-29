#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

constexpr std::uint64_t UploadTimingKey = 0x7ec0de02;

constexpr std::size_t StagingMinBytes = std::size_t{1} << 20u;
constexpr std::size_t StagingChunkBytes = std::size_t{8} << 20u;
constexpr std::size_t StagingSuballocMaxBytes = std::size_t{4} << 20u;
constexpr std::size_t StagingIdleBytes = std::size_t{64} << 20u;

}

std::shared_ptr<Graphics::Buffer> ResidencyService::staging(std::size_t bytes) {
    const auto rounded = std::bit_ceil(std::max(bytes, StagingMinBytes));
    constexpr std::size_t StagingMaxPoolBytes = 16u * 1024u * 1024u;
    if (rounded > StagingMaxPoolBytes) {
        ++stagingCreated;
        return std::make_shared<Graphics::Buffer>(*context, rounded, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    std::shared_ptr<Graphics::Buffer> reused;
    std::size_t idle = 0;
    for (const auto& buffer : stagingPool) {
        if (buffer.use_count() != 1) continue;
        if (reused == nullptr && buffer->Bytes().size() == rounded) {
            reused = buffer;
            continue;
        }
        idle += buffer->Bytes().size();
    }
    const std::size_t needed = reused != nullptr ? 0u : rounded;
    if (idle + needed > StagingIdleBytes) {
        std::erase_if(stagingPool, [&](const std::shared_ptr<Graphics::Buffer>& buffer) {
            if (idle + needed <= StagingIdleBytes || buffer == reused || buffer.use_count() != 1) return false;
            idle -= buffer->Bytes().size();
            return true;
        });
    }
    if (reused != nullptr) {
        ++stagingReused;
        return reused;
    }
    auto created = std::make_shared<Graphics::Buffer>(*context, rounded, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    stagingPool.push_back(created);
    ++stagingCreated;
    return created;
}

void ResidencyService::refreshPendingLocked() {
    if (device && device->Blocked()) {
        bindBlocked.store(true, std::memory_order_release);
        if (const auto failure = device->Failure(); failure != VK_SUCCESS) bindFailure.store(failure, std::memory_order_release);
    }
    const bool queuedBinds = device != nullptr && device->Queued();
    bindsQueued.store(queuedBinds, std::memory_order_release);
    pendingWork.store((uploads != nullptr && uploads->Pending()) || queuedBinds, std::memory_order_release);
}

bool ResidencyService::Pending() const {
    return attached.load(std::memory_order_acquire) && pendingWork.load(std::memory_order_acquire);
}

bool ResidencyService::PendingOverlaps(const std::function<bool(std::uint64_t, std::uint64_t)>& overlaps) const {
    if (!Pending()) return false;
    std::shared_lock lock(mutex);
    if (device != nullptr && device->Queued()) return true;
    return uploads != nullptr && uploads->PendingOverlaps(overlaps);
}

bool ResidencyService::PendingOverlapsRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra, std::uint64_t* probes) const {
    if (!Pending()) return false;
    if (!extra && !bindsQueued.load(std::memory_order_acquire) && !pendingFilter.MayOverlap(ranges)) return false;
    std::shared_lock lock(mutex);
    if (device != nullptr && device->Queued()) return true;
    return uploads != nullptr && uploads->PendingOverlapsRanges(ranges, extra, probes);
}

void ResidencyService::SetBatchedBinds(bool enabled) {
    std::lock_guard lock(mutex);
    batchedBinds = enabled;
    if (device) device->SetBatched(enabled);
    preparesOffRecordMutex.store(context.has_value() && (batchedBinds || (context->sparseQueue != VK_NULL_HANDLE && context->sparseQueueMutex != nullptr)), std::memory_order_release);
}

bool ResidencyService::scattersLocked(std::vector<FlatUpload>& taken) {
    if (taken.size() < UploadScatter::FewestBlocks) return false;
    if (!std::exchange(scatterMade, true)) scatter = UploadScatter::Make(*context);
    if (scatter == nullptr) return false;
    if (UploadScatter::KeepNewest(taken)) ++scatterOverlaps;
    return true;
}

std::optional<std::size_t> ResidencyService::Record(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept, bool required) {
    if (!Attached()) return 0;
    BindLock lock(*this, BindLock::Work::Submit);
    if (!Attached()) return 0;
    if (BindFailure() != VK_SUCCESS) return std::nullopt;
    const auto ordered = device->Flush(context->recorder, required);
    if (ordered != VK_SUCCESS) {
        refreshPendingLocked();
        return std::nullopt;
    }
    bindBlocked.store(false, std::memory_order_release);
    const auto now = frame.load(std::memory_order_relaxed);
    if (touchedFrame != now) {
        ledger->TouchAll(served, now, servedVersion);
        touchedFrame = now;
    }
    uploads->TakeFlat(takenUploadsScratch, takenBytesScratch);
    struct InvalidateFailedRecord {
        const std::vector<FlatUpload>& items;
        int exceptions = std::uncaught_exceptions();
        ~InvalidateFailedRecord() {
            if (std::uncaught_exceptions() <= exceptions) return;
            for (const auto& item : items) MemoryCore::Get().ForgetBusy(item.guest, item.dataSize);
        }
    } invalidateFailedRecord{takenUploadsScratch};
    const auto& taken = takenUploadsScratch;
    refreshPendingLocked();
    if (taken.empty()) return 0;
    const bool scatters = scattersLocked(takenUploadsScratch);
    std::vector<GuestSpan> spans;
    spans.reserve(taken.size());
    for (const auto& upload : taken) spans.push_back({upload.guest, upload.dataSize});
    auto invalidate = [ranges = std::move(spans)] {
        for (const auto& range : ranges) MemoryCore::Get().ForgetBusy(range.address, range.size);
    };
    if (context->recorder != nullptr && context->recorder->RecordingInto(commands)) context->recorder->OnDiscard(std::move(invalidate));
    else invalidate();
    std::size_t uploadBytes = 0;
    for (const auto& upload : taken) uploadBytes += upload.dataSize;
    if (Downgrades::Watching()) {
        for (const auto& upload : taken) {
            Downgrades::WatchTouch("an upload recorded into the mirror", upload.guest, upload.dataSize);
            Downgrades::WatchWords("that upload", upload.guest, std::span<const std::byte>(upload.data, upload.dataSize));
        }
    }
    auto* const recorder = context->recorder != nullptr && context->recorder->RecordingInto(commands) ? context->recorder : nullptr;
    const auto timing = recorder != nullptr ? recorder->BeginGpuTiming(UploadTimingKey) : Graphics::Recorder::NoTiming;
    Graphics::RecordMemoryBarrier(*context, commands, ResidentStages, VK_PIPELINE_STAGE_TRANSFER_BIT, ResidentAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (cmdCopyBufferFn == nullptr) cmdCopyBufferFn = context->Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    bool scattered = false;
    if (scatters) scatter->Begin();
    for (std::size_t chunkStart = 0; chunkStart < taken.size();) {
        std::size_t chunkEnd = chunkStart;
        std::size_t chunkBytes = 0;
        while (chunkEnd < taken.size()) {
            const auto nextSize = taken[chunkEnd].dataSize;
            if (chunkEnd > chunkStart && chunkBytes + nextSize > StagingChunkBytes) break;
            chunkBytes += nextSize;
            ++chunkEnd;
            if (chunkBytes >= StagingChunkBytes) break;
        }
        std::size_t gathered = 0;
        std::uint32_t blocks = 0;
        for (std::size_t idx = chunkStart; scatters && idx < chunkEnd; ++idx) {
            if (!UploadScatter::Fits(taken[idx])) continue;
            gathered += taken[idx].dataSize;
            blocks += UploadScatter::BlocksOf(taken[idx]);
        }
        if (!UploadScatter::Holds(gathered, blocks)) {
            gathered = 0;
            blocks = 0;
        }
        const auto table = UploadScatter::TableOffset(gathered);
        const auto alone = table + blocks * sizeof(UploadScatter::Block);
        chunkBytes += alone - gathered;
        std::shared_ptr<Graphics::Buffer> staging;
        std::size_t baseOffset = 0;
        const bool suballoc = chunkBytes <= StagingSuballocMaxBytes;
        if (suballoc) {
            const std::size_t alignedOffset = (activeStagingOffset + 255u) & ~std::size_t{255u};
            if (activeStaging == nullptr || alignedOffset + chunkBytes > activeStaging->Bytes().size()) {
                activeStaging = this->staging(StagingChunkBytes);
                activeStagingOffset = 0;
                baseOffset = 0;
            } else {
                baseOffset = alignedOffset;
            }
            activeStagingOffset = baseOffset + chunkBytes;
            staging = activeStaging;
        } else {
            staging = this->staging(chunkBytes);
        }
        const auto bytes = staging->Bytes().subspan(baseOffset);
        auto* block = reinterpret_cast<UploadScatter::Block*>(bytes.data() + table);
        std::size_t packed = 0;
        std::size_t at = alone;
        copyRegionsScratch.clear();
        std::uint64_t batchHandle = 0;
        const auto copyAlone = [&] {
            if (copyRegionsScratch.empty()) return;
            cmdCopyBufferFn(commands, staging->Handle(), bufferOf(batchHandle), static_cast<std::uint32_t>(copyRegionsScratch.size()), copyRegionsScratch.data());
            copyRegionsScratch.clear();
        };
        for (std::size_t idx = chunkStart; idx < chunkEnd; ++idx) {
            const auto& upload = taken[idx];
            if (upload.dataSize == 0u) continue;
            if (blocks != 0u && UploadScatter::Fits(upload)) {
                CpuCacheProfile::CopyNonTemporal(bytes.data() + packed, upload.data, upload.dataSize);
                block = UploadScatter::Describe(block, packed, upload);
                packed += upload.dataSize;
                continue;
            }
            CpuCacheProfile::CopyNonTemporal(bytes.data() + at, upload.data, upload.dataSize);
            if (upload.handle != batchHandle) copyAlone();
            batchHandle = upload.handle;
            copyRegionsScratch.push_back(VkBufferCopy{baseOffset + at, upload.offset, upload.dataSize});
            at += upload.dataSize;
        }
        copyAlone();
        if (blocks != 0u) {
            scatter->Record(commands, staging->Handle(), baseOffset, gathered, blocks);
            scattered = true;
            scatterBlocks += blocks;
        }
        if (!suballoc || kept.empty() || kept.back() != staging) kept.push_back(std::move(staging));
        chunkStart = chunkEnd;
    }
    if (scattered) {
        kept.push_back(scatter);
        ++scatterJobs;
    }
    Graphics::RecordMemoryBarrier(*context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT | (scattered ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0u), ResidentStages, VK_ACCESS_TRANSFER_WRITE_BIT | (scattered ? VK_ACCESS_SHADER_WRITE_BIT : 0u), ResidentAccess);
    if (recorder != nullptr) {
        recorder->EndGpuTiming(timing, uploadBytes);
        recorder->MarkCovered(ResidentAccess);
    }
    recordedUploads += taken.size();
    recordedBytes += uploadBytes;
    return taken.size();
}

}
