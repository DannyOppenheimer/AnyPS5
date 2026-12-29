#include "prx/libSceAgcDriver/Unified/src/Programs/Shared.hpp"
#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

CaptureMemoTable& captureMemoTable() {
    static auto* table = new CaptureMemoTable();
    return *table;
}

std::uint64_t lookupArtifactMask(CaptureMemoTable& table, const void* artifact, std::uint64_t fallback) {
    const auto maskSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
    std::lock_guard lock(table.maskStripes[maskSlot & (CaptureMemoTable::Stripes - 1u)]);
    const auto& entry = table.artifactMasks[maskSlot];
    return entry.artifact == artifact ? entry.mask : fallback;
}

std::uint64_t updateArtifactMask(CaptureMemoTable& table, const void* artifact, std::uint64_t mask) {
    const auto maskSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
    std::lock_guard lock(table.maskStripes[maskSlot & (CaptureMemoTable::Stripes - 1u)]);
    auto& entry = table.artifactMasks[maskSlot];
    if (entry.artifact == artifact) entry.mask |= mask;
    else entry = {artifact, mask};
    return entry.mask;
}

ReadLists::StageKey readListKey(const CaptureMemoKey& key) {
    ReadLists::StageKey stageKey;
    stageKey.words = {reinterpret_cast<std::uintptr_t>(key.artifact), key.codeAddress, (static_cast<std::uint64_t>(key.stage) << 32u) | key.pushOffset, (static_cast<std::uint64_t>(key.pushBudget) << 32u) | key.firstUserSgpr, (static_cast<std::uint64_t>(key.waveSize) << 32u) | key.userDataCount, key.pixelHash, key.floatModeBits, key.vertexHash, key.computeHash, 0u, 0u, 0u};
    return stageKey;
}

void takeReadListHit(const ReadListHit& hit, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    takeReadList(*hit.list, hit.state, stage, decodeReads);
}

void verifyReadList(const ReadListHit& hit, const StageProgram& full, std::uint64_t codeAddress) {
    StageProgram listed;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
    takeReadListHit(hit, listed, reads);
    ReadLists::Note(ReadLists::Count::VerifyCompared);
    if (const auto* difference = readListDifference(listed, full); difference != nullptr) {
        ReadLists::Note(ReadLists::Count::VerifyMismatches);
        Downgrades::Note(codeAddress, Downgrades::Kind::ReadListMismatch, hit.state.changed ? 1u : 0u, difference);
    }
}

struct PreparedMemoEntry {
    DriverDetail::SharedCode code;
    std::size_t codeOffset = 0;
    std::uint64_t codeAddress = 0;
    ShaderRecompiler::BindingLayout layout;
    std::shared_ptr<const ShaderRecompiler::SourceHandle> handle;
};

std::array<std::atomic<std::uint64_t>, 65536>& preparedSeen() {
    static auto& table = *new std::array<std::atomic<std::uint64_t>, 65536>{};
    return table;
}

bool shaderPreparedBefore(std::uint64_t keyHash) {
    const auto tag = keyHash != 0u ? keyHash : 1u;
    return preparedSeen()[(tag ^ (tag >> 16u)) & 65535u].load(std::memory_order_relaxed) == tag;
}

void noteShaderPrepared(std::uint64_t keyHash) {
    const auto tag = keyHash != 0u ? keyHash : 1u;
    preparedSeen()[(tag ^ (tag >> 16u)) & 65535u].store(tag, std::memory_order_relaxed);
}

