#include "prx/libSceAgcDriver/Unified/include/UploadScatter.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Unified/shaders/UploadScatter_spv.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified {

namespace {

constexpr std::uint32_t MaxGroups = 65535u;
constexpr std::size_t TableAlignment = 16u;

struct Push {
    VkDeviceAddress table = 0;
    VkDeviceAddress data = 0;
    std::uint32_t first = 0;
};

constexpr std::uint32_t PushBytes = 2u * sizeof(VkDeviceAddress) + sizeof(std::uint32_t);

}

bool UploadScatter::Fits(const FlatUpload& upload) {
    return upload.dataSize != 0u && upload.dataSize <= LargestPiece && upload.device != 0u && ((upload.device | upload.dataSize) % sizeof(std::uint32_t)) == 0u;
}

std::uint32_t UploadScatter::BlocksOf(const FlatUpload& upload) {
    return static_cast<std::uint32_t>((upload.dataSize + BlockBytes - 1u) / BlockBytes);
}

std::uint32_t UploadScatter::BlocksOf(const MaskedUpload& upload) {
    std::uint32_t blocks = 0;
    for (std::size_t at = 0; at < upload.mask.size(); at += MaskBytes / sizeof(std::uint32_t)) {
        blocks += std::any_of(upload.mask.begin() + static_cast<std::ptrdiff_t>(at), upload.mask.begin() + static_cast<std::ptrdiff_t>(at + MaskBytes / sizeof(std::uint32_t)), [](std::uint32_t bits) { return bits != 0u; }) ? 1u : 0u;
    }
    return blocks;
}

std::size_t UploadScatter::TableOffset(std::size_t gathered) {
    return (gathered + TableAlignment - 1u) & ~(TableAlignment - 1u);
}

bool UploadScatter::Holds(std::size_t gathered, std::uint32_t blocks) {
    return blocks >= FewestBlocks && TableOffset(gathered) + blocks * sizeof(Block) <= ScratchBytes;
}

UploadScatter::Block* UploadScatter::Describe(Block* next, std::size_t source, const FlatUpload& upload) {
    for (std::size_t at = 0; at < upload.dataSize; at += BlockBytes) {
        const auto bytes = std::min(BlockBytes, upload.dataSize - at);
        *next++ = {static_cast<std::uint32_t>((source + at) / sizeof(std::uint32_t)), static_cast<std::uint32_t>(bytes / sizeof(std::uint32_t)), upload.device + at};
    }
    return next;
}

UploadScatter::Block* UploadScatter::Describe(Block* next, std::byte* gathered, std::size_t source, std::span<const MaskedUpload> uploads) {
    constexpr auto MaskWords = MaskBytes / sizeof(std::uint32_t);
    for (const auto& upload : uploads) {
        for (std::size_t part = 0; part < PageBytes / BlockBytes; ++part) {
            const auto mask = std::span(upload.mask).subspan(part * MaskWords, MaskWords);
            if (std::ranges::none_of(mask, [](std::uint32_t bits) { return bits != 0u; })) continue;
            std::memcpy(gathered + source, upload.data + part * BlockBytes, BlockBytes);
            std::memcpy(gathered + source + BlockBytes, mask.data(), MaskBytes);
            *next++ = {static_cast<std::uint32_t>(source / sizeof(std::uint32_t)), static_cast<std::uint32_t>(BlockWords) | Masked, upload.device + part * BlockBytes};
            source += MaskedBytes;
        }
    }
    return next;
}

