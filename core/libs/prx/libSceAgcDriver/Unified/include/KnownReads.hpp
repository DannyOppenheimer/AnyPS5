#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_KNOWNREADS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_KNOWNREADS_HPP

#include "IntermediateRepresentation/IrMetadata/ShaderInfo.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace AgcDriver::Unified::KnownReads {

using Block = std::array<std::byte, ShaderRecompiler::KnownBuffer::FixedReadLimitBytes>;

[[nodiscard]] inline std::uint64_t FixedBytes(std::span<const ShaderRecompiler::KnownBuffer> buffers, std::size_t index) {
    return index < buffers.size() && !buffers[index].written ? buffers[index].fixedBytes : 0u;
}

[[nodiscard]] inline bool EndsInsideFixedReads(std::uint64_t bytes, std::uint64_t fixedBytes) {
    return bytes != 0u && bytes < fixedBytes;
}

[[nodiscard]] inline std::span<const std::byte> ZeroPadded(std::span<const std::byte> bytes, std::uint64_t fixedBytes, Block& block) {
    const auto size = std::min<std::size_t>(static_cast<std::size_t>(fixedBytes), block.size());
    const auto kept = std::min(bytes.size(), size);
    std::ranges::copy(bytes.first(kept), block.begin());
    std::fill(block.begin() + static_cast<std::ptrdiff_t>(kept), block.begin() + static_cast<std::ptrdiff_t>(size), std::byte{0});
    return std::span<const std::byte>(block).first(size);
}

}

#endif
