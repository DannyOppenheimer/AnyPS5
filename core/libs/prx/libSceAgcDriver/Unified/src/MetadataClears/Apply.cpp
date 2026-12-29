#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

bool MetadataClears::CanApplyOptimal(std::uint64_t address, const VulkanSurface& surface) const {
    if (surface.Volume() || surface.Compressed() || !surface.Attachable() || surface.SupportsStorage()) return false;
    const VkFormat attachFormat = linearAttachFormat(surface.Format());
    if (!surface.AllowsFormat(attachFormat)) return false;
    const auto elementBytes = Graphics::BytesPerElement(surface.Resource().format);
    if (elementBytes == 0u || elementBytes > 16u) return false;
    const auto slices = surface.Slices(0u);
    if (slices == 0u || slices > MaxOptimalSlices) return false;
    Target target;
    {
        std::shared_lock lock(mutex);
        const auto found = targets.find(address);
        if (found == targets.end() || (!found->second.dccPending && !found->second.cmaskPending)) return false;
        target = found->second;
    }
    if (target.cmaskPending && slices != 1u) return false;
    std::uint32_t unpacked[4]{};
    std::uint32_t kindIndex = 0u;
    if (target.cmaskPending) {
        std::array<std::byte, 16> texel{};
        std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
        if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), unpacked, kindIndex)) return false;
    }
    if (target.dccPending) {
        const Graphics::DccKeys codes[4] = {Graphics::DccKeys::Clear0000, Graphics::DccKeys::Clear0001, Graphics::DccKeys::Clear1110, Graphics::DccKeys::Clear1111};
        std::array<std::byte, 16> texel{};
        for (std::size_t slot = 0; slot < 4u; ++slot) {
            if (!Graphics::FillDccClear(target.format, codes[slot], target.alphaOnMsb, std::span(texel.data(), elementBytes))) return false;
            if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), unpacked, kindIndex)) return false;
        }
        texel.fill(std::byte{0});
        std::memcpy(texel.data(), target.clearWords.data(), std::min<std::size_t>(sizeof(target.clearWords), elementBytes));
        if (!unpackAttachmentColor(attachFormat, std::span(texel.data(), elementBytes), unpacked, kindIndex)) return false;
    }
    return true;
}

bool MetadataClears::Apply(Graphics::Recorder& recorder, std::uint64_t address, VulkanSurface& surface, std::string& reason) {
    Target target;
    {
        std::lock_guard lock(mutex);
        const auto found = targets.find(address);
        if (found == targets.end() || (!found->second.dccPending && !found->second.cmaskPending)) return false;
        target = found->second;
        setPending(address, found->second, false, false);
    }
    const bool slices = surface.Volume() || std::max(surface.Geometry().imageLayers, 1u) != 1u;
    if (surface.Compressed() || (slices && target.cmaskPending)) {
        reason = surface.Compressed() ? "record is compressed" : target.cmaskPending ? "CMASK clear of a layered or volume record" : "record is layered or a volume";
        std::lock_guard lock(mutex);
        counts.refused++;
        return false;
    }
    const bool useOptimal = !surface.SupportsStorage();
    bool applied = false;
    try {
        if (target.cmaskPending) applied = (useOptimal ? applyCmaskOptimal(recorder, target, surface, reason) : applyCmask(recorder, target, surface, reason)) || applied;
        if (target.dccPending) applied = (useOptimal ? applyDccOptimal(recorder, target, surface, reason) : applyDcc(recorder, target, surface, reason)) || applied;
    } catch (const std::exception& error) {
        reason = std::string("metadata clear: ") + error.what();
        applied = false;
    }
    if (useOptimal && !surface.OptimalLayout() && surface.CurrentLayout() == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) surface.EnsureLayout(recorder.Commands(), VK_IMAGE_LAYOUT_GENERAL);
    if (!reason.empty()) {
        std::lock_guard lock(mutex);
        counts.refused++;
    }
    return applied;
}

bool MetadataClears::applyCmask(Graphics::Recorder& recorder, const Target& target, VulkanSurface& surface, std::string& reason) {
    RouteMemory::OwnedSpan span;
    if (!RouteMemory::ServeOwned(context, target.cmask, target.cmaskBytes, &span) || span.handle == 0u || target.cmask < span.origin) {
        reason = notResident("CMASK", target.cmask, target.cmaskBytes);
        return false;
    }
    const auto serial = recorder.OpenBatchSerial();
    if (serial != batch) {
        detiler->BeginBatch();
        batch = serial;
    }
    const auto commands = recorder.Commands();
    surface.EnsureGeneral(commands);
    const auto& resource = surface.Resource();
    const auto elementBytes = Graphics::BytesPerElement(resource.format);
    detiler->DispatchCmaskClear(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), target.cmask - span.origin, target.cmaskBytes, surface.StorageView(0u, 0u, elementBytes), resource.width, resource.height, elementBytes, target.clearWords, true);
    expand(recorder, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), target.cmask, target.cmask - span.origin, target.cmaskBytes);
    std::lock_guard lock(mutex);
    counts.cmaskApplied++;
    return true;
}

void MetadataClears::expand(Graphics::Recorder& recorder, VkBuffer buffer, std::uint64_t address, std::uint64_t offset, std::uint64_t bytes) {
    const auto whole = bytes & ~std::uint64_t{3u};
    if (whole == 0u || (offset & 3u) != 0u) return;
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, GuestShaderStages(context), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, buffer, offset, whole, 0xffffffffu);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, shaderConsumers(context), VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    std::lock_guard lock(mutex);
    expanded.emplace_back(address, whole);
    counts.expanded++;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> MetadataClears::TakeExpanded() {
    std::lock_guard lock(mutex);
    return std::exchange(expanded, {});
}

}
