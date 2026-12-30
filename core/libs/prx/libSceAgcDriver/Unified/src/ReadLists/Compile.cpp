#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

class Evaluator {
public:
    using ReadHook = bool (*)(void* context, std::uint32_t node, std::uint64_t& value);

    Evaluator(const ReadGraph& graph, std::span<const std::uint32_t> userData, ReadHook hook = nullptr, void* context = nullptr) : graph(graph), userData(userData), hook(hook), context(context), values(graph.nodes.size(), 0u), states(graph.nodes.size(), 0u) {}

    void Set(std::uint32_t index, std::uint64_t value) {
        values[index] = value;
        states[index] = 1u;
    }

    bool Value(std::uint32_t index, std::uint64_t& result, std::uint32_t depth = 0) {
        if (index >= graph.nodes.size() || depth > MaxDepth) return false;
        if (states[index] == 1u) {
            result = values[index];
            return true;
        }
        if (states[index] == 2u) return false;
        std::uint64_t value = 0;
        if (!compute(index, graph.nodes[index], value, depth)) {
            states[index] = 2u;
            return false;
        }
        Set(index, value);
        result = value;
        return true;
    }

private:
    bool compute(std::uint32_t at, const GraphNode& node, std::uint64_t& result, std::uint32_t depth) {
        switch (node.op) {
            case NodeOp::Const: result = node.immediate; return true;
            case NodeOp::UserData:
                if (node.immediate >= userData.size()) return false;
                result = userData[static_cast<std::size_t>(node.immediate)];
                return true;
            case NodeOp::Read:
            case NodeOp::ReadConstBuffer: return hook != nullptr && hook(context, at, result);
            case NodeOp::Fail:
            case NodeOp::Opaque: return false;
            case NodeOp::LogicalAnd:
            case NodeOp::LogicalOr: {
                if (node.argumentCount < 2u) return false;
                const bool decisive = node.op == NodeOp::LogicalOr;
                std::uint64_t first = 0;
                std::uint64_t second = 0;
                const bool firstEvaluated = Value(node.arguments[0], first, depth + 1u);
                if (firstEvaluated && (first != 0u) == decisive) {
                    result = decisive ? 1u : 0u;
                    return true;
                }
                const bool secondEvaluated = Value(node.arguments[1], second, depth + 1u);
                if (secondEvaluated && (second != 0u) == decisive) {
                    result = decisive ? 1u : 0u;
                    return true;
                }
                if (!firstEvaluated || !secondEvaluated) return false;
                result = decisive ? 0u : 1u;
                return true;
            }
            case NodeOp::ULess32:
            case NodeOp::UGreater32: {
                if (node.argumentCount < 2u) return false;
                const bool greater = node.op == NodeOp::UGreater32;
                std::uint64_t first = 0;
                std::uint64_t second = 0;
                const bool firstEvaluated = Value(node.arguments[0], first, depth + 1u);
                if (firstEvaluated && static_cast<std::uint32_t>(first) == (greater ? 0u : 0xffffffffu)) {
                    result = 0u;
                    return true;
                }
                const bool secondEvaluated = Value(node.arguments[1], second, depth + 1u);
                if (secondEvaluated && static_cast<std::uint32_t>(second) == (greater ? 0xffffffffu : 0u)) {
                    result = 0u;
                    return true;
                }
                if (!firstEvaluated || !secondEvaluated) return false;
                const auto lhs = static_cast<std::uint32_t>(greater ? second : first);
                const auto rhs = static_cast<std::uint32_t>(greater ? first : second);
                result = lhs < rhs ? 1u : 0u;
                return true;
            }
            default: break;
        }
        std::array<std::uint64_t, 5> operand{};
        for (std::uint8_t index = 0; index < node.argumentCount && index < operand.size(); ++index) {
            if (!Value(node.arguments[index], operand[index], depth + 1u)) return false;
        }
        return combine(node, operand, result);
    }

    const ReadGraph& graph;
    std::span<const std::uint32_t> userData;
    ReadHook hook = nullptr;
    void* context = nullptr;
    std::vector<std::uint64_t> values;
    std::vector<std::uint8_t> states;
};

