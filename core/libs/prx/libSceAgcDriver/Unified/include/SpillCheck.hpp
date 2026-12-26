#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SPILLCHECK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SPILLCHECK_HPP

#include <cstddef>
#include <cstdint>
#include <span>

namespace AgcDriver::Unified::SpillCheck {

enum class Verdict : std::uint32_t { Clean, ReadBeforeWrite, Unreadable };

struct Finding {
    Verdict verdict = Verdict::Unreadable;
    std::uint32_t instruction = 0;
    std::uint32_t offset = 0;
    bool shared = false;
};

struct Instruction {
    std::uint64_t low = 0;
    std::uint64_t high = 0;
};

[[nodiscard]] Finding CheckCode(std::span<const Instruction> code);
[[nodiscard]] Finding CheckProgram(std::span<const std::byte> program);
[[nodiscard]] Finding CheckPipelineCache(std::span<const std::byte> cache);

}

#endif
