#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_WAITS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_WAITS_HPP

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace AgcDriver::Unified::Waits {

enum class Kind : std::uint32_t { Encoder, EncoderRoom, Record, Lane, LaneRoom, Publish, Ahead, Count };

enum class Timed : std::uint32_t { GuestLabel, ParkedSubmit, LockBusy, NoTimeline, Safety, Count };

struct Counts {
    std::uint64_t sleeps = 0;
    std::uint64_t wakes = 0;
    std::uint64_t spinHits = 0;
    std::uint64_t timeouts = 0;
    std::uint64_t samples = 0;
    std::uint64_t latencyNanoseconds = 0;
    std::uint64_t asleepNanoseconds = 0;
};

constexpr std::int64_t SpinNanoseconds = 15000;
constexpr std::int64_t OwnCoreSpinNanoseconds = 200000;

[[nodiscard]] bool Enabled();
void SetEnabled(bool enabled);
[[nodiscard]] std::int64_t Now();
void Pause();
void MarkOwnCore();
[[nodiscard]] bool OnOwnCore();
void NoteSpinHit(Kind kind);
void NoteWake(Kind kind);
void NoteSleep(Kind kind, std::int64_t sleptAt, bool timedOut = false);
void NoteTimed(Timed reason);
[[nodiscard]] Counts Total(Kind kind);
[[nodiscard]] std::uint64_t TimedTotal(Timed reason);
[[nodiscard]] std::string CensusLine();

template <typename TReady>
bool SpinUntil(std::int64_t until, TReady&& ready) {
    for (;;) {
        for (int round = 0; round < 32; ++round) {
            if (ready()) return true;
            Pause();
        }
        if (Now() >= until) return false;
    }
}

template <typename TReady>
bool Spin(Kind kind, TReady&& ready) {
    if (!SpinUntil(Now() + (OnOwnCore() ? OwnCoreSpinNanoseconds : SpinNanoseconds), ready)) return false;
    NoteSpinHit(kind);
    return true;
}

class SleepFlag {
public:
    template <typename TLock, typename TCondVar, typename TReady>
    void Wait(TLock& lock, TCondVar& wake, TReady&& ready) {
        wake.wait(lock, [&] { return armed(ready); });
        asleep.store(false, std::memory_order_seq_cst);
    }

    template <typename TLock, typename TCondVar, typename TDuration, typename TReady>
    bool WaitFor(TLock& lock, TCondVar& wake, TDuration limit, TReady&& ready) {
        const bool woken = wake.wait_for(lock, limit, [&] { return armed(ready); });
        asleep.store(false, std::memory_order_seq_cst);
        return woken;
    }

    template <typename TMutex, typename TCondVar, typename TNote>
    bool Wake(TMutex& mutex, TCondVar& wake, TNote&& note) {
        if (!asleep.load(std::memory_order_seq_cst) || !asleep.exchange(false, std::memory_order_seq_cst)) return false;
        note();
        { std::lock_guard lock(mutex); }
        wake.notify_all();
        return true;
    }

    [[nodiscard]] bool Asleep() const { return asleep.load(std::memory_order_seq_cst); }

private:
    template <typename TReady>
    bool armed(TReady& ready) {
        asleep.store(true, std::memory_order_seq_cst);
        return ready();
    }

    std::atomic<bool> asleep{false};
};

}

#endif
