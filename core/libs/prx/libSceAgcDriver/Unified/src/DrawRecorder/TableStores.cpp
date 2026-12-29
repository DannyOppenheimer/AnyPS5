#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::isBindlessStorageTable(const TableImages& entry) {
    if (entry.storagePositions.size() < 16u) return false;
    std::array<std::uint64_t, 8> seen{};
    std::size_t count = 0;
    for (const auto pos : entry.storagePositions) {
        if (pos >= entry.elements.size()) continue;
        const auto& words = entry.elements[pos].request.words;
        const auto addr = (static_cast<std::uint64_t>(words[1] & 0xFFu) << 32u) | words[0];
        if (addr == 0u) continue;
        bool found = false;
        for (std::size_t i = 0; i < count; ++i) {
            if (seen[i] == addr) {
                found = true;
                break;
            }
        }
        if (!found) {
            seen[count++] = addr;
            if (count == 8u) return true;
        }
    }
    return false;
}

inline bool DrawRecorder::tableStoresReported(const Tables::Mirror& mirror) {
    namespace Abi = ShaderRecompiler::ImageTableAbi;
    const auto& map = mirror.source != nullptr ? mirror.source->map : mirror.map;
    return map.size() > Abi::HeaderElementFaults && map[Abi::HeaderElementFaults] + map[Abi::HeaderElementCount] <= map.size();
}

inline ShaderRecompiler::BdaAbi::Fault DrawRecorder::readFaultHeader(std::span<const std::byte> bytes, bool reportLoop) {
    namespace Abi = ShaderRecompiler::BdaAbi;
    Abi::Fault report{};
    std::memcpy(&report, bytes.data(), sizeof(report));
    if (reportLoop && report.state == Abi::FaultState::Ready && report.reason == Abi::FaultReason::LoopLimit) {
        Graphics::NoteLoopGuardTrip(report.address, report.instruction, report.bytes);
    }
    return report;
}

inline void DrawRecorder::watchLoops(Graphics::Recorder& recorder, std::uint64_t serial) {
    if (faults.empty() || faults.back().serial != serial) return;
    faults.back().Watch(recorder, [buffer = faults.back().buffer] { readFaultHeader(buffer->Bytes(), true); });
}

