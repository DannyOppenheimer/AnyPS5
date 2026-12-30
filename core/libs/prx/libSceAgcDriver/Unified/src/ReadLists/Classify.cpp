#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

constexpr std::uint32_t LoKeyMask = 3u;
constexpr std::uint32_t HiKeyMask = 0xffff0000u;

bool isLeaf(NodeOp op) {
    return op == NodeOp::UserData || op == NodeOp::Read || op == NodeOp::ReadConstBuffer;
}

struct LeafUse {
    bool used = false;
    bool key = false;
    bool image = false;
    bool address = false;
    bool size = false;
    std::uint32_t mask = 0;
};

bool guardsDecide(const ReadGraph& graph) {
    if (!graph.allBranches) return true;
    std::vector<std::uint8_t> reopened(graph.gates, 0u);
    for (const auto& block : graph.blocks) {
        for (const auto gate : block.gates) {
            if (gate >= graph.flatGates) return true;
            if (gate < reopened.size()) reopened[gate] = 1u;
        }
    }
    bool required = false;
    for (std::size_t source = 0; source < graph.requiredBlocks.size(); ++source) {
        if (graph.requiredBlocks[source].empty()) continue;
        required = true;
        if (source >= reopened.size() || reopened[source] == 0u) return true;
    }
    if (!required) return false;
    for (std::size_t image = 0; image < graph.imageSources.size(); ++image) {
        const auto source = graph.imageSources[image];
        if (source >= graph.requiredBlocks.size() || graph.requiredBlocks[source].empty()) continue;
        const auto gate = graph.imageGates + image;
        if (gate >= reopened.size() || reopened[gate] == 0u) return true;
    }
    return false;
}

class Classifier {
public:
    explicit Classifier(const ReadGraph& graph) : graph(graph), genericSeen(graph.nodes.size(), 0u), readSeen(graph.nodes.size(), 0u), followSeen(graph.nodes.size(), 0u), leafOfNode(graph.nodes.size(), NoLeaf), uses(graph.userWords) {}

    bool Run() {
        if (graph.userWords > MaxUserWords) return refuse("user data past 64 words");
        for (std::uint32_t position = 0; position < graph.outputs.size(); ++position) {
            const auto& output = graph.outputs[position];
            if (output.node >= graph.nodes.size()) return refuse("output outside the graph");
            if (output.role == Role::Guard) continue;
            const auto& node = graph.nodes[output.node];
            if (output.role == Role::TableHeap || output.role == Role::TableOffset) {
                follow(output.node, 0);
                continue;
            }
            if (!isLeaf(node.op)) {
                generic(output.node, 0);
                continue;
            }
            const auto leaf = leafFor(output.node, 0);
            if (leaf == NoLeaf) return false;
            outputUse(leaf, output, position);
        }
        if (!guardsDecide(graph)) return refusal == nullptr;
        guardWalk = true;
        for (const auto& output : graph.outputs) {
            if (output.role == Role::Guard) generic(output.node, 0);
        }
        guardWalk = false;
        return refusal == nullptr;
    }

    const char* refusal = nullptr;
    const ReadGraph& graph;
    std::vector<std::uint8_t> genericSeen;
    std::vector<std::uint8_t> readSeen;
    std::vector<std::uint8_t> followSeen;
    std::vector<std::uint16_t> leafOfNode;
    std::vector<LeafUse> uses;
    std::vector<ShapeRead> reads;
    std::vector<Patch> patches;

private:
    bool guardWalk = false;

    bool refuse(const char* why) {
        if (refusal == nullptr) refusal = why;
        return false;
    }

    std::uint16_t userLeaf(std::uint64_t word) {
        if (word >= graph.userWords) {
            refuse("user word past the stage's count");
            return NoLeaf;
        }
        uses[static_cast<std::size_t>(word)].used = true;
        return static_cast<std::uint16_t>(word);
    }

    std::uint16_t leafFor(std::uint32_t index, std::uint32_t depth) {
        const auto& node = graph.nodes[index];
        if (node.op == NodeOp::UserData) return userLeaf(node.immediate);
        read(index, depth);
        return leafOfNode[index];
    }

    void addressUse(std::uint16_t leaf, std::uint32_t mask) {
        if (leaf == NoLeaf) return;
        auto& use = uses[leaf];
        use.used = true;
        use.address = true;
        use.mask |= mask;
    }

