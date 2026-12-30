#include "prx/libSceAgcDriver/Unified/src/ReadLists/Evaluator.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

NodeOp opOf(ShaderRecompiler::Detail::SrtTape::Op op) {
    using Op = ShaderRecompiler::Detail::SrtTape::Op;
    switch (op) {
        case Op::Fail: return NodeOp::Fail;
        case Op::Const: return NodeOp::Const;
        case Op::UserData: return NodeOp::UserData;
        case Op::Read: return NodeOp::Read;
        case Op::ReadConstBuffer: return NodeOp::ReadConstBuffer;
        case Op::BitwiseAnd32: return NodeOp::And32;
        case Op::BitwiseAnd64: return NodeOp::And64;
        case Op::BitwiseOr32: return NodeOp::Or32;
        case Op::BitwiseXor32: return NodeOp::Xor32;
        case Op::BitwiseNot32: return NodeOp::Not32;
        case Op::IAdd32: return NodeOp::IAdd32;
        case Op::IAdd64: return NodeOp::IAdd64;
        case Op::ISub32: return NodeOp::ISub32;
        case Op::ISub64: return NodeOp::ISub64;
        case Op::IMul32: return NodeOp::IMul32;
        case Op::IMul64: return NodeOp::IMul64;
        case Op::ShiftLeftLogical32: return NodeOp::Shl32;
        case Op::ShiftLeftLogical64: return NodeOp::Shl64;
        case Op::ShiftRightLogical32: return NodeOp::Shr32;
        case Op::ShiftRightLogical64: return NodeOp::Shr64;
        case Op::ExtractHalf: return NodeOp::ExtractHalf;
        case Op::AddCarry: return NodeOp::AddCarry;
        case Op::ConstructU64: return NodeOp::ConstructU64;
        case Op::BitFieldUExtract: return NodeOp::UExtract;
        case Op::Select: return NodeOp::Select;
        case Op::ConvertF32U32: return NodeOp::ConvertF32U32;
        case Op::ConvertU32F32: return NodeOp::ConvertU32F32;
        case Op::FPMul32: return NodeOp::FMul32;
        case Op::FPTrunc32: return NodeOp::FTrunc32;
        case Op::FPIsNan32: return NodeOp::FIsNan32;
        case Op::FPOrdLessThanEqual32: return NodeOp::FOrdLessEqual32;
        case Op::FPOrdGreaterThanEqual32: return NodeOp::FOrdGreaterEqual32;
        case Op::FPUnordLessThanEqual32: return NodeOp::FUnordLessEqual32;
        case Op::FPUnordGreaterThanEqual32: return NodeOp::FUnordGreaterEqual32;
        case Op::SMin32: return NodeOp::SMin32;
        case Op::UMin32: return NodeOp::UMin32;
        case Op::SMax32: return NodeOp::SMax32;
        case Op::UMax32: return NodeOp::UMax32;
        case Op::ShiftRightArithmetic32: return NodeOp::Sar32;
        case Op::ShiftRightArithmetic64: return NodeOp::Sar64;
        case Op::BitFieldSExtract: return NodeOp::SExtract;
        case Op::BitFieldInsert: return NodeOp::Insert;
        case Op::IEqual32: return NodeOp::IEqual32;
        case Op::INotEqual32: return NodeOp::INotEqual32;
        case Op::SLessThan32: return NodeOp::SLess32;
        case Op::ULessThan32: return NodeOp::ULess32;
        case Op::UGreaterThan32: return NodeOp::UGreater32;
        case Op::LogicalAnd: return NodeOp::LogicalAnd;
        case Op::LogicalOr: return NodeOp::LogicalOr;
        case Op::LogicalXor: return NodeOp::LogicalXor;
        case Op::LogicalNot: return NodeOp::LogicalNot;
        default: return NodeOp::Opaque;
    }
}

GraphNode graphNode(const ShaderRecompiler::Detail::SrtTape::Node& from) {
    GraphNode to;
    to.op = opOf(from.op);
    to.loaded = from.loaded;
    to.component = from.component;
    to.argumentCount = from.argumentCount;
    to.baseWord = from.baseWord;
    to.baseOffset = from.baseOffset;
    to.baseMask = from.baseMask;
    to.arguments = from.arguments;
    to.immediate = from.immediate;
    return to;
}

