#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_UPLOADROOMS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_UPLOADROOMS_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

struct UploadRoom {
    std::byte* bytes = nullptr;
    std::size_t size = 0;
    std::uint64_t handle = 0;
    std::shared_ptr<void> keep;

    [[nodiscard]] bool Holds(const std::byte* at) const { return at >= bytes && static_cast<std::size_t>(at - bytes) < size; }
};

class UploadRooms {
public:
    using Open = std::function<UploadRoom()>;
    static constexpr std::size_t RoomBytes = std::size_t{1} << 20u;
    static constexpr std::size_t Smallest = 4096;
    static constexpr std::size_t LeastLeft = std::size_t{64} << 10u;

    void SetSource(Open next) {
        open = std::move(next);
        Clear();
    }

    [[nodiscard]] std::byte* Allocate(std::size_t bytes) {
        if (!open || bytes < Smallest || bytes > RoomBytes) return nullptr;
        if (auto* const place = placeIn(bytes); place != nullptr) return place;
        if (exhausted) return nullptr;
        auto room = open();
        exhausted = room.bytes == nullptr;
        if (exhausted) return nullptr;
        rooms.push_back({std::move(room), 0u, false});
        return placeIn(bytes);
    }

    void Take(std::vector<UploadRoom>& out) {
        out.clear();
        for (const auto& held : rooms) {
            if (held.written) out.push_back(held.room);
        }
        exhausted = false;
        if (rooms.empty()) return;
        auto last = std::move(rooms.back());
        rooms.clear();
        if (last.room.size - last.used < LeastLeft) return;
        last.written = false;
        rooms.push_back(std::move(last));
    }

    void Clear() {
        rooms.clear();
        exhausted = false;
    }

private:
    struct Held {
        UploadRoom room;
        std::size_t used = 0;
        bool written = false;
    };

    [[nodiscard]] std::byte* placeIn(std::size_t bytes) {
        constexpr std::size_t LineMask = 63;
        if (rooms.empty()) return nullptr;
        auto& held = rooms.back();
        const auto start = (held.used + LineMask) & ~LineMask;
        if (start > held.room.size || held.room.size - start < bytes) return nullptr;
        held.used = start + bytes;
        held.written = true;
        return held.room.bytes + start;
    }

    Open open;
    std::vector<Held> rooms;
    bool exhausted = false;
};

}

#endif
