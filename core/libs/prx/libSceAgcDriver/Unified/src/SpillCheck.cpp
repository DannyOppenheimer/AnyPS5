#include "prx/libSceAgcDriver/Unified/include/SpillCheck.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <utility>
#include <vector>
#include <zstd.h>

namespace AgcDriver::Unified::SpillCheck {

namespace {

constexpr std::uint32_t NvidiaVendorId = 0x10de;
constexpr std::size_t CacheHeaderBytes = 32;
constexpr std::size_t CacheEntriesOffset = 36;
constexpr std::size_t CacheEntryBytes = 60;
constexpr std::uint32_t CacheEntryMagic = 0x564b5043;
constexpr std::size_t MostProgramBytes = 256u << 20u;

constexpr std::array<char, 4> ProgramMagic{'N', 'V', 'u', 'c'};
constexpr std::size_t ProgramOffset = 8;
constexpr std::size_t SectionCountOffset = 8;
constexpr std::size_t SectionsOffset = 32;
constexpr std::size_t SectionBytes = 32;
constexpr std::uint32_t CodeSection = 1;

constexpr std::uint32_t OpcodeMask = 0xfff;
constexpr std::uint32_t BaseOpcodeMask = 0x1ff;
constexpr std::uint32_t AlwaysPredicate = 7;
constexpr std::uint32_t NoRegister = 255;
constexpr std::uint32_t LaneBaseRegister = 0;
constexpr std::uint64_t UniformBase = 1ull << 27u;
constexpr std::uint64_t BranchFormMask = 0xfffc0000;
constexpr std::uint64_t PlainBranchForm = 0x03800000;

enum Opcode : std::uint32_t {
    LoadShared = 0x984,
    StoreShared = 0x388,
    StoreSharedImmediate = 0x988,
    LoadLocal = 0x983,
    StoreLocal = 0x387,
    StoreLocalImmediate = 0x987,
    Exit = 0x94d,
};

enum BaseOpcode : std::uint32_t {
    AbsoluteCall = 0x143,
    RelativeCall = 0x144,
    Branch = 0x147,
    IndirectBranch = 0x149,
    Jump = 0x14a,
    IndirectJump = 0x14c,
    Return = 0x150,
};

struct Access {
    std::uint32_t instruction = 0;
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t offset = 0;
    bool shared = false;
    bool store = false;
    bool always = false;
};

struct Block {
    std::vector<Access> accesses;
    std::vector<std::uint32_t> next;
    std::vector<std::uint64_t> written;
    bool reached = false;
};

template<typename Value>
std::optional<Value> readAt(std::span<const std::byte> bytes, std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < sizeof(Value)) return std::nullopt;
    Value value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(Value));
    return value;
}

std::uint32_t predicateOf(const Instruction& instruction) {
    return static_cast<std::uint32_t>(instruction.low >> 12u) & 15u;
}

std::int64_t branchTarget(const Instruction& instruction, std::size_t index) {
    const std::uint64_t bits = (instruction.low >> 34u) << 8u | ((instruction.low >> 16u) & 0xffu) | (instruction.high & 0x3ffffu) << 38u;
    const auto bytes = static_cast<std::int64_t>(bits << 8u) >> 8u;
    return static_cast<std::int64_t>(index) + 1 + bytes / 4;
}

std::uint32_t accessDwords(const Instruction& instruction) {
    const auto size = (instruction.high >> 9u) & 7u;
    return size == 6u ? 4u : size == 5u ? 2u : 1u;
}

std::optional<Access> spillAccess(const Instruction& instruction, std::size_t index) {
    const auto opcode = static_cast<std::uint32_t>(instruction.low) & OpcodeMask;
    const bool shared = opcode == LoadShared || opcode == StoreShared || opcode == StoreSharedImmediate;
    const bool local = opcode == LoadLocal || opcode == StoreLocal || opcode == StoreLocalImmediate;
    if (!shared && !local) return std::nullopt;
    const auto base = static_cast<std::uint32_t>(instruction.low >> 24u) & 0xffu;
    if ((instruction.high & UniformBase) != 0u || base != (shared ? LaneBaseRegister : NoRegister)) return std::nullopt;
    Access access;
    access.instruction = static_cast<std::uint32_t>(index);
    access.offset = static_cast<std::uint32_t>(instruction.low >> 40u);
    access.count = accessDwords(instruction);
    access.shared = shared;
    access.store = opcode != LoadShared && opcode != LoadLocal;
    access.always = predicateOf(instruction) == AlwaysPredicate;
    return access;
}

