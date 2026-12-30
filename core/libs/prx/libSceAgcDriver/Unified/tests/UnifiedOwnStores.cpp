#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "prx/libc/include/GuestArena.hpp"
#endif

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

#ifdef _WIN32
constexpr std::size_t BlockBytes = 65536;
constexpr std::size_t PageBytes = 4096;

class SharedBlock {
public:
    SharedBlock() : section(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE | SEC_RESERVE, 0, BlockBytes, nullptr)), memory(static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(BlockBytes, BlockBytes))) {
        if (Ready()) GuestArena::GuestArenaMap_nid_postfix(memory, BlockBytes, section, 0, PAGE_READWRITE);
    }
    ~SharedBlock() {
        if (memory != nullptr) {
            GuestArena::GuestArenaReset_nid_postfix(memory, BlockBytes);
            GuestArena::GuestArenaRelease_nid_postfix(memory, BlockBytes);
        }
        if (section != nullptr) CloseHandle(section);
    }
    SharedBlock(const SharedBlock&) = delete;
    SharedBlock& operator=(const SharedBlock&) = delete;

    [[nodiscard]] bool Ready() const { return section != nullptr && memory != nullptr; }
    [[nodiscard]] std::uint64_t Address(std::size_t offset) const { return reinterpret_cast<std::uint64_t>(memory + offset); }
    [[nodiscard]] bool Open(std::size_t offset) const {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(memory + offset, &info, sizeof(info)) == sizeof(info) && info.Protect == PAGE_READWRITE;
    }
    void Write(std::size_t offset, std::uint8_t value) const { static_cast<volatile std::uint8_t*>(memory)[offset] = value; }

private:
    HANDLE section;
    std::uint8_t* memory;
};

void testStoresCloseNoPageUntilTheyAreRead(bool ours) {
    using namespace AgcDriver::GuestMemory;
    const SharedBlock block;
    Expect(block.Ready(), "a block of the guest arena is mapped");
    if (!block.Ready()) return;
    const std::array<std::byte, 8> label{std::byte{1}};
    if (ours) TrackWritesOnceRead();
    const auto before = TrackerGeneration();
    Write(block.Address(16), label);
    static_cast<void>(MarkWritten(block.Address(8 * PageBytes), label.size()));
    Expect(block.Open(0) == ours && block.Open(8 * PageBytes) == ours, "with our core a store and a result of the graphics card close no page while nobody reads the tracker, with the shared core they do");
    block.Write(24, 0x33);
    const auto collected = CollectWritesUncached(block.Address(0), BlockBytes);
    Expect(collected != 0, "a reader collects the block");
    Expect(!UnchangedSince(block.Address(16), label.size(), before), "it learns of the store that came before it");
    Expect(!UnchangedSince(block.Address(0), PageBytes, before), "and of the write of the game");
    Expect(!block.Open(0), "its walk closes the pages it saw");
    Expect(UnchangedSince(block.Address(0), PageBytes, collected), "nothing changed since");
    Write(block.Address(16), label);
    Expect(!UnchangedSince(block.Address(16), label.size(), collected) && !block.Open(0), "from then on a store is noted and closes its page again");
    const auto stored = TrackerGeneration();
    block.Write(40, 0x44);
    CollectWritesUncached(block.Address(0), BlockBytes);
    Expect(!UnchangedSince(block.Address(0), PageBytes, stored), "so the next write of the game is told apart from it");
}
#endif

}

int main(int count, char** arguments) {
#ifdef _WIN32
    testStoresCloseNoPageUntilTheyAreRead(count < 2 || std::string_view(arguments[1]) != "tracked");
#else
    static_cast<void>(count);
    static_cast<void>(arguments);
#endif
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified own store tests passed\n");
    return 0;
}