bool learnedWord(std::span<const ShaderRecompiler::MemoryRegion> memory, std::uint64_t address, std::uint32_t& value) {
    for (const auto& region : memory) {
        if (address < region.guestAddress || address - region.guestAddress > region.bytes.size() || region.bytes.size() - (address - region.guestAddress) < sizeof(std::uint32_t)) continue;
        std::memcpy(&value, region.bytes.data() + (address - region.guestAddress), sizeof(value));
        return true;
    }
    return false;
}

bool outputZero(const ShaderRecompiler::ResourceSnapshot& snapshot, const GraphOutput& output) {
    const auto zero = [&](const std::vector<ShaderRecompiler::DescriptorValue>& values) { return output.index < values.size() && output.dword < values[output.index].dwords.size() && values[output.index].dwords[output.dword] == 0u; };
    switch (output.role) {
        case Role::Buffer: return zero(snapshot.buffers);
        case Role::KnownBuffer:
        case Role::KnownPointer: return zero(snapshot.knownBuffers);
        case Role::Image: return zero(snapshot.images);
        case Role::Sampler: return zero(snapshot.samplers);
        case Role::Flat: return output.index < snapshot.flattenedSrt.size() && snapshot.flattenedSrt[output.index] == 0u;
        case Role::Guard:
        case Role::TableHeap:
        case Role::TableOffset: return true;
    }
    return true;
}

enum class Learned : std::uint8_t { Unknown, Busy, Done, Null, Failed };

class Learner {
public:
    Learner(const Shape& shape, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, ReadList& list)
        : evaluator(shape.graph, userData, &Learner::hook, this), states(shape.reads.size(), Learned::Unknown), reasons(shape.reads.size(), nullptr), entries(shape.reads.size()), shape(shape), graph(shape.graph), memory(memory), list(list) {}

    Learned Learn(std::size_t index) {
        if (states[index] == Learned::Busy) {
            reasons[index] = "a read that depends on itself";
            return Learned::Failed;
        }
        if (states[index] != Learned::Unknown) return states[index];
        states[index] = Learned::Busy;
        const char* reason = nullptr;
        const auto state = learn(index, reason);
        states[index] = state;
        reasons[index] = reason;
        return state;
    }

    Evaluator evaluator;
    std::vector<Learned> states;
    std::vector<const char*> reasons;
    std::vector<ListRead> entries;
    std::uint32_t nullRoots = 0;

private:
    static bool hook(void* context, std::uint32_t node, std::uint64_t& value) {
        auto& self = *static_cast<Learner*>(context);
        if (node >= self.shape.leafOfNode.size()) return false;
        const auto leaf = self.shape.leafOfNode[node];
        if (leaf == NoLeaf || leaf < self.graph.userWords) return false;
        return self.leafValue(leaf, node, value);
    }

    bool leafValue(std::uint16_t leaf, std::uint32_t node, std::uint64_t& value) {
        if (leaf == NoLeaf) return evaluator.Value(node, value);
        if (leaf >= graph.userWords) {
            const auto state = Learn(leaf - graph.userWords);
            if (state != Learned::Done && state != Learned::Null) return false;
        }
        value = list.learned[leaf];
        return true;
    }