class SourceNodes {
public:
    SourceNodes(const ShaderRecompiler::IrResourcePlan& from, std::vector<std::uint32_t> sources, ReadGraph& graph) : graph(graph) {
        plan.stage = from.stage;
        plan.userDataBase = from.userDataBase;
        plan.userDataCount = from.userDataCount;
        plan.memoryInfo = from.memoryInfo;
        plan.descriptorSources = from.descriptorSources;
        plan.materializationSources = std::move(sources);
        plan.srtReads = from.srtReads;
        plan.cleanFlatSlots = from.cleanFlatSlots;
        plan.compact = from.compact;
        plan.srtPlanComplete = from.srtPlanComplete;
        tape = ShaderRecompiler::Detail::SrtTape::For(plan);
        if (tape == nullptr) return;
        placed.assign(tape->NodeList().size(), NoNode);
        for (std::size_t index = 0; index < graph.nodes.size(); ++index) known.try_emplace(keyOf(graph.nodes[index]), static_cast<std::uint32_t>(index));
    }

    std::uint32_t Of(std::uint32_t source, std::uint32_t dword) {
        if (tape == nullptr || source >= tape->SourceDwords().size()) return NoNode;
        const auto index = tape->SourceDwords()[source][dword];
        return index < placed.size() ? place(index) : NoNode;
    }

private:
    using Key = std::array<std::uint64_t, 7>;

    static Key keyOf(const GraphNode& node) {
        const auto pair = [](std::uint32_t low, std::uint32_t high) { return low | (static_cast<std::uint64_t>(high) << 32u); };
        return {static_cast<std::uint64_t>(node.op) | (node.loaded ? 0x100u : 0u) | (static_cast<std::uint64_t>(node.component) << 16u) | (static_cast<std::uint64_t>(node.argumentCount) << 24u) | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(node.baseWord)) << 32u),
                pair(node.baseOffset, node.baseMask), node.immediate, pair(node.arguments[0], node.arguments[1]), pair(node.arguments[2], node.arguments[3]), pair(node.arguments[4], node.arguments[5]), 0u};
    }

    std::uint32_t place(std::uint32_t index) {
        if (placed[index] != NoNode) return placed[index];
        auto node = graphNode(tape->NodeList()[index]);
        for (std::uint8_t argument = 0; argument < node.argumentCount && argument < node.arguments.size(); ++argument) node.arguments[argument] = place(node.arguments[argument]);
        const auto [at, isNew] = known.try_emplace(keyOf(node), static_cast<std::uint32_t>(graph.nodes.size()));
        if (isNew) graph.nodes.push_back(node);
        placed[index] = at->second;
        return at->second;
    }

    ReadGraph& graph;
    ShaderRecompiler::IrResourcePlan plan;
    const ShaderRecompiler::Detail::SrtTape* tape = nullptr;
    std::vector<std::uint32_t> placed;
    std::map<Key, std::uint32_t> known;
};

bool resizesFreely(const ShaderRecompiler::ShaderInfo& info, std::uint32_t index) {
    constexpr auto SingleLevel = ShaderRecompiler::EmulatedCompare::RequiresSingleLevel | ShaderRecompiler::EmulatedCompare::ConvertedSampleRequiresSingleLevel;
    const auto& image = info.images[index];
    if (image.table != ShaderRecompiler::NoTable || image.resourceClass != ShaderRecompiler::ImageResourceClass::Sampled || image.dimension != ShaderRecompiler::RdnaImageDimension::Dim2D) return false;
    if (image.written || image.atomic || image.atomic64 || image.depthCompare || image.volumeGather || image.r128 || image.targetMerge || (image.emulatedCompare & SingleLevel) != 0u) return false;
    return std::ranges::none_of(info.sampledPairs, [&](const auto& pair) { return pair.image == index && (pair.sampler >= info.samplers.size() || (info.samplers[pair.sampler].uses & ShaderRecompiler::SamplerUseGatherLod) != 0u); });
}

