#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

std::uint32_t floatBits(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

bool halfToFloatBits(std::uint16_t raw, std::uint32_t& bits) {
    const std::uint32_t sign = (static_cast<std::uint32_t>(raw) >> 15u) & 1u;
    const std::uint32_t exp = (static_cast<std::uint32_t>(raw) >> 10u) & 0x1fu;
    std::uint32_t mant = static_cast<std::uint32_t>(raw) & 0x3ffu;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign << 31u;
            return true;
        }
        std::uint32_t e = 113u;
        while ((mant & 0x400u) == 0u) {
            mant <<= 1u;
            --e;
        }
        mant &= 0x3ffu;
        bits = (sign << 31u) | (e << 23u) | (mant << 13u);
        return true;
    }
    if (exp == 31u) {
        if (mant != 0u) return false;
        bits = (sign << 31u) | 0x7f800000u;
        return true;
    }
    bits = (sign << 31u) | ((exp + 112u) << 23u) | (mant << 13u);
    return true;
}

bool ufloatToFloatBits(std::uint32_t raw, std::uint32_t mantBits, std::uint32_t& bits) {
    const std::uint32_t exp = raw >> mantBits;
    const std::uint32_t mant = raw & ((1u << mantBits) - 1u);
    if (exp == 0u) {
        if (mant == 0u) {
            bits = 0u;
            return true;
        }
        const float value = static_cast<float>(mant) / static_cast<float>(1u << (14u + mantBits));
        bits = floatBits(value);
        return true;
    }
    if (exp == 31u) {
        if (mant != 0u) return false;
        bits = 0x7f800000u;
        return true;
    }
    bits = ((exp + 112u) << 23u) | (mant << (23u - mantBits));
    return true;
}

