#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

bool Buries(const SurfaceKey& newer, const SurfaceKey& older) {
    if (newer.address == older.address || older.bytes == 0u) return false;
    const auto begin = std::max(newer.address, older.address);
    const auto end = std::min(newer.address + newer.bytes, older.address + older.bytes);
    if (end <= begin || (end - begin) * 2u < older.bytes) return false;
    const bool isLayered = newer.depth != 0u || older.depth != 0u;
    return !(isLayered && newer.format == older.format && newer.tileMode == older.tileMode && newer.width == older.width && newer.height == older.height);
}

bool SurfaceTable::outdatesLocked(const Surface& newer, const Surface& older) const {
    if (newer.retired || older.retired || newer.lastWriter != 0u || older.lastWriter != 0u || newer.gpuNewer || older.gpuNewer) return false;
    const auto& taken = newer.registered;
    const auto& held = older.registered;
    if (taken.after == 0u || !held.Known() || taken.after < held.by || taken.at - held.at < MemoryReuseGap || !Buries(newer.key, older.key)) return false;
    const auto newerEnd = newer.key.address + newer.key.bytes;
    const auto olderEnd = older.key.address + older.key.bytes;
    if (newer.key.address >= older.key.address && newerEnd <= olderEnd && !taken.fresh) return false;
    const auto changed = [&](std::uint64_t begin, std::uint64_t end) { return begin >= end || shared.ChangedSince(begin, end - begin, held.stamp); };
    return changed(std::max(newer.key.address, older.key.address), std::min(newerEnd, olderEnd)) && changed(newer.key.address, older.key.address) && changed(olderEnd, newerEnd);
}

void SurfaceTable::buryLocked(const std::shared_ptr<Surface>& surface, std::chrono::steady_clock::time_point now) {
    if (surface->buried) return;
    surface->buried = true;
    surface->buriedAt = now;
    buried.push_back(surface);
    ++outdated;
}

void SurfaceTable::keepRegistrationLocked(const Surface& surface) {
    if (!surface.registered.Known()) return;
    if (registrations.size() >= RegistrationsKept) registrations.clear();
    registrations[surface.key] = surface.registered;
}

void SurfaceTable::restoreRegistrationLocked(const std::shared_ptr<Surface>& surface) {
    if (registrations.empty()) return;
    const auto found = registrations.find(surface->key);
    if (found == registrations.end()) return;
    surface->registered = found->second;
    surface->registered.settled = true;
    registrations.erase(found);
    unexamined.emplace_back(std::chrono::steady_clock::now(), surface);
}

void SurfaceTable::NoteRegistered(const std::shared_ptr<Surface>& surface, std::uint64_t after, std::uint64_t by, std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex);
    if (surface == nullptr || surface->retired || surface->lastWriter != 0u || surface->gpuNewer || surface->registered.by > after) return;
    surface->registered = {after, by, shared.Serial(), !surface->registered.Known(), false, now};
    surface->buried = false;
    unexamined.emplace_back(now, surface);
    ++registered;
}

void SurfaceTable::NoteSeen(const std::shared_ptr<Surface>& surface, std::uint64_t by, std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex);
    if (surface == nullptr || surface->retired || surface->lastWriter != 0u || surface->gpuNewer || surface->registered.Known()) return;
    surface->registered = {0u, by, shared.Serial(), false, false, now};
    unexamined.emplace_back(now, surface);
}

std::size_t SurfaceTable::ExamineRegistrations(std::size_t limit, std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex);
    std::size_t examined = 0;
    while (examined < limit && !unexamined.empty() && now - unexamined.front().first >= RegistrationDelay) {
        const auto surface = unexamined.front().second.lock();
        unexamined.pop_front();
        if (surface == nullptr || surface->retired) continue;
        ++examined;
        static_cast<void>(visitOverlapping(surface->key.address, surface->key.bytes, [&](const std::shared_ptr<Surface>& other) {
            if (other == surface) return false;
            if (outdatesLocked(*surface, *other)) buryLocked(other, now);
            else if (outdatesLocked(*other, *surface)) buryLocked(surface, now);
            return false;
        }));
        if (surface->registered.settled) continue;
        surface->registered.settled = true;
        surface->registered.stamp = shared.Serial();
    }
    return examined;
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::TakeBuried(std::uint64_t bytes, std::chrono::steady_clock::time_point now) {
    std::lock_guard lock(mutex);
    std::vector<std::shared_ptr<Surface>> taken;
    std::uint64_t wanted = bytes;
    for (auto left = buried.size(); left != 0u && wanted != 0u; --left) {
        auto surface = buried.front().lock();
        if (surface != nullptr && surface->buried && !surface->retired && now - surface->buriedAt < BurialDelay) break;
        buried.pop_front();
        if (surface == nullptr || !surface->buried || surface->retired) continue;
        if (surface->refreshing || surface->state != State::Ready) {
            buried.push_back(surface);
            continue;
        }
        surface->buried = false;
        if (surface->gpuNewer || surface->lastWriter != 0u) continue;
        wanted -= std::min(wanted, surface->key.bytes);
        taken.push_back(std::move(surface));
    }
    return taken;
}

