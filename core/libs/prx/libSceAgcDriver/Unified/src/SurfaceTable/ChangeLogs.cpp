#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::size_t ChangedSurfaceBound = 65536u;

struct ChangedSurfaceLog {
    std::atomic<bool> on{false};
    std::atomic<bool> pending{false};
    std::mutex mutex;
    std::vector<const void*> surfaces;
    bool overflowed = false;
};

ChangedSurfaceLog& changedSurfaceLog() {
    static ChangedSurfaceLog log;
    return log;
}

}

namespace {

std::atomic<bool> linearTargetsDrawn{false};

}

void NoteLinearTarget() {
    linearTargetsDrawn.store(true, std::memory_order_release);
}

bool LinearTargetsDrawn() {
    return linearTargetsDrawn.load(std::memory_order_acquire);
}

std::uint64_t NextGeneration() {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void RaiseGeneration(Surface& surface) {
    surface.generation = NextGeneration();
    auto& log = changedSurfaceLog();
    if (!log.on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(log.mutex);
    if (log.surfaces.size() >= ChangedSurfaceBound) {
        log.surfaces.clear();
        log.overflowed = true;
    }
    log.surfaces.push_back(&surface);
    log.pending.store(true, std::memory_order_release);
}

namespace {

constexpr std::size_t ReadyImageBound = 1024u;

struct ReadyImageLog {
    std::atomic<bool> on{false};
    std::atomic<bool> pending{false};
    std::mutex mutex;
    std::vector<ReadyImage> images;
};

ReadyImageLog& readyImageLog() {
    static ReadyImageLog log;
    return log;
}

}

void LogReadyImages(bool on) {
    auto& log = readyImageLog();
    std::lock_guard lock(log.mutex);
    log.on.store(on, std::memory_order_relaxed);
    log.images.clear();
    log.pending.store(false, std::memory_order_release);
}

void NoteReadyImage(const ReadyImage& image) {
    auto& log = readyImageLog();
    if (!log.on.load(std::memory_order_relaxed) || image.address == 0u) return;
    std::lock_guard lock(log.mutex);
    if (log.images.size() >= ReadyImageBound) log.images.erase(log.images.begin(), log.images.begin() + ReadyImageBound / 2u);
    log.images.push_back(image);
    log.pending.store(true, std::memory_order_release);
}

bool HasReadyImages() {
    return readyImageLog().pending.load(std::memory_order_acquire);
}

std::vector<ReadyImage> TakeReadyImages() {
    auto& log = readyImageLog();
    std::lock_guard lock(log.mutex);
    log.pending.store(false, std::memory_order_release);
    return std::exchange(log.images, {});
}

void LogChangedSurfaces(bool on) {
    auto& log = changedSurfaceLog();
    std::lock_guard lock(log.mutex);
    log.on.store(on, std::memory_order_relaxed);
    log.surfaces.clear();
    log.overflowed = false;
    log.pending.store(false, std::memory_order_release);
}

bool HasChangedSurfaces() {
    return changedSurfaceLog().pending.load(std::memory_order_acquire);
}

std::vector<const void*> TakeChangedSurfaces(bool& overflowed) {
    auto& log = changedSurfaceLog();
    if (!log.pending.load(std::memory_order_acquire)) {
        overflowed = false;
        return {};
    }
    std::lock_guard lock(log.mutex);
    overflowed = std::exchange(log.overflowed, false);
    log.pending.store(false, std::memory_order_release);
    return std::exchange(log.surfaces, {});
}

}
