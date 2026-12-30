#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PASSUNIT_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PASSUNIT_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace AgcDriver::Unified::PassUnits {

inline constexpr std::size_t PassUnitCap = 64u;
inline constexpr std::size_t WorkerArenaBytes = std::size_t{2} << 20u;
inline constexpr std::size_t WorkerArenaSlabs = 4u;

[[nodiscard]] inline bool Enabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("APS5_RECODE_PASS_UNITS");
        return value == nullptr || value[0] == '\0' || value[0] != '0';
    }();
    return enabled;
}

struct Range {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    bool write = false;

    bool operator==(const Range&) const = default;
};

struct PassGroupKey {
    bool dispatch = false;
    std::uint64_t key = 0;

    bool operator==(const PassGroupKey&) const = default;
};

class WorkerBumpArena {
public:
    explicit WorkerBumpArena(std::size_t slabBytes = WorkerArenaBytes) : slabSize(slabBytes) {
        slabs.reserve(WorkerArenaSlabs);
    }

    struct Slab {
        std::unique_ptr<std::byte[]> memory;
        std::size_t capacity = 0;
        std::size_t used = 0;
        std::uint64_t retireSerial = 0;
    };

    void RetireThrough(std::uint64_t completedSerial) noexcept {
        for (std::size_t i = 0; i < slabs.size(); ++i) {
            if (slabs[i].retireSerial != 0u && slabs[i].retireSerial <= completedSerial) {
                slabs[i].used = 0u;
                slabs[i].retireSerial = 0u;
            }
        }
        for (std::size_t i = 0; i < slabs.size(); ++i) {
            if (slabs[i].retireSerial == 0u && slabs[i].used == 0u) {
                activeIndex = i;
                return;
            }
        }
    }

    void MarkActiveRetire(std::uint64_t serial) noexcept {
        if (activeIndex < slabs.size() && slabs[activeIndex].used != 0u) {
            slabs[activeIndex].retireSerial = std::max(slabs[activeIndex].retireSerial, serial);
        }
    }

    void ResetActive() noexcept {
        if (activeIndex < slabs.size()) {
            slabs[activeIndex].used = 0u;
            slabs[activeIndex].retireSerial = 0u;
        }
    }

    [[nodiscard]] void* Allocate(std::size_t bytes, std::size_t alignment = 16u) {
        const std::size_t alignMask = alignment > 1u ? alignment - 1u : 0u;
        auto tryFrom = [&](Slab& slab) -> void* {
            const auto base = reinterpret_cast<std::uintptr_t>(slab.memory.get());
            const auto alignedAddr = (base + slab.used + alignMask) & ~alignMask;
            const auto offset = static_cast<std::size_t>(alignedAddr - base);
            if (offset + bytes > slab.capacity) return nullptr;
            slab.used = offset + bytes;
            return slab.memory.get() + offset;
        };
        if (activeIndex < slabs.size()) {
            if (void* ptr = tryFrom(slabs[activeIndex]); ptr != nullptr) return ptr;
        }
        for (std::size_t i = slabs.size(); i-- > 0u;) {
            if (slabs[i].retireSerial == 0u && slabs[i].used == 0u && slabs[i].capacity >= bytes) {
                activeIndex = i;
                if (void* ptr = tryFrom(slabs[i]); ptr != nullptr) return ptr;
            }
        }
        const std::size_t cap = std::max(slabSize, bytes + alignment);
        Slab next;
        next.memory = std::make_unique_for_overwrite<std::byte[]>(cap);
        next.capacity = cap;
        slabs.push_back(std::move(next));
        activeIndex = slabs.size() - 1u;
        return tryFrom(slabs[activeIndex]);
    }

    template <typename T>
    [[nodiscard]] std::span<T> AllocateArray(std::size_t count) {
        if (count == 0u) return {};
        auto* raw = static_cast<T*>(Allocate(count * sizeof(T), alignof(T)));
        return {raw, count};
    }

    [[nodiscard]] std::size_t ActiveUsed() const noexcept {
        return activeIndex < slabs.size() ? slabs[activeIndex].used : 0u;
    }

    [[nodiscard]] std::size_t SlabCount() const noexcept {
        return slabs.size();
    }

private:
    std::size_t slabSize = WorkerArenaBytes;
    std::vector<Slab> slabs;
    std::size_t activeIndex = 0;
};

[[nodiscard]] inline std::span<Range> BuildRangeUnion(WorkerBumpArena& arena, std::span<const Range> input) {
    if (input.empty()) return {};
    auto out = arena.AllocateArray<Range>(input.size());
    std::size_t count = 0u;
    for (const auto& r : input) {
        if (r.end > r.begin) out[count++] = r;
    }
    if (count == 0u) return {};
    std::sort(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(count), [](const Range& a, const Range& b) {
        if (a.begin != b.begin) return a.begin < b.begin;
        if (a.end != b.end) return a.end < b.end;
        return a.write && !b.write;
    });
    std::size_t merged = 0u;
    for (std::size_t i = 0; i < count; ++i) {
        if (merged != 0u && out[i].begin <= out[merged - 1u].end) {
            out[merged - 1u].end = std::max(out[merged - 1u].end, out[i].end);
            out[merged - 1u].write = out[merged - 1u].write || out[i].write;
        } else {
            out[merged++] = out[i];
        }
    }
    return out.first(merged);
}

}

#endif
