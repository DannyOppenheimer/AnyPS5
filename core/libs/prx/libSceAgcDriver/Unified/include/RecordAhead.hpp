#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDAHEAD_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDAHEAD_HPP

#include <atomic>
#include <cstdint>
#include <memory>

namespace AgcDriver::Unified::RecordAhead {

inline std::atomic<std::uint64_t>& Detachments() noexcept {
    static std::atomic<std::uint64_t> count{0};
    return count;
}

struct FoundPipeline {
    std::uint64_t detachments = 0;
    std::uint64_t device = 0;
    std::uint64_t heap = 0;
    std::uint64_t mainLayout = 0;
    std::uint64_t fragmentLayout = 0;
    std::uint64_t hash = 0;
    std::weak_ptr<void> pipeline;
    std::uint64_t shape = 0;
    bool namesBuffers = false;
    std::unique_ptr<const FoundPipeline> before;

    [[nodiscard]] bool Current() const noexcept { return detachments == Detachments().load(std::memory_order_acquire); }
};

class PipelineSlot {
public:
    PipelineSlot() = default;
    PipelineSlot(const PipelineSlot&) noexcept {}
    PipelineSlot& operator=(const PipelineSlot&) noexcept { return *this; }
    ~PipelineSlot() { delete held.load(std::memory_order_acquire); }

    [[nodiscard]] const FoundPipeline* Get() const noexcept {
        const auto* const found = held.load(std::memory_order_acquire);
        return found != nullptr && found->Current() ? found : nullptr;
    }
    void Publish(std::unique_ptr<FoundPipeline> made) const noexcept {
        const auto* last = held.load(std::memory_order_acquire);
        if (last != nullptr && last->Current()) return;
        made->before.reset(last);
        if (held.compare_exchange_strong(last, made.get(), std::memory_order_acq_rel, std::memory_order_acquire)) static_cast<void>(made.release());
        else static_cast<void>(made->before.release());
    }
    void Clear() noexcept { delete held.exchange(nullptr, std::memory_order_acq_rel); }

private:
    mutable std::atomic<const FoundPipeline*> held{nullptr};
};

[[nodiscard]] bool OnBuilders();

}

#endif
