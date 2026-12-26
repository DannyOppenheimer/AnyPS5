#include "prx/libSceAgcDriver/Unified/include/SpillCheck.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <span>
#include <utility>
#include <vector>
#include <zstd.h>

using namespace AgcDriver::Unified::SpillCheck;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint32_t Always = 7;
constexpr std::uint32_t LocalBase = 255;
constexpr std::uint32_t SharedBase = 0;
constexpr std::uint64_t Dword = 4ull << 9u;
constexpr std::uint64_t Qword = 5ull << 9u;
constexpr std::uint64_t UniformForm = 1ull << 27u;

Instruction memory(std::uint32_t opcode, std::uint32_t base, std::uint32_t offset, std::uint64_t form = Dword, std::uint32_t predicate = Always) {
    return {opcode | std::uint64_t{predicate} << 12u | std::uint64_t{base} << 24u | std::uint64_t{offset} << 40u, form};
}

Instruction storeShared(std::uint32_t offset, std::uint64_t form = Dword, std::uint32_t predicate = Always) {
    return memory(0x388u, SharedBase, offset, form, predicate);
}

Instruction loadShared(std::uint32_t offset, std::uint64_t form = Dword) {
    return memory(0x984u, SharedBase, offset, form);
}

Instruction storeLocal(std::uint32_t offset, std::uint64_t form = Dword) {
    return memory(0x387u, LocalBase, offset, form);
}

Instruction loadLocal(std::uint32_t offset, std::uint64_t form = Dword) {
    return memory(0x983u, LocalBase, offset, form);
}

Instruction branch(int distance, std::uint32_t predicate = Always, std::uint64_t form = 0x03800000u) {
    const auto offset = static_cast<std::uint64_t>(std::int64_t{distance} * 4) & 0xffffffffffffffull;
    return {0x947u | std::uint64_t{predicate} << 12u | (offset & 0xffu) << 16u | (offset >> 8u & 0x3fffffffu) << 34u, form | offset >> 38u};
}

Instruction exitProgram(std::uint32_t predicate = Always) {
    return {0x94du | std::uint64_t{predicate} << 12u, 0x03800000u};
}

Instruction plain() {
    return {0x7918u, 0u};
}

Verdict verdictOf(std::vector<Instruction> code) {
    return CheckCode(code).verdict;
}

void testStraightCode() {
    Expect(verdictOf({plain(), exitProgram()}) == Verdict::Clean, "code without spills is clean");
    Expect(verdictOf({storeShared(0x280u), loadShared(0x280u), exitProgram()}) == Verdict::Clean, "a shared slot written first is clean");
    Expect(verdictOf({storeLocal(0x10u), loadLocal(0x10u), exitProgram()}) == Verdict::Clean, "a local slot written first is clean");
    const std::vector<Instruction> early{plain(), loadShared(0x280u), storeShared(0x280u), exitProgram()};
    const auto finding = CheckCode(early);
    Expect(finding.verdict == Verdict::ReadBeforeWrite && finding.instruction == 1u && finding.offset == 0x280u && finding.shared, "a shared slot read before its store is found");
    Expect(verdictOf({storeShared(0x10u), loadLocal(0x10u), exitProgram()}) == Verdict::ReadBeforeWrite, "shared and local slots are not the same");
    Expect(verdictOf({storeLocal(0x10u), loadLocal(0x10u, Qword), exitProgram()}) == Verdict::ReadBeforeWrite, "both halves of a wide read must be written");
    Expect(verdictOf({storeLocal(0x10u, Qword), loadLocal(0x14u), exitProgram()}) == Verdict::Clean, "a wide store writes both halves");
}

void testOnlySpillSlotsCount() {
    Expect(verdictOf({memory(0x984u, 9u, 0x10u), exitProgram()}) == Verdict::Clean, "shared memory of the shader itself is not a spill");
    Expect(verdictOf({memory(0x983u, 9u, 0x10u), exitProgram()}) == Verdict::Clean, "an indexed local array is not a spill");
    Expect(verdictOf({loadLocal(0x10u, Dword | UniformForm), exitProgram()}) == Verdict::Clean, "a local array indexed by a uniform register is not a spill");
}

void testBranches() {
    Expect(verdictOf({branch(1, 0u), storeLocal(0x8u), loadLocal(0x8u), exitProgram()}) == Verdict::ReadBeforeWrite, "a store that a branch can skip does not count");
    Expect(verdictOf({branch(2, 0u), storeLocal(0x8u), branch(1), storeLocal(0x8u), loadLocal(0x8u), exitProgram()}) == Verdict::Clean, "a store on both sides counts");
    Expect(verdictOf({branch(1), loadLocal(0x8u), exitProgram()}) == Verdict::Clean, "code that is never reached is not judged");
    Expect(verdictOf({branch(1, Always, 0x0b840000u), storeLocal(0x8u), loadLocal(0x8u), exitProgram()}) == Verdict::ReadBeforeWrite, "a branch on divergence may fall through or jump");
    Expect(verdictOf({storeLocal(0x8u), loadLocal(0x8u), branch(-2, 0u), exitProgram()}) == Verdict::Clean, "a loop that writes first is clean");
    Expect(verdictOf({branch(1), storeLocal(0x8u), loadLocal(0x8u), branch(-3, 0u), exitProgram()}) == Verdict::ReadBeforeWrite, "the first pass of a loop counts");
    Expect(verdictOf({storeShared(0x8u, Dword, 0u), loadShared(0x8u), exitProgram()}) == Verdict::Clean, "a read right after a conditional store of the same path is accepted");
    Expect(verdictOf({storeShared(0x8u, Dword, 0u), branch(0), loadShared(0x8u), exitProgram()}) == Verdict::ReadBeforeWrite, "a conditional store does not reach another block");
    Expect(verdictOf({exitProgram(0u), loadLocal(0x8u), exitProgram()}) == Verdict::ReadBeforeWrite, "a conditional exit falls through");
}