bool unpackAttachmentColor(VkFormat attachFormat, std::span<const std::byte> texel, std::uint32_t (&out)[4], std::uint32_t& kindIndex) {
    std::memset(out, 0, sizeof(out));
    const auto u8At = [&](std::size_t idx) -> std::uint8_t { return static_cast<std::uint8_t>(texel[idx]); };
    const auto u16At = [&](std::size_t idx) -> std::uint16_t {
        std::uint16_t v = 0;
        std::memcpy(&v, texel.data() + idx * 2u, 2u);
        return v;
    };
    const auto u32At = [&](std::size_t idx) -> std::uint32_t {
        std::uint32_t v = 0;
        std::memcpy(&v, texel.data() + idx * 4u, 4u);
        return v;
    };
    const auto unpackUnorm8 = [&](std::size_t channels, bool bgra) {
        if (texel.size() < channels) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const std::size_t dst = bgra ? (c == 0u ? 2u : c == 2u ? 0u : c) : c;
            out[dst] = floatBits(static_cast<float>(u8At(c)) / 255.0f);
        }
        return true;
    };
    const auto unpackSnorm8 = [&](std::size_t channels) {
        if (texel.size() < channels) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const auto s = static_cast<std::int8_t>(u8At(c));
            if (s == -128) return false;
            out[c] = floatBits(static_cast<float>(s) / 127.0f);
        }
        return true;
    };
    const auto unpackUint8 = [&](std::size_t channels) {
        if (texel.size() < channels) return false;
        kindIndex = 1u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(u8At(c));
        return true;
    };
    const auto unpackSint8 = [&](std::size_t channels) {
        if (texel.size() < channels) return false;
        kindIndex = 2u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(u8At(c))));
        return true;
    };
    const auto unpackUnorm16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = floatBits(static_cast<float>(u16At(c)) / 65535.0f);
        return true;
    };
    const auto unpackSnorm16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const auto s = static_cast<std::int16_t>(u16At(c));
            if (s == -32768) return false;
            out[c] = floatBits(static_cast<float>(s) / 32767.0f);
        }
        return true;
    };
    const auto unpackUint16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 1u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(u16At(c));
        return true;
    };
    const auto unpackSint16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 2u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(u16At(c))));
        return true;
    };
    const auto unpackFloat16 = [&](std::size_t channels) {
        if (texel.size() < channels * 2u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            if (!halfToFloatBits(u16At(c), out[c])) return false;
        }
        return true;
    };
    const auto unpackUint32 = [&](std::size_t channels) {
        if (texel.size() < channels * 4u) return false;
        kindIndex = 1u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = u32At(c);
        return true;
    };
    const auto unpackSint32 = [&](std::size_t channels) {
        if (texel.size() < channels * 4u) return false;
        kindIndex = 2u;
        for (std::size_t c = 0; c < channels; ++c) out[c] = u32At(c);
        return true;
    };
    const auto unpackFloat32 = [&](std::size_t channels) {
        if (texel.size() < channels * 4u) return false;
        kindIndex = 0u;
        for (std::size_t c = 0; c < channels; ++c) {
            const std::uint32_t w = u32At(c);
            if ((w & 0x7fffffffu) > 0x7f800000u) return false;
            out[c] = w;
        }
        return true;
    };
    switch (attachFormat) {
        case VK_FORMAT_R8_UNORM: return unpackUnorm8(1u, false);
        case VK_FORMAT_R8_SNORM: return unpackSnorm8(1u);
        case VK_FORMAT_R8_UINT: return unpackUint8(1u);
        case VK_FORMAT_R8_SINT: return unpackSint8(1u);
        case VK_FORMAT_R8G8_UNORM: return unpackUnorm8(2u, false);
        case VK_FORMAT_R8G8_SNORM: return unpackSnorm8(2u);
        case VK_FORMAT_R8G8_UINT: return unpackUint8(2u);
        case VK_FORMAT_R8G8_SINT: return unpackSint8(2u);
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return unpackUnorm8(4u, false);
        case VK_FORMAT_B8G8R8A8_UNORM: return unpackUnorm8(4u, true);
        case VK_FORMAT_R8G8B8A8_SNORM: return unpackSnorm8(4u);
        case VK_FORMAT_R8G8B8A8_UINT: return unpackUint8(4u);
        case VK_FORMAT_R8G8B8A8_SINT: return unpackSint8(4u);
        case VK_FORMAT_R16_UNORM: return unpackUnorm16(1u);
        case VK_FORMAT_R16_SNORM: return unpackSnorm16(1u);
        case VK_FORMAT_R16_UINT: return unpackUint16(1u);
        case VK_FORMAT_R16_SINT: return unpackSint16(1u);
        case VK_FORMAT_R16_SFLOAT: return unpackFloat16(1u);
        case VK_FORMAT_R16G16_UNORM: return unpackUnorm16(2u);
        case VK_FORMAT_R16G16_SNORM: return unpackSnorm16(2u);
        case VK_FORMAT_R16G16_UINT: return unpackUint16(2u);
        case VK_FORMAT_R16G16_SINT: return unpackSint16(2u);
        case VK_FORMAT_R16G16_SFLOAT: return unpackFloat16(2u);
        case VK_FORMAT_R16G16B16A16_UNORM: return unpackUnorm16(4u);
        case VK_FORMAT_R16G16B16A16_SNORM: return unpackSnorm16(4u);
        case VK_FORMAT_R16G16B16A16_UINT: return unpackUint16(4u);
        case VK_FORMAT_R16G16B16A16_SINT: return unpackSint16(4u);
        case VK_FORMAT_R16G16B16A16_SFLOAT: return unpackFloat16(4u);
        case VK_FORMAT_R32_UINT: return unpackUint32(1u);
        case VK_FORMAT_R32_SINT: return unpackSint32(1u);
        case VK_FORMAT_R32_SFLOAT: return unpackFloat32(1u);
        case VK_FORMAT_R32G32_UINT: return unpackUint32(2u);
        case VK_FORMAT_R32G32_SINT: return unpackSint32(2u);
        case VK_FORMAT_R32G32_SFLOAT: return unpackFloat32(2u);
        case VK_FORMAT_R32G32B32A32_UINT: return unpackUint32(4u);
        case VK_FORMAT_R32G32B32A32_SINT: return unpackSint32(4u);
        case VK_FORMAT_R32G32B32A32_SFLOAT: return unpackFloat32(4u);
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: {
            if (texel.size() < 4u) return false;
            kindIndex = 0u;
            const std::uint32_t w = u32At(0u);
            return ufloatToFloatBits(w & 0x7ffu, 6u, out[0]) && ufloatToFloatBits((w >> 11u) & 0x7ffu, 6u, out[1]) && ufloatToFloatBits((w >> 22u) & 0x3ffu, 5u, out[2]);
        }
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: {
            if (texel.size() < 4u) return false;
            kindIndex = 0u;
            const std::uint32_t w = u32At(0u);
            const bool bgra = attachFormat == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
            const std::uint32_t c0 = floatBits(static_cast<float>(w & 0x3ffu) / 1023.0f);
            const std::uint32_t c1 = floatBits(static_cast<float>((w >> 10u) & 0x3ffu) / 1023.0f);
            const std::uint32_t c2 = floatBits(static_cast<float>((w >> 20u) & 0x3ffu) / 1023.0f);
            const std::uint32_t c3 = floatBits(static_cast<float>((w >> 30u) & 0x3u) / 3.0f);
            out[0] = bgra ? c2 : c0;
            out[1] = c1;
            out[2] = bgra ? c0 : c2;
            out[3] = c3;
            return true;
        }
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: {
            if (texel.size() < 4u) return false;
            kindIndex = 1u;
            const std::uint32_t w = u32At(0u);
            out[0] = w & 0x3ffu;
            out[1] = (w >> 10u) & 0x3ffu;
            out[2] = (w >> 20u) & 0x3ffu;
            out[3] = (w >> 30u) & 0x3u;
            return true;
        }
        default: return false;
    }
}

}

}
