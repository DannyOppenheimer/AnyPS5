#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ENCODEDDRAWS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ENCODEDDRAWS_HPP

#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::EncodedDraws {

enum class Mode : std::uint8_t { Off, On, Compare };

[[nodiscard]] Mode ModeOf(const char* value);
[[nodiscard]] Mode Chosen();

inline constexpr std::size_t Setups = DrawChain::MaxHeld;
inline constexpr std::size_t Packs = 4;

struct Setup {
    DrawPacks::Layout layout;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, 2> sets{};
    std::array<std::uint32_t, 2> offsets{};
    std::uint32_t setCount = 1;
    std::uint32_t pushCount = 0;
    std::array<VkPushConstantRange, 2> pushes{};
    std::array<std::uint32_t, DrawPacks::MaxStages> slots{};
};

struct Place {
    std::uint32_t constant = 0;
    std::uint64_t device = 0;
};

struct Input {
    std::uint32_t span = 0;
    std::uint64_t handle = 0;
    std::uint64_t offset = 0;
};

struct Block {
    VkCommandBuffer commands = VK_NULL_HANDLE;
    std::byte* words = nullptr;
    std::uint64_t wordsAt = 0;
    std::uint32_t stride = 0;
    std::uint32_t setup = 0;
    std::uint32_t pack = 0;
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    bool patched = false;
    bool compared = false;
};

struct Drawn {
    std::array<std::byte, DrawPacks::PushBytes> push{};
    std::array<VkBuffer, DrawPacks::MaxVertexBuffers> vertexBuffers{};
    std::array<VkDeviceSize, DrawPacks::MaxVertexBuffers> vertexOffsets{};
    VkBuffer indexBuffer = VK_NULL_HANDLE;
    VkDeviceSize indexOffset = 0;
    VkIndexType indexType = VK_INDEX_TYPE_MAX_ENUM;
    std::uint32_t vertexCount = 0;
};

class Expander {
public:
    void Open(std::uint32_t at, const Setup& facts, std::span<const std::uint32_t> slots);
    void Take(std::uint32_t at, std::shared_ptr<const DrawPacks::Pack> pack);
    void Put(std::uint32_t at, std::span<const Place> places, std::span<const Input> inputs, std::span<const Place> written = {});
    void Expect(const Drawn& drawn, std::span<const std::byte> words);
    void Draw(const Block& block, const CommandEncoder::DrawCalls& calls);
    [[nodiscard]] std::uint64_t Compared() const { return compared.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t Differed() const { return differed.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t Unplaced() const { return unplaced.load(std::memory_order_relaxed); }

private:
    struct HeldSetup {
        Setup facts;
        std::vector<std::uint32_t> slots;
    };
    struct HeldPlace {
        std::uint64_t device = 0;
        std::uint64_t stamp = 0;
    };
    struct HeldInput {
        std::uint64_t handle = 0;
        std::uint64_t offset = 0;
        std::uint64_t stamp = 0;
    };
    struct HeldPack {
        std::shared_ptr<const DrawPacks::Pack> pack;
        std::uint64_t stamp = 0;
        std::array<HeldPlace, DrawPacks::Pack::Constants> places{};
        std::array<HeldInput, DrawPacks::Pack::Spans> inputs{};
        std::array<HeldPlace, DrawPacks::Pack::Writes> written{};

        [[nodiscard]] std::uint64_t DeviceOf(std::uint32_t constant) const { return places[constant].stamp == stamp ? places[constant].device : pack->places[constant]; }
        [[nodiscard]] std::uint64_t WrittenOf(std::uint32_t at) const { return written[at].stamp == stamp ? written[at].device : 0u; }
        [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> PlaceOf(std::uint32_t span) const {
            if (inputs[span].stamp == stamp) return {inputs[span].handle, inputs[span].offset};
            return {pack->served[span].handle, pack->served[span].offset};
        }
    };
    struct Expected {
        Drawn drawn;
        std::vector<std::byte> words;
    };
    using Bytes = std::array<std::byte, DrawPacks::DrawDataBytes>;

    void fill(const HeldSetup& setup, const HeldPack& held, const DrawPacks::Draw& entry, bool patched, Bytes& bytes);
    void bind(const HeldPack& held, const DrawPacks::Draw& entry, const DrawPacks::Call& call, Drawn& now);
    void noteUnplaced(const HeldPack& held, const char* what, std::uint32_t at);
    void compare(const Drawn& now, std::span<const std::byte> words, const Block& block, std::uint32_t index);

    std::array<HeldSetup, Setups> setups;
    std::array<HeldPack, Packs> packs;
    std::deque<Expected> expected;
    std::atomic<std::uint64_t> compared{0};
    std::atomic<std::uint64_t> differed{0};
    std::atomic<std::uint64_t> unplaced{0};
};

void SendSetup(std::uint32_t at, const Setup& setup, std::span<const std::vector<std::uint32_t>> slots);
void SendPack(std::uint32_t at, const std::shared_ptr<const DrawPacks::Pack>& pack);
void SendPlaces(std::uint32_t at, std::span<const Place> places, std::span<const Input> inputs, std::span<const Place> written = {});
void SendExpected(const Drawn& drawn, std::span<const std::byte> words);
void Send(const Block& block);

struct Checks {
    std::uint64_t compared = 0;
    std::uint64_t differed = 0;
    std::uint64_t unplaced = 0;
};

[[nodiscard]] Checks Checked();
[[nodiscard]] std::string Line();

}

#endif
