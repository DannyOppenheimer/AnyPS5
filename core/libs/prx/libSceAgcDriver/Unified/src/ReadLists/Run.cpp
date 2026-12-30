#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

Outcome runPicks(const ReadList& list, const Reader& reader, RunState& state, bool& moved) {
    const auto& shape = *list.shape;
    std::array<std::uint64_t, MaxPickSteps> results;
    if (!runPickSteps(shape, state.values, results)) return Outcome::Unsafe;
    state.picked.resize(list.picked.size());
    for (std::size_t index = 0; index < list.picked.size(); ++index) {
        const auto& learned = list.picked[index];
        auto& entry = state.picked[index];
        if (!learned.Active()) {
            entry = learned;
            continue;
        }
        if (!placeEntry(shape.graph.picks[index], shape.picks[index], results, entry)) return Outcome::KeyChanged;
        auto status = ReadStatus::Ok;
        if (reader.entry != nullptr) {
            status = reader.entry(reader.context, entry.address, entry.words);
        } else {
            for (std::size_t word = 0; word < EntryWords && status == ReadStatus::Ok; ++word) status = reader.read(reader.context, entry.address + word * sizeof(std::uint32_t), 0u, entry.words[word]);
        }
        if (status != ReadStatus::Ok) return status == ReadStatus::GpuOwned ? Outcome::GpuOwned : Outcome::Unreadable;
        moved = moved || !(entry == learned);
    }
    return Outcome::Hit;
}

}

Outcome Run(const ReadList& list, std::span<const std::uint32_t> userData, const Reader& reader, RunState& state, bool allowImageMove) {
    const auto& shape = *list.shape;
    const auto users = list.userWords;
    if (userData.size() < users) return Outcome::ShortUserData;
    auto& values = state.values;
    const auto* learned = list.learned.data();
    const auto* kinds = shape.kinds.data();
    const auto* masks = keyMasksOf(list).data();
    bool changed = false;
    state.picked.clear();
    state.guardChanged = false;
    state.imageMoved = false;
    const auto miss = [&](std::uint16_t leaf, Outcome outcome) {
        if (outcome == Outcome::KeyChanged && leaf < shape.guardLeaves.size()) state.guardChanged = shape.guardLeaves[leaf] != 0u;
        return outcome;
    };
    for (std::uint32_t word = 0; word < users; ++word) {
        values[word] = userData[word];
        changed = changed || userData[word] != learned[word];
    }
    const auto check = [&](std::uint16_t leaf, std::uint32_t value) {
        const auto before = learned[leaf];
        if (value == before) return Outcome::Hit;
        const auto kind = kinds[leaf];
        if (kind == LeafKind::Pass) return Outcome::Hit;
        const auto mask = masks[leaf];
        if (((value ^ before) & mask) != 0u) return Outcome::KeyChanged;
        if (kind == LeafKind::Image) {
            if (!allowImageMove || list.registeredImages) return Outcome::ImageMoved;
            state.imageMoved = true;
            return Outcome::Hit;
        }
        if (((value & ~mask) == 0u) != ((before & ~mask) == 0u)) return Outcome::KeyChanged;
        return Outcome::Hit;
    };
    for (const auto leaf : shape.userChecks) {
        if (const auto outcome = check(leaf, values[leaf]); outcome != Outcome::Hit) return miss(leaf, outcome);
    }
    const auto count = list.reads.size();
    const auto* reads = list.reads.data();
    for (std::size_t index = 0; index < count; ++index) {
        const auto& read = reads[index];
        std::uint64_t lo = read.lo != NoLeaf ? values[read.lo] : read.loConst;
        if (read.loAdds) {
            lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(lo)) + read.loAdd;
            if (lo > 0xffffffffull) return Outcome::Unsafe;
        }
        lo = static_cast<std::uint32_t>(lo) & read.loMask;
        const std::uint64_t hi = read.hi != NoLeaf ? (values[read.hi] & read.hiMask) : read.hiConst;
        const auto base = ((hi << 32u) | lo) & AddressMask;
        std::uint64_t address = 0;
        std::uint32_t value = 0;
        if (read.mode < ReadMode::BufferOutside) {
            if (read.mode == ReadMode::BufferWord) {
                address = ((base & ~std::uint64_t{3}) + static_cast<std::uint64_t>(read.offset)) & ~std::uint64_t{3};
            } else if (!signedAddress(base & ~std::uint64_t{3}, read.offset, address)) {
                return Outcome::Unsafe;
            }
            if (base == 0u) return Outcome::Unsafe;
            switch (reader.read(reader.context, address, read.learnedAddress, value)) {
                case ReadStatus::Ok: break;
                case ReadStatus::GpuOwned: return Outcome::GpuOwned;
                case ReadStatus::Unreadable: return Outcome::Unreadable;
            }
        }
        state.addresses[index] = address;
        const auto leaf = static_cast<std::uint16_t>(users + index);
        values[leaf] = value;
        if (value != learned[leaf]) {
            changed = true;
            if (const auto outcome = check(leaf, value); outcome != Outcome::Hit) return miss(leaf, outcome);
        }
    }
    if (!list.picked.empty()) {
        if (const auto outcome = runPicks(list, reader, state, changed); outcome != Outcome::Hit) return outcome;
    }
    state.changed = changed;
    return Outcome::Hit;
}

