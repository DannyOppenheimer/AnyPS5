#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_READLISTS_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_READLISTS_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "ImageTableAbi.hpp"
#include "Optimization/SrtWalker.hpp"
#include "Optimization/SrtWalker/SrtTape.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace AgcDriver::Unified::ReadLists {

namespace {

constexpr std::uint64_t AddressMask = 0x0000ffffffffffffull;

constexpr std::uint32_t MaxDepth = 1024;

bool isRead(NodeOp op) {
    return op == NodeOp::Read || op == NodeOp::ReadConstBuffer;
}

std::uint64_t mixHash(std::uint64_t hash, std::uint64_t value) {
    hash ^= value;
    hash *= 0x100000001b3ull;
    return hash;
}

const std::vector<std::uint32_t>& keyMasksOf(const ReadList& list) {
    return list.keyMasks.empty() ? list.shape->keyMasks : list.keyMasks;
}

std::uint64_t computeSignature(const ReadList& list, bool includeImageAddresses) {
    const auto& shape = *list.shape;
    const auto& learned = list.learned;
    const auto& masks = keyMasksOf(list);
    std::uint64_t signature = mixHash(0xcbf29ce484222325ull, reinterpret_cast<std::uintptr_t>(&shape));
    for (std::size_t leaf = 0; leaf < learned.size(); ++leaf) {
        const auto kind = shape.kinds[leaf];
        if (kind == LeafKind::Pass) continue;
        const auto mask = masks[leaf];
        signature = mixHash(signature, (static_cast<std::uint64_t>(leaf) << 40u) | (static_cast<std::uint64_t>(kind) << 33u) | ((learned[leaf] & ~mask) == 0u ? (std::uint64_t{1} << 32u) : 0u) | (learned[leaf] & mask));
        if (includeImageAddresses && kind == LeafKind::Image) signature = mixHash(signature, learned[leaf]);
    }
    return signature;
}

std::atomic<bool> allBranches{false};

}

}

#endif
