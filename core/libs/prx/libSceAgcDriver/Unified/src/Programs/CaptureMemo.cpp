#include "prx/libSceAgcDriver/Unified/src/Programs/Shared.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

std::array<std::uint64_t, MissPartNames.size()> missParts(const ShaderRecompiler::ResourceSnapshot& snapshot) {
    std::array<std::uint64_t, MissPartNames.size()> parts{};
    const auto mix = [](std::uint64_t& hash, std::uint64_t value) {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    const auto descriptors = [&](std::uint64_t& hash, const std::vector<ShaderRecompiler::DescriptorValue>& values) {
        mix(hash, values.size());
        for (const auto& value : values) {
            for (std::uint32_t index = 0; index < value.dwordCount && index < value.dwords.size(); ++index) mix(hash, value.dwords[index]);
        }
    };
    descriptors(parts[0], snapshot.buffers);
    mix(parts[11], snapshot.images.size());
    for (const auto& value : snapshot.images) {
        if (value.dwordCount == 0u) continue;
        mix(parts[1], value.dwords[0]);
        mix(parts[1], value.dwords[1] & 0xffu);
        if (value.dwordCount > 1u) mix(parts[11], value.dwords[1] & ~0xffu);
        for (std::uint32_t index = 2; index < value.dwordCount && index < value.dwords.size(); ++index) mix(parts[11], value.dwords[index]);
    }
    descriptors(parts[2], snapshot.samplers);
    for (const auto& view : snapshot.registeredImages) {
        mix(parts[3], view.record);
        mix(parts[3], view.backingSerial);
        mix(parts[4], view.address);
        mix(parts[4], view.rangeAddress);
        mix(parts[4], view.allocationAddress);
        for (const auto word : view.provenance.dwords) mix(parts[5], word);
        for (const auto word : view.effective.dwords) mix(parts[5], word);
        mix(parts[15], view.resource);
        mix(parts[15], view.rangeBytes);
        mix(parts[15], view.allocationBytes);
        mix(parts[15], (view.hasRange ? 1u : 0u) | (view.readable ? 2u : 0u) | (view.writable ? 4u : 0u) | (view.gpu ? 8u : 0u));
    }
    const auto table = [&](const ShaderRecompiler::ImageTableColumnSnapshot& column) {
        mix(parts[6], column.base);
        mix(parts[6], column.size);
        mix(parts[7], column.words.Hash());
        mix(parts[8], column.pointers.Hash());
        mix(parts[8], column.codes.Hash());
        mix(parts[12], column.records);
        mix(parts[12], column.keys);
        mix(parts[12], column.fault);
        mix(parts[12], (column.outside ? 1u : 0u) | (column.nested ? 2u : 0u) | (column.pointerKeyed ? 4u : 0u));
        mix(parts[13], column.readRanges.Hash());
    };
    mix(parts[12], snapshot.tables.shader);
    for (const auto& column : snapshot.tables.tables) table(column);
    for (const auto& column : snapshot.tables.nested) table(column);
    for (const auto& [base, size] : snapshot.tables.ranges) {
        mix(parts[14], base);
        mix(parts[14], size);
    }
    mix(parts[9], static_cast<std::uint64_t>(snapshot.uniformFill.kind));
    mix(parts[9], snapshot.uniformFill.value);
    mix(parts[10], snapshot.flattenedSrt.size());
    mix(parts[10], snapshot.userData.size());
    return parts;
}

void captureBorderColors(const QueueState& queue, ProgramSet& out) {
    out.borderColors.clear();
    for (const auto& stage : out.stages) {
        if (!stage.result->directHeap || stage.capture->snapshot.samplers.empty()) continue;
        const auto& samplers = stage.capture->snapshot.samplers;
        for (const auto& binding : stage.variant->info.bindings.descriptors) {
            if (binding.kind != ShaderRecompiler::DescriptorBindingKind::Samplers) continue;
            for (const auto resource : binding.resources) {
                if (resource >= samplers.size()) continue;
                const auto index = Graphics::BorderColorTableIndex(std::span(samplers[resource].dwords).first(4));
                if (!index || std::ranges::any_of(out.borderColors, [&](const auto& entry) { return entry.first == *index; })) continue;
                const auto base = stage.stage == Stage::Compute
                    ? Graphics::BorderColorTableBase(queue.userConfig, Graphics::ComputeBorderColorBase)
                    : Graphics::BorderColorTableBase(queue.context, Graphics::GraphicsBorderColorBase);
                if (!base) throw std::runtime_error("sampler reads border color table entry " + std::to_string(*index) + ", but the table base register was never written");
                const auto address = Graphics::BorderColorTableEntry(*base, *index);
                Graphics::BorderColor color{};
                const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Capture);
                GuestMemory::Read(address, std::as_writable_bytes(std::span(color)), 4);
                out.decodeReads.emplace_back(address, sizeof(color));
                out.borderColors.emplace_back(*index, color);
            }
        }
    }
}

