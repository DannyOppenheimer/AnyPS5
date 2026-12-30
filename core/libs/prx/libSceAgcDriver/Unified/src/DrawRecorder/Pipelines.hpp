#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_PIPELINES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_PIPELINES_HPP

#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Inputs.hpp"

namespace AgcDriver::Unified::Record {

namespace {

bool precheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>* reads, std::string& reason) {
    if (draw.state == nullptr || draw.stages.empty()) {
        reason = "no state or stages";
        return false;
    }
    if (!draw.complete) {
        reason = "placeholder images";
        return false;
    }
    const auto& state = *draw.state;
    if ((state.stages.tessellation && (state.stages.tessellationGeometry || state.stages.mesh)) || state.tessellationCapture != nullptr) {
        reason = state.stages.tessellationGeometry || state.tessellationCapture != nullptr ? "tessellation with geometry" : "tessellation";
        return false;
    }
    if (state.stages.mesh) {
        const auto& mesh = *state.stages.mesh;
        if (parameters.indirect && (parameters.indirect->count != 1u || parameters.indirect->countIndirect)) {
            reason = "mesh: multi-draw or count-indirect";
            return false;
        }
        if (mesh.primitivesPerGroup == 0u) {
            reason = "mesh: no primitives per group";
            return false;
        }
        if (parameters.indexed && ((state.stages.registerValue >> 19u) & 3u) != 0u) {
            reason = "mesh: indexed fast launch";
            return false;
        }
        if (std::ranges::any_of(draw.stages, [](const Resolve::ResolvedStage& stage) { return stage.program.result->barycentricEmulation.active; })) {
            reason = "mesh: emulated barycentrics";
            return false;
        }
    }
    for (const auto& stage : draw.stages) {
        if (stage.program.result->readsDepthRemapPush) {
            reason = "depth remap push";
            return false;
        }
    }
    for (const auto& color : state.colors) {
        if (!supportedTargetSamples(color)) {
            reason = "multisampled color target";
            return false;
        }
        if (color.layers == 0u) {
            reason = color.layers == 0u ? "colour target without layers" : "layered color target";
            return false;
        }
    }
    if (state.depth && !supportedSampleCount(std::max(state.depth->samples, 1u))) {
        reason = "multisampled depth";
        return false;
    }
    for (const auto& binding : draw.layout.bindings) {
        if (binding.count != 1u) {
            reason = "buffer array binding";
            return false;
        }
        if (binding.source == Bindings::Source::Guest) {
            reason = binding.source == Bindings::Source::Gds ? "GDS buffer binding" : "guest buffer binding";
            return false;
        }
        if (binding.source == Bindings::Source::TableMap && draw.stages.at(binding.stage).tableMap == nullptr) {
            reason = "table map without a mirror";
            return false;
        }
    }
    for (const auto& attribute : draw.stages.front().program.vertexAttributes) {
        if (Graphics::NullVertexDescriptor(attribute) || Graphics::VertexFetchOutOfRange(attribute)) {
            reason = "null or out-of-range vertex descriptor";
            return false;
        }
        if (attribute.fetchIndex > 1u) {
            reason = "vertex fetch index";
            return false;
        }
        const auto address = DrawInputs::VertexAddress(attribute);
        if (reads != nullptr) reads->emplace_back(address, address + Graphics::VertexBufferExtent(attribute));
    }
    if (parameters.indexed && parameters.indexSize != 2u && parameters.indexSize != 4u) {
        reason = "index size";
        return false;
    }
    if (parameters.indirect) {
        const auto& args = *parameters.indirect;
        if (args.drawIndexEnabled || args.drawIndexSgpr >= 0) {
            reason = "indirect draw feeds user data";
            return false;
        }
        if (args.RangeBytes() == 0u) {
            reason = "empty indirect draw";
            return false;
        }
    }
    return true;
}

struct MergeRefused final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ComputePipeline {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;
    PFN_vkDestroyPipelineLayout destroyLayout = nullptr;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineCreationFeedbackFlags feedback = 0;
    std::uint64_t lockNanoseconds = 0;
    std::shared_ptr<const ComputePipeline> mergedOwner;
    std::atomic<VkPipeline> merged{VK_NULL_HANDLE};

