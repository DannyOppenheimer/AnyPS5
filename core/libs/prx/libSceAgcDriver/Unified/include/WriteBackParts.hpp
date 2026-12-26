#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_WRITEBACKPARTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_WRITEBACKPARTS_HPP

#include "prx/libSceAgcDriver/Graphics/include/TextureDetiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Images {

using GuestSpans = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

inline constexpr std::uint64_t WriteBackBlockBytes = 0x10000;

struct WriteBackPart {
    std::uint32_t level = 0;
    std::uint32_t layer = 0;
    Graphics::DetileWindow window;
};

GuestSpans TakeAskedBlocks(GuestSpans& live, std::span<const std::pair<std::uint64_t, std::uint64_t>> asked, std::uint64_t blockBytes = WriteBackBlockBytes);
bool SplitWriteBack(const Graphics::SurfaceGeometry& geometry, Graphics::TextureTileMode mode, std::uint32_t elementBytes, std::uint32_t layers, std::uint32_t pipeBankXor, std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::vector<WriteBackPart>& parts);

}

#endif
