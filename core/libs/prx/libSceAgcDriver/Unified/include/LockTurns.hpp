#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LOCKTURNS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LOCKTURNS_HPP

#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <atomic>
#include <cstdint>

namespace AgcDriver::Unified {

class LockTurns {
public:
    template <typename TryLock, typename Sleep>
    void Take(TryLock&& tryLock, Sleep&& sleep) {
        if (pressing.load(std::memory_order_relaxed) == 0u && tryLock()) return;
        if (Waits::OnOwnCore()) {
            pressing.fetch_add(1u, std::memory_order_seq_cst);
            if (!Waits::SpinUntil(Waits::Now() + Waits::OwnCoreSpinNanoseconds, tryLock)) sleep();
            pressing.fetch_sub(1u, std::memory_order_release);
            return;
        }
        waiting.fetch_add(1u, std::memory_order_seq_cst);
        if (pressing.load(std::memory_order_seq_cst) != 0u) static_cast<void>(Waits::SpinUntil(Waits::Now() + StepBackNanoseconds, [&] { return pressing.load(std::memory_order_acquire) == 0u; }));
        sleep();
        waiting.fetch_sub(1u, std::memory_order_release);
    }

    [[nodiscard]] std::uint32_t Waiting() const noexcept { return waiting.load(std::memory_order_seq_cst) + pressing.load(std::memory_order_seq_cst); }

private:
    static constexpr std::int64_t StepBackNanoseconds = 50000;

    std::atomic<std::uint32_t> waiting{0};
    std::atomic<std::uint32_t> pressing{0};
};

}

#endif