    Learned learn(std::size_t index, const char*& reason) {
        const auto& read = shape.reads[index];
        const auto& node = graph.nodes[read.node];
        auto& entry = entries[index];
        entry.lo = read.lo;
        entry.hi = read.hi;
        entry.loAdds = read.loAdds;
        entry.loAdd = read.loAdd;
        entry.loMask = read.loMask;
        entry.hiMask = read.hiMask;
        std::uint64_t lo = 0;
        std::uint64_t hi = 0;
        if (!leafValue(read.lo, read.loNode, lo) || !leafValue(read.hi, read.hiNode, hi)) {
            reason = "an address part the list cannot evaluate";
            return Learned::Failed;
        }
        if (read.lo == NoLeaf) entry.loConst = lo;
        if (read.hi == NoLeaf) entry.hiConst = hi;
        if (read.loAdds) {
            const auto sum = static_cast<std::uint64_t>(static_cast<std::uint32_t>(lo)) + read.loAdd;
            if (sum > 0xffffffffull) {
                reason = "a based read past 4 GiB";
                return Learned::Failed;
            }
            lo = sum;
        }
        lo = static_cast<std::uint32_t>(lo) & read.loMask;
        if (read.hi != NoLeaf) hi &= read.hiMask;
        const auto base = ((hi << 32u) | static_cast<std::uint32_t>(lo)) & AddressMask;
        std::uint64_t offsetValue = 0;
        if (!evaluator.Value(node.arguments[2], offsetValue)) {
            reason = "a read offset the list cannot evaluate";
            return Learned::Failed;
        }
        std::uint64_t address = 0;
        std::uint32_t value = 0;
        bool performs = true;
        if (read.buffer) {
            std::uint64_t records = 0;
            if (!evaluator.Value(node.arguments[3], records)) {
                reason = "a buffer size the list cannot evaluate";
                return Learned::Failed;
            }
            const auto byteOffset = (node.immediate & ~std::uint64_t{3}) + (static_cast<std::uint32_t>(offsetValue) & ~3u);
            const auto stride = (static_cast<std::uint32_t>(hi) >> 16u) & 0x3fffu;
            const auto size = stride == 0u ? static_cast<std::uint64_t>(static_cast<std::uint32_t>(records)) : static_cast<std::uint64_t>(stride) * static_cast<std::uint32_t>(records);
            entry.offset = static_cast<std::int64_t>(byteOffset);
            if (byteOffset > size || size - byteOffset < sizeof(std::uint32_t)) {
                entry.mode = ReadMode::BufferOutside;
                performs = false;
            } else {
                entry.mode = ReadMode::BufferWord;
                address = (base & ~std::uint64_t{3}) + byteOffset;
            }
        } else {
            entry.mode = ReadMode::Word;
            const auto immediate = static_cast<std::int64_t>(node.immediate);
            entry.offset = (immediate & ~std::int64_t{3}) + static_cast<std::int64_t>(static_cast<std::uint32_t>(offsetValue) & ~3u);
            if (!signedAddress(base & ~std::uint64_t{3}, entry.offset, address)) {
                reason = "a read address out of range";
                return Learned::Failed;
            }
        }
        entry.learnedAddress = address;
        if (performs) {
            if (base == 0u) {
                reason = "a read from a null root";
                if (node.loaded) return Learned::Failed;
                ++nullRoots;
                list.learned[graph.userWords + index] = 0u;
                return Learned::Null;
            }
            if (!learnedWord(memory, address, value)) {
                reason = "a read the capture did not make";
                return Learned::Failed;
            }
        }
        list.learned[graph.userWords + index] = value;
        return Learned::Done;
    }

    const Shape& shape;
    const ReadGraph& graph;
    std::span<const ShaderRecompiler::MemoryRegion> memory;
    ReadList& list;
};

