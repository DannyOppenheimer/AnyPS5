#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_STRUCTKEY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_STRUCTKEY_HPP

#include "prx/libSceAgcDriver/Unified/include/Operation.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace AgcDriver {
struct QueueState;
}

namespace AgcDriver::Unified {

enum class KeyPart : std::uint8_t {
    Packet,
    Program,
    Shader,
    Context,
    UserConfig,
    Layout,
    Scalars,
    Count,
};

enum class OpClass : std::uint8_t {
    Draw,
    Dispatch,
    Other,
};

inline constexpr std::size_t KeyParts = static_cast<std::size_t>(KeyPart::Count);

[[nodiscard]] constexpr bool CutsRun(OpKind kind) {
    return kind == OpKind::Wait || kind == OpKind::RenderingWait || kind == OpKind::LabelStore || kind == OpKind::Flip || kind == OpKind::SubmissionEnd;
}

namespace StructKey {

[[nodiscard]] bool Enabled();
[[nodiscard]] std::span<const std::uint32_t> TargetAddressRegisters();

inline constexpr std::uint32_t ClearWordBase = 0x323u;
inline constexpr std::uint32_t ColourRegisterStride = 0xfu;
inline constexpr std::uint32_t ColourSlotCount = 8u;

}

class StructKeys {
public:
    static constexpr std::size_t PatchCapacity = std::size_t{1} << 16u;
    static constexpr std::size_t PatchLimit = 512;

    StructKeys();
    StructKeys(const StructKeys&) = delete;
    StructKeys& operator=(const StructKeys&) = delete;

    void Draw(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue, const BankVersions& versions);
    void Dispatch(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue, const BankVersions& versions);
    void Draw(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue) { Draw(operation, packet, queue, VersionsOf(operation.snapshots)); }
    void Dispatch(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue) { Dispatch(operation, packet, queue, VersionsOf(operation.snapshots)); }
    [[nodiscard]] static BankVersions VersionsOf(const SnapshotIds& ids) { return {ids.context, ids.userConfig, ids.shader}; }
    void Other(Operation& operation);

    [[nodiscard]] std::span<const PatchWord> Patch(const Operation& operation) const;
    [[nodiscard]] std::uint64_t DrawShaderBase() const { return drawShaderBase; }

private:
    struct BankPart {
        std::uint64_t id = 0;
        std::uint64_t part = 0;
        std::uint64_t program = 0;
        std::uint64_t layout = 0;
        std::vector<PatchWord> words;
        bool operator==(const BankPart&) const = default;
    };

    void begin();
    void push(PatchSource source, std::uint32_t index, std::uint32_t value);
    void pushWide(PatchSource source, std::uint32_t lowIndex, std::uint64_t value);
    void append(const BankPart& bank);
    std::uint64_t packetPart(const Operation& operation, std::span<const std::uint32_t> packet, std::uint32_t dataWords);
    void contextPart(const QueueState& queue);
    void drawShaderPart(const QueueState& queue);
    void dispatchShaderPart(const QueueState& queue);
    void userConfigPart(const QueueState& queue);
    void refresh(BankPart& bank, std::uint64_t version, const QueueState& queue, void (StructKeys::*compute)(const QueueState&));
    void finish(Operation& operation, OpClass kind);

    std::vector<PatchWord> ring = std::vector<PatchWord>(PatchCapacity);
    std::uint64_t written = 0;
    std::uint64_t patchFirst = 0;
    std::array<std::uint64_t, KeyParts> parts{};
    BankPart context;
    BankPart drawShader;
    BankPart dispatchShader;
    BankPart userConfig;
    std::uint64_t drawShaderBase = 0;
    std::uint64_t run = 1;
    std::uint32_t position = 0;
};

}

#endif
