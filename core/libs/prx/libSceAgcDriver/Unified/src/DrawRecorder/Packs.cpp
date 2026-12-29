#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::takePackBit(std::span<std::uint64_t> bits, std::uint32_t index) {
    auto& word = bits[index / 64u];
    const auto bit = std::uint64_t{1} << (index % 64u);
    return (std::exchange(word, word | bit) & bit) == 0u;
}

inline bool DrawRecorder::packPageCurrent(const Graphics::Recorder& recorder, const DrawPacks::Span& page, std::uint64_t stamp) {
    const auto& pages = MemoryCore::Get().Pages();
    return !gpuPending(page.address, page.bytes) && !recorder.PendingWriteOverlaps(page.address, static_cast<std::size_t>(page.bytes)) && pages.NoGpuOwnedIn(page.address, page.bytes) && !pages.GpuWrittenIn(page.address, page.bytes) &&
        !Events::Shared().StoredSince(page.address, page.bytes, stamp);
}

inline bool DrawRecorder::packCopyHolds(const Hand& hand, const DrawPacks::Constant& constant) const {
    const auto changed = [&](std::uint8_t page) { return (hand.packUse->changedPages[page / 64u] >> (page % 64u) & 1u) != 0u; };
    return constant.device != 0u && !hand.packUse->stale && !changed(constant.pages[0]) && !changed(constant.pages[1]);
}

inline void DrawRecorder::askPackConstant(Hand& hand, const DrawPacks::Constant& constant, PackPlace& place) {
    using DrawChain::Level;
    place = {};
    DrawChain::Served served;
    if (constant.bytes > DrawInputs::KnownCopyLimitBytes || (constant.owned && (hand.chainRanges.Find(constant.address, constant.bytes, served) || constantClean(constant.address, constant.bytes)))) place.ask = askChain(hand, constant.address, constant.bytes, Level::Served);
    else if (!hand.chainRanges.Holds(constant.address, constant.bytes, Level::Ordered)) static_cast<void>(askChain(hand, constant.address, constant.bytes, Level::Ordered));
}

inline void DrawRecorder::verifyPackPart(Hand& hand, const Context& context, Graphics::Recorder& recorder, std::size_t begin, std::size_t end) {
    if (end - begin < 2u) return;
    const auto middle = begin + (end - begin) / 2u;
    for (const auto& [from, to] : {std::pair{begin, middle}, std::pair{middle, end}}) {
        hand.chainWanted.assign(hand.packWanted.begin() + static_cast<std::ptrdiff_t>(from), hand.packWanted.begin() + static_cast<std::ptrdiff_t>(to));
        hand.chainPairs.clear();
        if (verifyChain(hand, context, recorder) == DrawChain::Miss::None) hand.chainOwed.insert(hand.chainOwed.end(), hand.chainPairs.begin(), hand.chainPairs.end());
        else verifyPackPart(hand, context, recorder, from, to);
    }
}

constexpr std::uint8_t ConstantCopied = 0;
constexpr std::uint8_t ConstantFound = 1;
constexpr std::uint8_t ConstantServed = 2;