void SurfaceTable::GiveUp(const std::shared_ptr<Surface>& surface) {
    std::lock_guard lock(mutex);
    if (surface == nullptr) return;
    const auto found = surfaces.find(surface->key);
    if (found == surfaces.end() || found->second != surface) return;
    evictEntryLocked(surface->key, surface);
    evictedHold.push_back(surface);
    hasEvicted.store(true, std::memory_order_release);
    surfaces.erase(found);
    ++givenUp;
    givenUpBytes += surface->key.bytes;
}

std::array<BuriedImages, 2> SurfaceTable::Buried() const {
    struct Filled {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t born = 0;
        std::uint64_t stamp = 0;
        bool held = false;
        bool idle = false;
        bool underSameStart = false;
        bool underOther = false;
    };
    std::vector<Filled> filled;
    {
        std::lock_guard lock(mutex);
        const auto recent = useMarkBefore(std::chrono::steady_clock::now() - IdleImageTime);
        filled.reserve(surfaces.size());
        for (const auto& [key, surface] : surfaces) {
            if (surface->lastWriter != 0u || surface->gpuNewer) continue;
            filled.push_back({key.address, key.address + key.bytes, surface->born, surface->stamp, surface->device != nullptr && surface->device.use_count() > 1, surface->used < recent});
        }
    }
    std::ranges::sort(filled, {}, &Filled::begin);
    for (std::size_t index = 0; index < filled.size(); ++index) {
        for (auto next = index + 1u; next < filled.size() && filled[next].begin < filled[index].end; ++next) {
            auto& older = filled[index].born < filled[next].born ? filled[index] : filled[next];
            (filled[index].begin == filled[next].begin ? older.underSameStart : older.underOther) = true;
        }
    }
    std::array<BuriedImages, 2> sums{};
    for (const auto& image : filled) {
        if (!image.underSameStart && !image.underOther) continue;
        auto& sum = sums[image.underOther ? 1u : 0u];
        const auto bytes = image.end - image.begin;
        ++sum.records;
        sum.bytes += bytes;
        if (image.held) sum.heldBytes += bytes;
        if (image.idle) sum.idleBytes += bytes;
        if (shared.ChangedSince(image.begin, bytes, image.stamp)) sum.changedBytes += bytes;
    }
    return sums;
}

