#include "prx/libSceAgcDriver/Unified/include/BuildNotes.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace AgcDriver::Unified {

namespace {

constexpr std::string_view Head = "shaders being built (thread:module, + with its helpers merged):";
constexpr std::size_t Slots = 32;
constexpr std::size_t Width = 28;

struct Board {
    std::array<std::atomic<bool>, Slots> taken{};
    std::array<char, Head.size() + Slots * Width + 1u> text{};

    Board() {
        text.fill(' ');
        std::ranges::copy(Head, text.begin());
        text.back() = '\0';
        if (LibcCrashHint_nid_no_patch() == nullptr) LibcSetCrashHint_nid_no_patch(text.data());
    }

    [[nodiscard]] char* At(std::size_t slot) { return text.data() + Head.size() + slot * Width; }
};

Board& board() {
    static auto* shared = new Board;
    return *shared;
}

unsigned long currentThread() {
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    return static_cast<unsigned long>(gettid());
#endif
}

}

BuildNote::BuildNote(std::uint64_t module, bool merged) : slot(0u) {
    auto& shared = board();
    while (slot < Slots && shared.taken[slot].exchange(true, std::memory_order_acquire)) ++slot;
    if (slot == Slots) return;
    char entry[Width + 1u];
    const auto length = std::snprintf(entry, sizeof(entry), " %lu:%016llx%s", currentThread(), static_cast<unsigned long long>(module), merged ? "+" : "");
    std::memcpy(shared.At(slot), entry, std::min(static_cast<std::size_t>(std::max(length, 0)), Width));
}

BuildNote::~BuildNote() {
    if (slot == Slots) return;
    auto& shared = board();
    std::memset(shared.At(slot), ' ', Width);
    shared.taken[slot].store(false, std::memory_order_release);
}

const char* BuildNote::Text() {
    return board().text.data();
}

}
