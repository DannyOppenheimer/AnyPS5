#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWINPUTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWINPUTS_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <cstdint>
#include <span>

namespace AgcDriver::Unified::DrawInputs {

inline constexpr std::uint64_t KnownBufferLimitBytes = 1024ull << 20u;
inline constexpr std::uint64_t KnownCopyLimitBytes = 64ull << 10u;
inline constexpr std::uint64_t InputCopyLimitBytes = 64ull << 10u;

[[nodiscard]] std::uint64_t WrittenCopyLimit();
[[nodiscard]] std::uint64_t VertexAddress(const ShaderRecompiler::VertexAttribute& attribute);
[[nodiscard]] std::uint64_t UnclampedEnd(const ShaderRecompiler::VertexAttribute& attribute, std::uint64_t address, std::uint64_t end);
[[nodiscard]] std::uint64_t StreamClamped(std::uint64_t address, std::uint64_t end, std::uint64_t extended);
[[nodiscard]] bool ShaderDataBinding(const Resolve::ResolvedStage& stage, std::uint32_t index);
[[nodiscard]] bool HasShaderData(const ShaderRecompiler::RecompileResult& result);
[[nodiscard]] std::span<const std::uint32_t> WordsOf(const ShaderRecompiler::TemplateWords& stageWords, const Resolve::StageProgram& program, std::uint32_t index);

}

#endif