inline std::optional<DrawPacks::BlockStop> DrawRecorder::gatherBlock(Hand& hand, const Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last) {
    using DrawChain::Level;
    using DrawPacks::BlockStop;
    constexpr auto Page = DrawPacks::Page;
    auto& use = *hand.packUse;
    hand.packSpans.clear();
    hand.blockPlaces.clear();
    hand.packConstants.clear();
    hand.blockTakes.clear();
    hand.blockDecodes.clear();
    hand.packCopies.clear();
    hand.chainPairs.clear();
    hand.chainReads.clear();
    hand.chainSpans.clear();
    const auto add = [&](std::uint64_t address, std::uint64_t bytes, bool reads) {
        const auto first = address & ~(Page - 1u);
        const auto end = (address + bytes + Page - 1u) & ~(Page - 1u);
        hand.chainPairs.emplace_back(first, end);
        hand.chainSpans.emplace_back(first, end - first);
        if (reads) hand.chainReads.emplace_back(first, end - first);
        return std::pair{first, end - first};
    };
    auto spansSeen = use.askedSpans;
    auto constantsSeen = use.askedConstants;
    DrawChain::Served held;
    const auto& to = pack.draws[last];
    for (auto at = pack.draws[index].inputsBegin; at < to.inputsBegin + to.vertexCount + (to.indexed ? 1u : 0u); ++at) {
        const auto place = pack.inputs[at].span;
        if (!takePackBit(spansSeen, place)) continue;
        const auto& span = pack.spans[place];
        if (span.aliased) return BlockStop::Aliased;
        if (hand.chainRanges.Find(span.address, span.bytes, held)) {
            hand.packSpans.push_back(place);
            hand.blockPlaces.push_back(held);
            continue;
        }
        if (copiesChangedInput(hand, recorder, span.address, span.bytes)) {
            static_cast<void>(add(span.address, span.bytes, true));
            hand.packCopies.push_back(place);
            continue;
        }
        const auto [first, bytes] = add(span.address, span.bytes, !span.vertex);
        if (!chainClean(first, bytes, true)) return BlockStop::Input;
        hand.packSpans.push_back(place);
        hand.blockPlaces.push_back({});
    }
    const auto readWords = (std::size_t{to.readsEnd} + 63u) / 64u;
    hand.blockReads = {};
    for (auto draw = index; draw <= last; ++draw) {
        for (std::size_t word = 0; word < readWords; ++word) hand.blockReads[word] |= pack.readBits[draw][word];
    }
    for (std::size_t word = 0; word < readWords; ++word) {
        hand.blockReads[word] &= ~use.askedReads[word];
        for (auto bits = hand.blockReads[word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (hand.chainRanges.Holds(read.address, read.bytes, read.level)) continue;
            const auto [first, bytes] = add(read.address, read.bytes, true);
            if (read.level != Level::Ordered && !chainClean(first, bytes, true)) return BlockStop::Changed;
            if (read.decode) hand.blockDecodes.emplace_back(first, bytes);
        }
    }
    for (auto draw = index; draw <= last; ++draw) {
        const auto& entry = pack.draws[draw];
        for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
            const auto place = pack.known[at].constant;
            const auto& constant = pack.constants[place];
            if (packCopyHolds(hand, constant) || !takePackBit(constantsSeen, place)) continue;
            auto taken = ConstantCopied;
            held = {};
            if (constant.bytes > DrawInputs::KnownCopyLimitBytes || constant.owned) {
                if (hand.chainRanges.Find(constant.address, constant.bytes, held)) taken = ConstantFound;
                else if (constant.bytes > DrawInputs::KnownCopyLimitBytes || constantClean(constant.address, constant.bytes)) taken = ConstantServed;
            }
            if (taken == ConstantServed) {
                const auto [first, bytes] = add(constant.address, constant.bytes, true);
                if (!chainClean(first, bytes, true)) return BlockStop::Changed;
            } else if (taken == ConstantCopied && !hand.chainRanges.Holds(constant.address, constant.bytes, Level::Ordered)) {
                static_cast<void>(add(constant.address, constant.bytes, true));
            }
            hand.packConstants.push_back(place);
            hand.blockTakes.push_back(taken);
            hand.blockPlaces.push_back(held);
        }
    }
    return std::nullopt;
}

inline std::optional<DrawPacks::BlockStop> DrawRecorder::holdBlock(Hand& hand, const Graphics::Recorder& recorder) {
    using DrawPacks::BlockStop;
    if (hand.chainPairs.empty()) return std::nullopt;
    if (!hand.computes && RecordPlans::PassFeedback(true, hand.chainPairs, passTargets)) return BlockStop::Feedback;
    if (pendingGhostsOverlap(hand.chainSpans)) return BlockStop::Ghosts;
    refreshTapeDepth();
    if (!hand.chainReads.empty() && !RecordPlans::PreClear(*Resolve::Surfaces(), tapeRun.depth, hand.chainReads, {}) && readsUnsaved(hand.chainReads)) return BlockStop::Records;
    if (RouteMemory::PublishesInFlight()) RouteMemory::AwaitPublishesOver(hand.chainPairs);
    if (RouteMemory::UploadsPendingNow() && RouteMemory::UploadsPendingNowOverlappingRanges(hand.chainPairs)) return BlockStop::Uploads;
    if (queuedStoresTouch(recorder, hand.chainPairs)) return BlockStop::Stores;
    if (!hand.blockDecodes.empty() && !ResidencyService::Get().UnmappedPagesIn(hand.blockDecodes).empty()) return BlockStop::Unmapped;
    return std::nullopt;
}