template <typename T>
std::uint64_t capacityBytes(const std::vector<T>& values) {
    return static_cast<std::uint64_t>(values.capacity()) * sizeof(T);
}

void reportLargeTemplate(const ShaderRecompiler::ResultTemplate& shape) {
    static std::atomic<bool> reported{false};
    const auto bytes = ShaderRecompiler::ResultTemplateBytes(shape);
    if (bytes < (256u << 10u) || reported.exchange(true)) return;
    const auto& result = *shape.result;
    std::uint64_t descriptors = 0;
    std::uint64_t largestBinding = 0;
    for (const auto& binding : result.bindings) {
        descriptors += capacityBytes(binding.guestDescriptor);
        largestBinding = std::max<std::uint64_t>(largestBinding, binding.guestDescriptor.size());
    }
    std::uint64_t readRanges = capacityBytes(result.imageTableReadRanges);
    for (const auto& ranges : result.imageTableReadRanges) readRanges += capacityBytes(ranges);
    std::fprintf(stderr, "[recode-resolve] first large template: %llu bytes; %zu bindings, descriptor words %llu bytes (largest %llu words), push %zu, table poison %llu, table ranges %llu, table read ranges %llu, vertex patches %llu, runtime images %llu, fragment parameters %llu, vertex attributes %llu\n", static_cast<unsigned long long>(bytes), result.bindings.size(), static_cast<unsigned long long>(descriptors), static_cast<unsigned long long>(largestBinding), result.pushConstants.size(), static_cast<unsigned long long>(capacityBytes(result.imageTablePoison)), static_cast<unsigned long long>(capacityBytes(result.imageTableRanges)), static_cast<unsigned long long>(readRanges), static_cast<unsigned long long>(capacityBytes(result.vertexInputPatches)), static_cast<unsigned long long>(capacityBytes(result.runtimeImageResources)), static_cast<unsigned long long>(capacityBytes(result.fragmentParameters)), static_cast<unsigned long long>(capacityBytes(result.vertexAttributes)));
}

struct ForkSeen {
    std::vector<std::uint64_t> modules;
    ShaderRecompiler::ResourceSnapshot last;
};

void appendDescriptorChanges(std::string& line, const char* kind, const std::vector<ShaderRecompiler::DescriptorValue>& before, const std::vector<ShaderRecompiler::DescriptorValue>& after, std::uint32_t& shown) {
    if (before.size() != after.size()) {
        line += " " + std::string(kind) + "s " + std::to_string(before.size()) + "->" + std::to_string(after.size());
        return;
    }
    for (std::size_t index = 0; index < after.size(); ++index) {
        const auto& a = before[index];
        const auto& b = after[index];
        for (std::uint32_t word = 0; word < std::max(a.dwordCount, b.dwordCount) && word < b.dwords.size(); ++word) {
            if (a.dwords[word] == b.dwords[word]) continue;
            if (shown++ >= 8u) return;
            char text[96];
            std::snprintf(text, sizeof(text), " %s%zu.w%u %08x->%08x", kind, index, word, a.dwords[word], b.dwords[word]);
            line += text;
        }
    }
}

