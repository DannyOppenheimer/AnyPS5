#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_KNOWNBUFFERS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_KNOWNBUFFERS_HPP

#include "Recompiler.hpp"
#include <cstdint>
#include <span>
#include <vector>

namespace ShaderRecompiler {
struct CompiledShaderInfo;
struct IrResourcePlan;
}

namespace AgcDriver::Unified {

struct SpirvKnownBufferAnalysis {
    std::uint64_t writeOnlyMask = 0;
    bool unattributedRead = false;
    bool unattributedStore = false;
    std::uint64_t readMask = 0;
    std::uint64_t storedMask = 0;
    bool hasPhysicalPointers = false;
    bool bindlessDescriptorRead = false;
};
struct KnownBufferGuestBase {
    std::uint32_t knownIndex = 0;
    bool flattenedSrt = false;
    bool full64 = false;
    std::uint32_t lowDword = 0;
    std::uint32_t highDword = 0;
};
std::vector<KnownBufferGuestBase> CollectKnownBufferGuestBases(const ShaderRecompiler::CompiledShaderInfo& info, const ShaderRecompiler::IrResourcePlan* plan);
SpirvKnownBufferAnalysis SpirvAnalyzeKnownBuffers(std::span<const std::uint32_t> words, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases = {});
SpirvKnownBufferAnalysis ShaderAnalyzeKnownBuffers(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases = {});
std::uint64_t SpirvKnownBufferWriteOnlyMask(std::span<const std::uint32_t> words, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases = {});
std::uint64_t ShaderKnownBufferWriteOnlyMask(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownBufferDword, std::uint32_t knownBufferCount, std::span<const KnownBufferGuestBase> guestBases = {});

}

#endif
