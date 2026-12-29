#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_SURFACETABLE_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_SURFACETABLE_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <limits>
#include <mutex>
#include <map>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::size_t RetiredLogEntries = 65536;

std::atomic<MemoryReliefHook> memoryReliefHook{nullptr};

struct LifeWatch {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    std::atomic<std::uint32_t> lines{0};
    double afterMilliseconds = 0.0;
    std::uint32_t width = 0;
    std::uint32_t format = 0;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

LifeWatch& lifeWatch() {
    static LifeWatch watch;
    static const bool parsed = [] {
        if (const char* after = std::getenv("APS5_RECODE_WATCH_RECORDS_AFTER"); after != nullptr) watch.afterMilliseconds = std::strtod(after, nullptr) * 1000.0;
        if (const char* width = std::getenv("APS5_RECODE_WATCH_RECORDS_WIDTH"); width != nullptr) {
            char* end = nullptr;
            watch.width = static_cast<std::uint32_t>(std::strtoul(width, &end, 10));
            if (end != nullptr && *end == ':') watch.format = static_cast<std::uint32_t>(std::strtoul(end + 1, nullptr, 10));
        }
        const char* value = std::getenv("APS5_RECODE_WATCH_RECORDS");
        for (const char* at = value; at != nullptr && *at != '\0';) {
            char* end = nullptr;
            const auto address = std::strtoull(at, &end, 16);
            std::uint64_t bytes = 1;
            if (end != nullptr && *end == '+') bytes = std::strtoull(end + 1, &end, 16);
            if (end == at) break;
            watch.ranges.emplace_back(address, bytes);
            at = end;
            while (*at == ',' || *at == ' ') ++at;
        }
        return true;
    }();
    static_cast<void>(parsed);
    return watch;
}

struct LifeEntry {
    double milliseconds = 0.0;
    const char* event = "";
    SurfaceKey key{};
    bool gpuNewer = false;
    std::uint64_t writer = 0;
    std::string detail;
};

void watchLife(const char* event, const Surface& surface, const std::string& detail = {}) {
    auto& watch = lifeWatch();
    if (watch.ranges.empty()) return;
    const auto& key = surface.key;
    if (watch.width != 0u && key.width != watch.width) return;
    if (watch.format != 0u && key.format != watch.format) return;
    if (std::ranges::none_of(watch.ranges, [&](const auto& range) { return range.first < key.address + key.bytes && key.address < range.first + range.second; })) return;
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - watch.start).count();
    if (elapsed < watch.afterMilliseconds) return;
    if (watch.lines.fetch_add(1, std::memory_order_relaxed) >= 4000u) return;
    std::fprintf(stderr, "[recode-record-life] %.3f ms %s %p 0x%llx+0x%llx %ux%u mips %u format %u tile %u gpu-newer %u state %u writer %016llx%s%s\n", elapsed, event, static_cast<const void*>(&surface), static_cast<unsigned long long>(key.address), static_cast<unsigned long long>(key.bytes), key.width, key.height, key.mips, key.format, key.tileMode, surface.gpuNewer ? 1u : 0u, static_cast<unsigned>(surface.state), static_cast<unsigned long long>(surface.lastWriter), detail.empty() ? "" : ": ", detail.c_str());
}

bool watchesLife() {
    return !lifeWatch().ranges.empty();
}

}

template<typename TVisit>
bool SurfaceTable::visitOverlapping(std::uint64_t address, std::uint64_t bytes, TVisit&& visit) const {
    if (bytes == 0u || !occupancy.Occupied(address, bytes)) return false;
    const auto end = address + bytes;
    for (const auto& surface : large) {
        if (surface->key.address < end && address < surface->key.address + surface->key.bytes && visit(surface)) return true;
    }
    if (addressBuckets.empty()) return false;
    const auto firstBucket = address >> AddressBucketShift;
    const auto lastBucket = (end - 1u) >> AddressBucketShift;
    const auto visitBucket = [&](std::uint64_t b, const std::vector<std::shared_ptr<Surface>>& bucket) {
        for (const auto& surface : bucket) {
            const auto& key = surface->key;
            if (b > firstBucket && (key.address >> AddressBucketShift) < b) continue;
            if (key.address < end && address < key.address + key.bytes && visit(surface)) return true;
        }
        return false;
    };
    if ((lastBucket - firstBucket) < addressBuckets.size()) {
        for (auto b = firstBucket; b <= lastBucket; ++b) {
            const auto it = addressBuckets.find(b);
            if (it != addressBuckets.end() && visitBucket(b, it->second)) return true;
        }
    } else {
        for (const auto& [b, bucket] : addressBuckets) {
            if (b >= firstBucket && b <= lastBucket && visitBucket(b, bucket)) return true;
        }
    }
    return false;
}

}

#endif