bool holds(const std::vector<std::uint64_t>& written, const Access& access) {
    for (auto slot = access.first; slot < access.first + access.count; ++slot) {
        if ((written[slot / 64u] >> (slot % 64u) & 1u) == 0u) return false;
    }
    return true;
}

void note(std::vector<std::uint64_t>& written, const Access& access) {
    for (auto slot = access.first; slot < access.first + access.count; ++slot) written[slot / 64u] |= 1ull << (slot % 64u);
}

Finding checkPayload(std::span<const std::byte> payload) {
    const auto size = readAt<std::uint32_t>(payload, 0);
    if (!size || *size == 0u || *size > MostProgramBytes) return {};
    std::vector<std::byte> program(*size);
    const auto frame = payload.subspan(sizeof(std::uint32_t));
    const auto written = ZSTD_decompress(program.data(), program.size(), frame.data(), frame.size());
    if (ZSTD_isError(written) != 0u || written != program.size()) return {};
    return CheckProgram(program);
}

}

Finding CheckCode(std::span<const Instruction> code) {
    if (code.empty()) return {};
    std::vector<bool> seen(code.size());
    std::vector<bool> leads(code.size());
    std::map<std::uint32_t, std::vector<std::uint32_t>> ends;
    std::vector<std::uint32_t> pending{0u};
    std::vector<Access> accesses;
    leads[0] = true;
    while (!pending.empty()) {
        std::size_t index = pending.back();
        pending.pop_back();
        for (; index < code.size() && !seen[index]; ++index) {
            seen[index] = true;
            const auto& instruction = code[index];
            if (const auto access = spillAccess(instruction, index)) accesses.push_back(*access);
            const auto base = static_cast<std::uint32_t>(instruction.low) & BaseOpcodeMask;
            if (base == AbsoluteCall || base == RelativeCall || base == IndirectBranch || base == Jump || base == IndirectJump || base == Return) return {};
            if (base == Branch) {
                const auto target = branchTarget(instruction, index);
                if (target < 0 || target >= static_cast<std::int64_t>(code.size())) return {};
                const bool plain = (static_cast<std::uint32_t>(instruction.low) & OpcodeMask) == 0x947u && predicateOf(instruction) == AlwaysPredicate && (instruction.high & BranchFormMask) == PlainBranchForm;
                auto& next = ends[static_cast<std::uint32_t>(index)];
                next.push_back(static_cast<std::uint32_t>(target));
                if (!plain && index + 1u < code.size()) next.push_back(static_cast<std::uint32_t>(index + 1u));
                for (const auto lead : next) {
                    leads[lead] = true;
                    if (!seen[lead]) pending.push_back(lead);
                }
                break;
            }
            if ((static_cast<std::uint32_t>(instruction.low) & OpcodeMask) == Exit && predicateOf(instruction) == AlwaysPredicate) {
                ends[static_cast<std::uint32_t>(index)];
                break;
            }
        }
    }
    std::map<std::pair<bool, std::uint32_t>, std::uint32_t> slots;
    for (const auto& access : accesses) {
        for (std::uint32_t dword = 0; dword < access.count; ++dword) slots.emplace(std::pair(access.shared, access.offset / 4u + dword), 0u);
    }
    std::uint32_t slotCount = 0;
    for (auto& [key, slot] : slots) slot = slotCount++;
    for (auto& access : accesses) access.first = slots.at(std::pair(access.shared, access.offset / 4u));
    std::ranges::sort(accesses, {}, &Access::instruction);

    std::map<std::uint32_t, Block> blocks;
    auto access = accesses.begin();
    Block* block = nullptr;
    for (std::uint32_t index = 0; index < code.size(); ++index) {
        if (!seen[index]) {
            block = nullptr;
            continue;
        }
        if (leads[index] || block == nullptr) {
            auto& started = blocks[index];
            if (block != nullptr) block->next.push_back(index);
            block = &started;
        }
        for (; access != accesses.end() && access->instruction == index; ++access) block->accesses.push_back(*access);
        if (const auto end = ends.find(index); end != ends.end()) {
            block->next = end->second;
            block = nullptr;
        }
    }

    const std::size_t words = (slotCount + 63u) / 64u;
    std::deque<std::uint32_t> work{0u};
    blocks.at(0u).written.assign(words, 0u);
    blocks.at(0u).reached = true;
    while (!work.empty()) {
        const auto& from = blocks.at(work.front());
        work.pop_front();
        auto written = from.written;
        for (const auto& used : from.accesses) {
            if (used.store && used.always) note(written, used);
        }
        for (const auto lead : from.next) {
            auto& into = blocks.at(lead);
            auto merged = into.reached ? into.written : written;
            for (std::size_t word = 0; word < words; ++word) merged[word] &= written[word];
            if (into.reached && merged == into.written) continue;
            into.written = std::move(merged);
            into.reached = true;
            work.push_back(lead);
        }
    }
    for (const auto& [lead, from] : blocks) {
        auto written = from.written;
        if (!from.reached) continue;
        for (const auto& used : from.accesses) {
            if (used.store) note(written, used);
            else if (!holds(written, used)) return {Verdict::ReadBeforeWrite, used.instruction, used.offset, used.shared};
        }
    }
    return {Verdict::Clean};
}