inline bool DrawRecorder::askBlock(Hand& hand, const Context& context, Graphics::Recorder& recorder, const DrawPacks::Pack& pack, std::uint32_t index, std::uint32_t last) {
    using DrawChain::Level;
    using DrawPacks::BlockStop;
    constexpr auto Page = DrawPacks::Page;
    auto& use = *hand.packUse;
    const auto stops = [&](BlockStop why) {
        ++packCounts.stops[static_cast<std::size_t>(why)];
        hand.chainPairs.clear();
        return false;
    };
    if (const auto stop = gatherBlock(hand, recorder, pack, index, last)) return stops(*stop);
    const auto placeOf = [&](std::uint64_t address, std::uint64_t bytes) -> std::optional<DrawChain::Served> {
        const auto first = address & ~(Page - 1u);
        const auto end = (address + bytes + Page - 1u) & ~(Page - 1u);
        RouteMemory::OwnedSpan span;
        if (!RouteMemory::ServeOwned(context, first, end - first, &span) || span.handle == 0u || span.address == 0u) return std::nullopt;
        return DrawChain::Served{span.address + (address - first), span.handle, address - span.origin};
    };
    auto& places = hand.blockPlaces;
    for (std::size_t at = 0; at < hand.packSpans.size(); ++at) {
        if (places[at].handle != 0u) continue;
        const auto& span = pack.spans[hand.packSpans[at]];
        const auto found = placeOf(span.address, span.bytes);
        if (!found) return stops(BlockStop::Place);
        places[at] = *found;
    }
    const auto constantsFrom = hand.packSpans.size();
    for (std::size_t at = 0; at < hand.packConstants.size(); ++at) {
        const auto place = hand.packConstants[at];
        const auto taken = hand.blockTakes[at];
        if (taken != ConstantServed) continue;
        const auto found = placeOf(pack.constants[place].address, pack.constants[place].bytes);
        if (!found) return stops(BlockStop::Place);
        places[constantsFrom + at] = *found;
    }
    if (const auto stop = holdBlock(hand, recorder)) return stops(*stop);
    for (std::size_t at = 0; at < hand.packSpans.size(); ++at) {
        const auto place = hand.packSpans[at];
        const auto& span = pack.spans[place];
        static_cast<void>(takePackBit(use.askedSpans, place));
        use.served[place] = places[at];
        const auto first = span.address & ~(Page - 1u);
        recorder.NotePendingRead(first, static_cast<std::size_t>(((span.address + span.bytes + Page - 1u) & ~(Page - 1u)) - first), Graphics::Recorder::ReadKind::DrawInput);
        if (!span.vertex) hand.chainRanges.Add(span.address, span.bytes, Level::Served, places[at]);
    }
    for (const auto place : hand.packCopies) {
        static_cast<void>(takePackBit(use.askedSpans, place));
        const auto copy = copyChangedInput(hand, pack.spans[place].address, pack.spans[place].bytes, recorder.CompletedThrough());
        use.served[place] = copy.value_or(DrawChain::Served{});
        use.failed = use.failed || !copy.has_value();
    }
    for (std::size_t word = 0; word < hand.blockReads.size(); ++word) {
        use.askedReads[word] |= hand.blockReads[word];
        for (auto bits = hand.blockReads[word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            hand.chainRanges.Add(read.address, read.bytes, read.level);
        }
    }
    for (std::size_t at = 0; at < hand.packConstants.size(); ++at) {
        const auto place = hand.packConstants[at];
        const auto taken = hand.blockTakes[at];
        const auto& constant = pack.constants[place];
        const auto& found = places[constantsFrom + at];
        static_cast<void>(takePackBit(use.askedConstants, place));
        use.places[place] = {};
        use.places[place].device = found.device;
        if (taken != ConstantCopied) ++chainCounts.knownServed;
        if (taken != ConstantFound) hand.chainRanges.Add(constant.address, constant.bytes, taken == ConstantServed ? Level::Served : Level::Ordered, found);
    }
    for (const auto& [begin, end] : hand.chainPairs) hand.chainRanges.See(begin, end - begin);
    hand.chainOwed.insert(hand.chainOwed.end(), hand.chainPairs.begin(), hand.chainPairs.end());
    use.NoteAsked(index, last);
    ++packCounts.whole;
    packCounts.wholeRanges += hand.chainPairs.size();
    return true;
}

inline void DrawRecorder::askPack(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source) {
    using DrawChain::Level;
    using DrawChain::Miss;
    const auto& pack = *source.pack;
    const auto index = source.index;
    auto& use = *hand.packUse;
    const auto ready = pack.ready.load(std::memory_order_acquire);
    const bool steps = hand.computes || recorder.PassHoldsWrites();
    auto last = index;
    while (!use.alone && last + 1u < ready && !use.Asked(last + 1u) && (!steps || pack.draws[last + 1u].step == pack.draws[index].step)) ++last;
    ++packCounts.checks;
    const auto& to = pack.draws[last];
    for (auto at = use.pages; at < to.pagesEnd && !use.stale; ++at) {
        hand.chainRanges.See(pack.pages[at].address, pack.pages[at].bytes);
        if (packPageCurrent(recorder, pack.pages[at], pack.stamp)) continue;
        use.changedPages[at / 64u] |= std::uint64_t{1} << (at % 64u);
        use.changed = true;
        ++packCounts.changed;
    }
    use.pages = std::max(use.pages, to.pagesEnd);
    if (DrawPacks::ChecksBlocks() && !use.failed && askBlock(hand, context, recorder, pack, index, last)) {
        if (!hand.computes) sendPlaces(hand, context, source);
        hand.chainPairs.clear();
        return;
    }
    hand.packSpans.clear();
    hand.packCopies.clear();
    hand.packConstants.clear();
    for (auto at = pack.draws[index].inputsBegin; at < to.inputsBegin + to.vertexCount + (to.indexed ? 1u : 0u); ++at) {
        const auto span = pack.inputs[at].span;
        if (!takePackBit(use.askedSpans, span)) continue;
        if (copiesChangedInput(hand, recorder, pack.spans[span].address, pack.spans[span].bytes)) {
            hand.packCopies.push_back(span);
            continue;
        }
        static_cast<void>(askChain(hand, pack.spans[span].address, pack.spans[span].bytes, Level::Served, true, false, pack.spans[span].vertex));
        hand.packSpans.push_back(span);
    }
    for (const auto span : hand.packCopies) static_cast<void>(askChain(hand, pack.spans[span].address, pack.spans[span].bytes, Level::Ordered));
    DrawPacks::Pack::ReadBits reads{};
    const auto readWords = (std::size_t{to.readsEnd} + 63u) / 64u;
    for (auto draw = index; draw <= last; ++draw) {
        for (std::size_t word = 0; word < readWords; ++word) reads[word] |= pack.readBits[draw][word];
    }
    for (std::size_t word = 0; word < readWords; ++word) {
        reads[word] &= ~use.askedReads[word];
        use.askedReads[word] |= reads[word];
        for (auto bits = reads[word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (!hand.chainRanges.Holds(read.address, read.bytes, read.level)) static_cast<void>(askChain(hand, read.address, read.bytes, read.level, false, read.decode));
        }
    }
    for (auto draw = index; draw <= last; ++draw) {
        const auto& entry = pack.draws[draw];
        for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
            const auto constant = pack.known[at].constant;
            if (packCopyHolds(hand, pack.constants[constant]) || !takePackBit(use.askedConstants, constant)) continue;
            askPackConstant(hand, pack.constants[constant], use.places[constant]);
            hand.packConstants.push_back(constant);
        }
    }
    use.NoteAsked(index, last);
    hand.chainReader = last == index ? hand.packReader : nullptr;
    const auto miss = verifyChain(hand, context, recorder);
    hand.chainReader = nullptr;
    const bool whole = miss == Miss::None;
    if (last != index && (miss == Miss::Ghosts || miss == Miss::Records)) use.alone = true;
    if (whole) {
        hand.chainOwed.insert(hand.chainOwed.end(), hand.chainPairs.begin(), hand.chainPairs.end());
    } else {
        ++packCounts.misses[static_cast<std::size_t>(miss)];
        ++packCounts.split;
        use.failed = true;
        hand.packAsks.swap(hand.chainAsks);
        hand.packWanted.swap(hand.chainWanted);
        hand.chainAsks.clear();
        verifyPackPart(hand, context, recorder, 0, hand.packWanted.size());
        hand.packAsks.swap(hand.chainAsks);
    }
    const auto served = [&](ChainAsk& ask) { return whole || ask.held || findServed(hand, ask, ask.at); };
    for (std::size_t at = 0; at < hand.packSpans.size(); ++at) use.served[hand.packSpans[at]] = served(hand.chainAsks[at]) ? hand.chainAsks[at].at : DrawChain::Served{};
    for (const auto span : hand.packCopies) {
        const auto& input = pack.spans[span];
        const bool ordered = whole || hand.chainRanges.Holds(input.address, input.bytes, Level::Ordered);
        const auto copy = ordered ? copyChangedInput(hand, input.address, input.bytes, recorder.CompletedThrough()) : std::nullopt;
        use.served[span] = copy.value_or(DrawChain::Served{});
        use.failed = use.failed || !copy.has_value();
    }
    for (const auto constant : hand.packConstants) {
        auto& place = use.places[constant];
        if (place.ask == ChainNoAsk) {
            place.failed = !whole && !hand.chainRanges.Holds(pack.constants[constant].address, pack.constants[constant].bytes, Level::Ordered);
        } else if (served(hand.chainAsks[place.ask])) {
            place.device = hand.chainAsks[place.ask].at.device;
            ++chainCounts.knownServed;
        } else {
            place.failed = true;
        }
    }
    for (std::size_t word = 0; word < readWords && !whole; ++word) {
        for (auto bits = reads[word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (!hand.chainRanges.Holds(read.address, read.bytes, read.level)) use.failedReads[word] |= bits & (~bits + 1u);
        }
    }
    if (!hand.computes) sendPlaces(hand, context, source);
    hand.chainAsks.clear();
    hand.chainWanted.clear();
    hand.chainWantedPages.Clear();
    hand.chainPairs.clear();
}

inline bool DrawRecorder::packFails(Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index) {
    auto& use = *hand.packUse;
    if (!use.failed) return false;
    const auto& entry = pack.draws[index];
    for (std::size_t word = 0; word < use.failedReads.size(); ++word) {
        for (auto bits = use.failedReads[word] & pack.readBits[index][word]; bits != 0u; bits &= bits - 1u) {
            const auto& read = pack.reads[word * 64u + static_cast<std::size_t>(std::countr_zero(bits))];
            if (!hand.chainRanges.Holds(read.address, read.bytes, read.level)) return true;
            use.failedReads[word] &= ~(bits & (~bits + 1u));
        }
    }
    for (std::uint32_t input = 0; input < entry.vertexCount + (entry.indexed ? 1u : 0u); ++input) {
        const auto span = pack.inputs[entry.inputsBegin + input].span;
        const auto& held = pack.spans[span];
        if (use.served[span].handle == 0u && !hand.chainRanges.Find(held.address, held.bytes, use.served[span]) && !(held.vertex && findVertices(hand, held.address, held.bytes, use.served[span]))) return true;
    }
    for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
        const auto& constant = pack.constants[pack.known[at].constant];
        auto& place = use.places[pack.known[at].constant];
        if (packCopyHolds(hand, constant) || !place.failed) continue;
        DrawChain::Served served;
        if (place.ask == ChainNoAsk ? !hand.chainRanges.Holds(constant.address, constant.bytes, DrawChain::Level::Ordered) : !hand.chainRanges.Find(constant.address, constant.bytes, served)) return true;
        place.device = served.device;
        place.failed = false;
    }
    return false;
}

inline bool DrawRecorder::packStillMapped(const DrawPacks::Pack& pack, PackUse& use, std::uint32_t index, std::uint64_t allocations) {
    if (use.id == pack.id && use.mapped == allocations && index < use.mappedDraws) return true;
    if (mapChanges.from != pack.allocations || mapChanges.to != allocations) {
        mapChanges.spans.clear();
        std::uint64_t observed = 0;
        const bool known = GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(pack.allocations, mapChanges.spans, observed) && observed == allocations;
        mapChanges.from = known ? pack.allocations : 0u;
        mapChanges.to = known ? allocations : 0u;
        if (!known) return false;
    }
    const auto draws = pack.ready.load(std::memory_order_acquire);
    if (DrawPacks::TouchedBy(pack, draws, mapChanges.spans)) return false;
    const auto isAliased = [](const DrawPacks::InputSpan& span) {
        const auto first = span.address & ~(DrawPacks::Page - 1u);
        const auto end = (span.address + span.bytes + DrawPacks::Page - 1u) & ~(DrawPacks::Page - 1u);
        return DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(first), static_cast<std::size_t>(end - first));
    };
    if (std::any_of(pack.spans.begin(), pack.spans.begin() + pack.draws[draws - 1u].spansEnd, isAliased)) return false;
    use.mapped = allocations;
    use.mappedDraws = draws;
    ++packCounts.keptMapped;
    return true;
}

