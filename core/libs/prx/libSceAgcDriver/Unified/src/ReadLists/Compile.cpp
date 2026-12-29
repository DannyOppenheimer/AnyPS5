#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

void coalesceRanges(std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
    if (ranges.empty()) return;
    std::ranges::sort(ranges);
    std::size_t out = 0;
    for (const auto& [begin, bytes] : ranges) {
        if (bytes == 0u) continue;
        if (out != 0u && begin <= ranges[out - 1u].first + ranges[out - 1u].second) {
            const auto end = std::max(ranges[out - 1u].first + ranges[out - 1u].second, begin + bytes);
            ranges[out - 1u].second = end - ranges[out - 1u].first;
        } else {
            ranges[out++] = {begin, bytes};
        }
    }
    ranges.resize(out);
}

float float32(std::uint64_t bits) {
    return std::bit_cast<float>(static_cast<std::uint32_t>(bits));
}

std::uint64_t float32Bits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}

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
        const auto a = operand[0];
        const auto b = operand[1];
        const auto c = operand[2];
        const auto d = operand[3];
        switch (node.op) {
            case NodeOp::ConvertF32U32: result = float32Bits(static_cast<float>(static_cast<std::uint32_t>(a))); return true;
            case NodeOp::ConvertU32F32: {
                const auto value = float32(a);
                if (!std::isfinite(value) || value < 0.0f || static_cast<double>(value) > 4294967295.0) return false;
                result = static_cast<std::uint32_t>(value);
                return true;
            }
            case NodeOp::FMul32: result = float32Bits(float32(a) * float32(b)); return true;
            case NodeOp::FTrunc32: result = float32Bits(std::trunc(float32(a))); return true;
            case NodeOp::FIsNan32: result = std::isnan(float32(a)) ? 1u : 0u; return true;
            case NodeOp::FOrdLessEqual32: result = float32(a) <= float32(b) ? 1u : 0u; return true;
            case NodeOp::FOrdGreaterEqual32: result = float32(a) >= float32(b) ? 1u : 0u; return true;
            case NodeOp::FUnordLessEqual32: result = !(float32(a) > float32(b)) ? 1u : 0u; return true;
            case NodeOp::FUnordGreaterEqual32: result = !(float32(a) < float32(b)) ? 1u : 0u; return true;
            case NodeOp::SMin32: result = static_cast<std::uint32_t>(std::min(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)), std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)))); return true;
            case NodeOp::UMin32: result = std::min(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b)); return true;
            case NodeOp::SMax32: result = static_cast<std::uint32_t>(std::max(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)), std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)))); return true;
            case NodeOp::UMax32: result = std::max(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b)); return true;
            case NodeOp::Sar32: result = static_cast<std::uint32_t>(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)) >> (b & 31u)); return true;
            case NodeOp::Sar64: result = static_cast<std::uint64_t>(std::bit_cast<std::int64_t>(a) >> (b & 63u)); return true;
            case NodeOp::SExtract: {
                const auto offset = static_cast<std::uint32_t>(b);
                const auto width = static_cast<std::uint32_t>(c);
                if (offset > 32u || width > 32u - offset) return false;
                if (width == 0u) {
                    result = 0;
                    return true;
                }
                const auto mask = width == 32u ? 0xffffffffu : (std::uint32_t{1} << width) - 1u;
                auto bits = (static_cast<std::uint32_t>(a) >> offset) & mask;
                if (width < 32u && (bits & (std::uint32_t{1} << (width - 1u))) != 0u) bits |= ~mask;
                result = bits;
                return true;
            }
            case NodeOp::Insert: {
                const auto offset = static_cast<std::uint32_t>(c);
                const auto width = static_cast<std::uint32_t>(d);
                if (offset > 32u || width > 32u - offset) return false;
                if (width == 0u) {
                    result = static_cast<std::uint32_t>(a);
                    return true;
                }
                const auto mask = width == 32u ? 0xffffffffu : ((std::uint32_t{1} << width) - 1u) << offset;
                result = (static_cast<std::uint32_t>(a) & ~mask) | ((static_cast<std::uint32_t>(b) << offset) & mask);
                return true;
            }
            case NodeOp::IEqual32: result = static_cast<std::uint32_t>(a) == static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
            case NodeOp::INotEqual32: result = static_cast<std::uint32_t>(a) != static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
            case NodeOp::SLess32: result = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)) < std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)) ? 1u : 0u; return true;
            case NodeOp::LogicalXor: result = (a != 0u) != (b != 0u) ? 1u : 0u; return true;
            case NodeOp::LogicalNot: result = a == 0u ? 1u : 0u; return true;
            default: break;
        }
        switch (node.op) {
            case NodeOp::And32: result = static_cast<std::uint32_t>(a & b); return true;
            case NodeOp::And64: result = a & b; return true;
            case NodeOp::Or32: result = static_cast<std::uint32_t>(a | b); return true;
            case NodeOp::Xor32: result = static_cast<std::uint32_t>(a ^ b); return true;
            case NodeOp::Not32: result = ~static_cast<std::uint32_t>(a); return true;
            case NodeOp::IAdd32: result = static_cast<std::uint32_t>(a + b); return true;
            case NodeOp::IAdd64: result = a + b; return true;
            case NodeOp::ISub32: result = static_cast<std::uint32_t>(a - b); return true;
            case NodeOp::ISub64: result = a - b; return true;
            case NodeOp::IMul32: result = static_cast<std::uint32_t>(a * b); return true;
            case NodeOp::IMul64: result = a * b; return true;
            case NodeOp::Shl32: result = static_cast<std::uint32_t>(a) << (b & 31u); return true;
            case NodeOp::Shl64: result = a << (b & 63u); return true;
            case NodeOp::Shr32: result = static_cast<std::uint32_t>(a) >> (b & 31u); return true;
            case NodeOp::Shr64: result = a >> (b & 63u); return true;
            case NodeOp::ExtractHalf: result = static_cast<std::uint32_t>(a >> (node.component * 32u)); return true;
            case NodeOp::AddCarry: {
                const auto sum = static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) + static_cast<std::uint32_t>(b);
                result = node.component == 0u ? static_cast<std::uint32_t>(sum) : static_cast<std::uint32_t>(sum >> 32u);
                return true;
            }
            case NodeOp::ConstructU64: result = static_cast<std::uint32_t>(a) | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(b)) << 32u); return true;
            case NodeOp::UExtract: {
                const auto offset = static_cast<std::uint32_t>(b);
                const auto width = static_cast<std::uint32_t>(c);
                if (offset > 32u || width > 32u - offset) return false;
                const auto mask = width == 32u ? 0xffffffffu : width == 0u ? 0u : (std::uint32_t{1} << width) - 1u;
                result = width == 0u ? 0u : (static_cast<std::uint32_t>(a) >> offset) & mask;
                return true;
            }
            case NodeOp::Select: result = a != 0u ? b : c; return true;
            default: return false;
        }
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
        case Role::TableSource: return true;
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

