#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDAHEAD_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDAHEAD_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace AgcDriver::Unified::Resolve {
struct ResolvedDraw;
}

namespace AgcDriver::Unified::RecordAhead {

struct Entry {
    std::shared_ptr<const Resolve::ResolvedDraw> work;
    std::uint64_t index = 0;
    std::uint64_t submission = 0;
};

enum class Stop : std::uint32_t { None, Lead, Count };

class Feed {
public:
    static constexpr std::uint64_t Lead = 192u;
    static constexpr std::uint64_t Never = ~std::uint64_t{0};

    explicit Feed(bool open = true) : open(open) {}
    void Open() noexcept { open.store(true, std::memory_order_release); }
    void Push(Entry entry);
    void NotePopped(std::uint64_t count) noexcept;
    void Raise(std::uint64_t to) noexcept;
    [[nodiscard]] std::uint64_t Floor() const noexcept { return floor.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t Popped() const noexcept { return popped.load(std::memory_order_acquire); }
    std::size_t Take(std::vector<Entry>& out, std::size_t limit);
    void Keep(Entry entry) { kept.push_back(std::move(entry)); }
    std::size_t TakeKept(std::vector<Entry>& out);
    [[nodiscard]] Stop Stopped() const noexcept { return stopped; }
    [[nodiscard]] std::uint64_t Late() const noexcept { return late; }

private:
    bool stopAt(std::uint64_t count, Stop reason) noexcept;

    SrwMutex mutex;
    std::atomic<bool> open;
    std::vector<Entry> incoming;
    std::atomic<bool> anyIncoming{false};
    alignas(64) std::atomic<std::uint64_t> popped{0};
    std::atomic<std::uint64_t> wakeAt{Never};
    std::atomic<std::uint64_t> floor{0};
    alignas(64) std::vector<Entry> taking;
    std::deque<Entry> ahead;
    std::deque<Entry> kept;
    std::uint64_t keptFloor = 0;
    std::uint64_t resumeAt = 0;
    std::uint64_t late = 0;
    Stop stopped = Stop::None;
};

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

private:
    mutable std::atomic<const FoundPipeline*> held{nullptr};
};

struct Prepared {
    std::size_t ranges = 0;
    bool pipeline = false;
    bool busy = false;
};

using Prepare = Prepared (*)(const Resolve::ResolvedDraw& work, std::uint64_t submission, std::uint64_t floor, bool again);

[[nodiscard]] bool Enabled();
[[nodiscard]] bool OnBuilders();
void Run(Prepare prepare);
[[nodiscard]] Feed* Attach();
[[nodiscard]] std::uint64_t WakeSerial() noexcept;
[[nodiscard]] std::string CensusLine();

}

#endif