Finding CheckProgram(std::span<const std::byte> program) {
    if (program.size() < ProgramOffset + SectionsOffset) return {};
    const auto body = program.subspan(ProgramOffset);
    if (std::memcmp(body.data(), ProgramMagic.data(), ProgramMagic.size()) != 0) return {};
    const auto sections = readAt<std::uint16_t>(body, SectionCountOffset);
    if (!sections) return {};
    Finding finding;
    for (std::size_t section = 0; section < *sections; ++section) {
        const auto entry = SectionsOffset + section * SectionBytes;
        const auto type = readAt<std::uint32_t>(body, entry);
        const auto size = readAt<std::uint32_t>(body, entry + 4u);
        const auto offset = readAt<std::uint32_t>(body, entry + 8u);
        if (!type || !size || !offset) return {};
        if (*type != CodeSection) continue;
        if (*offset > body.size() || *size > body.size() - *offset || *size % sizeof(Instruction) != 0u) return {};
        std::vector<Instruction> code(*size / sizeof(Instruction));
        std::memcpy(code.data(), body.data() + *offset, *size);
        finding = CheckCode(code);
        if (finding.verdict != Verdict::Clean) return finding;
    }
    return finding;
}

Finding CheckPipelineCache(std::span<const std::byte> cache) {
    const auto vendor = readAt<std::uint32_t>(cache, 8);
    if (!vendor) return {};
    if (*vendor != NvidiaVendorId) return {Verdict::Clean};
    const auto entries = readAt<std::uint32_t>(cache, CacheHeaderBytes);
    if (!entries) return {};
    Finding finding;
    auto offset = CacheEntriesOffset;
    for (std::uint32_t entry = 0; entry < *entries; ++entry) {
        const auto size = readAt<std::uint32_t>(cache, offset + 16u);
        const auto magic = readAt<std::uint32_t>(cache, offset + 20u);
        if (!size || !magic || *magic != CacheEntryMagic || cache.size() - offset < CacheEntryBytes || *size > cache.size() - offset - CacheEntryBytes) return {};
        finding = checkPayload(cache.subspan(offset + CacheEntryBytes, *size));
        if (finding.verdict != Verdict::Clean) return finding;
        offset += CacheEntryBytes + *size;
    }
    return finding;
}

}
