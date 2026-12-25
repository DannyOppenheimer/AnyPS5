#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_EARLYRESOLVE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_EARLYRESOLVE_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::EarlyResolve {

using Range = std::pair<std::uint64_t, std::uint64_t>;

enum class Follow : std::uint8_t { None, Part, All };

struct Access {
    Follow (*followed)(std::uint64_t address, std::uint64_t bytes);
    bool (*copy)(std::uint64_t address, std::span<std::byte> out);
    bool (*gpuWritten)(std::uint64_t address, std::uint64_t bytes);
    std::uint64_t (*tableDrops)();
};

enum class Verdict : std::uint8_t { Holds, Changed, GpuWritten, Unsure, TableDropped, Forced, Count };

class Witness {
public:
    static constexpr std::uint64_t MaxBytes = std::uint64_t{64} << 10u;

    [[nodiscard]] static Witness Unknown();
    [[nodiscard]] static Witness Take(std::vector<Range> ranges, const Access& access);
    [[nodiscard]] bool Covers(std::span<const Range> read) const;
    [[nodiscard]] Verdict Check(const Access& access) const;
    [[nodiscard]] std::size_t Bytes() const { return bytes.size(); }

private:
    std::vector<Range> ranges;
    std::vector<Range> held;
    std::vector<std::byte> bytes;
    std::uint64_t drops = 0;
    bool follows = false;
    bool unsure = false;
};

class TurnKeepers {
public:
    static constexpr std::size_t MaxPrograms = 1024;

    bool Add(std::uint64_t program);
    [[nodiscard]] bool Keeps(std::uint64_t program) const;
    [[nodiscard]] std::size_t Size() const { return count.load(std::memory_order_acquire); }

private:
    mutable SrwMutex mutex;
    std::vector<std::uint64_t> programs;
    std::atomic<std::size_t> count{0};
};

[[nodiscard]] bool Enabled();
[[nodiscard]] const Access& GuestAccess();
[[nodiscard]] TurnKeepers& Keepers();
[[nodiscard]] Verdict CheckAtRecord(const Witness& witness);
void NoteEarly();
void NoteRenewed(std::uint64_t program, Verdict verdict);
[[nodiscard]] std::string Line();

}

#endif