std::string SurfaceTable::Kinds() const {
    struct Group {
        std::uint64_t count = 0;
        std::uint64_t bytes = 0;
    };
    std::map<std::tuple<bool, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, Group> groups;
    Group totals[2];
    std::uint64_t covered[2]{};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans[2];
    {
        std::lock_guard lock(mutex);
        for (const auto& [key, surface] : surfaces) {
            const bool written = surface->lastWriter != 0u || surface->gpuNewer;
            auto& group = groups[{written, key.width, key.height, key.depth, key.format, key.mips}];
            group.count++;
            group.bytes += key.bytes;
            totals[written ? 1 : 0].count++;
            totals[written ? 1 : 0].bytes += key.bytes;
            spans[written ? 1 : 0].emplace_back(key.address, key.address + key.bytes);
        }
    }
    for (std::size_t kind = 0; kind < 2u; ++kind) {
        std::sort(spans[kind].begin(), spans[kind].end());
        std::uint64_t end = 0;
        for (const auto& [from, to] : spans[kind]) {
            if (to <= end) continue;
            covered[kind] += to - std::max(from, end);
            end = to;
        }
    }
    std::vector<std::pair<std::uint64_t, std::string>> rows;
    for (const auto& [key, group] : groups) {
        char text[128];
        std::snprintf(text, sizeof(text), "%s %ux%ux%u format %u mips %u x%llu %llu MiB", std::get<0>(key) ? "written" : "memory", std::get<1>(key), std::get<2>(key), std::get<3>(key), std::get<4>(key), std::get<5>(key), static_cast<unsigned long long>(group.count), static_cast<unsigned long long>(group.bytes >> 20u));
        rows.emplace_back(group.bytes, text);
    }
    std::sort(rows.begin(), rows.end(), [](const auto& left, const auto& right) { return left.first > right.first; });
    char head[256];
    std::snprintf(head, sizeof(head), "[recode-image-kinds] by guest bytes: made from memory %llu records %llu MiB over %llu MiB of memory; GPU-written %llu records %llu MiB over %llu MiB of memory; largest:", static_cast<unsigned long long>(totals[0].count), static_cast<unsigned long long>(totals[0].bytes >> 20u), static_cast<unsigned long long>(covered[0] >> 20u), static_cast<unsigned long long>(totals[1].count), static_cast<unsigned long long>(totals[1].bytes >> 20u), static_cast<unsigned long long>(covered[1] >> 20u));
    std::string line = head;
    for (std::size_t index = 0; index < rows.size() && index < 24u; ++index) line += (index == 0u ? " " : "; ") + rows[index].second;
    const auto under = Buried();
    for (std::size_t kind = 0; kind < under.size(); ++kind) {
        const auto& sum = under[kind];
        char text[256];
        std::snprintf(text, sizeof(text), "; under a newer one %s: %llu records %llu MiB, %llu held by tables or batches, %llu not used for 30 s, %llu with changed memory", kind == 0u ? "at the same address" : "that starts elsewhere", static_cast<unsigned long long>(sum.records), static_cast<unsigned long long>(sum.bytes >> 20u), static_cast<unsigned long long>(sum.heldBytes >> 20u), static_cast<unsigned long long>(sum.idleBytes >> 20u), static_cast<unsigned long long>(sum.changedBytes >> 20u));
        line += text;
    }
    {
        std::lock_guard lock(mutex);
        char text[160];
        std::snprintf(text, sizeof(text), "; textures registered %llu, outdated by one %llu (%zu waiting), given up %llu with %llu MiB", static_cast<unsigned long long>(registered), static_cast<unsigned long long>(outdated), buried.size(), static_cast<unsigned long long>(givenUp), static_cast<unsigned long long>(givenUpBytes >> 20u));
        line += text;
    }
    return line + "\n";
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> SurfaceTable::Spans(bool written) const {
    std::lock_guard lock(mutex);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    for (const auto& [key, surface] : surfaces) {
        if ((surface->lastWriter != 0u) == written) spans.emplace_back(key.address, key.bytes);
    }
    return spans;
}

SurfaceTable::MirrorSpans SurfaceTable::SpansForMirror(std::uint64_t quietBefore) const {
    std::lock_guard lock(mutex);
    MirrorSpans spans;
    for (const auto& [key, surface] : surfaces) {
        if (surface->lastWriter != 0u || surface->gpuNewer || surface->mirrorStale) {
            spans.written.emplace_back(key.address, key.bytes);
            continue;
        }
        const bool quiet = surface->state == State::Ready && !surface->refreshing && !surface->retired && surface->mirrorUse != 0u && surface->mirrorUse < quietBefore;
        (quiet ? spans.quiet : spans.busy).emplace_back(key.address, key.bytes);
    }
    return spans;
}

std::pair<std::uint64_t, std::uint64_t> SurfaceTable::RetiredAlive() const {
    std::lock_guard lock(mutex);
    std::erase_if(retiredSurfaces, [](const std::weak_ptr<Surface>& surface) { return surface.expired(); });
    std::uint64_t bytes = 0;
    for (const auto& weak : retiredSurfaces) {
        if (const auto surface = weak.lock()) bytes += surface->key.bytes;
    }
    return {retiredSurfaces.size(), bytes};
}

void SurfaceTable::ReleaseAllStorageSlotOwners() {
    std::lock_guard lock(mutex);
    for (const auto& [key, surface] : surfaces) {
        if (surface != nullptr) static_cast<void>(surface->ReleaseStorageSlotOwner());
    }
}

}