inline void DrawRecorder::readFaults(std::span<std::byte> bytes, std::uint64_t serial, bool observed) {
    namespace Abi = ShaderRecompiler::BdaAbi;
    auto* words = reinterpret_cast<std::uint32_t*>(bytes.data());
    totals.faultReads++;
    if (words[Abi::NotedOverflowWord] != 0u) totals.writtenOverflows++;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> written;
    if (Abi::ForEachNotedRange(words, [&](std::uint64_t begin, std::size_t size) { written.emplace_back(begin, size); })) {
        totals.writtenRanges += written.size();
        for (const auto& [begin, size] : written) {
            if (begin < ShaderRecompiler::ImageTableAbi::StoreNoteBase) {
                landWritten(begin, size, serial);
                continue;
            }
            for (std::uint64_t offset = 0; offset < size; offset += 1ull << ShaderRecompiler::ImageTableAbi::StoreNotePageShift) pendingTableStores.push_back(((begin - ShaderRecompiler::ImageTableAbi::StoreNoteBase + offset) >> ShaderRecompiler::ImageTableAbi::StoreNotePageShift) << ShaderRecompiler::ImageTableAbi::StoreNoteDescriptorShift);
        }
    }
    const auto report = readFaultHeader(bytes, !observed);
    if (report.state == Abi::FaultState::Ready) {
        totals.faults++;
        const auto code = static_cast<std::uint32_t>(report.reason);
        faultReasons[code]++;
        if (report.reason == Abi::FaultReason::Unmapped) totals.unmappedFaults++;
        const bool loop = report.reason == Abi::FaultReason::LoopLimit;
        if (!loop && Downgrades::Active()) {
            char text[96];
            std::snprintf(text, sizeof(text), "pc 0x%x stage %u at 0x%llx+%u", report.instruction, report.stage, static_cast<unsigned long long>(report.address), report.bytes);
            Downgrades::NoteHashed(0u, Downgrades::Kind::PageFault, code, text);
        }
        const FaultKey faultKey{code, report.stage, report.instruction, report.address};
        if (!loop && seenFaults.size() < 32u && seenFaults.insert(faultKey).second) {
            std::fprintf(stderr, "[recode-record] first fault: reason %u at 0x%llx, %u bytes, stage %u, pc 0x%x (batch %llu)\n", code, static_cast<unsigned long long>(report.address), report.bytes, report.stage, report.instruction, static_cast<unsigned long long>(serial));
            if (report.reason == Abi::FaultReason::ImageTable && GuestMemory::Accessible(reinterpret_cast<const std::byte*>(report.address), 32u, false)) {
                std::uint32_t descriptor[8];
                std::memcpy(descriptor, reinterpret_cast<const void*>(report.address), sizeof(descriptor));
                const char* detail = report.bytes == ShaderRecompiler::ImageTableAbi::OutsideSnapshotPoison ? ": outside the snapshot"
                    : report.bytes == ShaderRecompiler::ImageTableAbi::OutsideDomainPoison ? ": outside the key domain"
                    : "";
                std::fprintf(stderr, "[recode-record] image table fault selected the descriptor %08x %08x %08x %08x %08x %08x %08x %08x (poison record %u%s)\n", descriptor[0], descriptor[1], descriptor[2], descriptor[3], descriptor[4], descriptor[5], descriptor[6], descriptor[7], report.bytes, detail);
            }
        }
        std::vector<std::uint64_t> pages;
        if (Abi::ForEachFaultPage(words, [&](std::uint64_t page) { pages.push_back(page); }) && !pages.empty()) {
            totals.faultPages += pages.size();
            RouteMemory::ServeFaultPages(pages);
        }
    }
    if (const auto probed = words[Abi::ProbeCountWord]; probed != 0u) {
        static std::atomic<std::uint32_t> lines{0};
        for (std::uint32_t slot = 0; slot < std::min(probed, Abi::ProbeSlots) && lines.fetch_add(1, std::memory_order_relaxed) < 600u; ++slot) {
            const auto* entry = words + Abi::ProbeListWord + slot * Abi::ProbeSlotWords;
            float position[4];
            std::memcpy(position, entry + 3, sizeof(position));
            std::fprintf(stderr, "[recode-probe-position] batch %llu program %08x vertex %u instance %u position %g %g %g %g z bits %08x (%u probed)\n", static_cast<unsigned long long>(serial), entry[0], entry[1], entry[2], position[0], position[1], position[2], position[3], entry[5], probed);
        }
    }
    std::memset(bytes.data(), 0, bytes.size());
}

inline void DrawRecorder::landTableStores(Graphics::Recorder& recorder) {
    auto* table = Resolve::Surfaces();
    for (const auto descriptor : pendingTableStores) {
        std::array<std::uint32_t, 8> words{};
        std::uint64_t base = 0;
        std::optional<Images::ImageKey> key;
        if (GuestMemory::Accessible(reinterpret_cast<const std::byte*>(descriptor), sizeof(words), false)) {
            std::memcpy(words.data(), reinterpret_cast<const void*>(descriptor), sizeof(words));
            try {
                base = Graphics::DecodeTextureResource(words).baseAddress;
            } catch (const std::exception&) {
                base = 0;
            }
            std::string keyWhy;
            key = Images::KeyOf(words, keyWhy);
        }
        std::uint32_t marked = 0;
        if (table != nullptr && base != 0u) {
            for (const auto& record : table->Overlapping(base, 1u)) {
                if (record->retired) continue;
                if (key.has_value()) {
                    if (!Images::SameBacking(record->key, key->surface)) continue;
                } else if (record->key.address != base) {
                    continue;
                }
                const auto owner = Images::OwnerOf(*record);
                static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, owner));
                static_cast<void>(Events::Shared().Note(record->key.address, record->key.bytes, owner));
                markRecordWritten(recorder, *table, *record);
                totals.recordWrites++;
                marked++;
            }
        }
        static std::uint32_t lines = 0;
        if (Downgrades::Active() && lines < 40u) {
            lines++;
            std::fprintf(stderr, "[recode-table-store] descriptor 0x%llx (image 0x%llx, words %08x %08x %08x %08x): %u records marked written\n", static_cast<unsigned long long>(descriptor), static_cast<unsigned long long>(base), words[0], words[1], words[2], words[3], marked);
        }
    }
    pendingTableStores.clear();
}

}

}
