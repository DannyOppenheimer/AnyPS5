#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SIDEGATE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SIDEGATE_HPP

#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <atomic>
#include <cstdint>
#include <thread>

namespace AgcDriver::Unified {

class SideGate {
public:
    class Yielding {
    public:
        explicit Yielding(SideGate& gate) noexcept : gate(gate) {
            for (;;) {
                gate.yielding.fetch_add(1u, std::memory_order_seq_cst);
                if (gate.leading.load(std::memory_order_seq_cst) == 0u) return;
                gate.yielding.fetch_sub(1u, std::memory_order_seq_cst);
                awaitNone(gate.leading);
            }
        }
        ~Yielding() { gate.yielding.fetch_sub(1u, std::memory_order_release); }
        Yielding(const Yielding&) = delete;
        Yielding& operator=(const Yielding&) = delete;

    private:
        SideGate& gate;
    };

    class Leading {
    public:
        explicit Leading(SideGate& gate) noexcept : gate(gate) {
            gate.leading.fetch_add(1u, std::memory_order_seq_cst);
            awaitNone(gate.yielding);
        }
        ~Leading() { gate.leading.fetch_sub(1u, std::memory_order_release); }
        Leading(const Leading&) = delete;
        Leading& operator=(const Leading&) = delete;

    private:
        SideGate& gate;
    };

private:
    static void awaitNone(const std::atomic<std::uint32_t>& side) noexcept {
        for (std::uint32_t spin = 1; side.load(std::memory_order_seq_cst) != 0u; ++spin) {
            if (spin % 256u == 0u) std::this_thread::yield();
            else Waits::Pause();
        }
    }

    alignas(64) std::atomic<std::uint32_t> yielding{0};
    alignas(64) std::atomic<std::uint32_t> leading{0};
};

}

#endif