    ComputePipeline() = default;
    ComputePipeline(const ComputePipeline&) = delete;
    ComputePipeline& operator=(const ComputePipeline&) = delete;
    [[nodiscard]] VkPipeline Bound() const {
        const auto published = merged.load(std::memory_order_acquire);
        return published != VK_NULL_HANDLE ? published : pipeline;
    }
    void PublishMerged(std::shared_ptr<const ComputePipeline> built) {
        mergedOwner = std::move(built);
        merged.store(mergedOwner->pipeline, std::memory_order_release);
    }
    ~ComputePipeline() {
        if (pipeline != VK_NULL_HANDLE) destroyPipeline(device, pipeline, nullptr);
        if (layout != VK_NULL_HANDLE) destroyLayout(device, layout, nullptr);
    }
};

struct DrawPipelineJob {
    std::uint64_t hash = 0;
    Graphics::Context context;
    VulkanDevice* owner = nullptr;
    std::shared_ptr<const Graphics::State> state;
    Graphics::VertexInputLayout vertexInput;
    VkDescriptorSetLayout main = VK_NULL_HANDLE;
    VkDescriptorSetLayout fragment = VK_NULL_HANDLE;
    VkDescriptorSetLayout heap = VK_NULL_HANDLE;
    bool split = false;
    std::vector<std::uint32_t> mainKey;
    std::vector<std::uint32_t> fragmentKey;
    std::vector<std::shared_ptr<const ShaderRecompiler::RecompileResult>> results;
    std::vector<Graphics::CompiledShader> shaders;
};

struct DrawPipelineBuilds {
    SrwMutex mutex;
    SrwCondVar wake;
    SrwCondVar drain;
    std::deque<std::unique_ptr<DrawPipelineJob>> queue;
    std::unordered_set<std::uint64_t> pending;
    std::unordered_set<std::uint64_t> built;
    std::uint32_t activeWorkers = 0;
    std::uint64_t unsavedNanoseconds = 0;
    bool started = false;
};

DrawPipelineBuilds& drawPipelineBuilds() {
    static auto* builds = new DrawPipelineBuilds;
    return *builds;
}

struct PipelineJob {
    std::vector<std::uint64_t> key;
    Graphics::Context context;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    VkDescriptorSetLayout main = VK_NULL_HANDLE;
    VkDescriptorSetLayout heap = VK_NULL_HANDLE;
    VkDescriptorSetLayout empty = VK_NULL_HANDLE;
    VkDescriptorSetLayout workgroup = VK_NULL_HANDLE;
    VkPipelineCreateFlags flags = 0;
    VkPipelineShaderStageCreateFlags stageFlags = 0;
    std::uint32_t subgroupSize = 0;
    VulkanDevice* owner = nullptr;
    std::uint64_t codeAddress = 0;
    std::uint64_t spirvBytes = 0;
    std::uint32_t heapSampledSlots = 0;
    std::uint32_t heapSamplerSlots = 0;
    std::uint32_t heapStorageSlots = 0;
    bool merged = false;
};

bool dispatchPrecheck(const Resolve::ResolvedDraw& dispatch, std::string& reason) {
    if (dispatch.stages.size() != 1u || dispatch.stages.front().program.stage != ShaderRecompiler::ShaderStage::Compute) {
        reason = "not one compute stage";
        return false;
    }
    if (!dispatch.complete) {
        reason = "placeholder images";
        return false;
    }
    if (dispatch.operation.dispatch.indirect && dispatch.operation.dispatch.indirectAddress == 0u) {
        reason = "indirect dispatch";
        return false;
    }
    const auto& result = *dispatch.stages.front().program.result;
    if (result.scratchPoolSlotDwords != 0u) {
        reason = "scratch pool";
        return false;
    }
    if (dispatch.stages.front().program.words.pushConstants.size() > Graphics::ComputePushConstantBytes) {
        reason = "push data outside the block";
        return false;
    }
    for (const auto& binding : dispatch.layout.bindings) {
        if (binding.count != 1u) {
            reason = "buffer array binding";
            return false;
        }
        if (binding.source == Bindings::Source::Guest) {
            reason = binding.source == Bindings::Source::Gds ? "GDS buffer binding" : "guest buffer binding";
            return false;
        }
        if (binding.source == Bindings::Source::TableMap && dispatch.stages.front().tableMap == nullptr) {
            reason = "table map without a mirror";
            return false;
        }
    }
    return true;
}

void noteStages(const Resolve::ResolvedDraw& draw, Downgrades::Kind kind, std::string_view detail) {
    if (!Downgrades::Active()) return;
    for (const auto& stage : draw.stages) Downgrades::Note(stage.program.codeAddress, kind, 0, detail);
}

void noteStagesWork(const Resolve::ResolvedDraw& draw, Downgrades::Work work, std::uint64_t groups) {
    if (!Downgrades::Active()) return;
    for (const auto& stage : draw.stages) Downgrades::NoteWork(stage.program.codeAddress, work, groups);
}

bool excludedStages(const Resolve::ResolvedDraw& draw, std::string& reason) {
    if (!std::ranges::any_of(draw.stages, [](const Resolve::ResolvedStage& stage) { return Downgrades::Excluded(stage.program.codeAddress); })) return false;
    reason = "excluded by APS5_RECODE_EXCLUDE";
    return true;
}

struct DrawPipelineFastEntry {
    std::uint64_t detachments = 0;
    VkDevice device = VK_NULL_HANDLE;
    VkDescriptorSetLayout heap = VK_NULL_HANDLE;
    const Graphics::State* stateRaw = nullptr;
    std::weak_ptr<const Graphics::State> state;
    std::uint32_t stageCount = 0;
    bool split = false;
    std::array<const ShaderRecompiler::RecompileResult*, 4> resultRaws{};
    std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, 4> results{};
    std::array<std::uint32_t, 4> stages{};
    std::array<std::uint32_t, 4> pushOffsets{};
    std::uint64_t vertexHash = 0;
    Graphics::VertexInputLayout vertexInput;
    std::vector<std::uint32_t> key0;
    std::vector<std::uint32_t> key1;
    VkDescriptorSetLayout mainLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout fragmentLayout = VK_NULL_HANDLE;
    std::uint64_t pipelineHash = 0;
    std::weak_ptr<Graphics::Pipeline> pipeline;
};

bool sameVertexInput(const Graphics::VertexInputLayout& left, const Graphics::VertexInputLayout& right) {
    const auto sameBinding = [](const VkVertexInputBindingDescription& a, const VkVertexInputBindingDescription& b) { return a.binding == b.binding && a.stride == b.stride && a.inputRate == b.inputRate; };
    const auto sameAttribute = [](const VkVertexInputAttributeDescription& a, const VkVertexInputAttributeDescription& b) { return a.location == b.location && a.binding == b.binding && a.format == b.format && a.offset == b.offset; };
    return std::ranges::equal(left.bindings, right.bindings, sameBinding) && std::ranges::equal(left.attributes, right.attributes, sameAttribute) && left.zeroLayoutLocations == right.zeroLayoutLocations;
}

class DrawPipelineFastCache {
public:
    struct Place {
        std::size_t slot = 0;
        std::uint64_t vertexHash = 0;
    };