const char* pickTables(const ShaderRecompiler::IrResourcePlan& plan, ReadGraph& graph) {
    if (std::ranges::any_of(plan.info.samplers, [](const auto& sampler) { return sampler.table != ShaderRecompiler::NoTable; })) return "sampler tables";
    std::vector<std::uint32_t> sources;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> origins;
    for (const auto& image : plan.info.images) {
        if (image.table == ShaderRecompiler::NoTable) continue;
        if (image.source >= plan.descriptorSources.size() || !plan.descriptorSources[image.source].tableColumn.has_value()) return "an image table without its column";
        const auto& column = *plan.descriptorSources[image.source].tableColumn;
        if (!column.selected || column.sampler || column.address || column.buffer || column.indirect || column.dynamic || column.dwordCount != EntryWords) return "whole image tables";
        if (image.dimension == ShaderRecompiler::RdnaImageDimension::Dim1DArray) return "array rows in an image table";
        if (const auto known = std::ranges::find(graph.picks, image.table, &TablePick::table); known != graph.picks.end()) {
            if (known->source != image.source) return "an image table with two sources";
            continue;
        }
        const auto plain = [&](std::uint32_t source, std::uint32_t dwords) { return source < plan.descriptorSources.size() && plan.descriptorSources[source].dwordCount == dwords && !plan.descriptorSources[source].tableColumn.has_value(); };
        if (!plain(column.heapSource, 4u) || !plain(column.selection, 1u)) return "an image table inside another";
        graph.picks.push_back({image.table, image.source, column.addend, column.offset, column.foldedAddend, column.foldedCarry, {}, NoNode});
        origins.emplace_back(column.heapSource, column.selection);
        sources.insert(sources.end(), {column.heapSource, column.selection});
    }
    if (!std::ranges::all_of(graph.picks, [&](const TablePick& pick) { return pick.table < graph.picks.size(); })) return "an image table without an image";
    std::ranges::sort(sources);
    sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
    SourceNodes nodes(plan, std::move(sources), graph);
    for (std::uint32_t index = 0; index < graph.picks.size(); ++index) {
        auto& pick = graph.picks[index];
        const auto gate = plan.controlFlow.empty() ? NoGate : pick.source;
        for (std::uint32_t dword = 0; dword < pick.heap.size(); ++dword) {
            pick.heap[dword] = nodes.Of(origins[index].first, dword);
            graph.outputs.push_back({Role::TableHeap, index, dword, pick.heap[dword], gate, NoGate});
        }
        pick.selection = nodes.Of(origins[index].second, 0u);
        graph.outputs.push_back({Role::TableOffset, index, 0u, pick.selection, gate, NoGate});
        if (pick.selection == NoNode || std::ranges::find(pick.heap, NoNode) != pick.heap.end()) return "a table entry without a tape node";
    }
    return nullptr;
}

}