    void outputUse(std::uint16_t leaf, const GraphOutput& output, std::uint32_t position) {
        auto& use = uses[leaf];
        use.used = true;
        switch (output.role) {
            case Role::Buffer:
            case Role::KnownBuffer:
            case Role::KnownPointer:
                if (output.dword == 0u) addressUse(leaf, LoKeyMask);
                else if (output.dword == 1u) addressUse(leaf, HiKeyMask);
                else if (output.dword == 2u && output.role == Role::KnownBuffer) use.size = true;
                else use.key = true;
                break;
            case Role::Image:
                if (const auto bits = ImageKeyBits(output.dword, resizes(output.index)); bits != ~std::uint32_t{0}) {
                    use.image = true;
                    use.mask |= bits;
                } else {
                    use.key = true;
                }
                break;
            case Role::Sampler:
            case Role::Guard: use.key = true; break;
            case Role::Flat:
            case Role::TableHeap:
            case Role::TableOffset: break;
        }
        if (output.role != Role::Sampler && output.role != Role::Guard && (output.role != Role::Image || ImageKeyBits(output.dword, resizes(output.index)) != ~std::uint32_t{0})) patches.push_back({output.role, output.index, output.dword, leaf, position});
    }

    [[nodiscard]] bool resizes(std::uint32_t image) const { return image < graph.resizable.size() && graph.resizable[image] != 0u; }

    void generic(std::uint32_t index, std::uint32_t depth) {
        if (refusal != nullptr) return;
        if (index >= graph.nodes.size()) {
            refuse("argument outside the graph");
            return;
        }
        if (depth > MaxDepth) {
            refuse("graph too deep");
            return;
        }
        if (genericSeen[index] != 0u) return;
        genericSeen[index] = 1u;
        const auto& node = graph.nodes[index];
        switch (node.op) {
            case NodeOp::Fail:
                if (!guardWalk) refuse("a failing tape node");
                return;
            case NodeOp::Const: return;
            case NodeOp::UserData: {
                const auto leaf = userLeaf(node.immediate);
                if (leaf != NoLeaf) uses[leaf].key = true;
                return;
            }
            case NodeOp::Read:
            case NodeOp::ReadConstBuffer: {
                read(index, depth + 1u);
                if (leafOfNode[index] != NoLeaf) {
                    uses[leafOfNode[index]].used = true;
                    uses[leafOfNode[index]].key = true;
                }
                return;
            }
            default:
                for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) generic(node.arguments[argument], depth + 1u);
                return;
        }
    }

    void follow(std::uint32_t index, std::uint32_t depth) {
        if (refusal != nullptr) return;
        if (index >= graph.nodes.size() || depth > MaxDepth) {
            refuse("a table entry picked outside the graph");
            return;
        }
        if (followSeen[index] != 0u) return;
        followSeen[index] = 1u;
        const auto& node = graph.nodes[index];
        if (node.op == NodeOp::Fail || node.op == NodeOp::Opaque) {
            refuse("a table entry picked by an unknown operation");
        } else if (isLeaf(node.op)) {
            if (const auto leaf = leafFor(index, depth + 1u); leaf != NoLeaf) uses[leaf].used = true;
        } else {
            for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) follow(node.arguments[argument], depth + 1u);
        }
    }

    void addressArgument(std::uint32_t index, bool high, ShapeRead& shape, std::uint32_t depth) {
        if (index >= graph.nodes.size()) {
            refuse("argument outside the graph");
            return;
        }
        (high ? shape.hiNode : shape.loNode) = index;
        const auto& node = graph.nodes[index];
        auto source = index;
        std::uint32_t mask = ~std::uint32_t{0};
        if (node.op == NodeOp::And32 && node.argumentCount >= 2u && node.arguments[0] < graph.nodes.size() && node.arguments[1] < graph.nodes.size()) {
            const auto& left = graph.nodes[node.arguments[0]];
            const auto& right = graph.nodes[node.arguments[1]];
            if (right.op == NodeOp::Const && isLeaf(left.op)) {
                source = node.arguments[0];
                mask = static_cast<std::uint32_t>(right.immediate);
            } else if (left.op == NodeOp::Const && isLeaf(right.op)) {
                source = node.arguments[1];
                mask = static_cast<std::uint32_t>(left.immediate);
            }
        }
        if (!isLeaf(graph.nodes[source].op)) {
            generic(index, depth + 1u);
            return;
        }
        const auto leaf = leafFor(source, depth + 1u);
        if (leaf == NoLeaf) {
            refuse("unresolved address source");
            return;
        }
        addressUse(leaf, high ? HiKeyMask : LoKeyMask);
        (high ? shape.hi : shape.lo) = leaf;
        (high ? shape.hiMask : shape.loMask) = mask;
    }

    void read(std::uint32_t index, std::uint32_t depth) {
        if (refusal != nullptr || readSeen[index] != 0u) return;
        if (depth > MaxDepth) {
            refuse("graph too deep");
            return;
        }
        readSeen[index] = 1u;
        const auto& node = graph.nodes[index];
        const bool buffer = node.op == NodeOp::ReadConstBuffer;
        if (node.argumentCount < (buffer ? 5u : 3u)) {
            refuse("a read without its arguments");
            return;
        }
        ShapeRead shape;
        shape.node = index;
        shape.buffer = buffer;
        if (node.baseWord >= 0) {
            const auto leaf = userLeaf(static_cast<std::uint64_t>(node.baseWord));
            if (leaf == NoLeaf) return;
            addressUse(leaf, LoKeyMask);
            shape.lo = leaf;
            shape.loAdds = true;
            shape.loAdd = node.baseOffset;
            shape.loMask = node.baseMask;
        } else {
            addressArgument(node.arguments[0], false, shape, depth);
        }
        addressArgument(node.arguments[1], true, shape, depth);
        generic(node.arguments[2], depth + 1u);
        if (buffer) {
            generic(node.arguments[3], depth + 1u);
            generic(node.arguments[4], depth + 1u);
        }
        if (refusal != nullptr) return;
        if (reads.size() >= MaxReads) {
            refuse("more than 512 reads");
            return;
        }
        leafOfNode[index] = static_cast<std::uint16_t>(graph.userWords + reads.size());
        uses.emplace_back();
        reads.push_back(shape);
    }
};

}

