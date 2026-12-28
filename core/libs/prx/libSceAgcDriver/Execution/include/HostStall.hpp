#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_HOSTSTALL_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_HOSTSTALL_HPP

#include "prx/libkernel/Time/include/Time.hpp"
#include <cstdint>
#if ANYPS5_UNIFIED
#include <cstdlib>
#include <cstring>
#endif

namespace AgcDriver::HostStall {

inline thread_local bool guestBlocking = false;

inline void MarkGuestBlockingThread() {
    guestBlocking = true;
}

#if ANYPS5_UNIFIED
inline bool PauseClockForCompilation() {
    static const bool enabled = [] {
        const auto* value = std::getenv("APS5_PAUSE_CLOCK_FOR_PIPELINES");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

#endif
class Scope {
public:
    explicit Scope(bool enabled = true) : stall(enabled && guestBlocking ? KernelBeginHostStall_nid_no_patch() : 0) {}
    ~Scope() {
        if (stall != 0) KernelEndHostStall_nid_no_patch(stall);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    const std::uint64_t stall;
};

#if ANYPS5_UNIFIED
class ClockPauseScope {
public:
    explicit ClockPauseScope(bool enabled = true)
        : paused(enabled && guestBlocking && PauseClockForCompilation()) {
        if (paused) KernelPauseGuestClock_nid_no_patch();
    }
    ~ClockPauseScope() {
        if (paused) KernelResumeGuestClock_nid_no_patch();
    }
    ClockPauseScope(const ClockPauseScope&) = delete;
    ClockPauseScope& operator=(const ClockPauseScope&) = delete;

private:
    const bool paused;
};

#endif
}

#endif