inline const DrawPacks::Draw* DrawRecorder::packedDraw(Hand& hand, const Context& context, Graphics::Recorder& recorder, const PackedDraw& source) {
    if (source.pack == nullptr) return nullptr;
    const auto& pack = *source.pack;
    const auto& entry = pack.draws[source.index];
    if (!hand.chain->packs || pack.arena != packArena || entry.decodes != (hand.chain->pageTable != VK_NULL_HANDLE) || entry.layout != hand.chain->packed.key) {
        ++packCounts.unusable;
        return nullptr;
    }
    if (hand.packUse->id != pack.id) {
        const auto held = std::ranges::find(hand.packUses, pack.id, &PackUse::id);
        hand.packUse = held != hand.packUses.end() ? &*held : &hand.packUses[hand.packUseNext++ % hand.packUses.size()];
    }
    auto& use = *hand.packUse;
    if (pack.allocations != hand.chainScope.allocations && !packStillMapped(pack, use, source.index, hand.chainScope.allocations)) {
        ++packCounts.remapped;
        return nullptr;
    }
    if (use.id != pack.id || use.epoch != hand.chainRangesEpoch) {
        use.alone = use.alone && use.id == pack.id;
        use.id = pack.id;
        use.epoch = hand.chainRangesEpoch;
        use.asked = 0;
        use.pages = 0;
        use.chunks = 0;
        use.failed = false;
        use.sent = false;
        use.unsendable = false;
        use.changed = false;
        use.changedPages = {};
        use.stale = pack.releases != DrawPacks::CpuReleases();
        use.askedReads = {};
        use.failedReads = {};
        use.askedSpans = {};
        use.askedConstants = {};
        if (use.stale) ++packCounts.stale;
    }
    if (!use.Asked(source.index)) askPack(hand, context, recorder, source);
    if (!packFails(hand, pack, source.index)) return &entry;
    ++packCounts.left;
    return nullptr;
}

