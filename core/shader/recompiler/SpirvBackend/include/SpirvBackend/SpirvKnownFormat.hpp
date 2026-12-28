#ifndef CORE_SHADER_RECOMPILER_SPIRVBACKEND_SPIRVKNOWNFORMAT_HPP
#define CORE_SHADER_RECOMPILER_SPIRVBACKEND_SPIRVKNOWNFORMAT_HPP

#include "IntermediateRepresentation/IrMetadata/ResourcePlan.hpp"
#include "PipelineSpecialization.hpp"
#include "SpirvBackend/SpirvEmitterHelpers.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace ShaderRecompiler::KnownFormat {

inline constexpr std::uint32_t Words = PipelineSpecialization::KnownFormatWords;

using Constants = std::array<std::uint32_t, Words>;

enum class Code : std::uint32_t { Zero, IntegerOne, FloatOne, Word, Uint, Sint, Unorm, Snorm, Uscaled, Sscaled, Half, Float11, Float10, Count };

struct Output {
    Code code = Code::Zero;
    std::uint32_t shift = 0;
    std::uint32_t width = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;

    [[nodiscard]] std::uint32_t Pack() const;
    bool operator==(const Output&) const = default;
};

[[nodiscard]] Output OutputOf(std::uint32_t word);
void Note(const MemoryInfo& memory, KnownBuffer& known);
[[nodiscard]] bool Used(const KnownBuffer& known);
[[nodiscard]] Constants WordsOf(const KnownBuffer& known, const DescriptorValue& descriptor);

class Seen {
public:
    void Settle(const std::vector<KnownBuffer>& known, ResourceSnapshot& snapshot);

private:
    std::mutex mutex;
    std::vector<Constants> held;
};

[[nodiscard]] bool Loads(const SpirvEmitterState& state, const IrValue& instruction, const MemoryInfo& memory, std::uint32_t components);
[[nodiscard]] std::uint32_t EmitLoad(SpirvValueEmitContext& context, const IrValue& instruction, std::uint32_t components, std::uint32_t enable, const std::function<std::uint32_t()>& general);

}

#endif