const char* walkBlocks(const ReadGraph& graph, Learner& learner, std::vector<std::uint8_t>& active, std::vector<std::uint8_t>& visited) {
    if (graph.flatGates > active.size() || graph.imageGates > graph.flatGates || graph.imageGates + graph.imageSources.size() > graph.flatGates || graph.requiredBlocks.size() > graph.imageGates) return "control flow out of step";
    for (const auto& block : graph.blocks) {
        for (const auto gate : block.gates) {
            if (gate >= active.size()) return "control flow out of step";
            active[gate] = 0u;
        }
    }
    std::vector<std::uint32_t> pending{0u};
    while (!pending.empty()) {
        const auto index = pending.back();
        pending.pop_back();
        if (index >= visited.size()) return "a successor outside the blocks";
        if (visited[index] != 0u) continue;
        visited[index] = 1u;
        const auto& block = graph.blocks[index];
        for (const auto gate : block.gates) active[gate] = 1u;
        std::uint64_t condition = 0;
        const auto nullRootsBefore = learner.nullRoots;
        bool clean = block.condition != NoNode && learner.evaluator.Value(block.condition, condition);
        if (learner.nullRoots != nullRootsBefore) clean = false;
        if (clean) {
            if (block.successors.size() < 2u) return "a guard without two successors";
            pending.push_back(block.successors[static_cast<std::uint32_t>(condition) != 0u ? 0u : 1u]);
        } else {
            pending.insert(pending.end(), block.successors.begin(), block.successors.end());
        }
    }
    bool guarded = false;
    for (std::size_t source = 0; source < graph.requiredBlocks.size(); ++source) {
        const auto& blocks = graph.requiredBlocks[source];
        if (blocks.empty()) continue;
        guarded = true;
        for (const auto block : blocks) {
            if (block >= visited.size()) return "a source guard outside the blocks";
            if (visited[block] == 0u) active[source] = 0u;
        }
    }
    if (guarded) {
        for (std::size_t image = 0; image < graph.imageSources.size(); ++image) {
            const auto source = graph.imageSources[image];
            if (source >= graph.imageGates) return "an image source outside the sources";
            if (source < graph.requiredBlocks.size() && !graph.requiredBlocks[source].empty() && active[source] == 0u) active[graph.imageGates + image] = 0u;
        }
    }
    if (graph.allBranches) {
        for (const auto& block : graph.blocks) {
            for (const auto gate : block.gates) {
                if (gate < graph.flatGates) active[gate] = 1u;
            }
        }
    }
    return nullptr;
}

}

namespace {

const char* learnPicks(ReadList& list, std::span<const std::uint8_t> active, std::span<const ShaderRecompiler::MemoryRegion> memory, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    const auto& picks = list.shape->graph.picks;
    const auto& tables = snapshot.tables.tables;
    if (tables.size() != picks.size() || !snapshot.tables.nested.empty()) return "image tables out of step";
    if (picks.empty()) return nullptr;
    std::array<std::uint64_t, MaxPickSteps> results;
    if (!runPickSteps(*list.shape, list.learned, results)) return "a table entry the list cannot evaluate";
    list.picked.resize(picks.size());
    for (std::size_t index = 0; index < picks.size(); ++index) {
        const auto& pick = picks[index];
        const auto& column = tables[pick.table];
        auto& entry = list.picked[index];
        if (pick.source < active.size() && active[pick.source] == 0u) {
            if (column.fault != (ShaderRecompiler::ImageTableAbi::PoisonFlag | static_cast<std::uint32_t>(ShaderRecompiler::ImageTableAbi::PoisonReason::Inactive))) return "an unused table entry the capture read";
            continue;
        }
        if (!placeEntry(pick, list.shape->picks[index], results, entry)) return "a table entry outside its table";
        for (std::size_t word = 0; word < EntryWords; ++word) {
            if (!learnedWord(memory, entry.address + word * sizeof(std::uint32_t), entry.words[word])) return "a table entry the capture did not read";
        }
        const bool plain = column.fault == 0u && column.records == 1u && column.keys == 1u && !column.outside && !column.nested && !column.pointerKeyed && column.pointers.empty() && column.readRanges.empty() && column.resourceViews.empty() && column.addresses.empty();
        if (!plain || column.base != entry.base || column.codes.size() != 1u || column.codes[0] != 0u || column.words.size() != 1u || !(column.words[0] == entryValue(entry))) return "a table entry the list does not reproduce";
    }
    std::uint64_t key = 0xcbf29ce484222325ull;
    for (const auto& sampler : snapshot.samplers) {
        for (const auto word : sampler.dwords) key = mixHash(key, word);
    }
    list.pickKey = key;
    return nullptr;
}

}