void reportModuleFork(std::uint64_t codeAddress, const ShaderRecompiler::ResultTemplate& shape, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    if (!Downgrades::Active() || shape.result == nullptr) return;
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, ForkSeen> seen;
    static std::uint32_t lines = 0;
    const auto module = shape.result->spirv.ContentHash().low;
    std::lock_guard lock(mutex);
    auto& entry = seen[codeAddress];
    const bool known = std::ranges::find(entry.modules, module) != entry.modules.end();
    if (!known && !entry.modules.empty() && lines < 400u) {
        ++lines;
        std::string line;
        std::uint32_t shown = 0;
        appendDescriptorChanges(line, "image", entry.last.images, snapshot.images, shown);
        appendDescriptorChanges(line, "sampler", entry.last.samplers, snapshot.samplers, shown);
        appendDescriptorChanges(line, "buffer", entry.last.buffers, snapshot.buffers, shown);
        if (entry.last.registeredImages.size() != snapshot.registeredImages.size()) line += " registered " + std::to_string(entry.last.registeredImages.size()) + "->" + std::to_string(snapshot.registeredImages.size());
        if (entry.last.userData != snapshot.userData) line += " userData";
        if (entry.last.flattenedSrt != snapshot.flattenedSrt) line += " flattenedSrt";
        std::fprintf(stderr, "[recode-module-fork] %016llx module %zu %016llx:%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), entry.modules.size() + 1u, static_cast<unsigned long long>(module), line.empty() ? " no descriptor word differs" : line.c_str());
    }
    if (!known) entry.modules.push_back(module);
    entry.last = snapshot;
}

std::uint64_t hashCaptureMemoKey(const CaptureMemoKey& key) {
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    mix(reinterpret_cast<std::uintptr_t>(key.artifact));
    mix(key.codeAddress);
    mix((static_cast<std::uint64_t>(key.stage) << 32u) | key.pushOffset);
    mix((static_cast<std::uint64_t>(key.pushBudget) << 32u) | key.firstUserSgpr);
    mix((static_cast<std::uint64_t>(key.waveSize) << 32u) | key.userDataCount);
    mix(key.userDataMask);
    for (std::uint32_t i = 0; i < key.userDataCount; ++i) mix(key.userData[i]);
    mix(key.pixelHash);
    mix(key.floatModeBits);
    mix(key.vertexHash);
    mix(key.computeHash);
    return hash;
}

SpanDigest digestBytes(const void* data, std::size_t size) {
    if (size <= 16u) {
        SpanDigest raw{};
        if (size != 0u) std::memcpy(&raw, data, size);
        return raw;
    }
    const auto* ptr = static_cast<const std::byte*>(data);
    std::uint64_t h0 = 0x9e3779b97f4a7c15ull ^ size;
    std::uint64_t h1 = 0xbf58476d1ce4e5b9ull ^ (size * 0x94d049bb133111ebull);
    std::uint64_t h2 = 0x94d049bb133111ebull ^ (size * 0x9e3779b97f4a7c15ull);
    std::uint64_t h3 = 0x517cc1b727220a95ull ^ (size * 0xbf58476d1ce4e5b9ull);
    std::size_t offset = 0;
    while (offset + 32u <= size) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, ptr + offset, 8u);
        std::memcpy(&w1, ptr + offset + 8u, 8u);
        std::memcpy(&w2, ptr + offset + 16u, 8u);
        std::memcpy(&w3, ptr + offset + 24u, 8u);
        h0 = (h0 ^ w0) * 0x9e3779b185ebca87ull;
        h1 = (h1 ^ w1) * 0xc2b2ae3d27d4eb4full;
        h2 = (h2 ^ w2) * 0x165667b19e3779f9ull;
        h3 = (h3 ^ w3) * 0x85ebca77c2b2ae63ull;
        offset += 32u;
    }
    while (offset + 8u <= size) {
        std::uint64_t word = 0;
        std::memcpy(&word, ptr + offset, 8u);
        h0 = (h0 ^ word) * 0x9e3779b185ebca87ull;
        offset += 8u;
    }
    if (offset < size) {
        std::uint64_t tail = 0;
        std::memcpy(&tail, ptr + offset, size - offset);
        h1 = (h1 ^ tail) * 0xc2b2ae3d27d4eb4full;
    }
    h0 ^= h2 ^ (h0 >> 29u);
    h1 ^= h3 ^ (h1 >> 31u);
    h0 *= 0xff51afd7ed558ccdull;
    h1 *= 0xbf58476d1ce4e5b9ull;
    h0 ^= h0 >> 33u;
    h1 ^= h1 >> 27u;
    return {h0, h1};
}

