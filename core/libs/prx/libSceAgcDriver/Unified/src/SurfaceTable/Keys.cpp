#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

bool WatchesRecords() {
    return watchesLife();
}

void WatchRecord(const char* event, const Surface& surface, const std::string& detail) {
    watchLife(event, surface, detail);
}

std::optional<ImageKey> KeyOf(std::span<const std::uint32_t, 8> words, std::string& reason) {
    Graphics::GuestTextureResource resource{};
    try {
        resource = Graphics::DecodeTextureResource(words);
    } catch (const std::exception& error) {
        reason = std::string("image decode: ") + error.what();
        return std::nullopt;
    }
    return KeyOf(resource, reason);
}

bool HoldsImage(const SurfaceKey& held, const SurfaceKey& wanted) {
    if (held == wanted) return true;
    auto part = held;
    part.address = wanted.address;
    part.bytes = wanted.bytes;
    part.depth = wanted.depth;
    part.dimension = wanted.dimension;
    part.pipeBankXor = wanted.pipeBankXor;
    return part == wanted && held.address <= wanted.address && wanted.address + wanted.bytes <= held.address + held.bytes;
}

std::optional<ImageKey> KeyOf(const Graphics::GuestTextureResource& resource, std::string& reason) {
    std::uint64_t bytes = 0;
    try {
        bytes = Graphics::SurfaceGuestBytes(resource);
    } catch (const std::exception& error) {
        reason = std::string("image size: ") + error.what();
        return std::nullopt;
    }
    if (resource.baseAddress == 0u || bytes == 0u) {
        reason = "image without memory";
        return std::nullopt;
    }
    const std::uint32_t samples = std::max(resource.samples, 1u);
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        reason = "multisampled image";
        return std::nullopt;
    }
    if (resource.fmaskCmaskAddress != 0u && samples == 1u) {
        reason = "multisampled image";
        return std::nullopt;
    }
    ImageKey key;
    key.surface = {resource.baseAddress, bytes, resource.format, static_cast<std::uint32_t>(resource.tileMode), static_cast<std::uint32_t>(resource.dimension), resource.width, resource.height, resource.depthOrLastArray, std::max(resource.mipCount, resource.allocatedMipCount), resource.pipeBankXor, resource.gcnPitch != 0u ? resource.gcnPitch : resource.linearPitch, samples};
    const auto swizzle = static_cast<std::uint32_t>(resource.dstSelX) | static_cast<std::uint32_t>(resource.dstSelY) << 4u | static_cast<std::uint32_t>(resource.dstSelZ) << 8u | static_cast<std::uint32_t>(resource.dstSelW) << 12u | static_cast<std::uint32_t>(resource.bcSwizzle) << 16u;
    key.view = {resource.baseLevel, resource.lastLevel, resource.baseArray, resource.depthOrLastArray, swizzle, resource.format, resource.minLod};
    return key;
}

std::size_t SurfaceTable::KeyHash::operator()(const SurfaceKey& key) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
    mix(key.address);
    mix(key.bytes);
    mix(key.format);
    mix(key.tileMode);
    mix(key.dimension);
    mix(key.width);
    mix(key.height);
    mix(key.depth);
    mix(key.mips);
    mix(key.pipeBankXor);
    mix(key.pitch);
    if (key.samples != 1u) mix(key.samples);
    return static_cast<std::size_t>(hash);
}

SurfaceTable::ShapeKey SurfaceTable::shapeOf(const SurfaceKey& key) noexcept {
    return {key.bytes, key.format, key.tileMode, key.dimension, key.width, key.height, key.depth, key.mips, key.pitch, key.samples};
}

std::size_t SurfaceTable::ShapeKeyHash::operator()(const ShapeKey& key) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
    mix(key.bytes);
    mix(key.format);
    mix(key.tileMode);
    mix(key.dimension);
    mix(key.width);
    mix(key.height);
    mix(key.depth);
    mix(key.mips);
    mix(key.pitch);
    if (key.samples != 1u) mix(key.samples);
    return static_cast<std::size_t>(hash);
}

bool SameBacking(const SurfaceKey& left, const SurfaceKey& right) {
    if (left == right) return true;
    if (left.address != right.address || left.bytes != right.bytes || left.tileMode != right.tileMode || left.width != right.width || left.height != right.height || left.mips != right.mips || left.pipeBankXor != right.pipeBankXor || left.pitch != right.pitch || left.samples != right.samples) return false;
    const auto flat = [](std::uint32_t dimension) { return dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2D) || dimension == static_cast<std::uint32_t>(Graphics::TextureDimension::k2DArray); };
    if (left.dimension != right.dimension && !(flat(left.dimension) && flat(right.dimension) && left.depth == right.depth)) return false;
    if (CompressedSiblings(left.format, right.format)) return true;
    return Graphics::BlockWidth(left.format) == 1u && Graphics::BlockWidth(right.format) == 1u && Graphics::BytesPerElement(left.format) == Graphics::BytesPerElement(right.format);
}

bool MayServe(const SurfaceKey& made, const SurfaceKey& asked) {
    if (SameBacking(made, asked)) return true;
    return made.address == asked.address && made.format == asked.format && made.tileMode == asked.tileMode && made.width == asked.width && made.height == asked.height && made.mips == asked.mips && made.samples == asked.samples;
}

bool SameBlockTexels(const SurfaceKey& left, const SurfaceKey& right) {
    if (left.address != right.address || left.bytes != right.bytes || left.mips != right.mips || left.samples != right.samples) return false;
    const auto leftBlock = Graphics::BlockWidth(left.format);
    const auto rightBlock = Graphics::BlockWidth(right.format);
    if ((leftBlock == 1u) == (rightBlock == 1u) || Graphics::BytesPerElement(left.format) != Graphics::BytesPerElement(right.format)) return false;
    const auto& blocks = leftBlock != 1u ? left : right;
    const auto& texels = leftBlock != 1u ? right : left;
    const auto edge = std::max(leftBlock, rightBlock);
    return (blocks.width + edge - 1u) / edge == texels.width && (blocks.height + edge - 1u) / edge == texels.height;
}

std::shared_ptr<DeviceSurface> SurfaceDevice::CreateFromResource(const SurfaceKey&, const Graphics::GuestTextureResource&, std::string& reason) {
    reason = "surface device cannot create from a resource";
    return nullptr;
}

}