bool UploadScatter::KeepNewest(std::vector<FlatUpload>& uploads) {
    struct Place {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint32_t index = 0;
    };
    std::uint64_t last = 0;
    const bool ordered = std::ranges::all_of(uploads, [&](const FlatUpload& upload) { return upload.device >= std::exchange(last, upload.device + upload.dataSize); });
    if (ordered) return false;
    static FastTls<std::vector<Place>> placesTls;
    auto& places = placesTls.Get();
    places.clear();
    for (std::uint32_t index = 0; index < uploads.size(); ++index) places.push_back({uploads[index].device, uploads[index].device + uploads[index].dataSize, index});
    std::ranges::stable_sort(places, {}, &Place::begin);
    const auto overlapping = std::ranges::adjacent_find(places, [](const Place& left, const Place& right) { return right.begin < left.end; });
    if (overlapping == places.end()) return false;
    std::vector<FlatUpload> kept;
    kept.reserve(uploads.size() * 2u);
    std::vector<Place> open;
    std::uint32_t source = 0;
    const auto keep = [&](const Place& place, std::uint64_t begin, std::uint64_t end) {
        if (!kept.empty() && source == place.index && kept.back().device + kept.back().dataSize == begin) {
            kept.back().dataSize += static_cast<std::size_t>(end - begin);
            return;
        }
        const auto& upload = uploads[place.index];
        const auto offset = begin - upload.device;
        kept.push_back({upload.handle, upload.offset + offset, upload.guest + offset, upload.data + offset, static_cast<std::size_t>(end - begin), begin});
        source = place.index;
    };
    std::uint64_t at = 0;
    for (auto next = places.begin(); next != places.end() || !open.empty();) {
        if (open.empty()) at = next->begin;
        for (; next != places.end() && next->begin <= at; ++next) {
            open.push_back(*next);
            std::ranges::push_heap(open, {}, &Place::index);
        }
        const auto newest = open.front();
        if (newest.end <= at) {
            std::ranges::pop_heap(open, {}, &Place::index);
            open.pop_back();
            continue;
        }
        const auto until = next != places.end() ? std::min(newest.end, next->begin) : newest.end;
        keep(newest, at, until);
        at = until;
    }
    uploads.swap(kept);
    return true;
}

std::shared_ptr<UploadScatter> UploadScatter::Make(const Graphics::Context& context) {
    try {
        return std::make_shared<UploadScatter>(context);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-residency] uploads are copied piece by piece: %s\n", error.what());
        return nullptr;
    }
}

UploadScatter::UploadScatter(const Graphics::Context& context) : context(context) {
    VkShaderModule module = VK_NULL_HANDLE;
    try {
        scratch = std::make_unique<Graphics::Buffer>(context, ScratchBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, PushBytes};
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &push;
        Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &layoutInfo, nullptr, &layout), "vkCreatePipelineLayout upload scatter");
        module = Graphics::CreateShaderModule(context, UPLOAD_SCATTER_SPV, sizeof(UPLOAD_SCATTER_SPV), "vkCreateShaderModule upload scatter");
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.layout = layout;
        Graphics::Check(context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &info, nullptr, &pipeline), "vkCreateComputePipelines upload scatter");
        context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
    } catch (...) {
        if (module != VK_NULL_HANDLE) context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
        release();
        throw;
    }
}

UploadScatter::~UploadScatter() {
    release();
}

void UploadScatter::release() noexcept {
    if (pipeline != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline")(context.device, pipeline, nullptr);
    if (layout != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(context.device, layout, nullptr);
    pipeline = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
}

void UploadScatter::Record(VkCommandBuffer commands, VkBuffer staging, VkDeviceSize offset, std::size_t gathered, std::uint32_t blocks) {
    const auto table = TableOffset(gathered);
    const auto bytes = table + blocks * sizeof(Block);
    if (used + bytes > ScratchBytes) {
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        used = 0;
    }
    const VkBufferCopy region{offset, used, bytes};
    context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, staging, scratch->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    context.BindComputePipeline(commands, pipeline);
    const auto pushConstants = context.Resolved(&Graphics::DeviceFunctions::cmdPushConstants, "vkCmdPushConstants");
    const auto dispatch = context.Resolved(&Graphics::DeviceFunctions::cmdDispatch, "vkCmdDispatch");
    const auto address = scratch->DeviceAddress() + used;
    for (std::uint32_t first = 0; first < blocks; first += MaxGroups) {
        const Push push{address + table, address, first};
        pushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, PushBytes, &push);
        dispatch(commands, std::min(MaxGroups, blocks - first), 1, 1);
    }
    used = TableOffset(used + bytes);
}

}