namespace {

class PickLayout {
public:
    explicit PickLayout(Shape& shape) : shape(shape), stepOf(shape.graph.nodes.size(), NoLeaf) {}

    bool Run() {
        for (const auto& pick : shape.graph.picks) {
            PickPlaces places;
            for (std::size_t word = 0; word < places.heap.size(); ++word) {
                if (!place(pick.heap[word], places.heap[word])) return false;
            }
            if (!place(pick.selection, places.selection)) return false;
            places.leads = std::ranges::none_of(shape.graph.picks.begin(), shape.graph.picks.begin() + static_cast<std::ptrdiff_t>(shape.picks.size()), [&](const TablePick& earlier) { return earlier.source == pick.source; });
            shape.picks.push_back(places);
        }
        return true;
    }

private:
    bool place(std::uint32_t index, std::uint16_t& step) {
        if (stepOf[index] != NoLeaf) {
            step = stepOf[index];
            return true;
        }
        PickStep made{shape.graph.nodes[index], NoLeaf};
        if (made.node.op == NodeOp::UserData) {
            made.leaf = static_cast<std::uint16_t>(made.node.immediate);
        } else if (isRead(made.node.op)) {
            made.leaf = shape.leafOfNode[index];
            if (made.leaf == NoLeaf) return false;
        } else {
            for (std::uint8_t argument = 0; argument < made.node.argumentCount && argument < made.node.arguments.size(); ++argument) {
                std::uint16_t of = 0;
                if (!place(made.node.arguments[argument], of)) return false;
                made.node.arguments[argument] = of;
            }
        }
        if (shape.pickSteps.size() == MaxPickSteps) return false;
        step = static_cast<std::uint16_t>(shape.pickSteps.size());
        stepOf[index] = step;
        shape.pickSteps.push_back(made);
        return true;
    }

    Shape& shape;
    std::vector<std::uint16_t> stepOf;
};

}

Mode CurrentMode() {
    static const Mode mode = [] {
        const char* recordReplay = std::getenv("APS5_RECODE_RECORD_REPLAY");
        const bool replays = recordReplay == nullptr || *recordReplay == '\0' || std::strcmp(recordReplay, "0") != 0;
        return replays ? Mode::On : Mode::Off;
    }();
    return mode;
}

namespace {

std::atomic<bool> imageSizesAllowed{true};

void keepImageKeys(ReadList& list, const ShaderRecompiler::ResourceSnapshot* snapshot) {
    constexpr std::uint32_t PlainImage = 9u;
    constexpr std::uint8_t IsPlain = 1u;
    constexpr std::uint8_t Differs = 2u;
    const auto& resizable = list.shape->graph.resizable;
    if (resizable.empty()) return;
    std::vector<std::uint8_t> found(resizable.size(), 0u);
    const auto takesSize = [&](const Patch& patch) { return patch.role == Role::Image && patch.index < resizable.size() && resizable[patch.index] != 0u; };
    for (const auto& patch : list.patches) {
        if (!takesSize(patch)) continue;
        const auto value = list.learned[patch.leaf];
        if (patch.dword == 3u && (value >> 28u) == PlainImage) found[patch.index] |= IsPlain;
        if (patch.dword >= 2u && snapshot != nullptr && !outputMatches(*snapshot, patch, value)) found[patch.index] |= Differs;
    }
    const auto keeps = [&](const Patch& patch) { return takesSize(patch) && found[patch.index] != IsPlain; };
    if (std::ranges::none_of(list.patches, keeps)) return;
    list.keyMasks = list.shape->keyMasks;
    for (const auto& patch : list.patches) {
        if (keeps(patch)) list.keyMasks[patch.leaf] |= ImageKeyBits(patch.dword, false);
    }
    std::erase_if(list.patches, [&](const Patch& patch) { return patch.dword >= 2u && keeps(patch); });
}

}