std::shared_ptr<ReadList> Compile(const std::shared_ptr<const Shape>& shape, std::span<const std::uint32_t> userData, std::span<const ShaderRecompiler::MemoryRegion> memory, const ShaderRecompiler::ResourceSnapshot* snapshot, const char*& refusal, std::uint64_t capturedSerial) {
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
            if (guarded && output.role != Role::Guard && output.role != Role::TableSource && !outputActive(output) && !outputZero(*snapshot, output)) {
                refusal = "a guarded output the capture evaluated";
                return nullptr;
            }
        }
        if (!snapshot->tables.tables.empty()) {
            auto tv = std::make_shared<TableValidation>();
            tv->shaderBase = snapshot->tables.shader;
            tv->validSerial.store(capturedSerial != 0u ? capturedSerial : Events::Shared().SettledSerial(), std::memory_order_release);
            std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges(snapshot->tables.ranges.begin(), snapshot->tables.ranges.end());
            std::uint64_t tableHash = 0xcbf29ce484222325ull;
            for (const auto& col : snapshot->tables.tables) {
                tableHash = mixHash(tableHash, col.base);
                tableHash = mixHash(tableHash, col.size);
                tableHash = mixHash(tableHash, (static_cast<std::uint64_t>(col.records) << 32u) | col.keys);
                tableHash = mixHash(tableHash, col.codes.Hash());
                tableHash = mixHash(tableHash, col.words.Hash());
                const auto colRanges = col.readRanges.Span();
                ranges.insert(ranges.end(), colRanges.begin(), colRanges.end());
                for (const auto& rv : col.resourceViews) {
                    if (!rv.identities.empty()) list->registeredImages = true;
                }
            }
            if (!graph.tableEvalSources.empty()) {
                if (shape->plan == nullptr) {
                    refusal = "table sources without a plan";
                    return nullptr;
                }
                struct CompileReadContext {
                    std::span<const ShaderRecompiler::MemoryRegion> memory;
                    std::vector<std::pair<std::uint64_t, std::uint64_t>>* ranges = nullptr;
                    bool failed = false;
                } readCtx{memory, &ranges, false};
                const auto readFn = [](void* raw, std::uint64_t address, std::uint32_t* outWord) -> bool {
                    auto& ctx = *static_cast<CompileReadContext*>(raw);
                    if (!learnedWord(ctx.memory, address, *outWord)) {
                        ctx.failed = true;
                        return false;
                    }
                    ctx.ranges->emplace_back(address, sizeof(std::uint32_t));
                    return true;
                };
                ShaderRecompiler::SrtRuntime runtime;
                runtime.userData = userData;
                runtime.shaderBase = tv->shaderBase;
                runtime.readMemory = readFn;
                runtime.readSpecializationMemory = readFn;
                runtime.userContext = &readCtx;
                tv->learnedSources.reserve(graph.tableEvalSources.size());
                for (const auto src : graph.tableEvalSources) {
                    ShaderRecompiler::DescriptorValue val;
                    try {
                        ShaderRecompiler::SrtWalker{}.EvaluateDescriptorSource(*shape->plan, src, runtime, val);
                    } catch (const std::exception&) {
                        refusal = "table source evaluation failed";
                        return nullptr;
                    }
                    if (readCtx.failed) {
                        refusal = "table source read missed capture";
                        return nullptr;
                    }
                    LearnedTableSource learnedSrc{src, val.dwordCount, val.dwords};
                    tableHash = mixHash(tableHash, (static_cast<std::uint64_t>(src) << 32u) | val.dwordCount);
                    for (std::uint32_t d = 0; d < val.dwordCount && d < 8u; ++d) tableHash = mixHash(tableHash, val.dwords[d]);
                    tv->learnedSources.push_back(learnedSrc);
                }
            }
            coalesceRanges(ranges);
            auto& core = MemoryCore::Get();
            const auto& written = core.Written();
            const auto& pages = core.Pages();
            const bool anyWritten = !written.Empty();
            for (const auto& [addr, bytes] : ranges) {
                if (bytes == 0u) continue;
                if (anyWritten && written.Any(addr, bytes)) {
                    refusal = "table memory has pending GPU writes";
                    return nullptr;
                }
                if (!pages.QuietIn(addr, bytes)) {
                    refusal = "table memory is not quiet";
                    return nullptr;
                }
            }
            std::uint64_t uHash = 0xcbf29ce484222325ull;
            uHash = mixHash(uHash, userData.size());
            for (const auto w : userData) uHash = mixHash(uHash, w);
            tv->userDataHash = uHash;
            tv->ranges = std::move(ranges);
            tv->tableHash = tableHash;
            list->tableValidation = std::move(tv);
        }
    }
    const auto tableHash = list->tableValidation != nullptr ? list->tableValidation->tableHash : 0u;
    list->signature = computeSignature(*list, true, tableHash);
    return list;
}

}