    static Place PlaceOf(const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Graphics::VertexInputLayout& vertexInput, VkDescriptorSetLayout heap) {
        std::uint64_t h = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(draw.state.get())) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(heap)) << 7u);
        for (const auto& st : stages) {
            h = (h ^ static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(st.program.result.get())) ^ (static_cast<std::uint64_t>(st.program.pushOffset) << 3u) ^ static_cast<std::uint64_t>(st.program.stage)) * 0x100000001b3ull;
        }
        Place place;
        place.vertexHash = static_cast<std::uint64_t>(vertexInput.bindings.size()) ^ (static_cast<std::uint64_t>(vertexInput.attributes.size()) << 16u);
        for (const auto& b : vertexInput.bindings) place.vertexHash = (place.vertexHash ^ b.binding ^ (static_cast<std::uint64_t>(b.stride) << 8u) ^ (static_cast<std::uint64_t>(b.inputRate) << 32u)) * 0x100000001b3ull;
        for (const auto& a : vertexInput.attributes) place.vertexHash = (place.vertexHash ^ a.location ^ (static_cast<std::uint64_t>(a.binding) << 8u) ^ (static_cast<std::uint64_t>(a.format) << 16u) ^ (static_cast<std::uint64_t>(a.offset) << 32u)) * 0x100000001b3ull;
        h ^= place.vertexHash;
        for (const auto word : draw.layout.keys[0]) h = (h ^ word) * 0x100000001b3ull;
        for (const auto word : draw.layout.keys[1]) h = (h ^ word) * 0x100000001b3ull;
        if (draw.layout.split) h ^= 0x9e3779b97f4a7c15ull;
        place.slot = static_cast<std::size_t>(h ^ (h >> 17u)) & (Entries - 1u);
        return place;
    }

    [[nodiscard]] const DrawPipelineFastEntry* Find(const Place& place, const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Graphics::VertexInputLayout& vertexInput, VkDescriptorSetLayout heap) const {
        const auto& entry = entries[place.slot];
        if (entry.detachments != RecordAhead::Detachments().load(std::memory_order_acquire) || entry.device != context.device || entry.heap != heap || entry.stateRaw != draw.state.get() || entry.stageCount != stages.size() || entry.split != draw.layout.split || entry.vertexHash != place.vertexHash) return nullptr;
        if (entry.key0 != draw.layout.keys[0] || entry.key1 != draw.layout.keys[1] || entry.state.expired() || entry.state.owner_before(draw.state) || draw.state.owner_before(entry.state) || !sameVertexInput(entry.vertexInput, vertexInput)) return nullptr;
        for (std::size_t i = 0; i < stages.size(); ++i) {
            const auto& st = stages[i].program;
            if (entry.resultRaws[i] != st.result.get() || entry.stages[i] != static_cast<std::uint32_t>(st.stage) || entry.pushOffsets[i] != st.pushOffset || entry.results[i].expired() || entry.results[i].owner_before(st.result) || st.result.owner_before(entry.results[i])) return nullptr;
        }
        return &entry;
    }

    void Store(const Place& place, const Context& context, const Resolve::ResolvedDraw& draw, std::span<const Resolve::ResolvedStage> stages, const Graphics::VertexInputLayout& vertexInput, const Graphics::PipelineSetLayouts& sets, std::uint64_t hash, const std::shared_ptr<Graphics::Pipeline>& pipeline) {
        auto& entry = entries[place.slot];
        entry.detachments = RecordAhead::Detachments().load(std::memory_order_acquire);
        entry.device = context.device;
        entry.heap = sets.heap;
        entry.stateRaw = draw.state.get();
        entry.state = draw.state;
        entry.stageCount = static_cast<std::uint32_t>(stages.size());
        entry.split = draw.layout.split;
        entry.vertexHash = place.vertexHash;
        entry.vertexInput = vertexInput;
        entry.key0 = draw.layout.keys[0];
        entry.key1 = draw.layout.keys[1];
        entry.mainLayout = sets.main;
        entry.fragmentLayout = sets.fragment;
        entry.pipelineHash = hash;
        entry.pipeline = pipeline;
        for (std::size_t i = 0; i < stages.size(); ++i) {
            const auto& st = stages[i].program;
            entry.resultRaws[i] = st.result.get();
            entry.results[i] = st.result;
            entry.stages[i] = static_cast<std::uint32_t>(st.stage);
            entry.pushOffsets[i] = st.pushOffset;
        }
    }

private:
    static constexpr std::size_t Entries = 2048u;
    std::array<DrawPipelineFastEntry, Entries> entries{};
};

}

}

#endif
