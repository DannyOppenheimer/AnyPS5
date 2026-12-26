#include "prx/libSceAgcDriver/Unified/include/WriteBackParts.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include <algorithm>

namespace AgcDriver::Unified::Images {

namespace {

bool boundRectangle(const Graphics::TileMipLayout& mip, Graphics::TextureTileMode mode, std::uint32_t elementBytes, std::uint64_t low, std::uint64_t high, Graphics::DetileWindow& window) {
    if (mip.tail || mip.gcnSplitStride != 0u || Graphics::IsGcnTiled(mode)) return true;
    if (mode == Graphics::TextureTileMode::kLinear) {
        if (mip.pitchBytes == 0u) return true;
        window.rowBegin = static_cast<std::uint32_t>(low / mip.pitchBytes);
        window.rowEnd = static_cast<std::uint32_t>((high - 1u) / mip.pitchBytes) + 1u;
        return window.rowBegin < mip.height;
    }
    const auto block = Graphics::ThinBlockLayout(mode, elementBytes);
    if (block[0] == 0u || mip.blocksPerRow == 0u) return true;
    const auto firstBlock = low / block[0];
    const auto lastBlock = (high - 1u) / block[0];
    const auto firstRow = static_cast<std::uint32_t>(firstBlock / mip.blocksPerRow);
    const auto lastRow = static_cast<std::uint32_t>(lastBlock / mip.blocksPerRow);
    window.rowBegin = firstRow * block[2];
    window.rowEnd = (lastRow + 1u) * block[2];
    if (firstRow == lastRow) {
        window.columnBegin = static_cast<std::uint32_t>(firstBlock % mip.blocksPerRow) * block[1];
        window.columnEnd = static_cast<std::uint32_t>(lastBlock % mip.blocksPerRow + 1u) * block[1];
    }
    return window.rowBegin < mip.height && window.columnBegin < mip.width;
}

}

GuestSpans TakeAskedBlocks(GuestSpans& live, std::span<const std::pair<std::uint64_t, std::uint64_t>> asked, std::uint64_t blockBytes) {
    GuestSpans taken;
    if (live.empty()) return taken;
    GuestSpans blocks;
    for (const auto& [address, size] : asked) {
        if (size == 0u) continue;
        const auto end = address + size;
        const auto begin = address - address % blockBytes;
        const auto over = end % blockBytes;
        const auto rounded = over == 0u ? end : end + (blockBytes - over);
        const bool touches = std::ranges::any_of(live, [&](const auto& piece) { return address < piece.second && piece.first < end; });
        if (touches) blocks.emplace_back(begin, rounded);
    }
    if (blocks.empty()) return taken;
    std::ranges::sort(blocks);
    std::size_t merged = 0;
    for (std::size_t index = 1; index < blocks.size(); ++index) {
        if (blocks[index].first <= blocks[merged].second) blocks[merged].second = std::max(blocks[merged].second, blocks[index].second);
        else blocks[++merged] = blocks[index];
    }
    blocks.resize(merged + 1u);
    GuestSpans kept;
    kept.reserve(live.size() + blocks.size());
    for (const auto& [liveBegin, liveEnd] : live) {
        auto at = liveBegin;
        for (const auto& [begin, end] : blocks) {
            if (end <= at) continue;
            if (begin >= liveEnd) break;
            if (begin > at) kept.emplace_back(at, begin);
            const auto from = std::max(begin, at);
            const auto to = std::min(end, liveEnd);
            taken.emplace_back(from, to);
            at = to;
            if (at == liveEnd) break;
        }
        if (at < liveEnd) kept.emplace_back(at, liveEnd);
    }
    live = std::move(kept);
    return taken;
}

bool SplitWriteBack(const Graphics::SurfaceGeometry& geometry, Graphics::TextureTileMode mode, std::uint32_t elementBytes, std::uint32_t layers, std::uint32_t pipeBankXor, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<WriteBackPart>& parts) {
    parts.clear();
    if (elementBytes == 0u || geometry.thick || geometry.imageDepth > 1u) return false;
    for (std::uint32_t level = 0; level < geometry.mips.size(); ++level) {
        const auto& mip = geometry.mips[level];
        const auto mipMode = Graphics::MipTileMode(mode, mip);
        for (std::uint32_t layer = 0; layer < layers; ++layer) {
            if (!geometry.HasLayer(level, layer)) continue;
            const auto sliceBegin = geometry.GuestOffset(layer, mip);
            const auto sliceEnd = sliceBegin + mip.tiledSize;
            for (const auto& [begin, end] : spans) {
                if (end <= sliceBegin || sliceEnd <= begin || begin >= end) continue;
                const auto low = std::max(begin, sliceBegin) - sliceBegin;
                const auto high = std::min(end, sliceEnd) - sliceBegin;
                if (low % elementBytes != 0u || (high % elementBytes != 0u && high != mip.tiledSize) || high > 0xfffffffeull) return false;
                WriteBackPart part{level, layer, {}};
                part.window.pipeBankXor = pipeBankXor;
                if (low != 0u || high != mip.tiledSize) {
                    part.window.rangeBegin = static_cast<std::uint32_t>(low);
                    part.window.rangeEnd = static_cast<std::uint32_t>(high);
                    if (!boundRectangle(mip, mipMode, elementBytes, low, high, part.window)) continue;
                }
                parts.push_back(part);
            }
        }
    }
    return true;
}

}