std::shared_ptr<ReadList> Compile(const std::shared_ptr<const Shape>& shape, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, const ShaderRecompiler::ResourceSnapshot* snapshot, const char*& refusal) {
    refusal = nullptr;
    if (shape == nullptr) {
        refusal = "no shape";
        return nullptr;
    }
    const auto& graph = shape->graph;
    if (userData.size() < graph.userWords) {
        refusal = "user data shorter than the stage's count";
        return nullptr;
    }
    auto list = std::make_shared<ReadList>();
    list->shape = shape;
    list->userWords = graph.userWords;
    list->learned.assign(graph.userWords + shape->reads.size(), 0u);
    std::copy_n(userData.begin(), graph.userWords, list->learned.begin());
    list->reads.reserve(shape->reads.size());
    Learner learner(*shape, userData, memory, *list);
    const bool guarded = !graph.blocks.empty();
    std::vector<std::uint8_t> active(graph.gates, 1u);
    std::vector<std::uint8_t> visited(graph.blocks.size(), 0u);
    if (guarded) {
        if (const auto* why = walkBlocks(graph, learner, active, visited); why != nullptr) {
            refusal = why;
            return nullptr;
        }
    }
    const auto open = [&](std::uint32_t gate) { return gate >= active.size() || active[gate] != 0u; };
    const auto outputActive = [&](const GraphOutput& output) { return output.role != Role::Guard && open(output.gate) && open(output.alsoGate); };
    std::vector<std::uint8_t> needed(shape->reads.size(), guarded ? 0u : 1u);
    if (guarded) {
        std::vector<std::uint8_t> seen(graph.nodes.size(), 0u);
        std::vector<std::uint32_t> pending;
        for (const auto& output : graph.outputs) {
            if (outputActive(output)) pending.push_back(output.node);
        }
        while (!pending.empty()) {
            const auto index = pending.back();
            pending.pop_back();
            if (index >= graph.nodes.size() || seen[index] != 0u) continue;
            seen[index] = 1u;
            const auto& node = graph.nodes[index];
            if (isRead(node.op) && shape->leafOfNode[index] != NoLeaf && shape->leafOfNode[index] >= graph.userWords) needed[shape->leafOfNode[index] - graph.userWords] = 1u;
            for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) pending.push_back(node.arguments[argument]);
        }
    }
    for (std::size_t index = 0; index < shape->reads.size(); ++index) {
        if (needed[index] != 0u) {
            if (learner.Learn(index) != Learned::Done) {
                refusal = learner.reasons[index] != nullptr ? learner.reasons[index] : "a read the list cannot learn";
                return nullptr;
            }
            list->reads.push_back(learner.entries[index]);
        } else if (learner.states[index] == Learned::Done) {
            list->reads.push_back(learner.entries[index]);
        } else {
            ListRead skipped;
            skipped.mode = ReadMode::Skipped;
            list->learned[graph.userWords + index] = 0u;
            list->reads.push_back(skipped);
        }
    }
    list->patches.reserve(shape->patches.size());
    for (const auto& patch : shape->patches) {
        if (patch.output < graph.outputs.size() && outputActive(graph.outputs[patch.output])) list->patches.push_back(patch);
    }
    keepImageKeys(*list, snapshot);
    if (snapshot != nullptr) {
        if (snapshot->userData.size() < graph.userWords) {
            refusal = "captured user data shorter than the stage's count";
            return nullptr;
        }
        for (std::uint32_t word = 0; word < graph.userWords; ++word) {
            if (snapshot->userData[word] != userData[word]) {
                refusal = "captured user data differs";
                return nullptr;
            }
        }
        for (const auto& patch : list->patches) {
            if (!outputMatches(*snapshot, patch, list->learned[patch.leaf])) {
                refusal = "an output the list does not reproduce";
                return nullptr;
            }
        }
        for (const auto& output : graph.outputs) {
            if (guarded && output.role != Role::Guard && !outputActive(output) && !outputZero(*snapshot, output)) {
                refusal = "a guarded output the capture evaluated";
                return nullptr;
            }
        }
        if (const auto* why = learnPicks(*list, active, memory, *snapshot); why != nullptr) {
            refusal = why;
            return nullptr;
        }
    } else if (!graph.picks.empty()) {
        refusal = "a table entry without a capture";
        return nullptr;
    }
    list->signature = computeSignature(*list, true);
    return list;
}

}