std::shared_ptr<ReadList> CloneWithState(const ReadList& list, const RunState& state, std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture, const ShaderRecompiler::TemplateWords& words) {
    auto copy = std::make_shared<ReadList>(list);
    std::copy_n(state.values.begin(), copy->learned.size(), copy->learned.begin());
    for (std::size_t index = 0; index < copy->reads.size(); ++index) {
        if (copy->reads[index].mode < ReadMode::BufferOutside) copy->reads[index].learnedAddress = state.addresses[index];
    }
    copy->capture = std::move(capture);
    copy->words = words;
    copy->picked = state.picked;
    if (copy->shape != nullptr) {
        copy->signature = computeSignature(*copy, true);
    }
    return copy;
}

void Apply(const ReadList& list, const RunState& state, ShaderRecompiler::ResourceSnapshot& snapshot) {
    const auto users = std::min<std::size_t>(list.userWords, snapshot.userData.size());
    std::copy_n(state.values.begin(), users, snapshot.userData.begin());
    for (const auto& patch : list.patches) {
        const auto value = state.values[patch.leaf];
        if (patch.role == Role::Flat) {
            if (patch.index < snapshot.flattenedSrt.size()) snapshot.flattenedSrt[patch.index] = value;
            continue;
        }
        if (auto* descriptor = outputValue(snapshot, patch); descriptor != nullptr) descriptor->dwords[patch.dword] = value;
    }
    if (state.picked.empty()) return;
    auto& tables = snapshot.tables;
    tables.ranges.clear();
    for (std::size_t index = 0; index < state.picked.size(); ++index) {
        const auto& entry = state.picked[index];
        if (!entry.Active()) continue;
        if (list.shape->picks[index].leads) tables.ranges.emplace_back(entry.address, sizeof(entry.words));
        if (entry == list.picked[index]) continue;
        auto& column = tables.tables.at(list.shape->graph.picks[index].table);
        column.base = entry.base;
        column.words = ShaderRecompiler::SharedValues<ShaderRecompiler::DescriptorValue>({entryValue(entry)});
    }
}

void AppendReads(const ReadList& list, const RunState& state, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads) {
    const auto appendSpan = [&](std::uint64_t address, std::uint64_t bytes) {
        if (bytes == 0u) return;
        if (!reads.empty() && reads.back().first + reads.back().second == address) {
            reads.back().second += bytes;
            return;
        }
        if (!reads.empty() && address >= reads.back().first && address + bytes <= reads.back().first + reads.back().second) return;
        reads.emplace_back(address, bytes);
    };
    for (std::size_t index = 0; index < list.reads.size(); ++index) {
        if (list.reads[index].mode >= ReadMode::BufferOutside) continue;
        appendSpan(state.addresses[index], sizeof(std::uint32_t));
    }
    for (const auto& entry : state.picked) {
        if (entry.Active()) appendSpan(entry.address, sizeof(entry.words));
    }
}

}