inline std::uint64_t DrawRecorder::placePackConstant(Hand& hand, const Context& context, const DrawPacks::Constant& constant, PackPlace& place, std::uint64_t completed) {
    if (place.device != 0u) {
        ++packCounts.repeated;
        return place.device;
    }
    ChainKnown known{0u, 0u, ChainNoAsk, true, constant.owned, constant.address, constant.bytes, hand.chainReusesCopies ? hand.chainCopies.Find(constant.address, constant.bytes) : 0u};
    if (known.device == 0u) known.device = copyChainKnown(hand, context, known, completed);
    if (known.device == 0u && mapChainKnown(hand, *context.recorder, known) != DrawChain::Miss::None) return 0u;
    ++packCounts.placed;
    if (hand.chainReusesCopies) place.device = known.device;
    return known.device;
}

inline bool DrawRecorder::notePackWrites(Hand& hand, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry) {
    if (entry.writesBegin == entry.writesEnd) return true;
    if (hand.chain->writeAllocations != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) return false;
    for (std::size_t at = entry.writesBegin; at < entry.writesEnd; ++at) {
        const std::pair range{pack.writes[at].address, pack.writes[at].address + pack.writes[at].bytes};
        if (std::ranges::find(hand.chain->writes, range) == hand.chain->writes.end()) return false;
        hand.chainWrites.push_back(range);
    }
    return true;
}