void testUnreadableCode() {
    Expect(verdictOf({}) == Verdict::Unreadable, "no code is unreadable");
    Expect(verdictOf({branch(9), exitProgram()}) == Verdict::Unreadable, "a branch out of the code is unreadable");
    Expect(verdictOf({branch(-9), exitProgram()}) == Verdict::Unreadable, "a branch before the code is unreadable");
    for (const std::uint32_t opcode : {0x944u, 0x343u, 0x949u, 0x94au, 0x950u}) Expect(verdictOf({{opcode | Always << 12u, 0u}, exitProgram()}) == Verdict::Unreadable, "calls and indirect jumps are unreadable");
}

template<typename Value>
void append(std::vector<std::byte>& bytes, const Value& value) {
    const auto* data = reinterpret_cast<const std::byte*>(&value);
    bytes.insert(bytes.end(), data, data + sizeof(Value));
}

std::vector<std::byte> program(const std::vector<Instruction>& code) {
    std::vector<std::byte> bytes;
    for (const char letter : {'N', 'V', 'D', 'A', 'N', 'V', 'V', 'M', 'N', 'V', 'u', 'c'}) bytes.push_back(static_cast<std::byte>(letter));
    const auto codeBytes = static_cast<std::uint32_t>(code.size() * sizeof(Instruction));
    append(bytes, 1u);
    append(bytes, std::uint16_t{2u});
    append(bytes, std::uint16_t{16u});
    append(bytes, std::pair(0x00f00010u, 0x00040005u));
    append(bytes, std::pair(0u, codeBytes));
    append(bytes, 0u);
    for (const auto& [type, size, offset] : {std::array{0x45u, 0u, 0u}, std::array{1u, codeBytes, 96u}}) {
        append(bytes, type);
        append(bytes, size);
        append(bytes, offset);
        for (int word = 0; word < 5; ++word) append(bytes, 0u);
    }
    bytes.resize(8u + 96u);
    for (const auto& instruction : code) append(bytes, instruction);
    return bytes;
}

std::vector<std::byte> cache(const std::vector<std::byte>& content, std::uint32_t vendor = 0x10deu) {
    std::vector<std::byte> packed(ZSTD_compressBound(content.size()));
    packed.resize(ZSTD_compress(packed.data(), packed.size(), content.data(), content.size(), 1));
    std::vector<std::byte> bytes;
    append(bytes, 32u);
    append(bytes, 1u);
    append(bytes, vendor);
    bytes.resize(32u);
    append(bytes, 1u);
    bytes.resize(36u + 16u);
    append(bytes, static_cast<std::uint32_t>(packed.size() + 4u));
    append(bytes, 0x564b5043u);
    bytes.resize(36u + 60u);
    append(bytes, static_cast<std::uint32_t>(content.size()));
    bytes.insert(bytes.end(), packed.begin(), packed.end());
    return bytes;
}

void testContainers() {
    const auto clean = program({storeShared(0x8u), loadShared(0x8u), exitProgram()});
    const auto broken = program({loadShared(0x8u), storeShared(0x8u), exitProgram()});
    Expect(CheckProgram(clean).verdict == Verdict::Clean, "the code section of a program is found");
    Expect(CheckProgram(broken).verdict == Verdict::ReadBeforeWrite, "a fault in a program is found");
    Expect(CheckPipelineCache(cache(clean)).verdict == Verdict::Clean, "a cached clean program is clean");
    Expect(CheckPipelineCache(cache(broken)).verdict == Verdict::ReadBeforeWrite, "a cached broken program is found");
    Expect(CheckPipelineCache(cache(broken, 0x1002u)).verdict == Verdict::Clean, "another vendor's cache is not judged");
    Expect(CheckPipelineCache({}).verdict == Verdict::Unreadable, "an empty cache is unreadable");
    Expect(CheckProgram({}).verdict == Verdict::Unreadable, "an empty program is unreadable");
    const auto whole = cache(clean);
    for (std::size_t bytes = 0; bytes < whole.size(); ++bytes) {
        if (CheckPipelineCache(std::span(whole).first(bytes)).verdict == Verdict::Unreadable) continue;
        Expect(false, "a cut cache is unreadable");
        break;
    }
    for (std::size_t bytes = 0; bytes < clean.size(); ++bytes) {
        if (CheckProgram(std::span(clean).first(bytes)).verdict == Verdict::Unreadable) continue;
        Expect(false, "a cut program is unreadable");
        break;
    }
    auto noCode = clean;
    noCode[8u + 32u + 32u] = std::byte{9};
    Expect(CheckProgram(noCode).verdict == Verdict::Unreadable, "a program without a code section is unreadable");
}

int checkFiles(std::span<char*> paths) {
    constexpr const char* Names[]{"clean", "read-before-write", "unreadable"};
    for (const char* path : paths) {
        std::ifstream file(path, std::ios::binary);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        const auto finding = CheckPipelineCache(std::as_bytes(std::span(bytes)));
        std::printf("%s %s %u 0x%x\n", Names[static_cast<std::uint32_t>(finding.verdict)], path, finding.instruction, finding.offset);
    }
    return 0;
}

}

int main(int count, char** arguments) {
    if (count > 1) return checkFiles(std::span(arguments, static_cast<std::size_t>(count)).subspan(1));
    testStraightCode();
    testOnlySpillSlotsCount();
    testBranches();
    testUnreadableCode();
    testContainers();
    if (failures == 0) std::puts("unified spill check: all checks passed");
    return failures == 0 ? 0 : 1;
}