ReadGraph GraphFromPlan(const ShaderRecompiler::IrResourcePlan& plan, std::uint32_t userWords, const char*& refusal, bool gpuTables) {
    refusal = nullptr;
    ReadGraph graph;
    graph.userWords = userWords;
    if (ShaderRecompiler::GcnGuestShaders()) {
        refusal = "GCN guest shaders";
        return graph;
    }
    if (!plan.srtPlanComplete) {
        refusal = "incomplete SRT plan";
        return graph;
    }
    if (plan.uniformFill.fill.kind != ShaderRecompiler::UniformFillKind::None) {
        refusal = "uniform fill";
        return graph;
    }
    const auto& info = plan.info;
    const bool tables = std::ranges::any_of(info.images, [](const auto& image) { return image.table != ShaderRecompiler::NoTable; }) || std::ranges::any_of(info.samplers, [](const auto& sampler) { return sampler.table != ShaderRecompiler::NoTable; });
    const bool picks = tables && (!gpuTables || !ShaderRecompiler::ResourceMaterializer::BindlessServesTables(info, plan.stage));
    const auto* tape = ShaderRecompiler::Detail::SrtTape::For(plan);
    if (tape == nullptr) {
        refusal = "no SRT tape";
        return graph;
    }
    using Tape = ShaderRecompiler::Detail::SrtTape;
    const auto& nodes = tape->NodeList();
    graph.nodes.reserve(nodes.size());
    for (const auto& node : nodes) graph.nodes.push_back(graphNode(node));
    std::vector<std::uint32_t> directImages;
    std::vector<std::uint32_t> directSamplers;
    for (std::uint32_t image = 0; image < info.images.size(); ++image) {
        if (info.images[image].table == ShaderRecompiler::NoTable) directImages.push_back(image);
    }
    for (std::uint32_t sampler = 0; sampler < info.samplers.size(); ++sampler) {
        if (info.samplers[sampler].table == ShaderRecompiler::NoTable) directSamplers.push_back(sampler);
    }
    if (TakesImageSizes()) {
        graph.resizable.assign(info.images.size(), 0u);
        for (const auto image : directImages) graph.resizable[image] = resizesFreely(info, image) ? 1u : 0u;
        if (std::ranges::none_of(graph.resizable, [](std::uint8_t resizes) { return resizes != 0u; })) graph.resizable.clear();
    }
    const auto buffers = info.buffers.size();
    const auto images = directImages.size();
    const auto samplers = directSamplers.size();
    const auto knownFirst = buffers + images + samplers;
    if (plan.materializationSources.size() != knownFirst + info.knownBuffers.size()) {
        refusal = "materialization sources out of step";
        graph.nodes.clear();
        return graph;
    }
    const auto& sourceDwords = tape->SourceDwords();
    const bool guarded = !plan.controlFlow.empty();
    const auto sourceGates = static_cast<std::uint32_t>(plan.descriptorSources.size());
    const auto flatGates = sourceGates + static_cast<std::uint32_t>(info.images.size());
    for (std::size_t position = 0; position < plan.materializationSources.size(); ++position) {
        const auto sourceIndex = plan.materializationSources[position];
        if (sourceIndex >= plan.descriptorSources.size() || sourceIndex >= sourceDwords.size()) {
            refusal = "descriptor source outside the plan";
            graph.nodes.clear();
            return graph;
        }
        const auto& source = plan.descriptorSources[sourceIndex];
        GraphOutput output;
        if (position < buffers) {
            output.role = Role::Buffer;
            output.index = static_cast<std::uint32_t>(position);
        } else if (position < buffers + images) {
            output.role = Role::Image;
            output.index = directImages[position - buffers];
        } else if (position < knownFirst) {
            output.role = Role::Sampler;
            output.index = directSamplers[position - buffers - images];
        } else {
            output.index = static_cast<std::uint32_t>(position - knownFirst);
            output.role = info.knownBuffers[output.index].Pointer() ? Role::KnownPointer : Role::KnownBuffer;
        }
        if (guarded) {
            output.gate = sourceIndex;
            if (output.role == Role::Image) output.alsoGate = sourceGates + output.index;
            if (output.role == Role::KnownBuffer || output.role == Role::KnownPointer) output.alsoGate = info.knownBuffers[output.index].source;
        }
        for (std::uint32_t dword = 0; dword < source.dwordCount && dword < 8u; ++dword) {
            const auto node = sourceDwords[sourceIndex][dword];
            if (node == Tape::NoNode || node >= nodes.size()) {
                refusal = "a descriptor word without a tape node";
                graph.nodes.clear();
                return graph;
            }
            output.dword = dword;
            output.node = node;
            graph.outputs.push_back(output);
        }
    }
    if (picks) {
        refusal = pickTables(plan, graph);
        if (refusal != nullptr) {
            graph.nodes.clear();
            return graph;
        }
    }
    const auto& flatRoots = tape->FlatRoots();
    if (flatRoots.size() != plan.srtReads.size()) {
        refusal = "flat slots out of step";
        graph.nodes.clear();
        return graph;
    }
    for (std::size_t slot = 0; slot < plan.srtReads.size(); ++slot) {
        if (flatRoots[slot] == Tape::NoNode || flatRoots[slot] >= nodes.size()) {
            refusal = "a flat slot without a tape node";
            graph.nodes.clear();
            return graph;
        }
        const auto flatOffset = plan.srtReads[slot].flatOffset;
        if (guarded && flatOffset >= plan.srtReads.size()) {
            refusal = "a flat slot outside the guarded slots";
            graph.nodes.clear();
            return graph;
        }
        graph.outputs.push_back({Role::Flat, flatOffset, 0u, flatRoots[slot], guarded ? flatGates + flatOffset : NoGate, NoGate});
    }
    if (guarded) {
        const auto& conditions = tape->ConditionRoots();
        if (conditions.size() != plan.controlFlow.size()) {
            refusal = "conditions out of step";
            graph.nodes.clear();
            return graph;
        }
        graph.allBranches = AllBranches();
        graph.imageGates = sourceGates;
        graph.flatGates = flatGates;
        graph.gates = flatGates + static_cast<std::uint32_t>(plan.srtReads.size());
        graph.blocks.resize(plan.controlFlow.size());
        for (std::size_t index = 0; index < plan.controlFlow.size(); ++index) {
            const auto& from = plan.controlFlow[index];
            auto& to = graph.blocks[index];
            const auto condition = conditions[index];
            if (condition != Tape::NoNode && condition >= nodes.size()) {
                refusal = "a condition outside the tape";
                graph.nodes.clear();
                return graph;
            }
            to.condition = condition != Tape::NoNode ? condition : NoNode;
            to.successors = from.successors;
            bool inside = true;
            for (const auto source : from.sources) {
                inside = inside && source < flatGates;
                to.gates.push_back(source);
            }
            for (const auto image : from.images) {
                inside = inside && image < info.images.size();
                to.gates.push_back(sourceGates + image);
            }
            for (const auto slot : from.flatSlots) {
                inside = inside && slot < plan.srtReads.size();
                to.gates.push_back(flatGates + slot);
            }
            if (!inside) {
                refusal = "control flow out of step";
                graph.nodes.clear();
                return graph;
            }
            if (to.condition != NoNode) graph.outputs.push_back({Role::Guard, static_cast<std::uint32_t>(index), 0u, to.condition, NoGate, NoGate});
        }
        graph.requiredBlocks.resize(plan.descriptorSources.size());
        for (std::size_t source = 0; source < plan.descriptorSources.size(); ++source) graph.requiredBlocks[source] = plan.descriptorSources[source].requiredBlocks;
        graph.imageSources.reserve(info.images.size());
        for (const auto& image : info.images) graph.imageSources.push_back(image.source);
    }
    return graph;
}

}