inline DrawChain::Miss DrawRecorder::buildPacked(Hand& hand, const Context& context, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, const Pm4::DrawParameters& parameters, ChainDraw& next, std::uint64_t completed) {
    using DrawChain::Miss;
    auto& use = *hand.packUse;
    const auto inputOf = [&](std::uint32_t index) {
        const auto& input = pack.inputs[entry.inputsBegin + index];
        const auto& at = use.served[input.span];
        return DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(at.handle)), static_cast<VkDeviceSize>(at.offset + input.offset)};
    };
    next.vertexCount = entry.vertexCount;
    for (std::uint32_t index = 0; index < next.vertexCount; ++index) {
        const auto input = inputOf(index);
        next.vertexBuffers[index] = input.buffer;
        next.vertexOffsets[index] = input.offset;
    }
    next.index = entry.indexed ? inputOf(next.vertexCount) : DrawInput{};
    next.indexType = !entry.indexed ? VK_INDEX_TYPE_MAX_ENUM : parameters.indexSize == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    const auto& layout = hand.chain->packed;
    alignas(64) std::array<std::byte, DrawPacks::DrawDataBytes> bytes;
    std::memcpy(bytes.data(), pack.data.data() + entry.dataBegin, layout.Bytes());
    for (std::size_t stage = 0; stage < hand.chain->slots.size(); ++stage) {
        const auto& slots = hand.chain->slots[stage];
        if (!slots.empty()) std::memcpy(bytes.data() + layout.stages[stage].slots, slots.data(), slots.size() * sizeof(std::uint32_t));
    }
    for (auto at = entry.knownBegin; at < packKnownEnd(hand, entry); ++at) {
        const auto& word = pack.known[at];
        if (packCopyHolds(hand, pack.constants[word.constant])) continue;
        const auto known = placePackConstant(hand, context, pack.constants[word.constant], use.places[word.constant], completed);
        if (known == 0u) return Miss::KnownCopy;
        std::memcpy(bytes.data() + word.at, &known, sizeof(known));
    }
    for (std::size_t at = entry.writtenBegin; at < entry.writtenEnd; ++at) {
        const auto& target = pack.written[at];
        const auto device = hand.computes ? mirrorKnownWrite(target.address, target.bytes, hand.chain->serial, target.noted.address, target.noted.bytes) : mirroredWrite(target.address, target.bytes, hand.chain->removals);
        if (device == 0u) return Miss::Written;
        if (hand.computes) totals.knownWritten++;
        else countSkippedWrite(target.bytes);
        for (const auto place : target.at) {
            if (place != DrawPacks::NoPlace) std::memcpy(bytes.data() + place, &device, sizeof(device));
        }
    }
    std::memcpy(next.block.data(), bytes.data(), layout.pushBytes);
    std::memset(next.block.data() + layout.pushBytes, 0, next.block.size() - layout.pushBytes);
    if (layout.wordBytes != 0u) {
        const auto placed = ringWrite(std::span<const std::byte>(bytes).subspan(layout.wordsBegin, layout.wordBytes), hand.chain->serial, completed);
        if (!placed.has_value()) return Miss::RingFull;
        for (std::uint32_t index = 0; index < layout.blockCount; ++index) {
            const auto& block = layout.blocks[index];
            next.offsets[block.set][block.slot] = static_cast<std::uint32_t>(*placed + (block.at - layout.wordsBegin));
        }
    }
    for (; !use.stale && use.chunks < entry.chunksEnd; ++use.chunks) context.recorder->Keep(std::const_pointer_cast<DrawPacks::Chunk>(pack.chunks[use.chunks]));
    ++packCounts.packed;
    return Miss::None;
}

inline std::string DrawRecorder::packUncovered(const Hand& hand, const DrawPacks::Pack& pack, std::uint32_t index) const {
    using DrawChain::Level;
    const auto& entry = pack.draws[index];
    const auto holds = [](std::uint64_t address, std::uint64_t bytes, std::uint64_t page) { return page + DrawPacks::Page > address && page < address + bytes; };
    const auto covered = [&](std::uint64_t page, Level level) {
        for (std::uint32_t input = 0; input < entry.vertexCount + (entry.indexed ? 1u : 0u); ++input) {
            const auto& span = pack.spans[pack.inputs[entry.inputsBegin + input].span];
            if (holds(span.address, span.bytes, page)) return true;
        }
        for (std::size_t at = 0; at < entry.readsEnd; ++at) {
            const auto& read = pack.reads[at];
            if ((pack.readBits[index][at / 64u] >> (at % 64u) & 1u) != 0u && read.level >= level && holds(read.address, read.bytes, page)) return true;
        }
        return std::any_of(pack.known.begin() + entry.knownBegin, pack.known.begin() + entry.knownEnd, [&](const auto& word) { return holds(pack.constants[word.constant].address, pack.constants[word.constant].bytes, page); });
    };
    for (const auto& wanted : hand.chainWanted) {
        for (auto page = wanted.first; page < wanted.first + wanted.bytes; page += DrawPacks::Page) {
            if (covered(page, wanted.level)) continue;
            char text[96];
            std::snprintf(text, sizeof(text), "page 0x%llx at level %u isn't in the pack", static_cast<unsigned long long>(page), static_cast<unsigned>(wanted.level));
            return text;
        }
    }
    return {};
}