std::shared_ptr<const ShaderRecompiler::SourceHandle> prepareShader(const ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, bool probed,
        std::optional<ShaderRecompiler::PreparedShaderInvocation>& invocation, std::shared_ptr<const DriverDetail::PreparedShaderState::UserDataLink>& linking) {
    const auto prepare = [&] {
        if (request.shader.stage == Stage::Compute && DriverDetail::MayContainSwappc(request.shader.code)) {
            invocation = DriverDetail::InvocationFor(snapshot, codeOffset, request, false, &linking);
            return invocation->Source();
        }
        return ShaderRecompiler::PrepareShader(request);
    };
    const auto prepareWithPause = [&](std::uint64_t keyHash) {
        if (shaderPreparedBefore(keyHash)) return prepare();
        const HostStall::ClockPauseScope clockPause;
        auto handle = prepare();
        if (handle != nullptr) noteShaderPrepared(keyHash);
        if (handle != nullptr && !probed) InterfaceHistory::NoteUse(snapshot, codeOffset, request);
        return handle;
    };
    if (probed || !request.useCache || request.shader.code.data() != snapshot.code.data() + codeOffset || request.shader.code.size() != snapshot.code.size() - codeOffset) {
        const std::uint64_t fallbackHash = (request.shader.codeAddress * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(request.shader.stage) << 56u) ^ (codeOffset * 0x100000001b3ull);
        return prepareWithPause(fallbackHash);
    }
    constexpr std::size_t Slots = 1024;
    struct PreparedMemoCache {
        std::vector<PreparedMemoEntry> entries{Slots};
        std::vector<std::uint64_t> key;
    };
    static FastTls<PreparedMemoCache> memoCacheTls;
    auto& memoCache = memoCacheTls.Get();
    auto& entries = memoCache.entries;
    auto& key = memoCache.key;
    ShaderRecompiler::BuildPreparedShaderKey(request, key);
    std::uint64_t hash = 0xcbf29ce484222325ull ^ reinterpret_cast<std::uintptr_t>(request.shader.code.data());
    for (const auto word : key) hash = (hash ^ word) * 0x100000001b3ull;
    hash = (hash ^ request.layout.pushConstantOffsetBytes ^ (static_cast<std::uint64_t>(request.layout.pushConstantSizeBytes) << 32u)) * 0x100000001b3ull;
    auto& entry = entries[(hash ^ (hash >> 29u)) % Slots];
    const auto& layout = request.layout;
    if (entry.handle != nullptr && entry.code.SharesWith(snapshot.code) && entry.codeOffset == codeOffset && entry.codeAddress == request.shader.codeAddress && entry.layout.descriptorSet == layout.descriptorSet && entry.layout.firstBinding == layout.firstBinding && entry.layout.pushConstantOffsetBytes == layout.pushConstantOffsetBytes && entry.layout.pushConstantSizeBytes == layout.pushConstantSizeBytes && entry.handle->staticKey == key) return entry.handle;
    auto handle = prepareWithPause(hash);
    if (!invocation && handle != nullptr && handle->artifact != nullptr && handle->staticKey == key) entry = {snapshot.code, codeOffset, request.shader.codeAddress, layout, handle};
    return handle;
}

std::optional<SpanDigest> trackedDigest(std::uint64_t address, std::size_t bytes) {
    std::array<std::byte, 512> small;
    std::vector<std::byte> large;
    if (bytes > small.size()) large.resize(bytes);
    const auto out = bytes > small.size() ? std::span<std::byte>(large) : std::span<std::byte>(small).first(bytes);
    if (TableUpdates::Read(address, bytes, out) == TableUpdates::Cover::All) return digestBytes(out.data(), bytes);
    auto& core = MemoryCore::Get();
    if (core.Written().Any(address, bytes) || !core.Pages().NoGpuOwnedIn(address, bytes) || !MemoryCore::TryCopyGuest(address, out.data(), bytes)) return std::nullopt;
    static_cast<void>(TableUpdates::Read(address, bytes, out));
    return digestBytes(out.data(), bytes);
}

constexpr std::uint32_t HitsBeforeList = 2;
constexpr std::uint64_t FramesBetweenLists = 60;

