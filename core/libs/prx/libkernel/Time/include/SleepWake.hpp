#ifndef CORE_LIBS_PRX_LIBKERNEL_TIME_INCLUDE_SLEEPWAKE_HPP
#define CORE_LIBS_PRX_LIBKERNEL_TIME_INCLUDE_SLEEPWAKE_HPP

#include <cstdint>

namespace SleepWake {

constexpr std::uint64_t MAX_WAKEABLE_NANOS = 1000000ULL;
constexpr unsigned EARLY_WAKES_PER_RUN = 8;

void Sleep(std::uint64_t nanos);
void Sleep(std::uint64_t nanos, std::uint64_t requestedNanos);
#if ANYPS5_UNIFIED && defined(_WIN32)
std::uint64_t Completions();
bool SleepPolling(std::uint32_t milliseconds, std::uint64_t observed);
#endif

}

extern "C" {

void KernelWakeSleepers_nid_no_patch();
void KernelNoteGpuSubmit_nid_no_patch();

}

#endif
