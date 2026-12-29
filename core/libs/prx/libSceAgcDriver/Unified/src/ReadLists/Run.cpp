#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

Outcome Run(const ReadList& list, std::span<const std::uint32_t> userData, const Reader& reader, RunState& state, bool allowImageMove) {
    const auto& shape = *list.shape;
    const auto users = list.userWords;
    if (userData.size() < users) return Outcome::ShortUserData;
    auto& values = state.values;
    const auto* learned = list.learned.data();
    const auto* kinds = shape.kinds.data();
    const auto* masks = keyMasksOf(list).data();
    bool changed = false;
    state.extraReads.clear();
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
    if (list.tableValidation != nullptr) {
        const auto& tv = *list.tableValidation;
        auto& core = MemoryCore::Get();
        const auto& written = core.Written();
        const auto& pages = core.Pages();
        const auto& events = Events::Shared();
        const auto latestSerial = events.Serial();
        const auto nowSerial = events.SettledSerial();
        const auto prevSerial = tv.validSerial.load(std::memory_order_acquire);
        const bool anyWritten = !written.Empty();
        for (const auto& [addr, bytes] : tv.ranges) {
            if (bytes == 0u) continue;
            if (TableUpdates::Tracks(addr, bytes)) return Outcome::GpuOwned;
            if (anyWritten && written.Any(addr, bytes)) return Outcome::GpuOwned;
            if (latestSerial != prevSerial && events.ChangedSince(addr, bytes, prevSerial)) return Outcome::KeyChanged;
            if (!pages.QuietIn(addr, bytes)) return Outcome::KeyChanged;
        }
        if (!tv.learnedSources.empty()) {
            std::uint64_t uHash = 0xcbf29ce484222325ull;
            uHash = mixHash(uHash, userData.size());
            for (const auto w : userData) uHash = mixHash(uHash, w);
            if (uHash != tv.userDataHash) {
                if (shape.plan == nullptr) return Outcome::Unsafe;
                struct RunReadContext {
                    const Reader* reader = nullptr;
                    std::vector<std::pair<std::uint64_t, std::uint64_t>>* extraReads = nullptr;
                    ReadStatus status = ReadStatus::Ok;
                } readCtx{&reader, &state.extraReads, ReadStatus::Ok};
                const auto readFn = [](void* raw, std::uint64_t address, std::uint32_t* outWord) -> bool {
                    auto& ctx = *static_cast<RunReadContext*>(raw);
                    const auto st = ctx.reader->read(ctx.reader->context, address, 0u, *outWord);
                    if (st != ReadStatus::Ok) {
                        ctx.status = st;
                        return false;
                    }
                    ctx.extraReads->emplace_back(address, sizeof(std::uint32_t));
                    return true;
                };
                ShaderRecompiler::SrtRuntime runtime;
                runtime.userData = userData;
                runtime.shaderBase = tv.shaderBase;
                runtime.readMemory = readFn;
                runtime.readSpecializationMemory = readFn;
                runtime.userContext = &readCtx;
                for (const auto& learnedSrc : tv.learnedSources) {
                    ShaderRecompiler::DescriptorValue val;
                    try {
                        ShaderRecompiler::SrtWalker{}.EvaluateDescriptorSource(*shape.plan, learnedSrc.source, runtime, val);
                    } catch (const std::exception&) {
                        if (readCtx.status == ReadStatus::GpuOwned) return Outcome::GpuOwned;
                        return Outcome::Unreadable;
                    }
                    if (readCtx.status == ReadStatus::GpuOwned) return Outcome::GpuOwned;
                    if (readCtx.status != ReadStatus::Ok) return Outcome::Unreadable;
                    if (val.dwordCount != learnedSrc.dwordCount) return Outcome::KeyChanged;
                    for (std::uint32_t d = 0; d < learnedSrc.dwordCount && d < 8u; ++d) {
                        if (val.dwords[d] != learnedSrc.dwords[d]) return Outcome::KeyChanged;
                    }
                }
            }
        }
        if (nowSerial != prevSerial) tv.validSerial.store(nowSerial, std::memory_order_release);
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
    if (copy->shape != nullptr) {
        const auto tableHash = copy->tableValidation != nullptr ? copy->tableValidation->tableHash : 0u;
        copy->signature = computeSignature(*copy, true, tableHash);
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
    for (const auto& [address, bytes] : state.extraReads) appendSpan(address, bytes);
    if (list.tableValidation != nullptr) {
        for (const auto& [address, bytes] : list.tableValidation->ranges) appendSpan(address, bytes);
    }
}

}
