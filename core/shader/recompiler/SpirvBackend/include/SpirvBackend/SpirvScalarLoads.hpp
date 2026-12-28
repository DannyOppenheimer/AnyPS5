#ifndef CORE_SHADER_RECOMPILER_SPIRVBACKEND_SPIRVSCALARLOADS_HPP
#define CORE_SHADER_RECOMPILER_SPIRVBACKEND_SPIRVSCALARLOADS_HPP

#include "SpirvBackend/SpirvEmitterHelpers.hpp"
#include <cstdint>

namespace ShaderRecompiler::ScalarLoads {

[[nodiscard]] bool Short(const SpirvEmitterState& state, const IrValue& instruction, const MemoryInfo& memory);
[[nodiscard]] std::uint32_t EmitLoads(SpirvValueEmitContext& context, const IrValue& instruction, std::uint32_t count);

}

#endif