template <typename Lap>
bool materializeStage(const ProgramInputs& inputs, ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, std::uint32_t budget, ShaderMemory& shaderMemory, ProgramSet& out, const Lap& lap, StageProgram& stage, std::string& reason) {
    struct OutcomeTimer {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::size_t outcome = 2;
        ~OutcomeTimer() {
            auto& table = captureMemoTable();
            table.stageNanos[outcome].fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
            table.stageCounts[outcome].fetch_add(1, std::memory_order_relaxed);
        }
    } outcomeTimer;
    GpuImages::Apply(request, snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
    std::optional<ShaderRecompiler::PreparedShaderInvocation> prepared;
    std::shared_ptr<const DriverDetail::PreparedShaderState::UserDataLink> linking;
    const auto source = prepareShader(request, snapshot, codeOffset, false, prepared, linking);
    lap(PhaseVariant);
    if (source == nullptr || source->artifact == nullptr) {
        reason = "compiled variant not reachable";
        return false;
    }
    static const bool dumpsRequests = std::getenv("APS5_DUMP_SHADERS") != nullptr;
    const std::uint32_t usedUserData = std::min<std::uint32_t>(static_cast<std::uint32_t>(request.context.userData.size()), source->artifact->info.userDataCount);
    const std::uint64_t allUsedMask = usedUserData >= 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << usedUserData) - 1u);
    const bool canMemo = !prepared && !dumpsRequests && inputs.templates != nullptr && usedUserData <= 64u;
    CaptureMemoKey memoKey;
    std::size_t memoSlot = 0;
    const auto readMode = canMemo ? ReadLists::CurrentMode() : ReadLists::Mode::Off;
    ReadLists::StageKey readKey;
    static FastTls<ReadListHit> readHitTls;
    auto& readHit = readHitTls.Get();
    readHit.list.reset();
    bool learnsList = false;
    if (canMemo) {
        auto& table = captureMemoTable();
        const std::uint64_t lookupMask = lookupArtifactMask(table, source->artifact.get(), allUsedMask) & allUsedMask;
        memoKey.artifact = source->artifact.get();
        memoKey.codeAddress = snapshot.codeAddress + codeOffset * sizeof(std::uint32_t);
        memoKey.stage = static_cast<std::uint32_t>(request.shader.stage);
        memoKey.pushOffset = request.layout.pushConstantOffsetBytes;
        memoKey.pushBudget = request.layout.pushConstantSizeBytes;
        memoKey.firstUserSgpr = request.context.userDataBaseRegister;
        memoKey.waveSize = request.context.waveSize;
        memoKey.userDataCount = usedUserData;
        memoKey.userDataMask = lookupMask;
        for (std::uint32_t i = 0; i < usedUserData; ++i) {
            memoKey.userData[i] = ((lookupMask >> i) & 1u) != 0u ? request.context.userData[i] : 0u;
        }
        if (request.context.pixel.has_value()) {
            std::uint64_t pixelHash = 14695981039346656037ull;
            const auto mix = [&](std::uint64_t value) {
                pixelHash ^= value;
                pixelHash *= 1099511628211ull;
            };
            mix(request.context.pixel->targetMerges.size());
            for (const auto& merge : request.context.pixel->targetMerges) {
                for (const auto word : merge.descriptor) mix(word);
            }
            memoKey.pixelHash = pixelHash;
        }
        if (request.context.floatMode.has_value()) {
            const auto& mode = *request.context.floatMode;
            memoKey.floatModeBits = static_cast<std::uint64_t>(mode.floatMode) | (mode.dx10Clamp ? (std::uint64_t{1} << 32u) : 0u) | (mode.ieeeMode ? (std::uint64_t{1} << 33u) : 0u) | (mode.fp16Overflow ? (std::uint64_t{1} << 34u) : 0u) | (std::uint64_t{1} << 35u);
        }
        if (request.context.vertex.has_value()) memoKey.vertexHash = VertexFormatHash(*request.context.vertex);
        if (request.context.compute.has_value()) {
            std::uint64_t computeHash = 14695981039346656037ull;
            const auto mix = [&](std::uint64_t value) {
                computeHash ^= value;
                computeHash *= 1099511628211ull;
            };
            for (const auto threads : request.context.compute->partialThreads) mix(threads);
            memoKey.computeHash = computeHash;
        }
        if (readMode != ReadLists::Mode::Off) {
            readKey = readListKey(memoKey);
            if (runReadLists(readKey, request.context.userData, readHit) && readMode == ReadLists::Mode::On) {
                takeReadListHit(readHit, stage, out.decodeReads);
                stage.readList = readHit.state.imageMoved ? ReadLists::CloneWithState(*readHit.list, readHit.state, stage.capture, stage.words) : std::move(readHit.list);
                outcomeTimer.outcome = 0;
                lap(PhasePrepare);
                lap(PhaseCapture);
                lap(PhaseMaterialize);
                return true;
            }
        }
        memoSlot = static_cast<std::size_t>(hashCaptureMemoKey(memoKey) & (CaptureMemoTable::Sets - 1u));
        if (readMode != ReadLists::Mode::Verify) {
        std::array<std::shared_ptr<const CaptureMemoBody>, CaptureMemoTable::Ways> bodies;
        {
            std::lock_guard lock(table.stripes[memoSlot & (CaptureMemoTable::Stripes - 1u)]);
            const auto& ways = table.sets[memoSlot];
            for (std::size_t way = 0; way < ways.size(); ++way) {
                if (ways[way].Occupied() && ways[way].key == memoKey) bodies[way] = ways[way].body;
            }
        }
        bool foundKey = false;
        bool lastAllocMatched = true;
        const auto relocatedAddress = [&](const WatchedSpan& span, bool& relocated) -> std::optional<std::uint64_t> {
            if (span.baseWord < 0) return span.address;
            const auto wordIndex = static_cast<std::uint32_t>(span.baseWord);
            if (wordIndex >= request.context.userData.size()) return std::nullopt;
            const std::uint32_t newVal = request.context.userData[wordIndex];
            if (newVal == 0u || newVal > 0xfffe0000u || (newVal & 3u) != (span.baseValue & 3u)) return std::nullopt;
            if (newVal == span.baseValue) return span.address;
            relocated = true;
            return span.address - static_cast<std::uint64_t>(span.baseValue & ~std::uint32_t{3}) + static_cast<std::uint64_t>(newVal & ~std::uint32_t{3});
        };
        for (const auto& body : bodies) {
            if (body == nullptr) continue;
            const auto& entry = *body;
            foundKey = true;
            entry.used.store(table.clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            const bool allocMatched = entry.capture->snapshot.registeredImages.empty() ||
                                      entry.allocationsGeneration == GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            bool matched = allocMatched;
            std::uint64_t currentShared = 0;
            bool anyRelocated = false;
            if (matched) {
                auto& core = MemoryCore::Get();
                const auto& written = core.Written();
                const auto& pages = core.Pages();
                const bool anyWritten = !written.Empty();
                const auto& events = Events::Shared();
                const auto latestShared = events.Serial();
                currentShared = events.SettledSerial();
                const bool noPendingFaults = latestShared != 0u && !pages.HasPendingFaults();
                const auto verifiedSerial = entry.verifiedSerial.load(std::memory_order_relaxed);
                const bool sameSerial = noPendingFaults && verifiedSerial == latestShared;
                for (std::size_t index = 0; index < entry.watched.size(); ++index) {
                    const auto& span = entry.watched[index];
                    auto& seen = entry.marks[index];
                    const auto liveAddress = relocatedAddress(span, anyRelocated);
                    if (!liveAddress.has_value()) {
                        matched = false;
                        break;
                    }
                    if (TableUpdates::Tracks(*liveAddress, span.size)) {
                        const auto stamp = TableUpdates::Stamp(*liveAddress, span.size);
                        const auto mark = seen.mark.load(std::memory_order_relaxed);
                        if (stamp != 0u && mark == SpanMark::Of(stamp, *liveAddress)) continue;
                        const bool stamped = stamp != 0u && mark != 0u && (seen.link.load(std::memory_order_relaxed) ^ mark) == *liveAddress;
                        const bool exact = stamped && (*liveAddress | span.size) % TableUpdates::History::BlockBytes == 0u;
                        const auto seenDigest = exact ? std::nullopt : trackedDigest(*liveAddress, span.size);
                        if (seenDigest == span.digest) {
                            seen.Set(stamp, *liveAddress);
                            continue;
                        }
                        matched = false;
                        break;
                    }
                    if ((anyWritten && written.Any(*liveAddress, span.size)) || !pages.NoGpuOwnedIn(*liveAddress, span.size)) {
                        matched = false;
                        break;
                    }
                    if (*liveAddress == span.address && noPendingFaults && (sameSerial || (verifiedSerial != 0u && !events.ChangedSince(*liveAddress, span.size, verifiedSerial))) && pages.QuietIn(*liveAddress, span.size)) continue;
                    const void* live = GuestMemory::OwnStoreTarget(*liveAddress, span.size);
                    if (live == nullptr || digestBytes(live, span.size) != span.digest) {
                        matched = false;
                        break;
                    }
                }
            }
            std::shared_ptr<ShaderRecompiler::ResourceCapture> patched;
            std::shared_ptr<const ShaderRecompiler::ResultTemplate> patchedShape;
            ShaderRecompiler::TemplateWords patchedWords;
            if (matched && entry.patchWords != 0u) {
                bool differs = false;
                const auto& stored = entry.capture->snapshot.userData;
                for (std::uint32_t word = 0; word < usedUserData && word < stored.size(); ++word) {
                    if (((entry.patchWords >> word) & 1u) != 0u && stored[word] != request.context.userData[word]) differs = true;
                }
                if (differs) {
                    bool usable = false;
                    try {
                        patched = std::make_shared<ShaderRecompiler::ResourceCapture>();
                        if (ShaderRecompiler::RepatchUserWords(*entry.capture, std::span<const std::uint32_t>(request.context.userData.data(), request.context.userData.size()), entry.patchWords, *patched)) {
                            const auto invocation = DriverDetail::InvocationFor(snapshot, codeOffset, request, false);
                            const auto key = invocation.TemplateKey(*patched);
                            patchedShape = key == entry.templateKey ? entry.shape : inputs.templates->Find(key);
                            if (patchedShape != nullptr && patchedShape->refillable) {
                                ShaderRecompiler::RefillTemplate(*patchedShape, patched->snapshot, patchedWords);
                                usable = true;
                                if (key != entry.templateKey) table.patchOtherShape.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    } catch (const std::exception&) {
                        usable = false;
                    }
                    if (!usable) {
                        patched.reset();
                        patchedShape.reset();
                        matched = false;
                        table.patchRefused.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (matched && readMode == ReadLists::Mode::On && !readHit.found.refused && entry.hitCount.load(std::memory_order_relaxed) >= HitsBeforeList && entry.listTried + FramesBetweenLists <= Plans::Frame()) {
                learnsList = true;
                break;
            }
            if (matched) {
                entry.hitCount.fetch_add(1u, std::memory_order_relaxed);
                if (!anyRelocated) entry.verifiedSerial.store(currentShared, std::memory_order_relaxed);
                table.hits.fetch_add(1, std::memory_order_relaxed);
                if (anyRelocated) table.relocatedHits.fetch_add(1, std::memory_order_relaxed);
                if (patched != nullptr) table.patchedHits.fetch_add(1, std::memory_order_relaxed);
                maybeReportCaptureMemo(table);
                const bool repatched = patched != nullptr;
                stage.capture = repatched ? std::shared_ptr<const ShaderRecompiler::ResourceCapture>(std::move(patched)) : entry.capture;
                stage.result = repatched ? patchedShape->result : entry.result;
                stage.variant = source->artifact;
                stage.shape = repatched ? patchedShape : entry.shape;
                stage.words = repatched ? std::move(patchedWords) : entry.words;
                if (stage.shape != nullptr && stage.shape->refillable && !stage.shape->userWords.empty()) {
                    if (stage.shape->pushData) {
                        for (std::size_t word = 0; word < stage.shape->userWords.size(); ++word) {
                            const auto ud = stage.shape->userWords[word];
                            if (ud < request.context.userData.size() && (word + 1u) * sizeof(std::uint32_t) <= stage.words.pushConstants.size()) {
                                std::memcpy(stage.words.pushConstants.data() + word * sizeof(std::uint32_t), &request.context.userData[ud], sizeof(std::uint32_t));
                            }
                        }
                    } else {
                        for (auto& [position, words] : stage.words.bindings) {
                            if (position != stage.shape->shaderData) continue;
                            for (std::size_t word = 0; word < stage.shape->userWords.size(); ++word) {
                                const auto ud = stage.shape->userWords[word];
                                if (ud < request.context.userData.size() && word < words.size()) words[word] = request.context.userData[ud];
                            }
                            break;
                        }
                    }
                }
                stage.targetMerges = entry.targetMerges;
                outcomeTimer.outcome = 0;
                for (const auto& span : entry.watched) {
                    bool unusedRelocated = false;
                    const auto liveAddress = relocatedAddress(span, unusedRelocated);
                    out.decodeReads.emplace_back(liveAddress.value_or(span.address), span.size);
                }
                lap(PhasePrepare);
                lap(PhaseCapture);
                lap(PhaseMaterialize);
                return true;
            }
            lastAllocMatched = allocMatched;
            if (entry.relocatableMask != 0u) continue;
            break;
        }
        if (learnsList) {
            outcomeTimer.outcome = 1;
        } else if (foundKey) {
            outcomeTimer.outcome = 1;
            table.invalidated.fetch_add(1, std::memory_order_relaxed);
            if (!lastAllocMatched) table.missAllocGen.fetch_add(1, std::memory_order_relaxed);
            else table.missWatched.fetch_add(1, std::memory_order_relaxed);
        } else {
            outcomeTimer.outcome = 1;
            table.misses.fetch_add(1, std::memory_order_relaxed);
            const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(memoKey.artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
            std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
            auto& prev = table.lastArtifactKey[whySlot];
            if (prev.artifact != memoKey.artifact) table.missFirstArtifact.fetch_add(1, std::memory_order_relaxed);
            else if (prev.userDataCount != memoKey.userDataCount || prev.userDataMask != memoKey.userDataMask || prev.userData != memoKey.userData) {
                table.missUserData.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t diffMask = 0;
                const auto limit = std::min(prev.userDataCount, memoKey.userDataCount);
                for (std::uint32_t i = 0; i < limit && i < 64u; ++i) {
                    if (prev.userData[i] != memoKey.userData[i]) diffMask |= (std::uint64_t{1} << i);
                }
                const auto b = table.lastAsBase[whySlot];
                const auto v = table.lastAsValue[whySlot];
                if ((diffMask & b & ~v) != 0u) table.udChgBaseOnly.fetch_add(1, std::memory_order_relaxed);
                if ((diffMask & b & v) != 0u) table.udChgBaseVal.fetch_add(1, std::memory_order_relaxed);
                if ((diffMask & ~b & v) != 0u) table.udChgValOnly.fetch_add(1, std::memory_order_relaxed);
            }
            else if (prev.pixelHash != memoKey.pixelHash) table.missPixelHash.fetch_add(1, std::memory_order_relaxed);
            else if (prev.vertexHash != memoKey.vertexHash) table.missVertexHash.fetch_add(1, std::memory_order_relaxed);
            else if (prev.computeHash != memoKey.computeHash) table.missComputeHash.fetch_add(1, std::memory_order_relaxed);
            else table.missOtherKey.fetch_add(1, std::memory_order_relaxed);
            prev = memoKey;
        }
        maybeReportCaptureMemo(table);
        }
    }
    const bool preparedEarly = prepared.has_value();
    if (!prepared) prepared = DriverDetail::InvocationFor(snapshot, codeOffset, request, false);
    auto& invocation = *prepared;
    lap(PhasePrepare);
    const auto capturedSerial = Events::Shared().SettledSerial();
    const auto capturedChanges = TableUpdates::Changes();
    const auto capture = DriverDetail::CaptureInvocation(shaderMemory, snapshot, codeOffset, request, invocation, preparedEarly ? &linking : nullptr);
    if (linking != nullptr) {
        for (const auto& dependency : linking->dependencies) {
            for (const auto& [address, count] : dependency->runs) out.decodeReads.emplace_back(address, count * sizeof(std::uint32_t));
        }
    }
    lap(PhaseCapture);
    out.memory = shaderMemory.Regions();
    request.context.memory = out.memory;
    if (dumpsRequests) static_cast<void>(DriverDetail::Driver::dumpRequest(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), request));
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::ResultTemplate> shape;
    ShaderRecompiler::TemplateWords words;
    std::uint64_t templateKey = 0;
    if (inputs.templates != nullptr) {
        const auto key = invocation.TemplateKey(*capture);
        templateKey = key;
        shape = inputs.templates->Find(key);
        const bool stale = shape != nullptr && !shape->refillable && shape->snapshotKey != invocation.TemplateSnapshotKey(*capture);
        if (shape == nullptr || stale) {
            const HostStall::ClockPauseScope clockPause;
            const auto built = invocation.BuildTemplate(*capture);
            inputs.templates->CountBuild(stale);
            shape = inputs.templates->Store(key, built, stale);
            if (shape != built && !shape->refillable && shape->snapshotKey != invocation.TemplateSnapshotKey(*capture)) shape = built;
            reportLargeTemplate(*shape);
            reportModuleFork(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), *shape, capture->snapshot);
        }
        result = shape->result;
        if (shape->refillable) {
            ShaderRecompiler::RefillTemplate(*shape, capture->snapshot, words);
        } else {
            words.pushConstants = result->pushConstants;
            words.poisonedSrtReads = result->poisonedSrtReads;
        }
    } else {
        result = invocation.Materialize(*capture);
        if (result != nullptr) {
            words.pushConstants = result->pushConstants;
            words.poisonedSrtReads = result->poisonedSrtReads;
        }
    }
    lap(PhaseMaterialize);
    const auto recent = shaderMemory.TakeRecentRegions();
    if (result == nullptr) {
        reason = "materialize failed";
        return false;
    }
    if (!capture->snapshot.tables.nested.empty()) {
        reason = "nested image tables";
        return false;
    }
    if (result->pushConstants.size() > budget) {
        reason = "push constants past the stage budget";
        return false;
    }
    stage.capture = capture;
    stage.result = std::move(result);
    stage.variant = preparedEarly ? invocation.Source()->artifact : source->artifact;
    stage.shape = std::move(shape);
    stage.words = std::move(words);
    stage.targetMerges.clear();
    if (request.context.pixel && std::ranges::any_of(source->artifact->info.info.images, [](const ShaderRecompiler::ImageResource& image) { return image.targetMerge; })) {
        for (const auto& merge : request.context.pixel->targetMerges) stage.targetMerges.push_back(merge.descriptor);
    }
    if (readMode != ReadLists::Mode::Off) {
        if (readHit.list != nullptr) {
            verifyReadList(readHit, stage, snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
            readHit.list.reset();
        }
        stage.readList = learnReadList(readKey, capture, out.memory, stage, capturedSerial);
    }
    if (!canMemo) {
        captureMemoTable().skipCanMemo.fetch_add(1, std::memory_order_relaxed);
    } else if (capture->snapshot.tables.nested.empty()) {
        if (recent.size() > 512u) {
            captureMemoTable().skipRegions.fetch_add(1, std::memory_order_relaxed);
        } else {
            const std::uint64_t plain = (capture->userDataUse.asValue & ~capture->userDataUse.asComputed & allUsedMask);
            const std::uint64_t asValue = capture->userDataUse.asComputed;
            const std::uint64_t rawReloc = ((capture->userDataUse.asBase | plain) & ~asValue) & allUsedMask;
            std::uint64_t relocatable = (stage.shape != nullptr && stage.shape->refillable) ? rawReloc : 0u;
            std::vector<std::pair<std::uint64_t, std::int32_t>> reads;
            if (relocatable != 0u) {
                reads = capture->userDataUse.reads;
                std::sort(reads.begin(), reads.end());
                reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
                const auto covered = [&](std::uint64_t address) {
                    return std::any_of(recent.begin(), recent.end(), [&](const ShaderRecompiler::MemoryRegion& region) {
                        return address >= region.guestAddress && address - region.guestAddress + sizeof(std::uint32_t) <= region.bytes.size();
                    });
                };
                const auto drop = [&](std::int32_t origin) {
                    if (origin >= 0) relocatable &= ~(std::uint64_t{1} << origin);
                };
                for (std::size_t i = 0; i < reads.size(); ++i) {
                    if (i + 1 < reads.size() && reads[i].first == reads[i + 1].first) {
                        drop(reads[i].second);
                        drop(reads[i + 1].second);
                    }
                    const auto origin = reads[i].second;
                    if (origin >= 0 && ((reads[i].first & 3u) != 0u || !covered(reads[i].first) || static_cast<std::uint32_t>(origin) >= usedUserData || request.context.userData[static_cast<std::uint32_t>(origin)] == 0u || request.context.userData[static_cast<std::uint32_t>(origin)] > 0xfffe0000u)) {
                        drop(origin);
                    }
                }
            }
            std::vector<WatchedSpan> watched;
            watched.reserve(recent.size());
            for (const auto& region : recent) {
                if (region.bytes.empty()) continue;
                if (relocatable == 0u || (region.bytes.size() & 3u) != 0u) {
                    watched.push_back(WatchedSpan{region.guestAddress, region.bytes.size(), digestBytes(region.bytes.data(), region.bytes.size()), -1, 0u});
                    continue;
                }
                DriverDetail::ForEachRelocationRun(region.guestAddress, region.bytes.size() / sizeof(std::uint32_t), reads, relocatable, [&](std::size_t first, std::size_t last, std::int8_t origin) {
                    const auto byteOffset = first * sizeof(std::uint32_t);
                    const auto byteSize = (last - first) * sizeof(std::uint32_t);
                    const auto baseVal = origin >= 0 ? request.context.userData[static_cast<std::uint32_t>(origin)] : 0u;
                    watched.push_back(WatchedSpan{region.guestAddress + byteOffset, byteSize, digestBytes(region.bytes.data() + byteOffset, byteSize), origin, baseVal});
                });
            }
            auto marks = std::make_unique<SpanMark[]>(watched.size());
            for (std::size_t index = 0; index < watched.size(); ++index) {
                const auto& span = watched[index];
                if (!TableUpdates::Tracks(span.address, span.size) || TableUpdates::Changes() != capturedChanges) continue;
                const auto stamp = TableUpdates::Stamp(span.address, span.size);
                marks[index].Set(TableUpdates::Changes() == capturedChanges ? stamp : 0u, span.address);
            }
            const std::size_t storedBytes = watched.size() * sizeof(WatchedSpan);
            auto& table = captureMemoTable();
            if (stage.shape == nullptr || !stage.shape->refillable) {
                table.udNonRefillable.fetch_add(1, std::memory_order_relaxed);
            } else {
                if ((capture->userDataUse.asValue & ~capture->userDataUse.asBase & allUsedMask) != 0u) table.udAsValueOnly.fetch_add(1, std::memory_order_relaxed);
                if ((capture->userDataUse.asValue & capture->userDataUse.asBase & allUsedMask) != 0u) table.udAsBaseAndValue.fetch_add(1, std::memory_order_relaxed);
                if ((rawReloc & ~relocatable) != 0u) table.udRelocDropped.fetch_add(1, std::memory_order_relaxed);
            }
            const std::uint64_t entryMask = (stage.shape != nullptr && stage.shape->refillable) ? (((capture->userDataUse.asBase | capture->userDataUse.asValue) & ~relocatable) & allUsedMask) : allUsedMask;
            const std::uint64_t effectiveMask = updateArtifactMask(table, source->artifact.get(), entryMask) & allUsedMask;
            {
                const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(source->artifact.get()) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
                std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
                table.lastAsBase[whySlot] = capture->userDataUse.asBase;
                table.lastAsValue[whySlot] = capture->userDataUse.asValue;
            }
            if (effectiveMask != memoKey.userDataMask) {
                memoKey.userDataMask = effectiveMask;
                for (std::uint32_t i = 0; i < usedUserData; ++i) {
                    memoKey.userData[i] = ((effectiveMask >> i) & 1u) != 0u ? request.context.userData[i] : 0u;
                }
                memoSlot = static_cast<std::size_t>(hashCaptureMemoKey(memoKey) & (CaptureMemoTable::Sets - 1u));
            }
            if (table.totalWatchedBytes.load(std::memory_order_relaxed) + storedBytes > CaptureMemoTable::MaxTotalWatchedBytes) {
                evictCaptureMemo(table, (CaptureMemoTable::MaxTotalWatchedBytes * 3u) / 4u);
            }
            auto body = std::make_shared<CaptureMemoBody>();
            body->used.store(table.clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            body->allocationsGeneration = capture->snapshot.registeredImages.empty() ? std::uint64_t{0} : GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            body->verifiedSerial.store(capturedSerial, std::memory_order_relaxed);
            body->listTried = learnsList ? Plans::Frame() : 0u;
            body->relocatableMask = relocatable;
            body->patchWords = relocatable & plain;
            body->templateKey = templateKey;
            body->watched = std::move(watched);
            body->marks = std::move(marks);
            body->capture = stage.capture;
            body->result = stage.result;
            body->shape = stage.shape;
            body->words = stage.words;
            body->targetMerges = stage.targetMerges;
            std::shared_ptr<const CaptureMemoBody> replaced;
            {
                std::lock_guard lock(table.stripes[memoSlot & (CaptureMemoTable::Stripes - 1u)]);
                auto& ways = table.sets[memoSlot];
                const auto sameWatchedStructure = [&](const CaptureMemoBody& other) {
                    return std::ranges::equal(other.watched, body->watched, [](const WatchedSpan& left, const WatchedSpan& right) { return left.size == right.size && left.baseWord == right.baseWord && left.digest == right.digest; });
                };
                CaptureMemoEntry* target = nullptr;
                for (auto& way : ways) {
                    if (way.Occupied() && way.key == memoKey && (relocatable == 0u || (way.body->relocatableMask == relocatable && sameWatchedStructure(*way.body)))) {
                        target = &way;
                        break;
                    }
                    if (!way.Occupied() && target == nullptr) target = &way;
                }
                if (target == nullptr) {
                    target = &ways[0];
                    for (std::size_t i = 1; i < CaptureMemoTable::Ways; ++i) {
                        if ((ways[i].Hits() == 0u) != (target->Hits() == 0u) ? (ways[i].Hits() == 0u) : (ways[i].Used() < target->Used())) target = &ways[i];
                    }
                }
                const std::size_t oldBytes = target->Occupied() ? target->watchedBytes : 0u;
                const std::size_t currentTotal = table.totalWatchedBytes.load(std::memory_order_relaxed);
                if (currentTotal - oldBytes + storedBytes > CaptureMemoTable::MaxTotalWatchedBytes) {
                    table.skipCap.fetch_add(1, std::memory_order_relaxed);
                } else {
                    if (storedBytes >= oldBytes) table.totalWatchedBytes.fetch_add(storedBytes - oldBytes, std::memory_order_relaxed);
                    else table.totalWatchedBytes.fetch_sub(oldBytes - storedBytes, std::memory_order_relaxed);
                    replaced = std::exchange(target->body, std::move(body));
                    target->watchedBytes = storedBytes;
                    target->key = memoKey;
                }
            }
            {
                const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(memoKey.artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
                std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
                table.lastArtifactKey[whySlot] = memoKey;
            }
        }
    }
    return true;
}

}

}