inline std::string DrawRecorder::packDifference(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const DrawPacks::Pack& pack, const DrawPacks::Draw& entry, const ChainDraw& mine, const ChainDraw& usual) {
    const auto held = ring->Bytes();
    const auto sameInput = [&](std::uint32_t index, const DrawInput& left, const DrawInput& right, std::uint64_t address, std::uint64_t bytes) {
        if (left.buffer == right.buffer && left.offset == right.offset) return true;
        if (left.buffer != ring->Handle() && right.buffer != ring->Handle()) return false;
        ++chainCounts.compareCopies;
        if (left.buffer != right.buffer || std::memcmp(held.data() + left.offset, held.data() + right.offset, static_cast<std::size_t>(bytes)) == 0) return true;
        const auto& input = pack.inputs[entry.inputsBegin + index];
        const bool samePlace = pack.spans[input.span].address + input.offset == address;
        if (samePlace && packMoments++ < 16u) std::fprintf(stderr, "[recode-draw-pack-moment] input %u of %016llx at 0x%llx+0x%llx was written between the two copies\n", index, static_cast<unsigned long long>(Downgrades::ProgramHash(draw.stages.back().program.codeAddress)), static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
        return samePlace;
    };
    if (mine.vertexCount != usual.vertexCount) return "vertex buffer count";
    for (std::uint32_t index = 0; index < mine.vertexCount; ++index) {
        const auto& attribute = draw.stages.front().program.vertexAttributes[index];
        const auto address = DrawInputs::VertexAddress(attribute);
        const auto end = address + Graphics::VertexBufferExtent(attribute);
        const auto bytes = DrawInputs::UnclampedEnd(attribute, address, end) - address;
        if (!sameInput(index, {mine.vertexBuffers[index], mine.vertexOffsets[index]}, {usual.vertexBuffers[index], usual.vertexOffsets[index]}, address, bytes)) return "vertex buffer " + std::to_string(index);
    }
    if (mine.indexType != usual.indexType || !sameInput(mine.vertexCount, mine.index, usual.index, parameters.indexAddress, static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize)) return "index buffer";
    std::array<std::vector<std::byte>, 2> copies;
    const auto copyOf = [&](std::size_t which, std::uint32_t at, std::size_t bytes) {
        const auto from = held.subspan(at, bytes);
        copies[which].assign(from.begin(), from.end());
        return std::span<const std::byte>(copies[which]);
    };
    for (std::uint32_t set = 0; set < (hand.chain->split ? 2u : 1u); ++set) {
        for (std::uint32_t index = 0; index < hand.chain->wordCounts[set]; ++index) {
            const auto& binding = *hand.chain->words[set][index];
            const auto block = wordBlockOf(hand, draw, binding);
            if (!chainBlockSame(draw, binding.stage, block.known, copyOf(0, mine.offsets[set][index], block.bytes), copyOf(1, usual.offsets[set][index], block.bytes))) return "words of binding " + std::to_string(binding.binding) + " in set " + std::to_string(set);
        }
    }
    for (std::uint32_t stage = 0; stage < draw.stages.size(); ++stage) {
        const auto& program = draw.stages[stage].program;
        const bool known = program.variant != nullptr && program.variant->info.bindings.UsesPushData();
        const auto knownBytes = known ? (std::size_t{program.variant->info.bindings.KnownBufferDword()} + std::size_t{program.variant->info.bindings.knownBufferCount} * ShaderRecompiler::KnownBufferDwords) * sizeof(std::uint32_t) : 0u;
        const auto size = std::min(std::max(program.words.pushConstants.size(), knownBytes), mine.block.size() - program.pushOffset);
        if (size != 0u && !chainBlockSame(draw, stage, known, std::span<const std::byte>(mine.block).subspan(program.pushOffset, size), std::span<const std::byte>(usual.block).subspan(program.pushOffset, size))) return "push data of stage " + std::to_string(stage);
    }
    for (auto at = entry.copiedBegin; at < entry.knownEnd; ++at) {
        const auto& constant = pack.constants[pack.known[at].constant];
        if (!packCopyHolds(hand, constant) || std::memcmp(held.data() + (constant.device - ringAddress), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(constant.address)), constant.bytes) == 0) continue;
        char text[96];
        std::snprintf(text, sizeof(text), "constants 0x%llx+0x%x changed after their copy", static_cast<unsigned long long>(constant.address), constant.bytes);
        return text;
    }
    return {};
}