void evictCaptureMemo(CaptureMemoTable& table, std::size_t targetBytes) {
    if (table.evicting.exchange(true, std::memory_order_acq_rel)) return;
    struct ResetGuard {
        std::atomic<bool>& flag;
        ~ResetGuard() { flag.store(false, std::memory_order_release); }
    } reset{table.evicting};
    for (int pass = 0; pass < 3 && table.totalWatchedBytes.load(std::memory_order_relaxed) > targetBytes; ++pass) {
        const auto nowClock = table.clock.load(std::memory_order_relaxed);
        for (std::size_t step = 0; step < CaptureMemoTable::Stripes && table.totalWatchedBytes.load(std::memory_order_relaxed) > targetBytes; ++step) {
            const auto stripe = table.evictCursor.fetch_add(1u, std::memory_order_relaxed) & (CaptureMemoTable::Stripes - 1u);
            std::size_t freedBytes = 0;
            std::uint64_t freedEntries = 0;
            std::vector<std::shared_ptr<const CaptureMemoBody>> freed;
            const auto release = [&](CaptureMemoEntry& way) {
                freedBytes += way.watchedBytes;
                ++freedEntries;
                freed.push_back(std::move(way.body));
                way = CaptureMemoEntry{};
            };
            {
                std::lock_guard lock(table.stripes[stripe]);
                for (std::size_t slot = stripe; slot < CaptureMemoTable::Sets; slot += CaptureMemoTable::Stripes) {
                    auto& ways = table.sets[slot];
                    if (pass == 0) {
                        for (auto& way : ways) {
                            if (way.Occupied() && way.Hits() == 0u && way.Used() + 8192u < nowClock) release(way);
                        }
                    } else if (pass == 1) {
                        for (auto& way : ways) {
                            if (way.Occupied() && way.Used() + 65536u < nowClock) release(way);
                        }
                    } else {
                        CaptureMemoEntry* victim = nullptr;
                        for (auto& way : ways) {
                            if (!way.Occupied()) continue;
                            if (victim == nullptr || ((way.Hits() == 0u) != (victim->Hits() == 0u) ? (way.Hits() == 0u) : (way.Used() < victim->Used()))) {
                                victim = &way;
                            }
                        }
                        if (victim != nullptr) release(*victim);
                    }
                }
            }
            if (freedBytes != 0u) table.totalWatchedBytes.fetch_sub(freedBytes, std::memory_order_relaxed);
            if (freedEntries != 0u) table.evicted.fetch_add(freedEntries, std::memory_order_relaxed);
        }
    }
}

void maybeReportCaptureMemo(CaptureMemoTable& table) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto due = table.nextReport.load(std::memory_order_relaxed);
    if (now < due || !table.nextReport.compare_exchange_strong(due, now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(10)).count(), std::memory_order_relaxed)) return;
    {
        std::array<double, 3> average{};
        std::array<std::uint64_t, 3> counts{};
        for (std::size_t outcome = 0; outcome < 3; ++outcome) {
            counts[outcome] = table.stageCounts[outcome].exchange(0, std::memory_order_relaxed);
            const auto nanos = table.stageNanos[outcome].exchange(0, std::memory_order_relaxed);
            average[outcome] = counts[outcome] == 0u ? 0.0 : static_cast<double>(nanos) / static_cast<double>(counts[outcome]) / 1000.0;
        }
        std::fprintf(stderr, "[recode-stage-outcomes] since the last report: memo hits %llu at %.1f us, misses %llu at %.1f us, unmemoized %llu at %.1f us per stage\n", static_cast<unsigned long long>(counts[0]), average[0], static_cast<unsigned long long>(counts[1]), average[1], static_cast<unsigned long long>(counts[2]), average[2]);
    }
    std::fprintf(stderr, "[recode-capture-memo] hits %llu (relocated %llu, patched %llu, %llu of them with another template, patch refused %llu) misses %llu invalidated %llu (allocGen %llu watched %llu) evicted %llu skipped (canMemo %llu regions %llu cap %llu) watched %.1f MiB; missWhy (first %llu ud %llu px %llu vx %llu cs %llu other %llu); udStore (nonRefill %llu valOnly %llu baseVal %llu relocDrop %llu); udChg (baseOnly %llu baseVal %llu valOnly %llu)\n", static_cast<unsigned long long>(table.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.relocatedHits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchedHits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchOtherShape.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchRefused.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.misses.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.invalidated.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missAllocGen.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missWatched.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.evicted.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipCanMemo.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipRegions.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipCap.load(std::memory_order_relaxed)), static_cast<double>(table.totalWatchedBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0), static_cast<unsigned long long>(table.missFirstArtifact.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missUserData.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missPixelHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missVertexHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missComputeHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missOtherKey.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udNonRefillable.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udAsValueOnly.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udAsBaseAndValue.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udRelocDropped.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgBaseOnly.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgBaseVal.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgValOnly.load(std::memory_order_relaxed)));
}

}

}