bool TakesImageSizes() {
    return imageSizesAllowed.load(std::memory_order_relaxed);
}

void AllowImageSizes(bool allowed) {
    imageSizesAllowed.store(allowed, std::memory_order_relaxed);
}

std::uint32_t ImageKeyBits(std::uint32_t dword, bool resizable) {
    constexpr std::uint32_t AddressHighByte = 0xffu;
    constexpr std::uint32_t WidthLow = 0xc0000000u;
    constexpr std::uint32_t WidthHighAndHeight = 0x0fffcfffu;
    constexpr std::uint32_t ShownLevels = 0x000ff000u;
    constexpr std::uint32_t LastLevelAndUsageCounter = 0x020000f0u;
    constexpr std::uint32_t UsageCounterBank = 0xffu;
    switch (dword) {
        case 0u: return 0u;
        case 1u: return resizable ? ~(AddressHighByte | WidthLow) : ~AddressHighByte;
        case 2u: return resizable ? ~WidthHighAndHeight : ~std::uint32_t{0};
        case 3u: return resizable ? ~ShownLevels : ~std::uint32_t{0};
        case 5u: return resizable ? ~LastLevelAndUsageCounter : ~std::uint32_t{0};
        case 6u: return resizable ? ~UsageCounterBank : ~std::uint32_t{0};
        default: return ~std::uint32_t{0};
    }
}

void SetAllBranches(bool enabled) {
    allBranches.store(enabled, std::memory_order_relaxed);
}

bool AllBranches() {
    return allBranches.load(std::memory_order_relaxed);
}

std::shared_ptr<const Shape> Classify(ReadGraph graph, const char*& refusal) {
    refusal = nullptr;
    auto shape = std::make_shared<Shape>();
    shape->graph = std::move(graph);
    Classifier classifier(shape->graph);
    if (!classifier.Run()) {
        refusal = classifier.refusal != nullptr ? classifier.refusal : "unclassified";
        return nullptr;
    }
    shape->reads = std::move(classifier.reads);
    shape->leafOfNode = std::move(classifier.leafOfNode);
    shape->patches = std::move(classifier.patches);
    const auto leaves = classifier.uses.size();
    shape->kinds.assign(leaves, LeafKind::Pass);
    shape->keyMasks.assign(leaves, 0u);
    for (std::size_t leaf = 0; leaf < leaves; ++leaf) {
        const auto& use = classifier.uses[leaf];
        if (!use.used) continue;
        if (use.key || (use.size && (use.image || use.address))) {
            shape->kinds[leaf] = LeafKind::Key;
            shape->keyMasks[leaf] = ~std::uint32_t{0};
        } else if (use.image) {
            shape->kinds[leaf] = LeafKind::Image;
            shape->keyMasks[leaf] = use.mask;
        } else if (use.address) {
            shape->kinds[leaf] = LeafKind::Address;
            shape->keyMasks[leaf] = use.mask;
        } else if (use.size) {
            shape->kinds[leaf] = LeafKind::Size;
            shape->keyMasks[leaf] = 0u;
        }
        if (leaf < shape->graph.userWords && shape->kinds[leaf] != LeafKind::Pass) shape->userChecks.push_back(static_cast<std::uint16_t>(leaf));
    }
    if (!PickLayout(*shape).Run()) {
        refusal = "a table entry picked in more than 256 steps";
        return nullptr;
    }
    const auto& nodes = shape->graph.nodes;
    std::vector<std::uint32_t> pending;
    for (const auto& output : shape->graph.outputs) {
        if (output.role == Role::Guard && guardsDecide(shape->graph)) pending.push_back(output.node);
    }
    if (!pending.empty()) {
        shape->guardLeaves.assign(leaves, 0u);
        std::vector<std::uint8_t> seen(nodes.size(), 0u);
        while (!pending.empty()) {
            const auto index = pending.back();
            pending.pop_back();
            if (index >= nodes.size() || seen[index] != 0u) continue;
            seen[index] = 1u;
            const auto& node = nodes[index];
            if (node.op == NodeOp::UserData) {
                if (node.immediate < shape->graph.userWords) shape->guardLeaves[static_cast<std::size_t>(node.immediate)] = 1u;
                continue;
            }
            if (isRead(node.op) && shape->leafOfNode[index] != NoLeaf) shape->guardLeaves[shape->leafOfNode[index]] = 1u;
            for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) pending.push_back(node.arguments[argument]);
        }
    }
    return shape;
}

}