inline void DrawRecorder::comparePacked(Hand& hand, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const PackedDraw& source, std::string difference) {
    const auto& entry = source.pack->draws[source.index];
    if (difference.empty()) difference = packDifference(hand, draw, parameters, *source.pack, entry, hand.packNext, hand.chain->Next());
    ++packCounts.compared;
    if (difference.empty()) return;
    ++packCounts.differed;
    if (packDifferences++ >= 64u) return;
    std::fprintf(stderr, "[recode-draw-pack-differs] program %016llx, draw %u of pack %llu: %s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(draw.stages.back().program.codeAddress)), source.index, static_cast<unsigned long long>(source.pack->id), difference.c_str());
}

inline void DrawRecorder::bindChainSet(Hand& hand, PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, std::uint32_t first, VkDescriptorSet set, std::span<const std::uint32_t> offsets) {
    std::array<std::uint64_t, 13> values{static_cast<std::uint64_t>(VK_PIPELINE_BIND_POINT_GRAPHICS), handleBits(hand.chain->pipeline->Layout()), first, handleBits(set), offsets.size()};
    std::ranges::copy(offsets, values.begin() + 5);
    if (!bindSets(bind, commands, hand.chain->serial, true, std::span<const std::uint64_t>(values.data(), 5u + offsets.size()))) throw std::runtime_error("a chained draw's descriptor set was refused");
}

inline void DrawRecorder::emitChain(Hand& hand, const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    auto& next = hand.chain->Next();
    const auto& last = hand.chain->Last();
    const bool bound = hand.chain->bound && hand.chain->commands == commands;
    hand.chain->bound = false;
    hand.chain->pipeline->Continue(recorder.GraphicsState(), *draw.state, hand.chain->masked.has_value() ? &*hand.chain->masked : nullptr);
    const auto bind = context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    for (std::uint32_t set = 0; set < (hand.chain->split ? 2u : 1u); ++set) {
        const auto offsets = std::span<const std::uint32_t>(next.offsets[set].data(), hand.chain->wordCounts[set]);
        if (bound && std::equal(offsets.begin(), offsets.end(), last.offsets[set].begin())) continue;
        bindChainSet(hand, bind, commands, set == 0u ? ShaderRecompiler::RuntimeAbi::DescriptorSet : ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet, hand.chain->sets[set], offsets);
    }
    bindChainSet(hand, bind, commands, ShaderRecompiler::RuntimeAbi::DirectHeapSet, hand.chain->heap->Set(), {});
    if (hand.chain->meshWindow && !bound) Graphics::BindMeshWindow(context, commands, hand.chain->pipeline->Layout());
    if (!bound || next.block != last.block) hand.chain->pipeline->PushConstants(commands, hand.chain->pushStages, next.block);
    if (next.vertexCount != 0u && !(bound && std::equal(next.vertexBuffers.begin(), next.vertexBuffers.begin() + next.vertexCount, last.vertexBuffers.begin()) && std::equal(next.vertexOffsets.begin(), next.vertexOffsets.begin() + next.vertexCount, last.vertexOffsets.begin()))) {
        context.Resolved(&Graphics::DeviceFunctions::cmdBindVertexBuffers, "vkCmdBindVertexBuffers")(commands, 0, next.vertexCount, next.vertexBuffers.data(), next.vertexOffsets.data());
    }
    const bool bindsIndices = next.indexType != VK_INDEX_TYPE_MAX_ENUM;
    if (bindsIndices && !(bound && next.indexType == last.indexType && next.index.buffer == last.index.buffer && next.index.offset == last.index.offset)) {
        context.Resolved(&Graphics::DeviceFunctions::cmdBindIndexBuffer, "vkCmdBindIndexBuffer")(commands, next.index.buffer, next.index.offset, next.indexType);
    }
    if (!bindsIndices && bound) {
        next.index = last.index;
        next.indexType = last.indexType;
    }
    noteFaultToken(context, recorder, commands, draw.stages, FaultStage::graphics, parameters.indirect ? "indirect" : (parameters.indexed ? "indexed" : "draw"), parameters.indexCount, parameters.instanceCount);
    recorder.NoteSampledDraw(commands);
    const auto timing = recorder.BeginInPassGpuTiming(DrawTimingKey | (std::uint64_t{0x7ec} << 48u) | (hand.chain->timedProgram & 0xffffffffffffull));
    if (next.mesh.has_value()) {
        context.Function<PFN_vkCmdDrawMeshTasksEXT>("vkCmdDrawMeshTasksEXT")(commands, next.mesh->groups, parameters.instanceCount, next.mesh->layers);
    } else if (parameters.indirect.has_value()) {
        const auto& args = *parameters.indirect;
        if (parameters.indexed) context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexedIndirect, "vkCmdDrawIndexedIndirect")(commands, next.arguments, next.argumentOffset, args.count, args.stride);
        else context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndirect, "vkCmdDrawIndirect")(commands, next.arguments, next.argumentOffset, args.count, args.stride);
    } else if (parameters.indexed) {
        context.Resolved(&Graphics::DeviceFunctions::cmdDrawIndexed, "vkCmdDrawIndexed")(commands, parameters.indexCount, parameters.instanceCount, 0, static_cast<std::int32_t>(parameters.firstVertex), parameters.firstInstance);
    } else {
        context.Resolved(&Graphics::DeviceFunctions::cmdDraw, "vkCmdDraw")(commands, parameters.indexCount, parameters.instanceCount, parameters.firstVertex, parameters.firstInstance);
    }
    recorder.EndGpuTiming(timing);
    hand.chain->current ^= 1u;
    hand.chain->commands = commands;
    hand.chain->bound = true;
}

}

}
