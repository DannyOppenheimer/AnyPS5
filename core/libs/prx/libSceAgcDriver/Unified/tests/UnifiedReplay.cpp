#include "prx/libSceAgcDriver/Unified/include/EpochMemoryView.hpp"
#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/PassUnit.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/tests/PlanDifference.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Ranges.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "BdaAbi.hpp"
#include "Recompiler.hpp"
#include <spirv/unified1/spirv.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::Resolve;

namespace {

int failures = 0;

void Expect(bool condition, const std::string& what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

const char* MissName(Plans::Miss miss) {
    switch (miss) {
        case Plans::Miss::None: return "hit";
        case Plans::Miss::NoPlan: return "no plan";
        case Plans::Miss::KeyChanged: return "key changed";
        case Plans::Miss::ImageMoved: return "image moved";
        case Plans::Miss::GpuOwned: return "GPU-owned";
        case Plans::Miss::Unreadable: return "unreadable";
        case Plans::Miss::Unsafe: return "unsafe";
        case Plans::Miss::ShortUserData: return "short user data";
        case Plans::Miss::Allocations: return "allocations";
        case Plans::Miss::Check: return "failed check";
        case Plans::Miss::GpuWritten: return "GPU-written";
        case Plans::Miss::Sync: return "sync";
        case Plans::Miss::Unplanned: return "unplanned";
        case Plans::Miss::TargetOverlap: return "target overlap";
        default: return "?";
    }
}

void ExpectMiss(Plans::Miss got, Plans::Miss wanted, const std::string& what) {
    Expect(got == wanted, what + ": got " + MissName(got) + ", wanted " + MissName(wanted));
}

struct alignas(4096) Page {
    std::array<std::uint32_t, 1024> words{};
};

std::uint32_t Low(const void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::uint32_t High(const void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer) >> 32u);
}

std::uint64_t Address(const void* pointer) {
    return reinterpret_cast<std::uintptr_t>(pointer);
}

ShaderRecompiler::MemoryRegion Region(const Page& page) {
    return {Address(&page), std::as_bytes(std::span(page.words))};
}

class Graph {
public:
    explicit Graph(std::uint32_t userWords) { graph.userWords = userWords; }

    std::uint32_t Add(ReadLists::GraphNode node) {
        graph.nodes.push_back(node);
        return static_cast<std::uint32_t>(graph.nodes.size() - 1u);
    }
    std::uint32_t Const(std::uint64_t value) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::Const;
        node.immediate = value;
        return Add(node);
    }
    std::uint32_t User(std::uint32_t word) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::UserData;
        node.immediate = word;
        return Add(node);
    }
    std::uint32_t Read(std::uint32_t lo, std::uint32_t hi, std::int64_t immediate) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::Read;
        node.argumentCount = 3;
        node.arguments = {lo, hi, Const(0), 0u, 0u};
        node.immediate = static_cast<std::uint64_t>(immediate);
        return Add(node);
    }
    std::uint32_t Based(std::int32_t word, std::uint32_t hi, std::int64_t immediate) {
        ReadLists::GraphNode node;
        node.op = ReadLists::NodeOp::Read;
        node.argumentCount = 3;
        node.baseWord = word;
        node.arguments = {User(static_cast<std::uint32_t>(word)), hi, Const(0), 0u, 0u};
        node.immediate = static_cast<std::uint64_t>(immediate);
        return Add(node);
    }
    void Output(ReadLists::Role role, std::uint32_t index, std::uint32_t dword, std::uint32_t node) { graph.outputs.push_back({role, index, dword, node}); }

    ReadLists::ReadGraph graph;
};

constexpr std::uint64_t ProgramAddress = 0x7f00001000ull;
constexpr std::uint64_t Key = 0x51a7e5ull;

std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot>& registered() {
    static std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot> snapshot = [] {
        auto made = std::make_shared<AgcDriver::DriverDetail::ShaderSnapshot>();
        made->codeAddress = ProgramAddress;
        return std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot>(std::move(made));
    }();
    return snapshot;
}

std::shared_ptr<const AgcDriver::DriverDetail::ShaderSnapshot> LookupProgram(const void*, std::uint64_t address, std::uint8_t) {
    return address == ProgramAddress ? registered() : nullptr;
}

void BufferUses(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>&, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>&, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo) {
    for (const auto& value : snapshot.buffers) {
        if (value.dwordCount < 4u) continue;
        const auto address = static_cast<std::uint64_t>(value.dwords[0]) | (static_cast<std::uint64_t>(value.dwords[1] & 0xffffu) << 32u);
        if (address == 0u || value.dwords[2] == 0u) continue;
        uses.push_back({address, value.dwords[2], false});
    }
    if (knownMemo != nullptr) knownMemo->clear();
}

constexpr std::uint32_t PickedHeapAt = 0x100;
constexpr std::uint32_t PickedKeyAt = 0x110;
constexpr std::uint32_t PickedRecordBytes = 32;

ReadLists::ReadGraph ChaseGraph(bool picks = false) {
    Graph graph(8);
    const auto pointerLow = graph.Based(0, graph.User(1), 0);
    const auto pointerHigh = graph.Based(0, graph.User(1), 4);
    const auto nextLow = graph.Read(pointerLow, pointerHigh, 8);
    const auto nextHigh = graph.Read(pointerLow, pointerHigh, 12);
    for (std::uint32_t dword = 0; dword < 4u; ++dword) graph.Output(ReadLists::Role::Buffer, 0, dword, graph.Read(nextLow, nextHigh, 0x10 + dword * 4));
    for (std::uint32_t dword = 0; dword < 8u; ++dword) graph.Output(ReadLists::Role::Image, 0, dword, graph.Read(nextLow, nextHigh, 0x40 + dword * 4));
    graph.Output(ReadLists::Role::Sampler, 0, 0, graph.User(2));
    graph.Output(ReadLists::Role::Flat, 0, 0, graph.User(4));
    graph.Output(ReadLists::Role::Flat, 1, 0, graph.Read(nextLow, nextHigh, 0x80));
    if (!picks) return graph.graph;
    ReadLists::TablePick pick;
    for (std::uint32_t dword = 0; dword < 4u; ++dword) {
        pick.heap[dword] = graph.Read(nextLow, nextHigh, PickedHeapAt + dword * 4);
        graph.Output(ReadLists::Role::TableHeap, 0, dword, pick.heap[dword]);
    }
    ReadLists::GraphNode scaled;
    scaled.op = ReadLists::NodeOp::Shl32;
    scaled.argumentCount = 2;
    scaled.arguments = {graph.Read(nextLow, nextHigh, PickedKeyAt), graph.Const(5), 0u, 0u};
    pick.selection = graph.Add(scaled);
    graph.Output(ReadLists::Role::TableOffset, 0, 0, pick.selection);
    graph.graph.picks.push_back(pick);
    return graph.graph;
}

std::shared_ptr<const ShaderRecompiler::RecompileResult> BufferResult() {
    auto result = std::make_shared<ShaderRecompiler::RecompileResult>();
    ShaderRecompiler::DescriptorBinding binding{};
    binding.guestDescriptor.resize(4u);
    result->bindings.push_back(binding);
    return result;
}

std::shared_ptr<const ShaderRecompiler::ResultTemplate> BufferTemplate(const std::shared_ptr<const ShaderRecompiler::RecompileResult>& result) {
    auto shape = std::make_shared<ShaderRecompiler::ResultTemplate>();
    shape->result = result;
    shape->buffers.push_back({0u, {0u}});
    shape->refillable = true;
    return shape;
}

struct Scene {
    Page first;
    Page second;
    Page third;
    Page moved;
    std::array<std::uint32_t, 8> userData{};
    AgcDriver::Registers shader;
    Operation operation;
    std::vector<PatchWord> patch;
    ReadLists::GuestPageCache cache;
    std::shared_ptr<ReadLists::ReadList> list;
    std::shared_ptr<Plans::Plan> plan;
    Plans::ImageSpanFunction imageSpan = nullptr;
    Plans::PickedTableFunction pickedTable = nullptr;
    Page table;

    void Point(Page& table, std::uint32_t index, const Page& to) {
        table.words[index] = Low(&to);
        table.words[index + 1u] = High(&to);
    }

    void Load() {
        shader.insert_or_assign(0x213u, static_cast<std::uint32_t>(userData.size()) << 1u);
        for (std::uint32_t word = 0; word < userData.size(); ++word) shader.insert_or_assign(0x240u + word, userData[word]);
    }

    Plans::Live Live() {
        Plans::Live live;
        live.operation = &operation;
        live.patch = patch;
        live.shader = &shader;
        live.lookup = &LookupProgram;
        live.bufferUses = &BufferUses;
        live.imageSpan = imageSpan;
        live.pickedTable = pickedTable;
        live.tables = this;
        live.reader = ReadLists::GuestReader(&cache);
        live.cache = &cache;
        live.now = {Events::Shared().Serial(), Events::Images().Serial()};
        return live;
    }
};

constexpr std::array<std::uint32_t, 8> PlainImage{0x00100000u, 0xc3800012u, 0x00ffc0ffu, 0x909b0facu, 0u, 0x000000a0u, 0x00000058u, 0u};
constexpr std::array<std::uint32_t, 8> LargerImage{0x00200000u, 0xc3800034u, 0x01ffc1ffu, 0x90980facu, 0u, 0x020000b0u, 0x000000b1u, 0u};

std::optional<Heap::Span> ImageSpan(const std::array<std::uint32_t, 8>& words) {
    const auto width = (((words[1] >> 30u) & 3u) | ((words[2] & 0xfffu) << 2u)) + 1u;
    const auto height = ((words[2] >> 14u) & 0x3fffu) + 1u;
    return Heap::Span{((static_cast<std::uint64_t>(words[1] & 0xffu) << 32u) | words[0]) << 8u, std::uint64_t{width} * height * 4u};
}

std::array<std::uint32_t, 8> PickedImage(std::uint32_t record) {
    auto words = PlainImage;
    words[0] += record << 8u;
    return words;
}

std::unique_ptr<Scene> MakeScene(bool resizable = false, bool picks = false) {
    auto scene = std::make_unique<Scene>();
    auto& s = *scene;
    s.userData = {Low(&s.first), High(&s.first), 0x1234u, 0x5555u, 0xabcdu, 0, 0, 0};
    s.Point(s.first, 0, s.second);
    s.Point(s.second, 2, s.third);
    s.third.words[4] = 0x10000000u;
    s.third.words[5] = 0x00200012u;
    s.third.words[6] = 0x100u;
    s.third.words[7] = 0x31016facu;
    for (std::uint32_t word = 0; word < 8u; ++word) s.third.words[16u + word] = 0x1000u * (word + 1u);
    if (resizable) std::ranges::copy(PlainImage, s.third.words.begin() + 16);
    s.third.words[32] = 0x7777u;
    for (std::uint32_t record = 0; record < 64u; ++record) std::ranges::copy(PickedImage(record), s.table.words.begin() + record * 8u);
    const std::array<std::uint32_t, 5> picked{Low(&s.table), (High(&s.table) & 0xffffu) | PickedRecordBytes << 16u, 64u, 0x31016facu, 3u};
    std::ranges::copy(picked, s.third.words.begin() + PickedHeapAt / 4u);
    s.Load();
    s.patch = {{PatchFrom(PatchSource::Context, 0x318u), 0x1000u}, {PatchFrom(PatchSource::Shader, 0x240u), s.userData[0]}, {PatchFrom(PatchSource::Shader, 0x241u), s.userData[1]}, {PatchFrom(PatchSource::UserConfig, 0x24bu), 0x10u}, {PatchFrom(PatchSource::Context, 0x390u), 0x1u}};
    s.operation.kind = OpKind::Dispatch;
    s.operation.dispatch = {128u, 1u, 1u, 0x20u, false, 0u};
    s.operation.structure.key = Key;
    s.operation.structure.patchCount = static_cast<std::uint32_t>(s.patch.size());
    const std::array<ShaderRecompiler::MemoryRegion, 4> memory{Region(s.first), Region(s.second), Region(s.third), Region(s.table)};
    const char* refusal = nullptr;
    auto graph = ChaseGraph();
    if (resizable) graph.resizable = {1u};
    const auto shape = ReadLists::Classify(std::move(graph), refusal);
    Expect(shape != nullptr, std::string("scene: classify refused: ") + (refusal != nullptr ? refusal : "?"));
    if (shape == nullptr) return nullptr;
    s.list = ReadLists::Compile(shape, s.userData, memory, nullptr, refusal);
    Expect(s.list != nullptr, std::string("scene: compile refused: ") + (refusal != nullptr ? refusal : "?"));
    if (s.list == nullptr) return nullptr;
    ReadLists::RunState state;
    ReadLists::GuestPageCache cache;
    Expect(ReadLists::Run(*s.list, s.userData, ReadLists::GuestReader(&cache), state) == ReadLists::Outcome::Hit, "scene: the list hits its own memory");
    auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>();
    capture->snapshot.userData.assign(s.userData.begin(), s.userData.end());
    capture->snapshot.buffers.resize(1);
    capture->snapshot.buffers[0].dwordCount = 4;
    capture->snapshot.flattenedSrt = {0u, 0u};
    if (resizable) {
        capture->snapshot.images.resize(1);
        capture->snapshot.images[0].dwordCount = 8;
        capture->snapshot.images[0].dwords = PlainImage;
        capture->snapshot.samplers.resize(1);
        capture->snapshot.samplers[0].dwordCount = 4;
    }
    ReadLists::Apply(*s.list, state, capture->snapshot);
    if (picks) {
        ShaderRecompiler::DescriptorValue value;
        value.dwordCount = 8u;
        value.availableDwordMask = 0xffu;
        value.dwords = PickedImage(3u);
        auto& column = capture->snapshot.tables.tables.emplace_back();
        column.base = Address(&s.table) + 3u * PickedRecordBytes;
        column.size = PickedRecordBytes;
        column.records = 1u;
        column.keys = 1u;
        column.codes = ShaderRecompiler::SharedValues<std::uint32_t>({0u});
        column.words = ShaderRecompiler::SharedValues<ShaderRecompiler::DescriptorValue>({value});
        capture->snapshot.tables.ranges = {{column.base, PickedRecordBytes}};
        auto pickedGraph = ChaseGraph(true);
        pickedGraph.resizable = {1u};
        const auto pickedShape = ReadLists::Classify(std::move(pickedGraph), refusal);
        Expect(pickedShape != nullptr, std::string("scene: classify refused a picked entry: ") + (refusal != nullptr ? refusal : "?"));
        if (pickedShape == nullptr) return nullptr;
        s.list = ReadLists::Compile(pickedShape, s.userData, memory, &capture->snapshot, refusal);
        Expect(s.list != nullptr && s.list->picked.size() == 1u, std::string("scene: compile refused a picked entry: ") + (refusal != nullptr ? refusal : "?"));
        if (s.list == nullptr) return nullptr;
    }
    const auto result = BufferResult();
    const auto shapeOfResult = BufferTemplate(result);
    s.list->capture = capture;
    s.list->result = result;
    s.list->templateShape = shapeOfResult;
    s.list->variant = std::make_shared<ShaderRecompiler::CompiledVariant>();
    ShaderRecompiler::RefillTemplate(*shapeOfResult, capture->snapshot, s.list->words);
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = Key;
    plan->dispatch = true;
    plan->patchCount = static_cast<std::uint32_t>(s.patch.size());
    Plans::LearnPatch(*plan, s.patch);
    Expect(plan->compared.size() == 1u && plan->compared[0].first == 3u && plan->addresses.size() == 2u && plan->addresses[0].position == 0u && plan->addresses[0].keyMask == Plans::AddressKeyBits && plan->addresses[1].keyMask == ~Plans::AddressKeyBits, "scene:the user-config word is compared and the colour base is an address word");
    plan->compute = ShaderRecompiler::ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    plan->compute->partialThreads = {};
    plan->partialThreads = {};
    Plans::PlanStage stage;
    stage.source.snapshot = registered();
    stage.source.address = ProgramAddress;
    stage.source.resourceRegister = 0x213u;
    stage.source.userDataBase = 0x240u;
    stage.source.compute = true;
    stage.program.stage = ShaderRecompiler::ShaderStage::Compute;
    stage.program.codeAddress = ProgramAddress;
    stage.program.readList = s.list;
    stage.program.capture = capture;
    stage.program.result = result;
    stage.program.variant = s.list->variant;
    stage.program.shape = shapeOfResult;
    stage.program.words = s.list->words;
    stage.learn.plannable = true;
    if (resizable) {
        stage.deferredImages.push_back({0u, {0u, 0u, PlainImage, 0u}});
        stage.allDirectImagesDeferred = true;
        stage.deferredImageIndex = {0u};
        stage.deferredUseIndex = {0u};
        stage.learn.imageUses.push_back({*ImageSpan(PlainImage), false});
    }
    plan->stages.push_back(std::move(stage));
    plan->bytes = Plans::EstimateBytes(*plan);
    s.plan = std::move(plan);
    return scene;
}

std::vector<std::shared_ptr<const Plans::Plan>> HeldPlans(std::uint64_t key, std::uint64_t frame) {
    std::vector<std::shared_ptr<const Plans::Plan>> plans;
    const auto found = Plans::Lookup(key, frame);
    if (found.held == nullptr) return plans;
    if (found.Refusal() != nullptr) plans.push_back(found.held->refusal);
    for (const auto& group : found.held->groups) {
        for (const auto& [chosen, plan] : group.plans) plans.push_back(plan);
    }
    return plans;
}

void EndFrames(std::uint64_t last) {
    for (std::uint64_t frame = last + 1u - Plans::SweepFrames; frame <= last; ++frame) Plans::EndFrame(frame);
}

void MoveTable(Scene& s) {
    s.moved = s.third;
    s.moved.words[4] = 0x20000000u;
    s.moved.words[5] = 0x00200034u;
    s.moved.words[32] = 0x8888u;
    s.Point(s.second, 2, s.moved);
    s.userData[4] = 0xbeefu;
    s.Load();
}

bool Uses(const ResolvedDraw& draw, std::uint64_t address, std::uint64_t bytes) {
    return std::ranges::any_of(draw.uses, [&](const GuestUse& use) { return use.address == address && use.size == bytes; });
}

void testLearnThenHit() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "learn: the learning memory replays");
    Expect(out.stages.size() == 1u && out.stages[0].program.capture == s.list->capture, "learn: an unchanged run keeps the learned capture");
    Expect(Uses(out, 0x1210000000ull, 0x100u), "learn: the buffer use is the learned buffer");
    MoveTable(s);
    out = {};
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "learn: a moved table and a new buffer base replay");
    Expect(out.stages.size() == 1u && out.stages[0].program.capture != s.list->capture, "learn: a moved table gets a new capture");
    if (out.stages.empty()) return;
    const auto& snapshot = out.stages[0].program.capture->snapshot;
    Expect(snapshot.buffers[0].dwords[0] == 0x20000000u && snapshot.buffers[0].dwords[1] == 0x00200034u, "learn: the new base is in the capture");
    Expect(snapshot.flattenedSrt.size() == 2u && snapshot.flattenedSrt[0] == 0xbeefu && snapshot.flattenedSrt[1] == 0x8888u, "learn: flat words follow the new memory");
    const auto& bindings = out.stages[0].program.words.bindings;
    Expect(bindings.size() == 1u && bindings[0].second.size() == 4u && bindings[0].second[0] == 0x20000000u, "learn: the template words carry the new base");
    Expect(Uses(out, 0x3420000000ull, 0x100u) && !Uses(out, 0x1210000000ull, 0x100u), "learn: the buffer use follows the new base");
    const auto covers = [&](const Page& page) { return std::ranges::any_of(out.decodeReads, [&](const auto& read) { return read.first >= Address(&page) && read.first < Address(&page) + sizeof(Page); }); };
    Expect(covers(s.moved) && !covers(s.third), "learn: decode reads follow the moved table");
    Expect(out.imageBegin == out.uses.size() && out.targetBegin == 0u && out.targetEnd == 0u && out.state == nullptr, "learn: a dispatch has no targets and no image uses");
    Plans::Clear();
    Plans::Store(s.plan, 10u);
    const auto found = HeldPlans(Key, 10u);
    Expect(found.size() == 1u && found[0] == s.plan, "learn: a stored plan is found by its key");
    Plans::Clear();
}

void ExpectFresh(Scene& s, const ResolvedDraw& used, const std::string& what) {
    ResolvedDraw fresh;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), fresh, check), Plans::Miss::None, what + ": a new record replays");
    Expect(Plans::Difference(used, fresh).empty(), what + ": " + Plans::Difference(used, fresh));
    Expect(used.complete == fresh.complete && used.writtenMoved == fresh.writtenMoved && used.targetBegin == fresh.targetBegin && used.targetEnd == fresh.targetEnd && used.imageBegin == fresh.imageBegin, what + ": the same places");
    Expect(used.uses == fresh.uses && used.decodeReads == fresh.decodeReads, what + ": the same uses and reads");
    Expect(used.aheadPipeline.Get() == nullptr && used.lanePlan == nullptr && !used.readPages.prepared && used.readPages.decode.empty() && used.readPages.others.empty() && used.touches.Lines().empty(), what + ": nothing of the draw before");
}

void testARecordIsFilledAgain() {
    auto scene = MakeScene();
    auto images = MakeScene(true);
    if (scene == nullptr || images == nullptr) return;
    images->imageSpan = &ImageSpan;
    const auto record = std::make_shared<ResolvedDraw>();
    auto check = Plans::Check::Count;
    const auto use = [&](Scene& s, const std::string& what) {
        auto& out = *record;
        ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, what + ": a used record replays");
        ExpectFresh(s, out, what);
        out.lanePlan = s.plan;
        out.writtenMoved = true;
        out.stages.front().owners.push_back(s.plan);
        auto made = std::make_unique<RecordAhead::FoundPipeline>();
        made->detachments = RecordAhead::Detachments().load();
        out.aheadPipeline.Publish(std::move(made));
        out.readPages = {{{1u, 2u}}, {{3u, 4u}}, true, true};
        out.touches.Add(0x1000u, 64u, 4u);
    };
    use(*scene, "first draw");
    use(*images, "a draw with an image after it");
    use(*scene, "the first draw again");
    MoveTable(*scene);
    use(*scene, "with a capture of its own");
    const auto* const room = record->stages.front().captureRoom.get();
    const auto plans = scene->plan.use_count();
    scene->moved.words[32] = 0x9999u;
    scene->Load();
    use(*scene, "with other words in the same room");
    Expect(room != nullptr && record->stages.front().captureRoom.get() == room && record->stages.front().program.capture.get() == room, "a capture nobody else holds is filled again");
    const auto held = record->stages.front().program.capture;
    scene->moved.words[32] = 0xaaaau;
    scene->Load();
    use(*scene, "beside a reader of the old capture");
    Expect(record->stages.front().program.capture != held && held->snapshot.flattenedSrt[1] == 0x9999u, "a capture somebody still reads is left alone");
    Expect(scene->plan.use_count() == plans, "a refilled record holds its plan once");
    use(*scene, "after all of it");
}

void testARecordComesBackWithItsLastReader() {
    auto record = TakeRecord();
    const auto* const place = record.get();
    const auto image = std::make_shared<int>(1);
    record->Renew({}, 1u);
    record->stages.front().owners.push_back(image);
    record->uses.assign(40u, GuestUse{1u, 2u, false});
    std::shared_ptr<const ResolvedDraw> reader = std::move(record);
    auto last = reader;
    reader.reset();
    Expect(TakeRecord().get() != place && image.use_count() == 2 && last->uses.size() == 40u, "a record somebody still reads stays as it is");
    last.reset();
    Expect(image.use_count() == 1, "the last reader lets go of the images");
    std::vector<std::shared_ptr<ResolvedDraw>> taken;
    for (std::uint32_t index = 0; index < 4u; ++index) taken.push_back(TakeRecord());
    const auto same = std::ranges::find(taken, place, [](const auto& held) -> const ResolvedDraw* { return held.get(); });
    Expect(same != taken.end() && (*same)->uses.capacity() >= 40u, "the next draw gets the record with the room of its lists");
}

void testARecordBelongsToOneDraw() {
    constexpr std::uint32_t Builders = 4;
    constexpr std::uint32_t Each = 60000;
    std::array<std::vector<std::pair<std::uint64_t, std::shared_ptr<const ResolvedDraw>>>, 2> passed;
    std::array<std::mutex, 2> locks;
    std::atomic<std::uint32_t> building{Builders};
    std::atomic<std::uint32_t> mixed{0};
    std::vector<std::thread> threads;
    for (std::uint32_t builder = 0; builder < Builders; ++builder) {
        threads.emplace_back([&, builder] {
            std::shared_ptr<const ResolvedDraw> before;
            for (std::uint32_t index = 0; index < Each; ++index) {
                const auto number = (std::uint64_t{builder} << 32u) | index;
                auto record = TakeRecord();
                Operation operation;
                operation.sequence = number;
                record->Renew(operation, 1u + index % 3u);
                record->uses.assign(index % 7u, GuestUse{number, number, false});
                if (before != nullptr && before->operation.sequence != number - 1u) mixed.fetch_add(1u);
                before = record;
                const std::lock_guard lock(locks[index % 2u]);
                passed[index % 2u].emplace_back(number, std::move(record));
            }
            building.fetch_sub(1u);
        });
    }
    for (std::uint32_t side = 0; side < 2u; ++side) {
        threads.emplace_back([&, side] {
            for (bool more = true; more;) {
                more = building.load() != 0u;
                decltype(passed)::value_type taken;
                {
                    const std::lock_guard lock(locks[side]);
                    taken.swap(passed[side]);
                }
                for (const auto& [number, record] : taken) {
                    if (record->operation.sequence != number || !std::ranges::all_of(record->uses, [&](const GuestUse& use) { return use.address == number; })) mixed.fetch_add(1u);
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    Expect(mixed.load() == 0u, "no record is handed out while a draw still reads it");
}

void testRefilledWords() {
    const auto result = BufferResult();
    const auto shape = BufferTemplate(result);
    ShaderRecompiler::ResourceSnapshot snapshot;
    ShaderRecompiler::TemplateWords words;
    words.pushConstants.assign(500u, std::byte{7});
    words.bindings.assign(5u, {9u, std::vector<std::uint32_t>(3u, 9u)});
    words.poisonedSrtReads = 5u;
    for (std::uint32_t round = 0; round < 3u; ++round) {
        snapshot.buffers.assign(4u, {});
        for (std::uint32_t at = 0; at < 4u; ++at) snapshot.buffers[at].dwords = {round, at, round * at, 7u};
        snapshot.userData.assign(64u, round);
        snapshot.flattenedSrt.assign(2u + round, round);
        ShaderRecompiler::TemplateWords wanted;
        ShaderRecompiler::RefillTemplate(*shape, snapshot, wanted);
        RefillWords(*shape, snapshot, words);
        Expect(words.pushConstants == wanted.pushConstants && words.bindings == wanted.bindings && words.poisonedSrtReads == wanted.poisonedSrtReads, "words filled in place are those of a new template");
    }
}

void testResizedImage() {
    const auto show = [](Scene& s, const std::array<std::uint32_t, 8>& words) {
        s.moved = s.third;
        std::ranges::copy(words, s.moved.words.begin() + 16);
        s.Point(s.second, 2, s.moved);
        s.cache.Restart();
    };
    const auto replay = [](Scene& s, ResolvedDraw& out, Plans::Check& check) {
        out = {};
        check = Plans::Check::Count;
        return Plans::Replay(*s.plan, s.Live(), out, check);
    };
    auto scene = MakeScene(true);
    if (scene == nullptr) return;
    auto& s = *scene;
    s.imageSpan = &ImageSpan;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    const auto plain = *ImageSpan(PlainImage);
    const auto larger = *ImageSpan(LargerImage);
    ExpectMiss(replay(s, out, check), Plans::Miss::None, "resized: the learned texture replays");
    Expect(Uses(out, plain.address, plain.bytes), "resized: the learned texture is used");
    show(s, LargerImage);
    ExpectMiss(replay(s, out, check), Plans::Miss::None, "resized: a larger texture replays");
    Expect(out.stages.size() == 1u && out.stages[0].deferredImages.size() == 1u && out.stages[0].deferredImages[0].request.words == LargerImage, "resized: the request has every new word");
    Expect(Uses(out, larger.address, larger.bytes) && !Uses(out, plain.address, plain.bytes), "resized: the memory of the new size is used");
    s.imageSpan = [](const std::array<std::uint32_t, 8>&) { return std::optional<Heap::Span>{}; };
    ExpectMiss(replay(s, out, check), Plans::Miss::Check, "resized: a texture without a known size is built");
    s.imageSpan = &ImageSpan;
    auto swizzled = LargerImage;
    swizzled[3] ^= 1u;
    show(s, swizzled);
    ExpectMiss(replay(s, out, check), Plans::Miss::KeyChanged, "resized: another channel order is another plan");
    auto& stage = s.plan->stages[0];
    stage.deferredImages[0].request.words[3] = (PlainImage[3] & ~0xfffu) | 0x3acu;
    show(s, LargerImage);
    ExpectMiss(replay(s, out, check), Plans::Miss::Check, "resized: a converted request is built");
    auto moved = PlainImage;
    moved[0] = 0x00300000u;
    show(s, moved);
    ExpectMiss(replay(s, out, check), Plans::Miss::None, "resized: a converted request still moves");
    stage.deferredImages[0].request.words = PlainImage;
    auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>(*stage.program.capture);
    capture->snapshot.samplers[0].dwords[0] = 1u << 15u;
    stage.program.capture = capture;
    s.list->capture = capture;
    show(s, LargerImage);
    ExpectMiss(replay(s, out, check), Plans::Miss::Check, "resized: levels read with unnormalized coordinates are built");
    auto sameLevels = LargerImage;
    sameLevels[3] = PlainImage[3];
    show(s, sameLevels);
    ExpectMiss(replay(s, out, check), Plans::Miss::None, "resized: a new size with the same levels replays");
}

void testWrittenImageMoves() {
    constexpr auto Stored = Heap::RequestFlag::Storage | Heap::RequestFlag::Written;
    auto other = PlainImage;
    other[0] += 0x4000u;
    const auto plain = *ImageSpan(PlainImage);
    const std::vector<Heap::DeferredImage> requests{{0u, {0u, 0u, PlainImage, 0u}}, {1u, {0u, Stored, PlainImage, 1u}}, {2u, {0u, Stored, other, 2u}}};
    std::vector<Heap::ImageUse> uses{{*ImageSpan(other), true}, {plain, true}, {plain, false}};
    const auto places = Plans::PlaceImages(requests, uses, 3u, true);
    Expect(places.has_value() && places->images == std::vector<std::uint16_t>{0u, 1u, 2u} && places->uses == std::vector<std::uint16_t>{2u, 1u, 0u}, "written: every image finds its own use, a read and a write of one picture apart");
    Expect(!Plans::PlaceImages(requests, uses, 3u, false).has_value(), "written: without an image table written pictures stay where they are");
    Expect(!Plans::PlaceImages(requests, uses, 2u, true).has_value(), "written: a picture outside the program's list is refused");
    uses[1].write = false;
    Expect(!Plans::PlaceImages(requests, uses, 3u, true).has_value(), "written: a write without a written use is refused");
    uses[1].write = true;
    uses.push_back({plain, true});
    Expect(!Plans::PlaceImages(requests, uses, 3u, true).has_value(), "written: a use without a picture is refused");
    auto scene = MakeScene(true);
    if (scene == nullptr) return;
    auto& s = *scene;
    s.imageSpan = &ImageSpan;
    auto& stage = s.plan->stages[0];
    const auto replayAt = [&](std::uint32_t base, ResolvedDraw& out) {
        s.moved = s.third;
        s.moved.words[16] = base;
        s.Point(s.second, 2, s.moved);
        s.cache.Restart();
        out = {};
        auto check = Plans::Check::Count;
        return Plans::Replay(*s.plan, s.Live(), out, check);
    };
    ResolvedDraw out;
    ExpectMiss(replayAt(0x00300000u, out), Plans::Miss::None, "written: a picture that is only read moves");
    Expect(!out.writtenMoved, "written: a moved read isn't reported as a write");
    stage.deferredImages[0].request.flags = Stored;
    stage.learn.imageUses[0].write = true;
    ExpectMiss(replayAt(PlainImage[0], out), Plans::Miss::None, "written: the learned picture replays");
    Expect(!out.writtenMoved, "written: the learned picture hasn't moved");
    ExpectMiss(replayAt(0x00300000u, out), Plans::Miss::None, "written: a moved picture replays");
    const auto written = std::ranges::find_if(out.uses, [](const GuestUse& use) { return use.write && use.address == 0x1200300000ull << 8u; });
    Expect(out.writtenMoved && written != out.uses.end() && written->size == plain.bytes && static_cast<std::size_t>(written - out.uses.begin()) >= out.imageBegin, "written: the write is at the new place and reported");
    Expect(out.stages.size() == 1u && out.stages[0].deferredImages[0].request.words[0] == 0x00300000u && out.stages[0].deferredImages[0].request.flags == Stored, "written: the request names the new place");
    Expect(!Uses(out, plain.address, plain.bytes), "written: the learned place isn't used");
}

struct PickedAnswers {
    std::vector<std::pair<ReadLists::PickedEntry, Tables::PickedTable>> made;
    bool refuses = false;
};

PickedAnswers& pickedAnswers() {
    static PickedAnswers answers;
    return answers;
}

Tables::PickedTable AnswerPicked(void*, const StageProgram& program, const ReadLists::ReadList&, std::span<const ReadLists::PickedEntry> entries) {
    auto& answers = pickedAnswers();
    if (answers.refuses || entries.size() != 1u) return {};
    const auto& column = program.capture->snapshot.tables.tables.at(0);
    Expect(column.base == entries[0].base && column.words.size() == 1u && column.words[0].dwords == entries[0].words, "picked: the capture shows the picked entry when its map is asked for");
    for (const auto& [entry, table] : answers.made) {
        if (entry == entries[0]) return table;
    }
    const auto span = *ImageSpan(entries[0].words);
    const Tables::PickedTable table{std::make_shared<const Tables::Mirror>(), std::make_shared<const std::vector<Heap::ImageUse>>(std::vector<Heap::ImageUse>{{span, false}})};
    answers.made.emplace_back(entries[0], table);
    return table;
}

void testPickedEntryReplays() {
    auto scene = MakeScene(true, true);
    if (scene == nullptr) return;
    auto& s = *scene;
    s.imageSpan = &ImageSpan;
    auto& answers = pickedAnswers();
    answers = {};
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    const auto replay = [&] {
        out = {};
        check = Plans::Check::Count;
        s.cache.Restart();
        return Plans::Replay(*s.plan, s.Live(), out, check);
    };
    ExpectMiss(replay(), Plans::Miss::Unplanned, "picked: without a way to find its map the draw is built");
    s.pickedTable = &AnswerPicked;
    const auto shows = [&](std::uint32_t record, const char* step) {
        ExpectMiss(replay(), Plans::Miss::None, std::string("picked: ") + step);
        if (out.stages.size() != 1u) return;
        const auto& words = PickedImage(record);
        const auto span = *ImageSpan(words);
        const auto address = Address(&s.table) + record * PickedRecordBytes;
        const auto& column = out.stages[0].program.capture->snapshot.tables.tables.at(0);
        Expect(out.stages[0].tableMap != nullptr && out.stages[0].tableMap == answers.made.back().second.map, std::string("picked: the map of the entry is used, ") + step);
        Expect(Uses(out, span.address, span.bytes), std::string("picked: the picture's memory is used, ") + step);
        Expect(column.base == address && column.words[0].dwords == words && out.stages[0].program.capture->snapshot.tables.ranges == std::vector<std::pair<std::uint64_t, std::uint64_t>>{{address, PickedRecordBytes}}, std::string("picked: the capture holds the entry, ") + step);
        Expect(std::ranges::any_of(out.decodeReads, [&](const auto& read) { return read.first <= address && address + PickedRecordBytes <= read.first + read.second; }), std::string("picked: the entry is read, ") + step);
    };
    shows(3u, "the learned entry");
    s.third.words[PickedKeyAt / 4u] = 9u;
    shows(9u, "another key");
    s.table.words[9u * 8u] = PickedImage(41u)[0];
    ExpectMiss(replay(), Plans::Miss::None, "picked: a new picture under the same key replays");
    Expect(answers.made.size() == 3u && Uses(out, ImageSpan(PickedImage(41u))->address, ImageSpan(PickedImage(41u))->bytes), "picked: the new picture has a map of its own");
    s.third.words[PickedKeyAt / 4u] = 64u;
    ExpectMiss(replay(), Plans::Miss::KeyChanged, "picked: a key outside the table is built");
    s.third.words[PickedKeyAt / 4u] = 3u;
    answers.refuses = true;
    ExpectMiss(replay(), Plans::Miss::Check, "picked: a table without a lasting map is built");
    Expect(check == Plans::Check::Tables, "picked: that is the table check");
}

void testPickedTablesAreFoundByContent() {
    Tables::PickedTables tables;
    const auto entry = [](std::uint32_t record) { return ReadLists::PickedEntry{0x3f00000000ull + record * PickedRecordBytes, 0x3f00000000ull + record * PickedRecordBytes, PickedImage(record)}; };
    const auto made = [] { return Tables::PickedTable{std::make_shared<const Tables::Mirror>(), std::make_shared<const std::vector<Heap::ImageUse>>()}; };
    const std::array<ReadLists::PickedEntry, 2> both{entry(1u), entry(2u)};
    const std::array<ReadLists::PickedEntry, 2> turned{entry(2u), entry(1u)};
    const auto first = made();
    const auto second = made();
    Expect(tables.Find(7u, both, 1u).map == nullptr, "picked tables: nothing is known at first");
    tables.Keep(7u, both, first, 1u);
    tables.Keep(8u, both, second, 1u);
    Expect(tables.Find(7u, both, 2u).map == first.map && tables.Find(8u, both, 2u).map == second.map, "picked tables: another shader has a map of its own");
    Expect(tables.Find(7u, turned, 2u).map == nullptr, "picked tables: the order of the entries counts");
    auto changed = both;
    changed[1].words[3] ^= 1u;
    Expect(tables.Find(7u, changed, 2u).map == nullptr, "picked tables: one other bit is another picture");
    tables.Keep(7u, both, made(), 3u);
    Expect(tables.Find(7u, both, 3u).map == first.map && tables.Size() == 2u, "picked tables: the first map stays");
    std::uint64_t frame = 4u;
    for (; frame < 4u + Tables::PickedTables::IdleFrames + Tables::PickedTables::Shards; ++frame) static_cast<void>(tables.Find(7u, both, frame));
    Expect(tables.Size() == 1u && tables.Find(7u, both, frame).map == first.map, "picked tables: a map nobody asked for is dropped, one in use stays");
    tables.Clear();
    Expect(tables.Size() == 0u, "picked tables: a new device starts empty");
}

void testFillerBufferSpan() {
    ShaderRecompiler::DescriptorValue buffer;
    buffer.dwordCount = 4u;
    std::fill_n(buffer.dwords.begin(), 4u, 0xffffffffu);
    using Span = std::pair<std::uint64_t, std::uint64_t>;
    Expect(KnownBufferSpan(ShaderRecompiler::KnownBuffer{}, buffer) == Span{0u, 0u}, "filler: an all-ones descriptor list entry names no buffer");
    buffer.dwords[0] = 0x10000u;
    buffer.dwords[1] = 0x00100004u;
    buffer.dwords[2] = 8u;
    Expect(KnownBufferSpan(ShaderRecompiler::KnownBuffer{}, buffer) == Span{0x400010000ull, 128u}, "filler: a real buffer entry keeps its span");
}

void testKeyChanges() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    s.third.words[6] = 0x200u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::KeyChanged, "keys: a buffer size the list keys on");
    s.third.words[6] = 0x100u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: size restored");
    s.patch[0].value = 0x1001u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: the keyed low bits of a target base");
    Expect(check == Plans::Check::TargetBits, "keys: the low bits of a target base fail the target bits check");
    s.patch[0].value = 0x2000u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: a target base moved by whole 64 KiB blocks");
    s.patch[0].value = 0x10u;
    s.patch[4].value = 0u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a target base moved into the first 64 KiB");
    Expect(check == Plans::Check::TargetBits, "keys: a base in the first 64 KiB fails the target bits check");
    s.patch[0].value = 0x1000u;
    s.patch[4].value = 0x1u;
    s.patch[3].value = 0x11u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a compared user-config word");
    Expect(check == Plans::Check::Patch, "keys: the user-config word fails the patch check");
    s.patch[3].value = 0x10u;
    s.patch[4].value = 0x101u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: unused high bits of a target base");
    Expect(check == Plans::Check::TargetBits, "keys: unused high bits fail the target bits check");
    s.patch[4].value = 0x2u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: the address bits of a high base word move");
    s.patch[4].value = 0x1u;
    s.patch.push_back({PatchFrom(PatchSource::Shader, 0x242u), 0u});
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a patch of another length");
    s.patch.pop_back();
    const auto kept = registered();
    registered() = std::make_shared<AgcDriver::DriverDetail::ShaderSnapshot>(*kept);
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a re-registered program");
    Expect(check == Plans::Check::Program, "keys: a new snapshot fails the program check");
    registered() = kept;
    s.operation.dispatch.groupsX = 65u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::Check, "keys: a partial thread group");
    Expect(check == Plans::Check::PartialThreads, "keys: partial groups fail their check");
    s.operation.dispatch.groupsX = 256u;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "keys: whole groups of another count");
    s.userData[2] = 0x4321u;
    s.Load();
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::KeyChanged, "keys: a sampler word the list keys on");
}

void testGpuWritten() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    Operation draw;
    draw.kind = OpKind::Draw;
    draw.structure.key = Key;
    draw.structure.patchCount = 3u;
    ExpectMiss(Plans::Gate(draw, 3u), Plans::Miss::None, "gpu: a direct draw passes the gate");
    draw.draw.indirect = true;
    ExpectMiss(Plans::Gate(draw, 3u, false), Plans::Miss::GpuWritten, "gpu: with indirect plans off an indirect draw is refused");
    draw.draw.indirect = false;
    draw.kind = OpKind::DrawIndirect;
    ExpectMiss(Plans::Gate(draw, 3u, false), Plans::Miss::GpuWritten, "gpu: with indirect plans off an indirect draw kind is refused");
    auto& written = MemoryCore::Get().Written();
    const auto address = Address(&s.third.words[4]);
    static_cast<void>(written.Note(address, 16u, 1u));
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::GpuOwned, "gpu: a GPU-written V# takes the full path");
    static_cast<void>(written.Discard(address, 16u));
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), out, check), Plans::Miss::None, "gpu: landed again");
}

void testSharedInputs() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    Plans::DrawInputs inputs;
    ReadLists::WordMemo words;
    const auto live = [&] {
        auto made = s.Live();
        s.cache.memo = &words;
        made.inputs = &inputs;
        return made;
    };
    const auto next = [&] {
        inputs.Begin();
        words.Begin();
    };
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    next();
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::None, "shared: the first plan of a draw replays");
    s.third.words[6] = 0x200u;
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::None, "shared: a second plan of the same draw sees the same words");
    next();
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::KeyChanged, "shared: the next draw reads the memory again");
    s.third.words[6] = 0x100u;
    MoveTable(s);
    next();
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::None, "shared: the next draw takes new user data");
    Expect(Uses(out, 0x3420000000ull, 0x100u), "shared: the buffer use follows the new table");
    auto& written = MemoryCore::Get().Written();
    const auto beside = Address(&s.moved.words[48]);
    static_cast<void>(written.Note(beside, 16u, 1u));
    next();
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::None, "shared: a GPU write beside the words leaves them readable");
    static_cast<void>(written.Discard(beside, 16u));
    const auto address = Address(&s.moved.words[4]);
    static_cast<void>(written.Note(address, 16u, 1u));
    next();
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::GpuOwned, "shared: a GPU-written word is never kept");
    ExpectMiss(Plans::Replay(*s.plan, live(), out, check), Plans::Miss::GpuOwned, "shared: nor by the next plan");
    static_cast<void>(written.Discard(address, 16u));
    s.cache.memo = nullptr;
}

void testSync() {
    for (const auto kind : {OpKind::Flip, OpKind::Wait, OpKind::LabelStore, OpKind::Copy, OpKind::Fill, OpKind::SubmissionEnd, OpKind::RenderingWait, OpKind::Marker, OpKind::SampleDump}) {
        Operation operation;
        operation.kind = kind;
        operation.structure.key = Key;
        operation.structure.patchCount = 2u;
        ExpectMiss(Plans::Gate(operation, 2u), Plans::Miss::Sync, "sync: kind " + std::to_string(static_cast<int>(kind)) + " has no plan");
    }
    Operation dispatch;
    dispatch.kind = OpKind::Dispatch;
    ExpectMiss(Plans::Gate(dispatch, 0u), Plans::Miss::Unplanned, "sync: a dispatch without a structural key");
    dispatch.structure.key = Key;
    dispatch.structure.patchCount = 4u;
    ExpectMiss(Plans::Gate(dispatch, 2u), Plans::Miss::Unplanned, "sync: a patch the ring overwrote");
    ExpectMiss(Plans::Gate(dispatch, 4u), Plans::Miss::None, "sync: a dispatch with its patch");
}

void testImagesAndOwners() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    auto owner = std::make_shared<int>(7);
    auto& learn = s.plan->stages[0].learn;
    learn.owners = {owner};
    learn.imageSpans = {{Address(&s.moved), 256u}};
    learn.imageUses = {{{Address(&s.moved), 256u}, false}};
    learn.stamps = {Events::Shared().Serial(), Events::Images().Serial()};
    learn.storageWrittenVersion = 5u;
    auto live = s.Live();
    live.storageWrittenVersion = 5u;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::None, "images: an unchanged image replays");
    Expect(out.stages.size() == 1u && out.stages[0].owners.size() == 1u && out.stages[0].owners[0] == owner, "images: the owner is pinned");
    Expect(out.imageBegin + 1u == out.uses.size() && out.uses.back().address == Address(&s.moved), "images: the image use comes last");
    live.storageWrittenVersion = 6u;
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::Check, "images: a storage write elsewhere");
    Expect(check == Plans::Check::Images, "images: storage writes fail the image check");
    live.storageWrittenVersion = 5u;
    static_cast<void>(Events::Images().Note(Address(&s.moved), 64u));
    live.now = {Events::Shared().Serial(), Events::Images().Serial()};
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::Check, "images: a changed image span");
    Expect(check == Plans::Check::Images, "images: a changed span fails the image check");
    learn.imageSpans.clear();
    owner.reset();
    out = {};
    ExpectMiss(Plans::Replay(*s.plan, live, out, check), Plans::Miss::Check, "images: an expired owner");
    Expect(check == Plans::Check::Owners, "images: an expired owner fails the owner check");
}

void testOrder() {
    struct Job {
        int id = 0;
        std::atomic<bool> done{false};
    };
    struct Lane {
        std::mutex pendingMutex;
        std::deque<std::shared_ptr<Job>> pending;
    } lane;
    std::mutex commit;
    std::vector<int> output;
    const auto pending = [](void* raw) {
        auto& self = *static_cast<Lane*>(raw);
        std::lock_guard lock(self.pendingMutex);
        return !self.pending.empty();
    };
    {
        std::unique_lock held(commit);
        bool pushed = true;
        std::thread([&] { pushed = Plans::PushInOrder(commit, +pending, &lane, [&] { lane.pending.push_back(std::make_shared<Job>()); }, [&] {}); }).join();
        Expect(!pushed && lane.pending.size() == 1u, "order: a busy commit queues the replay behind it");
    }
    Expect(!Plans::PushInOrder(commit, +pending, &lane, [&] {}, [&] {}), "order: pending builds queue the replay");
    lane.pending.clear();
    Expect(Plans::PushInOrder(commit, +pending, &lane, [&] {}, [&] {}), "order: an idle queue pushes directly");
    const auto drain = [&] {
        std::lock_guard lock(commit);
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::lock_guard pendingLock(lane.pendingMutex);
                if (lane.pending.empty() || !lane.pending.front()->done.load(std::memory_order_acquire)) break;
                job = std::move(lane.pending.front());
                lane.pending.pop_front();
            }
            output.push_back(job->id);
        }
    };
    std::atomic<bool> stop{false};
    std::mutex buildMutex;
    std::deque<std::shared_ptr<Job>> builds;
    std::thread builder([&] {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::lock_guard lock(buildMutex);
                if (!builds.empty()) {
                    job = std::move(builds.front());
                    builds.pop_front();
                }
            }
            if (job == nullptr) {
                if (stop.load(std::memory_order_acquire)) return;
                std::this_thread::yield();
                continue;
            }
            for (volatile int spin = 0; spin < (job->id % 7) * 200; ++spin) {
            }
            job->done.store(true, std::memory_order_release);
        }
    });
    std::thread committer([&] {
        while (!stop.load(std::memory_order_acquire)) {
            drain();
            std::this_thread::yield();
        }
    });
    constexpr int Operations = 20000;
    for (int id = 0; id < Operations; ++id) {
        if (id % 3 == 0 || id % 11 == 5) {
            auto job = std::make_shared<Job>();
            job->id = id;
            {
                std::lock_guard lock(lane.pendingMutex);
                lane.pending.push_back(job);
            }
            std::lock_guard lock(buildMutex);
            builds.push_back(std::move(job));
            continue;
        }
        static_cast<void>(Plans::PushInOrder(commit, +pending, &lane, [&] {
            auto job = std::make_shared<Job>();
            job->id = id;
            job->done.store(true, std::memory_order_release);
            std::lock_guard lock(lane.pendingMutex);
            lane.pending.push_back(std::move(job));
        }, [&] { output.push_back(id); }));
    }
    for (;;) {
        {
            std::lock_guard lock(buildMutex);
            if (builds.empty()) break;
        }
        std::this_thread::yield();
    }
    for (;;) {
        drain();
        std::lock_guard lock(lane.pendingMutex);
        if (lane.pending.empty()) break;
    }
    stop.store(true, std::memory_order_release);
    builder.join();
    committer.join();
    drain();
    bool ordered = output.size() == static_cast<std::size_t>(Operations);
    for (std::size_t index = 0; ordered && index < output.size(); ++index) ordered = output[index] == static_cast<int>(index);
    Expect(ordered, "order: replayed operations reach the record queue in submission order behind pending builds (" + std::to_string(output.size()) + " pushed)");
}

void testRecycledObjects() {
    Plans::Recycled<std::vector<int>> objects(200);
    std::vector<std::shared_ptr<std::vector<int>>> held;
    for (int index = 0; index < 160; ++index) held.push_back(objects.Take());
    auto places = held;
    std::ranges::sort(places);
    Expect(objects.Kept() == 160u && std::ranges::adjacent_find(places) == places.end(), "objects in use are all different");
    for (int index = 0; index < 60; ++index) held.push_back(objects.Take());
    Expect(objects.Kept() == 200u && held.back().use_count() == 1, "beyond its limit it makes objects it does not keep");
    places.clear();
    held.clear();
    const auto stays = objects.Take();
    stays->assign(3, 7);
    bool apart = true;
    for (int index = 0; index < 10000; ++index) apart = apart && objects.Take() != stays;
    Expect(apart && stays->size() == 3u, "an object that stays in use is not handed out");
    Expect(objects.Kept() <= 64u, "a ring that lies idle shrinks, also around an object in use");

    Plans::Recycled<std::atomic<std::uint64_t>> numbers;
    std::mutex mutex;
    std::deque<std::pair<std::shared_ptr<std::atomic<std::uint64_t>>, std::uint64_t>> queue;
    std::atomic<bool> stop{false};
    std::uint64_t wrong = 0;
    std::thread reader([&] {
        for (;;) {
            std::pair<std::shared_ptr<std::atomic<std::uint64_t>>, std::uint64_t> next;
            {
                std::lock_guard lock(mutex);
                if (queue.empty()) {
                    if (stop.load()) return;
                    continue;
                }
                next = std::move(queue.front());
                queue.pop_front();
            }
            if (next.first->load(std::memory_order_relaxed) != next.second) ++wrong;
        }
    });
    for (std::uint64_t number = 1; number <= 200000u; ++number) {
        auto object = numbers.Take();
        object->store(number, std::memory_order_relaxed);
        std::lock_guard lock(mutex);
        queue.emplace_back(std::move(object), number);
    }
    stop.store(true);
    reader.join();
    Expect(wrong == 0u, "an object changes only when nobody else holds it");
}

void testHeldBatch() {
    Plans::HeldBatch<int> held;
    Expect(held.Empty() && !held.Full(2u), "batch: starts empty");
    held.Hold(std::make_shared<int>(0), true);
    held.Hold(std::make_shared<int>(1), false);
    Expect(!held.Empty() && !held.Full(2u), "batch: a marker does not count as work");
    held.Hold(std::make_shared<int>(2), true);
    Expect(held.Full(2u), "batch: full at its number of draws");
    const auto taken = held.Take();
    Expect(held.Empty() && !held.Full(2u), "batch: empty again after it was taken");
    bool ordered = taken.ordered.size() == 3u;
    for (std::size_t index = 0; ordered && index < taken.ordered.size(); ++index) ordered = *taken.ordered[index] == static_cast<int>(index);
    Expect(ordered, "batch: keeps the order of draws and markers");
    Expect(taken.work.size() == 2u && taken.work[0] == taken.ordered[0] && taken.work[1] == taken.ordered[2], "batch: only draws are work");
    held.Hold(std::make_shared<int>(0), true);
    for (int marker = 0; marker < 15; ++marker) held.Hold(std::make_shared<int>(marker), false);
    Expect(held.Full(2u), "batch: many markers fill it too");
    static_cast<void>(held.Take());
    Expect(!held.HasGroup() && held.SameGroup(false, 42u), "batch: empty batch accepts any pass group");
    held.Hold(std::make_shared<int>(10), true, false, 42u);
    Expect(held.HasGroup() && held.SameGroup(false, 42u) && !held.SameGroup(false, 43u) && !held.SameGroup(true, 42u), "batch: tracks pass and compute epoch group identity");
    static_cast<void>(held.Take());
    Expect(!held.HasGroup(), "batch: taking resets pass group");

    PassUnits::WorkerBumpArena arena(4096u);
    void* p0 = arena.Allocate(1024u, 64u);
    void* p1 = arena.Allocate(1024u, 64u);
    Expect(p0 != nullptr && p1 != nullptr && (reinterpret_cast<std::uintptr_t>(p0) & 63u) == 0u && arena.SlabCount() == 1u, "pass unit arena allocates aligned memory from first slab");
    arena.MarkActiveRetire(5u);
    void* p2 = arena.Allocate(3072u, 64u);
    Expect(p2 != nullptr && arena.SlabCount() == 2u, "pass unit arena spills to second slab when full");
    arena.RetireThrough(5u);
    void* p3 = arena.Allocate(256u, 64u);
    Expect(p3 == p0, "pass unit arena recycles retired slab LIFO for hot cache reuse");
    const std::array<PassUnits::Range, 5> raw{{{0x3000u, 0x4000u, false}, {0x1000u, 0x1800u, false}, {0x1400u, 0x2000u, true}, {0x2000u, 0x2400u, false}, {0x5000u, 0x5000u, false}}};
    const auto merged = PassUnits::BuildRangeUnion(arena, raw);
    Expect(merged.size() == 2u && merged[0].begin == 0x1000u && merged[0].end == 0x2400u && merged[0].write && merged[1].begin == 0x3000u && merged[1].end == 0x4000u && !merged[1].write, "pass unit range union sorts, deduplicates, and merges overlapping and adjacent ranges");

    EpochView::AttentionMap attention;
    Expect(attention.Empty() && !attention.MayOverlap(0x100000u, 0x110000u), "attention map starts empty");
    attention.Mark(0x100000u, 0x130000u);
    Expect(!attention.Empty() && attention.MayOverlap(0x120000u, 0x140000u) && !attention.MayOverlap(0x130000u, 0x140000u) && !attention.MayOverlap(0x200000u, 0x210000u), "attention map tracks 64 KiB block overlaps precisely");
    attention.Clear();
    Expect(attention.Empty() && !attention.MayOverlap(0x100000u, 0x130000u), "attention map clears cleanly");

    EpochView::ImmutableEpochView view;
    view.windowBase = 0x1000000u;
    view.windowEnd = 0x20000000u;
    view.windowDeviceAddr = 0x500000000u;
    view.Reset(1u);
    view.MarkMapped(0x2000000u, 0x2040000u);
    view.MarkGpuWritten(0x2010000u, 0x2020000u);
    Expect(view.AllMapped(0x2000000u, 0x2040000u) && !view.AllMapped(0x2000000u, 0x2050000u), "epoch view tracks mapped 64 KiB blocks");
    Expect(view.AnyGpuWritten(0x2010000u, 0x2020000u) && !view.AnyGpuWritten(0x2020000u, 0x2040000u), "epoch view tracks GPU-written 64 KiB blocks");
    view.Reset(2u);
    Expect(view.epochId == 2u && !view.AllMapped(0x2000000u, 0x2010000u) && !view.AnyGpuWritten(0x2010000u, 0x2020000u), "epoch view resets cleanly for next epoch");
}

void testDifference() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    ResolvedDraw replayed;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), replayed, check), Plans::Miss::None, "verify: the plan replays");
    ResolvedDraw full;
    ExpectMiss(Plans::Replay(*s.plan, s.Live(), full, check), Plans::Miss::None, "verify: the plan replays twice");
    Expect(Plans::Difference(replayed, full).empty(), "verify: equal results show no difference");
    auto slots = full;
    if (!slots.stages.empty()) slots.stages[0].slots.push_back(9u);
    Expect(Plans::Difference(replayed, slots) == "stage 0 slots", "verify: a slot difference is named, got '" + Plans::Difference(replayed, slots) + "'");
    auto words = full;
    if (!words.stages.empty() && !words.stages[0].program.words.bindings.empty()) words.stages[0].program.words.bindings[0].second[1] ^= 1u;
    Expect(Plans::Difference(replayed, words) == "stage 0 binding words", "verify: a word difference is named");
    auto uses = full;
    if (!uses.uses.empty()) uses.uses.back().size += 4u;
    Expect(Plans::Difference(replayed, uses).rfind("buffer use", 0) == 0u, "verify: a use difference is named");
    auto reads = full;
    reads.decodeReads.emplace_back(0x1000u, 4u);
    Expect(Plans::Difference(replayed, reads) == "decode reads", "verify: a decode read difference is named");
    using Reads = std::vector<std::pair<std::uint64_t, std::uint64_t>>;
    Expect(Plans::CoversReads(Reads{{0x2000u, 0x10u}, {0x1000u, 0x20u}, {0x1020u, 0x20u}}, Reads{{0x1000u, 0x40u}, {0x2000u, 0x10u}}), "verify: joined and reordered reads cover the same memory");
    Expect(Plans::CoversReads(Reads{{0x1000u, 0x40u}}, Reads{{0x1010u, 0x10u}, {0x3000u, 0u}}), "verify: a wider read covers a narrow one and an empty read needs nothing");
    Expect(!Plans::CoversReads(Reads{{0x1000u, 0x40u}, {0x1048u, 0x10u}}, Reads{{0x1030u, 0x20u}}), "verify: a read across a gap is not covered");
    Expect(!Plans::CoversReads(Reads{}, Reads{{0x1000u, 4u}}), "verify: no reads cover nothing");
}

std::shared_ptr<Plans::Plan> PlanWithList(std::uint64_t key) {
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = key;
    Plans::PlanStage stage;
    stage.program.readList = std::make_shared<ReadLists::ReadList>();
    plan->stages.push_back(std::move(stage));
    plan->bytes = Plans::EstimateBytes(*plan);
    return plan;
}

void testEviction() {
    Plans::Clear();
    Plans::Store(PlanWithList(1u), 100u);
    Plans::Store(PlanWithList(2u), 100u);
    Expect(Plans::PlanCount() == 2u && Plans::PlanBytes() > 0u, "evict: two plans held");
    const auto kept = HeldPlans(2u, 104u);
    if (kept.size() == 1u) kept[0]->used.store(104u + Plans::SweepFrames);
    EndFrames(100u + Plans::IdleFrames);
    Expect(Plans::PlanCount() == 2u, "evict: plans used in the last frames are kept");
    EndFrames(100u + Plans::IdleFrames + Plans::SweepFrames);
    Expect(HeldPlans(1u, 109u).empty() && HeldPlans(2u, 109u).size() == 1u, "evict: an idle plan is dropped, a used one kept");
    Plans::Clear();
    Expect(Plans::PlanCount() == 0u && Plans::PlanBytes() == 0u, "evict: clear releases every plan and its bytes");
    std::vector<std::shared_ptr<Plans::Plan>> ways;
    for (std::uint64_t frame = 1; frame <= Plans::PlansPerChoice + 1u; ++frame) {
        ways.push_back(PlanWithList(7u));
        Plans::Store(ways.back(), frame);
    }
    auto found = HeldPlans(7u, 10u);
    Expect(found.size() == Plans::PlansPerChoice, "evict: plans of one choice are bounded");
    Expect(std::ranges::none_of(found, [&](const auto& plan) { return plan == ways.front(); }), "evict: the least recently used way is replaced");
    auto same = PlanWithList(7u);
    same->stages[0].program.readList = ways.back()->stages[0].program.readList;
    Plans::Store(same, 11u);
    found = HeldPlans(7u, 11u);
    Expect(found.size() == Plans::PlansPerChoice && std::ranges::any_of(found, [&](const auto& plan) { return plan == same; }) && std::ranges::none_of(found, [&](const auto& plan) { return plan == ways.back(); }), "evict: a plan with the same read lists replaces its way");
    Plans::Clear();
    auto marker = std::make_shared<Plans::Plan>();
    marker->key = 8u;
    marker->refusal = "test refusal";
    marker->until = 20u + Plans::RefusalFrames;
    Plans::Store(marker, 20u);
    Expect(Plans::Lookup(8u, 21u).Refusal() != nullptr && Plans::Lookup(8u, 21u).Count() == 0u, "evict: a refused key is marked unplanned");
    Expect(Plans::Lookup(8u, 20u + Plans::RefusalFrames).held == nullptr, "evict: the refusal expires and the key may learn again");
    Plans::Clear();
    Expect(Plans::PlanCount() == 0u && Plans::PlanBytes() == 0u, "evict: a marker leaves no bytes behind");
}

std::shared_ptr<Plans::Plan> PlanFor(const Scene& s, std::uint32_t samplerWord, std::uint32_t formatWord) {
    auto userData = s.userData;
    userData[2] = samplerWord;
    auto third = std::make_unique<Page>(s.third);
    third->words[7] = formatWord;
    const std::array<ShaderRecompiler::MemoryRegion, 3> memory{Region(s.first), Region(s.second), ShaderRecompiler::MemoryRegion{Address(&s.third), std::as_bytes(std::span(third->words))}};
    const char* refusal = nullptr;
    auto list = ReadLists::Compile(s.list->shape, userData, memory, nullptr, refusal);
    if (list == nullptr) return nullptr;
    list->capture = s.list->capture;
    list->result = s.list->result;
    list->templateShape = s.list->templateShape;
    list->variant = s.list->variant;
    list->words = s.list->words;
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = s.plan->key;
    plan->dispatch = s.plan->dispatch;
    plan->patchCount = s.plan->patchCount;
    plan->stages = s.plan->stages;
    plan->compute = s.plan->compute;
    Plans::LearnPatch(*plan, s.patch);
    plan->stages[0].program.readList = std::move(list);
    plan->bytes = Plans::EstimateBytes(*plan);
    Plans::Choose(*plan);
    return plan;
}

void testChoice() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    Plans::Clear();
    constexpr std::uint32_t Variants = 300;
    std::vector<std::shared_ptr<Plans::Plan>> plans;
    for (std::uint32_t variant = 0; variant < Variants; ++variant) {
        plans.push_back(PlanFor(s, 0x9000u + variant, s.third.words[7]));
        if (plans.back() == nullptr) return Expect(false, "choice: a plan with another sampler did not compile");
        Plans::Store(plans.back(), 5u);
    }
    Expect(Plans::Lookup(Key, 5u).Count() == Variants, "choice: one key holds hundreds of plans");
    Plans::Candidates candidates;
    const auto choose = [&](std::uint32_t samplerWord) {
        s.userData[2] = samplerWord;
        s.Load();
        s.cache.Restart();
        const auto found = Plans::Lookup(Key, 5u);
        Plans::Select(found, s.Live(), candidates);
        std::vector<const Plans::Plan*> chosen;
        for (const auto& candidate : candidates) chosen.push_back(candidate.plan->get());
        return chosen;
    };
    for (const auto variant : {0u, 1u, 37u, 299u}) {
        const auto chosen = choose(0x9000u + variant);
        Expect(chosen.size() == 1u && chosen[0] == plans[variant].get(), "choice: only the plan of variant " + std::to_string(variant) + " is tried");
        ResolvedDraw out;
        auto check = Plans::Check::Count;
        if (chosen.size() == 1u) ExpectMiss(Plans::Replay(*chosen[0], s.Live(), out, check), Plans::Miss::None, "choice: the chosen plan replays");
    }
    Expect(choose(0x1234u).empty(), "choice: words no plan was learned with choose none");
    const auto other = PlanFor(s, 0x9000u, s.third.words[7] ^ 0x100u);
    if (other == nullptr) return Expect(false, "choice: a plan with another format did not compile");
    Plans::Store(other, 6u);
    auto both = choose(0x9000u);
    Expect(both.size() == 2u, "choice: plans that only differ in memory are both tried");
    plans[0]->lastAccess.store(10u);
    other->lastAccess.store(20u);
    both = choose(0x9000u);
    Expect(both.size() == 2u && both[0] == other.get(), "choice: the plan used last is tried first");
    plans[0]->lastAccess.store(30u);
    both = choose(0x9000u);
    Expect(both.size() == 2u && both[0] == plans[0].get(), "choice: the order follows the use");
    s.patch[0].value = 0x1001u;
    Expect(choose(0x9000u).empty(), "choice: the low bits of a target address belong to the choice");
    s.patch[0].value = 0x2000u;
    Expect(choose(0x9000u).size() == 2u, "choice: a moved target chooses the same plans");
    const auto count = Plans::PlanCount();
    Plans::Store(PlanFor(s, 0x9000u + 5u, s.third.words[7]), 7u);
    Expect(Plans::PlanCount() == count, "choice: a plan learned again replaces its twin");
    for (std::uint32_t variant = 0; variant < Plans::PlansPerKey; ++variant) Plans::Store(PlanFor(s, 0x20000u + variant, s.third.words[7]), 8u);
    Expect(Plans::Lookup(Key, 8u).Count() == Plans::PlansPerKey, "choice: the plans of a key are bounded");
    Expect(choose(0x20000u + Plans::PlansPerKey - 1u).size() == 1u && choose(0x9000u + 37u).empty(), "choice: the plans used last stay");
    Plans::Clear();
    Expect(Plans::PlanCount() == 0u && Plans::PlanBytes() == 0u, "choice: clear releases every plan and its bytes");
}

void testMergedUserWords() {
    AgcDriver::Registers shader;
    shader.insert_or_assign(0x10bu, 3u << 1u);
    for (std::uint32_t word = 0; word < 3u; ++word) shader.insert_or_assign(0x10cu + word, 0x70u + word);
    Page guest{};
    shader.insert_or_assign(0x102u, Low(&guest));
    shader.insert_or_assign(0x103u, High(&guest));
    Plans::StageSource local;
    local.address = ProgramAddress;
    local.type = 3u;
    local.resourceRegister = 0x10bu;
    local.userDataBase = 0x10cu;
    auto hull = local;
    hull.hiddenUserWords = 8u;
    hull.mergedPointer = 0x102u;
    Plans::DrawInputs inputs;
    inputs.Begin();
    const auto first = inputs.Of(local, &shader, {}, nullptr, &LookupProgram);
    const auto second = inputs.Of(hull, &shader, {}, nullptr, &LookupProgram);
    Expect(first != second && inputs.Of(hull, &shader, {}, nullptr, &LookupProgram) == second, "merged: the hull half has its own inputs");
    Expect(inputs.At(first).userData == std::vector<std::uint32_t>{0x70u, 0x71u, 0x72u}, "merged: the first half has its user words");
    Expect(inputs.At(second).userData == std::vector<std::uint32_t>{Low(&guest), High(&guest), 0u, 0u, 0u, 0u, 0u, 0u, 0x70u, 0x71u, 0x72u}, "merged: the second half starts with eight words, the pointer first");
    shader.erase(0x102u);
    shader.erase(0x103u);
    inputs.Begin();
    Expect(inputs.At(inputs.Of(hull, &shader, {}, nullptr, &LookupProgram)).userData[0] == 0u, "merged: a missing pointer reads zero");
    hull.mergedPointerRequired = true;
    inputs.Begin();
    Expect(inputs.At(inputs.Of(hull, &shader, {}, nullptr, &LookupProgram)).countRefused, "merged: a missing pointer that is needed refuses the stage");
    auto mesh = hull;
    mesh.mergedPointerRequired = false;
    mesh.readsIndices = true;
    DrawFacts facts;
    facts.indexed = true;
    facts.indexAddress = 0x0000123456789ab0ull;
    facts.indexCount = 7u;
    facts.indexSize = 2u;
    facts.instanceCount = 1u;
    inputs.Begin(&facts);
    const auto& words = inputs.At(inputs.Of(mesh, &shader, {}, nullptr, &LookupProgram)).userData;
    Expect(words.size() == 11u && words[4] == 0x56789ab0u && words[5] == 0x1234u && words[6] == 16u && words[8] == 0x70u, "merged: a mesh stage finds the index buffer of its draw in its user words");
    inputs.Begin();
    Expect(inputs.At(inputs.Of(mesh, &shader, {}, nullptr, &LookupProgram)).countRefused, "merged: a mesh stage without a draw is refused");
}

void testWordsFromPatch() {
    std::vector<PatchWord> patch{{PatchFrom(PatchSource::Context, 0x318u), 0x1000u}};
    for (std::uint32_t word = 0; word < 3u; ++word) patch.push_back({PatchFrom(PatchSource::Shader, 0x8cu + word), 0x70u + word});
    patch.push_back({PatchFrom(PatchSource::Shader, 0x82u), 0x1234u});
    patch.push_back({PatchFrom(PatchSource::Shader, 0x83u), 0x5u});
    Plans::StageSource source;
    source.address = ProgramAddress;
    source.resourceRegister = 0x8bu;
    source.userDataBase = 0x8cu;
    source.hiddenUserWords = 8u;
    source.mergedPointer = 0x82u;
    Plans::LearnUserWords(source, patch, 3u);
    Expect(source.wordsKnown && source.wordsAt == 1u && source.wordCount == 3u && source.pointerAt == 4u, "words: the places of a stage's words are learned");
    Plans::DrawInputs inputs;
    inputs.Begin();
    const auto place = inputs.Of(source, nullptr, patch, nullptr, &LookupProgram);
    Expect(!inputs.At(place).countRefused && inputs.At(place).userData == std::vector<std::uint32_t>{0x1234u, 0x5u, 0u, 0u, 0u, 0u, 0u, 0u, 0x70u, 0x71u, 0x72u}, "words: a stage is read without the registers");
    auto plain = source;
    plain.mergedPointer = 0u;
    Plans::LearnUserWords(plain, patch, 0u);
    Expect(plain.wordsKnown && plain.wordCount == 0u, "words: a stage without user words needs no registers");
    inputs.Begin();
    Expect(inputs.At(inputs.Of(plain, nullptr, patch, nullptr, &LookupProgram)).userData.empty(), "words: it reads none");
    auto gap = patch;
    gap.erase(gap.begin() + 2);
    Plans::LearnUserWords(plain, gap, 3u);
    Expect(!plain.wordsKnown, "words: a word that was never set sends the stage to the registers");
    inputs.Begin();
    Expect(inputs.At(inputs.Of(plain, nullptr, gap, nullptr, &LookupProgram)).countRefused, "words: without registers it is refused then");
    AgcDriver::Registers shader;
    shader.insert_or_assign(0x8bu, 3u << 1u);
    shader.insert_or_assign(0x8cu, 0x70u);
    shader.insert_or_assign(0x8eu, 0x72u);
    inputs.Begin();
    Expect(inputs.At(inputs.Of(plain, &shader, gap, nullptr, &LookupProgram)).userData == std::vector<std::uint32_t>{0x70u, 0u, 0x72u}, "words: with them the missing word reads zero");
    auto lost = patch;
    lost.pop_back();
    Plans::LearnUserWords(source, lost, 3u);
    Expect(!source.wordsKnown, "words: half a pointer sends the stage to the registers");
    lost.pop_back();
    Plans::LearnUserWords(source, lost, 3u);
    inputs.Begin();
    Expect(source.wordsKnown && source.pointerAt == Plans::NoWord && inputs.At(inputs.Of(source, nullptr, lost, nullptr, &LookupProgram)).userData[0] == 0u, "words: a pointer that was never set reads zero");
}

void testInstancePatches() {
    AgcDriver::Graphics::State state;
    DrawFacts facts;
    facts.indexCount = 12u;
    facts.instanceCount = 3u;
    Expect(Plans::InstancePatches(state, facts) == 0u, "patches: a draw without tessellation has none");
    state.stages.tessellation = ShaderRecompiler::TessellationConfiguration{};
    state.stages.tessellation->inputControlPoints = 3u;
    Expect(Plans::InstancePatches(state, facts) == 4u, "patches: an instanced draw compiles with the patches of an instance");
    facts.instanceCount = 1u;
    Expect(Plans::InstancePatches(state, facts) == 0u, "patches: one instance needs none");
    facts.instanceCount = 3u;
    state.stages.tessellation->breakAtInstance = true;
    Expect(Plans::InstancePatches(state, facts) == 0u, "patches: groups that break at an instance need none");
}

ShaderRecompiler::SpirvTarget BufferTarget() {
    static constexpr std::array<std::uint32_t, 6> capabilities{spv::CapabilityShader, spv::CapabilityImageGatherExtended, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess, spv::CapabilityClipDistance};
    static constexpr std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    ShaderRecompiler::SpirvTarget target{};
    target.bdaAbiVersion = ShaderRecompiler::BdaAbi::Version;
    target.supportedCapabilities = capabilities;
    target.supportedExtensions = extensions;
    target.vulkanVersion = 0x00401000u;
    target.spirvVersion = 0x00010300u;
    target.subgroupSize = 32u;
    target.fragmentShaderBarycentricEnabled = false;
    return target;
}

void testComputeCalleeReplacement() {
    alignas(256) static constexpr std::array<std::uint32_t, 64> caller{
        0x7e020280u, 0xbe8e0300u, 0xbe8f0301u, 0xbe8e210eu, 0x34040082u, 0xe0701000u, 0x80010102u, 0xbf810000u};
    Page callee{};
    callee.words[0] = 0x4a020285u;
    callee.words[1] = 0xbe80200eu;
    Page output{};
    const auto address = Address(caller.data());
    AgcDriver::QueueState queue;
    queue.shader = {{0x207, 64u}, {0x208, 1u}, {0x209, 1u}, {0x20c, static_cast<std::uint32_t>(address >> 8u)},
                    {0x20d, static_cast<std::uint32_t>(address >> 40u)}, {0x213, 8u << 1u},
                    {0x240, Low(&callee)}, {0x241, High(&callee)}, {0x242, 0u}, {0x243, 0u},
                    {0x244, Low(&output)}, {0x245, High(&output)}, {0x246, 256u}, {0x247, 0x31016facu}};
    const AgcDriver::DriverDetail::ShaderRegistry registry;
    const AgcDriver::Graphics::Context context{};
    const auto target = BufferTarget();
    TemplateTable templates(1u << 20u);
    const ProgramInputs inputs{queue, registry, context, target, false, &templates, &target, &target};
    const auto build = [&](ProgramSet& programs) {
        std::string reason;
        if (!BuildComputeProgram(inputs, {1u, 1u, 1u, 0x8041u}, programs, reason)) {
            Expect(false, "compute call refused before dispatch: " + reason);
            return false;
        }
        if (programs.stages.size() != 1u || !programs.stages.front().result) {
            Expect(false, "compute call produced no program");
            return false;
        }
        Expect(std::ranges::any_of(programs.decodeReads, [&](const auto& read) {
            return read.first == Address(&callee) && read.second == 8u;
        }), "compute call omitted the callee from its decode reads");
        return true;
    };
    ProgramSet first, second;
    if (!build(first)) return;
    callee.words[0] = 0x4a020281u;
    if (!build(second)) return;
    Expect(!(first.stages.front().result->spirv.ContentHash() == second.stages.front().result->spirv.ContentHash()),
           "compute call reused the old module after the callee changed at the same address");
}

struct CaptureMemory {
    Page root;
    Page middle;
    Page leaf;
    Page input;
    Page output;
    Page spare;
};

bool HostRead(void*, std::uint64_t address, std::uint32_t* value) {
    std::memcpy(value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), sizeof(*value));
    return true;
}

void testEquivalenceWithBuilders() {
    const std::vector<std::uint32_t> code{0xf4040200u, 0xfa000000u, 0xbf8cc07fu, 0xf4040284u, 0xfa000008u, 0xbf8cc07fu, 0xf4080305u, 0xfa000010u, 0xbf8cc07fu, 0x34020082u, 0xe0301000u, 0x80030201u, 0xbf8c3f70u, 0xe0701000u, 0x80010201u, 0xbf810000u};
    auto both = std::make_unique<std::array<CaptureMemory, 2>>();
    auto* memory = &(*both)[0];
    auto* moved = &(*both)[1];
    std::array<std::uint32_t, 16> userData{};
    const auto descriptor = [](const Page& page, std::uint32_t bytes) { return std::array<std::uint32_t, 4>{Low(&page), High(&page), bytes, 0x31016facu}; };
    const auto place = [&](CaptureMemory& at, const Page& inputPage) {
        userData[0] = Low(&at.root);
        userData[1] = High(&at.root);
        at.root.words[0] = Low(&at.middle);
        at.root.words[1] = High(&at.middle);
        at.middle.words[2] = Low(&at.leaf);
        at.middle.words[3] = High(&at.leaf);
        const auto input = descriptor(inputPage, 128u);
        std::copy(input.begin(), input.end(), at.leaf.words.begin() + 4);
        std::copy(input.begin(), input.end(), at.root.words.begin() + 8);
        std::copy(input.begin(), input.end(), userData.begin() + 8);
        const auto output = descriptor(at.output, 128u);
        std::copy(output.begin(), output.end(), userData.begin() + 4);
    };
    place(*memory, memory->input);
    std::array<ShaderRecompiler::MemoryRegion, 1> regions{{{Address(code.data()), std::as_bytes(std::span(code))}}};
    ShaderRecompiler::RecompileRequest request{};
    request.shader = {ShaderRecompiler::ShaderStage::Compute, Address(code.data()), code, 0, {}};
    request.context.waveSize = 64;
    request.context.userDataBaseRegister = 0;
    request.context.userData = userData;
    request.context.compute = ShaderRecompiler::ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    request.context.memory = regions;
    request.target = BufferTarget();
    request.layout.pushConstantSizeBytes = 128;
    request.useCache = false;
    const auto capture = [&] {
        ShaderRecompiler::SrtRuntime runtime{};
        runtime.userData = userData;
        runtime.readMemory = &HostRead;
        return ShaderRecompiler::CaptureResources(request, runtime);
    };
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> learned;
    try {
        learned = capture();
    } catch (const std::exception& error) {
        Expect(false, std::string("builders: capture threw: ") + error.what());
        return;
    }
    const char* refusal = nullptr;
    const auto shape = ReadLists::ShapeFor(learned->plan, static_cast<std::uint32_t>(learned->snapshot.userData.size()), refusal);
    Expect(shape != nullptr, std::string("builders: shape refused: ") + (refusal != nullptr ? refusal : "?"));
    if (shape == nullptr) return;
    const std::array<ShaderRecompiler::MemoryRegion, 3> pages{Region(memory->root), Region(memory->middle), Region(memory->leaf)};
    auto list = ReadLists::Compile(shape, learned->snapshot.userData, pages, &learned->snapshot, refusal);
    Expect(list != nullptr, std::string("builders: compile refused: ") + (refusal != nullptr ? refusal : "?"));
    if (list == nullptr) return;
    const auto result = std::make_shared<ShaderRecompiler::RecompileResult>();
    auto templateShape = std::make_shared<ShaderRecompiler::ResultTemplate>();
    templateShape->result = result;
    templateShape->refillable = true;
    list->capture = learned;
    list->result = result;
    list->templateShape = templateShape;
    list->variant = std::make_shared<ShaderRecompiler::CompiledVariant>();
    ShaderRecompiler::RefillTemplate(*templateShape, learned->snapshot, list->words);
    auto scene = std::make_unique<Scene>();
    auto& s = *scene;
    s.operation.kind = OpKind::Dispatch;
    s.operation.dispatch = {4u, 1u, 1u, 0u, false, 0u};
    s.operation.structure.key = Key;
    s.patch = {{PatchFrom(PatchSource::Shader, 0x240u), userData[0]}};
    s.operation.structure.patchCount = 1u;
    s.shader.insert_or_assign(0x213u, 16u << 1u);
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = Key;
    plan->dispatch = true;
    plan->patchCount = 1u;
    plan->compute = request.context.compute;
    plan->compute->partialThreads = {};
    Plans::PlanStage stage;
    stage.source.snapshot = registered();
    stage.source.address = ProgramAddress;
    stage.source.resourceRegister = 0x213u;
    stage.source.userDataBase = 0x240u;
    stage.source.compute = true;
    stage.program.stage = ShaderRecompiler::ShaderStage::Compute;
    stage.program.codeAddress = ProgramAddress;
    stage.program.readList = list;
    stage.learn.plannable = true;
    plan->stages.push_back(std::move(stage));
    const auto compare = [&](const char* step) {
        for (std::uint32_t word = 0; word < userData.size(); ++word) s.shader.insert_or_assign(0x240u + word, userData[word]);
        s.patch[0].value = userData[0];
        ResolvedDraw replayed;
        auto check = Plans::Check::Count;
        const auto miss = Plans::Replay(*plan, s.Live(), replayed, check);
        ExpectMiss(miss, Plans::Miss::None, std::string("builders, ") + step);
        if (miss != Plans::Miss::None || replayed.stages.empty()) return;
        std::shared_ptr<const ShaderRecompiler::ResourceCapture> full;
        try {
            full = capture();
        } catch (const std::exception& error) {
            Expect(false, std::string("builders: the full capture threw: ") + error.what());
            return;
        }
        ResolvedDraw built{s.operation, {}, {}, true};
        StageProgram program;
        program.stage = ShaderRecompiler::ShaderStage::Compute;
        program.codeAddress = ProgramAddress;
        program.readList = list;
        program.capture = full;
        program.result = result;
        program.variant = list->variant;
        program.shape = templateShape;
        ShaderRecompiler::RefillTemplate(*templateShape, full->snapshot, program.words);
        ReadLists::RunState state;
        ReadLists::GuestPageCache cache;
        Expect(ReadLists::Run(*list, userData, ReadLists::GuestReader(&cache), state) == ReadLists::Outcome::Hit, std::string("builders, ") + step + ": the builders' read list hits");
        ReadLists::AppendReads(*list, state, built.decodeReads);
        for (const auto& [address, size] : built.decodeReads) {
            if (address != 0u && size != 0u) built.uses.push_back({address, size, false});
        }
        std::vector<KnownBufferMemo> known;
        BufferUses(program.variant, full->plan, full->snapshot, built.uses, &known);
        built.stages.push_back({std::move(program), {}, {}, {}, {}, std::move(known)});
        built.imageBegin = built.uses.size();
        const auto difference = Plans::Difference(replayed, built);
        Expect(difference.empty(), std::string("builders, ") + step + ": the replay differs from the full capture in " + difference);
    };
    compare("learning memory");
    *moved = *memory;
    place(*moved, memory->spare);
    compare("every table and the input moved");
}

class TargetBlocks {
public:
    static constexpr std::size_t Bytes = std::size_t{1} << 16u;
    static constexpr std::size_t Count = 8;

    TargetBlocks() : base(static_cast<std::byte*>(::operator new(Bytes * Count, std::align_val_t{Bytes}))) { std::memset(base, 0, Bytes * Count); }
    ~TargetBlocks() { ::operator delete(base, std::align_val_t{Bytes}); }
    TargetBlocks(const TargetBlocks&) = delete;
    TargetBlocks& operator=(const TargetBlocks&) = delete;

    std::uint64_t At(std::size_t block) const { return Address(base + block * Bytes); }

private:
    std::byte* base;
};

struct Targets {
    std::uint64_t colour = 0;
    std::uint64_t depth = 0;
    std::uint64_t stencil = 0;
    std::uint64_t htile = 0;
    std::uint32_t clearLow = 0x3f000000u;
    std::uint32_t clearHigh = 0x11u;
    std::uint32_t baseVertex = 0x20u;
};

AgcDriver::QueueState TargetQueue(const Targets& at) {
    AgcDriver::QueueState queue;
    queue.userConfig[0x242] = 4;
    queue.userConfig[0x24a] = at.baseVertex;
    queue.context = {
        {0x2d5, 0x2000}, {0x1b6, 0}, {0x1b8, 0}, {0x207, 0}, {0x203, 0x800}, {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa}, {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240}, {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010}, {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4},
        {0x31c, 0x28028}, {0x31b, 0}, {0x31d, 0}, {0x3b0, (63u << 14u) | 3u}, {0x3b8, 0x9000000}, {0x1e0, 0}, {0xc, 0}, {0xd, 0x40040},
        {0x81, 0x80000000}, {0x82, 0x40040}, {0x90, 0x80000000}, {0x91, 0x40040}, {0x94, 0x80000000}, {0x95, 0x40040}, {0x3, 0}, {0xb4, 0},
        {0x000, 0}, {0x002, 0}, {0x007, (1u << 16u) | 3u}, {0x00a, 7}, {0x00b, 0}, {0x010, 0x22900983}, {0x011, 0x20000181},
        {0x200, 0x00700716}, {0x10b, 0x00050050}, {0x10c, 0x01ffff01}, {0x10d, 0x01ffff01},
    };
    queue.context[0xb5] = std::bit_cast<std::uint32_t>(1.0f);
    queue.context[0x10f] = std::bit_cast<std::uint32_t>(32.0f);
    queue.context[0x110] = std::bit_cast<std::uint32_t>(32.0f);
    queue.context[0x111] = std::bit_cast<std::uint32_t>(-2.0f);
    queue.context[0x112] = std::bit_cast<std::uint32_t>(2.0f);
    queue.context[0x113] = std::bit_cast<std::uint32_t>(1.0f);
    queue.context[0x114] = 0;
    const auto base = [&](std::uint32_t low, std::uint32_t high, std::uint64_t address) {
        queue.context[low] = static_cast<std::uint32_t>(address >> 8u);
        queue.context[high] = static_cast<std::uint32_t>(address >> 40u);
    };
    base(0x318, 0x390, at.colour);
    base(0x012, 0x01a, at.depth);
    base(0x014, 0x01c, at.depth);
    base(0x013, 0x01b, at.stencil);
    base(0x015, 0x01d, at.stencil);
    base(0x005, 0x01e, at.htile);
    queue.context[0x323] = at.clearLow;
    queue.context[0x324] = at.clearHigh;
    queue.context[0x332] = at.clearHigh + 1u;
    queue.shader[0x008] = 0x100;
    queue.shader[0x009] = 0;
    return queue;
}

std::uint64_t StructuralKey(const AgcDriver::QueueState& queue, std::vector<PatchWord>& patch) {
    auto keys = std::make_unique<StructKeys>();
    Operation operation;
    operation.kind = OpKind::Draw;
    keys->Draw(operation, {}, queue);
    const auto words = keys->Patch(operation);
    patch.assign(words.begin(), words.end());
    return operation.structure.key;
}

std::optional<AgcDriver::Graphics::State> Decoded(const AgcDriver::QueueState& queue) {
    try {
        return AgcDriver::Graphics::DecodeState(queue);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool LearnTargets(Scene& s, const Targets& at) {
    const auto queue = TargetQueue(at);
    std::optional<AgcDriver::Graphics::State> state;
    try {
        state = AgcDriver::Graphics::DecodeState(queue);
    } catch (const std::exception& error) {
        Expect(false, std::string("targets: the learning registers do not decode: ") + error.what());
        return false;
    }
    s.operation.kind = OpKind::Draw;
    s.operation.structure.key = StructuralKey(queue, s.patch);
    s.operation.structure.patchCount = static_cast<std::uint32_t>(s.patch.size());
    auto& plan = *s.plan;
    plan.key = s.operation.structure.key;
    plan.dispatch = false;
    plan.compute.reset();
    plan.patchCount = static_cast<std::uint32_t>(s.patch.size());
    Plans::LearnPatch(plan, s.patch);
    plan.targetUses.clear();
    TargetUses(*state, plan.targetUses);
    plan.state = std::make_shared<const AgcDriver::Graphics::State>(std::move(*state));
    plan.overlaps.clear();
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    const auto miss = Plans::Replay(plan, s.Live(), out, check);
    if (miss != Plans::Miss::None && miss != Plans::Miss::TargetOverlap) {
        Expect(false, std::string("targets: the learning draw does not replay: ") + MissName(miss));
        return false;
    }
    Plans::OverlapPattern(out, plan.overlaps);
    return true;
}

Plans::Miss ReplayAt(Scene& s, const Targets& at, ResolvedDraw& out, Plans::Check& check, bool* moved = nullptr) {
    const auto key = StructuralKey(TargetQueue(at), s.patch);
    Expect(key == s.plan->key, "targets: moved targets keep the structural key");
    out = {};
    return Plans::Replay(*s.plan, s.Live(), out, check, moved);
}

std::string StateDifference(const AgcDriver::Graphics::State& replayed, const AgcDriver::Graphics::State& built) {
    if (replayed.colors.size() != built.colors.size()) return "colour count";
    for (std::size_t index = 0; index < built.colors.size(); ++index) {
        if (!(replayed.colors[index] == built.colors[index])) return "colour " + std::to_string(index);
    }
    if (replayed.hasColorTarget != built.hasColorTarget || !(replayed.color == built.color)) return "first colour";
    if (replayed.depth.has_value() != built.depth.has_value() || (built.depth && !(*replayed.depth == *built.depth))) return "depth";
    if (replayed.renderExtent.width != built.renderExtent.width || replayed.renderExtent.height != built.renderExtent.height || replayed.samples != built.samples) return "render extent";
    return {};
}

void testMovedTargets() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    const Targets learned{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    if (!LearnTargets(s, learned)) return;
    const auto& plan = *s.plan;
    Expect(plan.state->colors.size() == 1u && plan.state->depth.has_value() && plan.state->depth->stencilAddress != 0u && plan.state->depth->htileAddress != 0u, "targets: the learning registers decode a colour target and a depth target with stencil and HTILE");
    Expect(plan.overlaps.empty(), "targets: the learned targets overlap nothing");
    Expect(plan.compared.empty() && plan.clears.size() == 3u && plan.addresses.size() >= 12u, "targets: the base vertex is not compared, clear words are listed and every target base word is an address word");
    for (const auto& address : plan.addresses) Expect(Plans::IsTargetAddress(s.patch[address.position].Index()), "targets: only target base registers are address words");
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    bool moved = true;
    ExpectMiss(ReplayAt(s, learned, out, check, &moved), Plans::Miss::None, "targets: the learning registers replay");
    Expect(!moved && out.state == plan.state && out.targetEnd - out.targetBegin == plan.targetUses.size(), "targets: unmoved targets share the learned state and uses");
    const auto compare = [&](const Targets& at, const std::string& step) {
        ResolvedDraw replayed;
        bool targetsMoved = false;
        const auto miss = ReplayAt(s, at, replayed, check, &targetsMoved);
        ExpectMiss(miss, Plans::Miss::None, "targets, " + step);
        if (miss != Plans::Miss::None) return;
        Expect(targetsMoved && replayed.state != plan.state, "targets, " + step + ": the hit reports moved targets and has its own state");
        const auto built = Decoded(TargetQueue(at));
        Expect(built.has_value(), "targets, " + step + ": the builders decode the moved registers");
        if (!built.has_value() || replayed.state == nullptr) return;
        const auto state = StateDifference(*replayed.state, *built);
        Expect(state.empty(), "targets, " + step + ": the rebuilt state differs from the builders' in " + state);
        std::vector<GuestUse> targets;
        TargetUses(*built, targets);
        const std::vector<GuestUse> rebuilt(replayed.uses.begin() + static_cast<std::ptrdiff_t>(replayed.targetBegin), replayed.uses.begin() + static_cast<std::ptrdiff_t>(replayed.targetEnd));
        Expect(rebuilt == targets, "targets, " + step + ": the rebuilt target uses equal the builders'");
        auto full = replayed;
        full.uses.erase(full.uses.begin() + static_cast<std::ptrdiff_t>(full.targetBegin), full.uses.begin() + static_cast<std::ptrdiff_t>(full.targetEnd));
        full.uses.insert(full.uses.begin() + static_cast<std::ptrdiff_t>(full.targetBegin), targets.begin(), targets.end());
        full.imageBegin = full.imageBegin - (replayed.targetEnd - replayed.targetBegin) + targets.size();
        full.targetEnd = full.targetBegin + targets.size();
        full.state = std::make_shared<const AgcDriver::Graphics::State>(*built);
        full.layout = plan.layout;
        const auto difference = Plans::Difference(replayed, full);
        Expect(difference.empty(), "targets, " + step + ": the replay differs from the builders in " + difference);
        Expect(replayed.layout.split == plan.layout.split && replayed.layout.keys == plan.layout.keys, "targets, " + step + ": the binding layout is the learned one");
    };
    compare({blocks.At(4), learned.depth, learned.stencil, learned.htile}, "colour moved");
    compare({learned.colour, blocks.At(5), blocks.At(6), learned.htile}, "depth and stencil moved");
    compare({blocks.At(7), blocks.At(4), blocks.At(5), blocks.At(6)}, "every target moved");
    compare({learned.colour, learned.depth, learned.stencil, blocks.At(7)}, "HTILE moved");
    compare({blocks.At(4), learned.depth, learned.stencil, learned.htile, 0x80402010u, 0x77u}, "colour moved with another clear colour");
    std::shared_ptr<const AgcDriver::Graphics::State> cleared;
    for (const std::uint32_t clear : {0x3f800000u, 0x3f800000u, 0x3e000000u}) {
        auto recoloured = learned;
        recoloured.clearLow = clear;
        recoloured.clearHigh = clear + 1u;
        out = {};
        ExpectMiss(ReplayAt(s, recoloured, out, check, &moved), Plans::Miss::None, "targets: another clear colour replays");
        const auto built = Decoded(TargetQueue(recoloured));
        Expect(!moved && built.has_value() && out.state != nullptr && out.state != plan.state, "targets: another clear colour has its own state and does not count as moved");
        if (!built.has_value() || out.state == nullptr) return;
        Expect(out.state->colors[0].clearWords == std::array<std::uint32_t, 2>{clear, clear + 1u}, "targets: the replayed state holds the new clear colour");
        const auto state = StateDifference(*out.state, *built);
        Expect(state.empty(), "targets: the recoloured state differs from the builders' in " + state);
        Expect(out.targetEnd - out.targetBegin == plan.targetUses.size(), "targets: another clear colour keeps the learned target uses");
        if (cleared != nullptr) Expect((cleared == out.state) == (cleared->colors[0].clearWords[0] == clear), "targets: draws with one clear colour share a state");
        cleared = out.state;
    }
    Expect(plan.state->colors[0].clearWords[0] == learned.clearLow, "targets: the learned state keeps its clear colour");
    auto keyed = learned;
    keyed.colour += 0x100u;
    ExpectMiss(ReplayAt(s, keyed, out, check), Plans::Miss::Check, "targets: a colour base off its 64 KiB block");
    Expect(check == Plans::Check::TargetBits, "targets: the colour base's low bits fail the target bits check");
    keyed = learned;
    keyed.depth += 0x1000u;
    ExpectMiss(ReplayAt(s, keyed, out, check), Plans::Miss::Check, "targets: a depth base off its 64 KiB block");
    Expect(check == Plans::Check::TargetBits, "targets: the depth base's low bits fail the target bits check");
    s.patch.clear();
    auto junk = TargetQueue(learned);
    junk.context[0x390] |= 0x100u;
    Expect(!Decoded(junk).has_value(), "targets: the builders refuse unused high bits of a colour base");
    if (StructuralKey(junk, s.patch) == plan.key) {
        out = {};
        ExpectMiss(Plans::Replay(plan, s.Live(), out, check), Plans::Miss::Check, "targets: unused high bits of a colour base");
        Expect(check == Plans::Check::TargetBits, "targets: unused high bits fail the target bits check");
    }
    auto shifted = learned;
    shifted.baseVertex = 0x21u;
    ExpectMiss(ReplayAt(s, shifted, out, check, &moved), Plans::Miss::None, "targets: another base vertex replays");
    Expect(!moved && out.state == plan.state, "targets: another base vertex shares the learned state");
    std::vector<PatchWord> ignored;
    for (const auto& [offset, value, what] : {std::tuple{0x31cu, 0x28024u, "format"}, std::tuple{0x3b0u, (31u << 14u) | 3u, "pitch"}, std::tuple{0x31bu, 0u | (1u << 13u), "slice"}}) {
        auto changed = TargetQueue(learned);
        changed.context[offset] = value;
        Expect(StructuralKey(changed, ignored) != plan.key, std::string("targets: a changed ") + what + " changes the structural key, so the plan is not looked up");
    }
    const Targets unmapped{0xffffff0000ull, learned.depth, learned.stencil, learned.htile};
    ExpectMiss(ReplayAt(s, unmapped, out, check), Plans::Miss::Check, "targets: a colour target moved to unmapped memory");
    Expect(check == Plans::Check::TargetMemory && !Decoded(TargetQueue(unmapped)).has_value(), "targets: unmapped memory fails the target memory check, as the builders refuse it");
}

void testTargetOverlaps() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    auto& learn = s.plan->stages[0].learn;
    learn.imageUses = {{{blocks.At(5), 4096u}, false}};
    const Targets learned{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    if (!LearnTargets(s, learned)) return;
    ResolvedDraw out;
    auto check = Plans::Check::Count;
    ExpectMiss(ReplayAt(s, {blocks.At(5), learned.depth, learned.stencil, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: a colour target moved onto a sampled image");
    ExpectMiss(ReplayAt(s, {blocks.At(6), learned.depth, learned.stencil, learned.htile}, out, check), Plans::Miss::None, "overlap: a colour target moved next to the sampled image");
    ExpectMiss(ReplayAt(s, {learned.colour, blocks.At(5), learned.stencil, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: a depth target moved onto a sampled image");
    ExpectMiss(ReplayAt(s, {learned.colour, learned.depth, learned.stencil, learned.colour}, out, check), Plans::Miss::TargetOverlap, "overlap: HTILE moved onto the colour target");
    ExpectMiss(ReplayAt(s, {learned.colour, learned.depth, learned.depth, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: stencil moved onto the depth plane");
    const Targets sampled{blocks.At(5), learned.depth, learned.stencil, learned.htile};
    if (!LearnTargets(s, sampled)) return;
    Expect(!s.plan->overlaps.empty(), "overlap: a colour target on a sampled image learns its overlap");
    ExpectMiss(ReplayAt(s, sampled, out, check), Plans::Miss::None, "overlap: the learned overlap replays");
    ExpectMiss(ReplayAt(s, {blocks.At(6), learned.depth, learned.stencil, learned.htile}, out, check), Plans::Miss::TargetOverlap, "overlap: a target moved off the sampled image it overlapped");
    std::vector<std::uint32_t> pattern;
    Plans::OverlapPattern(out, pattern);
    Expect(pattern.empty(), "overlap: the moved draw has no overlap");
}

std::uint64_t IndirectKey(const AgcDriver::QueueState& queue, std::span<const std::uint32_t> packet, std::vector<PatchWord>& patch) {
    auto keys = std::make_unique<StructKeys>();
    Operation operation;
    operation.kind = OpKind::DrawIndirect;
    keys->Draw(operation, packet, queue);
    const auto words = keys->Patch(operation);
    patch.assign(words.begin(), words.end());
    return operation.structure.key;
}

std::optional<DrawFacts> IndirectFacts(const AgcDriver::QueueState& queue, std::span<const std::uint32_t> packet) {
    try {
        const auto draw = AgcDriver::Pm4::ResolveDraw(packet, queue);
        DrawFacts facts{draw.indexAddress, draw.indexCount, draw.indexSize, draw.instanceCount, draw.flags, draw.firstVertex, draw.firstInstance, draw.indexed, draw.indirect.has_value()};
        if (draw.indirect) {
            facts.indirectAddress = draw.indirect->arguments;
            facts.indirectBytes = draw.indirect->RangeBytes();
            if (draw.indirect->countIndirect) facts.countAddress = draw.indirect->countAddress;
        }
        return facts;
    } catch (const std::exception& error) {
        Expect(false, std::string("indirect: the draw packet does not resolve: ") + error.what());
        return std::nullopt;
    }
}

void testIndirectDraws() {
    Operation gated;
    gated.kind = OpKind::DrawIndirect;
    gated.draw.indirect = true;
    gated.structure.key = Key;
    gated.structure.patchCount = 3u;
    Expect(Plans::IsIndirectDraw(gated), "indirect: an indirect draw kind is an indirect draw");
    ExpectMiss(Plans::Gate(gated, 3u, false), Plans::Miss::GpuWritten, "indirect: with indirect plans off an indirect draw is refused as GPU-written");
    ExpectMiss(Plans::Gate(gated, 3u, true), Plans::Miss::None, "indirect: with indirect plans on an indirect draw passes the gate");
    ExpectMiss(Plans::Gate(gated, 3u), Plans::Miss::None, "indirect: indirect plans are on by default");
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    const Targets at{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    auto arguments = std::make_unique<std::array<Page, 2>>();
    auto queue = TargetQueue(at);
    queue.drawIndirectBase = Address(&(*arguments)[0]);
    const std::array<std::uint32_t, 5> learnedPacket{0xc0032400u, 0x40u, 0u, 0u, 2u};
    const auto state = Decoded(queue);
    const auto facts = IndirectFacts(queue, learnedPacket);
    Expect(state.has_value(), "indirect: the learning registers decode");
    if (!state.has_value() || !facts.has_value()) return;
    Expect(facts->indirect && facts->indirectAddress == queue.drawIndirectBase + 0x40u && facts->indirectBytes == 16u && facts->countAddress == 0u, "indirect: the draw's argument range is its base plus the packet offset, one 16-byte record");
    s.operation.kind = OpKind::DrawIndirect;
    s.operation.draw = *facts;
    s.operation.structure.key = IndirectKey(queue, learnedPacket, s.patch);
    s.operation.structure.patchCount = static_cast<std::uint32_t>(s.patch.size());
    ExpectMiss(Plans::Gate(s.operation, s.patch.size()), Plans::Miss::None, "indirect: the decoded indirect draw passes the gate");
    auto& plan = *s.plan;
    plan.key = s.operation.structure.key;
    plan.dispatch = false;
    plan.compute.reset();
    plan.patchCount = static_cast<std::uint32_t>(s.patch.size());
    Plans::LearnPatch(plan, s.patch);
    plan.targetUses.clear();
    TargetUses(*state, plan.targetUses);
    plan.state = std::make_shared<const AgcDriver::Graphics::State>(*state);
    plan.overlaps.clear();
    ResolvedDraw learned;
    auto check = Plans::Check::Count;
    ExpectMiss(Plans::Replay(plan, s.Live(), learned, check), Plans::Miss::None, "indirect: the learning draw replays");
    Plans::OverlapPattern(learned, plan.overlaps);
    const auto learnedArguments = facts->indirectAddress;
    Expect(!learned.uses.empty() && learned.uses[0] == GuestUse{learnedArguments, 16u, false} && learned.complete, "indirect: the argument range is the draw's first use");
    for (const auto& [position, word] : plan.compared) Expect(word.Source() != PatchSource::Packet && word.Source() != PatchSource::Scalar, "indirect: no argument offset or base word is compared");
    const std::array<std::uint32_t, 5> movedPacket{0xc0032400u, 0x180u, 0u, 0u, 2u};
    queue.drawIndirectBase = Address(&(*arguments)[1]);
    const auto learnedPatch = s.patch;
    Expect(IndirectKey(queue, movedPacket, s.patch) == plan.key, "indirect: a moved argument base and offset keep the structural key");
    Expect(s.patch != learnedPatch, "indirect: the moved argument base and offset are patch words");
    const auto movedFacts = IndirectFacts(queue, movedPacket);
    if (!movedFacts.has_value()) return;
    s.operation.draw = *movedFacts;
    ResolvedDraw replayed;
    ExpectMiss(Plans::Replay(plan, s.Live(), replayed, check), Plans::Miss::None, "indirect: the plan replays with a moved argument address");
    const auto movedArguments = movedFacts->indirectAddress;
    Expect(Uses(replayed, movedArguments, 16u) && !Uses(replayed, learnedArguments, 16u), "indirect: the replay reads the moved argument range");
    ResolvedDraw full{s.operation, {}, {}, true};
    full.uses.push_back({movedFacts->indirectAddress, movedFacts->indirectBytes, false});
    full.uses.insert(full.uses.end(), learned.uses.begin() + 1, learned.uses.end());
    full.decodeReads = learned.decodeReads;
    full.targetBegin = learned.targetBegin;
    full.targetEnd = learned.targetEnd;
    full.imageBegin = learned.imageBegin;
    full.stages = learned.stages;
    full.state = learned.state;
    full.layout = learned.layout;
    const auto difference = Plans::Difference(replayed, full);
    Expect(difference.empty(), "indirect: the replay differs from the full resolve's argument range and learned remainder in " + difference);
    for (auto& page : *arguments) page.words.fill(0xdeadbeefu);
    ResolvedDraw rewritten;
    ExpectMiss(Plans::Replay(plan, s.Live(), rewritten, check), Plans::Miss::None, "indirect: new argument words replay");
    Expect(Plans::Difference(replayed, rewritten).empty(), "indirect: the resolve does not depend on the argument words");
    const auto rewrittenFacts = IndirectFacts(queue, movedPacket);
    Expect(rewrittenFacts.has_value() && rewrittenFacts->indirectAddress == movedFacts->indirectAddress && rewrittenFacts->indirectBytes == movedFacts->indirectBytes && rewrittenFacts->instanceCount == movedFacts->instanceCount && rewrittenFacts->indexCount == movedFacts->indexCount, "indirect: the decoded draw facts do not read the argument words");

    constexpr std::uint32_t VertexWord = 5u;
    constexpr std::uint32_t InstanceWord = 6u;
    constexpr std::uint32_t UserData = 0x240u;
    auto folded = std::make_shared<ShaderRecompiler::RecompileResult>(*plan.stages.front().program.result);
    folded->vertexOffsetSgpr = static_cast<std::int32_t>(8u + VertexWord);
    folded->instanceOffsetSgpr = static_cast<std::int32_t>(8u + InstanceWord);
    plan.stages.front().program.result = folded;
    s.list->result = folded;
    const auto replayWith = [&](std::uint32_t vertex, std::uint32_t instance) {
        s.userData[VertexWord] = vertex;
        s.userData[InstanceWord] = instance;
        s.Load();
        ResolvedDraw draw;
        ExpectMiss(Plans::Replay(plan, s.Live(), draw, check), Plans::Miss::None, "offsets: new offset words replay");
        return draw;
    };
    const auto indirectDraw = [](std::uint32_t vertexLocation, std::uint32_t instanceLocation) {
        AgcDriver::Pm4::DrawParameters draw{0, 3, 4, 0, 0, true};
        draw.indirect.emplace();
        draw.indirect->recordBytes = 20u;
        draw.indirect->count = 1u;
        draw.indirect->baseVertexLocation = vertexLocation;
        draw.indirect->startInstanceLocation = instanceLocation;
        draw.indirect->drawIndexLocation = 0x280u;
        return draw;
    };
    using Rule = AgcDriver::Pm4::DrawParameters::IndirectDraw::Rule;
    for (const auto& [vertex, instance] : {std::pair{4u, 1u}, std::pair{260u, 7u}}) {
        const auto draw = replayWith(vertex, instance);
        AgcDriver::Pm4::DrawParameters direct{0, 3, 4, 1, 0, true};
        direct.firstVertex = 10u;
        Expect(ApplyDrawOffsets(draw, direct) == nullptr, "offsets: valid draw accepted");
        Expect(direct.firstVertex == 10u + vertex && direct.firstInstance == instance, "offsets: a replayed direct draw takes its own user words, not the learning draw's");
        auto unnamed = indirectDraw(0x280u, 0x280u);
        Expect(ApplyDrawOffsets(draw, unnamed) == nullptr, "offsets: valid draw accepted");
        Expect(unnamed.indirect->vertexRule == Rule::Constant && unnamed.indirect->vertexConstant == vertex && unnamed.indirect->instanceRule == Rule::Constant && unnamed.indirect->instanceConstant == instance, "offsets: an indirect draw that names no registers draws with its user words");
        auto named = indirectDraw(UserData + VertexWord, UserData + InstanceWord);
        Expect(ApplyDrawOffsets(draw, named) == nullptr, "offsets: valid draw accepted");
        Expect(named.indirect->vertexRule == Rule::InPlace && named.indirect->instanceRule == Rule::InPlace, "offsets: an indirect draw that names the folded registers draws with each record's values");
        auto crossed = indirectDraw(UserData + InstanceWord, 0x280u);
        Expect(ApplyDrawOffsets(draw, crossed) != nullptr, "offsets: crossed register refused");
        Expect(crossed.indirect->vertexRule == Rule::Constant && crossed.indirect->vertexConstant == vertex, "offsets: a base vertex written to another register does not replace the folded one");
    }
    auto unfolded = std::make_shared<ShaderRecompiler::RecompileResult>(*folded);
    unfolded->vertexOffsetSgpr = -1;
    unfolded->instanceOffsetSgpr = -1;
    plan.stages.front().program.result = unfolded;
    s.list->result = unfolded;
    const auto plain = replayWith(33u, 2u);
    AgcDriver::Pm4::DrawParameters direct{0, 3, 4, 1, 0, true};
    direct.firstVertex = 10u;
    Expect(ApplyDrawOffsets(plain, direct) == nullptr, "offsets: valid draw accepted");
    Expect(direct.firstVertex == 10u && direct.firstInstance == 0u, "offsets: a program that adds its user words itself gets no second offset from the draw");
    auto named = indirectDraw(UserData + VertexWord, UserData + InstanceWord);
    Expect(ApplyDrawOffsets(plain, named) == nullptr, "offsets: valid draw accepted");
    Expect(named.indirect->vertexRule == Rule::Constant && named.indirect->vertexConstant == 0u && named.indirect->instanceRule == Rule::Constant && named.indirect->instanceConstant == 0u, "offsets: an indirect draw of such a program adds no offset either");

    const auto refused = [&](ShaderRecompiler::RecompileResult result, const AgcDriver::Pm4::DrawParameters& draw, bool firstInstance = true) {
        auto program = plain;
        program.stages.front().program.result = std::make_shared<ShaderRecompiler::RecompileResult>(std::move(result));
        auto parameters = draw;
        return ApplyDrawOffsets(program, parameters) != nullptr || (!firstInstance && NeedsIndirectFirstInstance(parameters));
    };
    const auto bothNamed = indirectDraw(UserData + VertexWord, UserData + InstanceWord);
    const auto noneNamed = indirectDraw(0x280u, 0x280u);
    Expect(!refused(*folded, bothNamed) && !refused(*folded, noneNamed), "offsets: records that write the folded registers, or none, are drawn");
    auto observed = *folded;
    observed.instanceOffsetShared = true;
    Expect(refused(observed, bothNamed), "offsets: do not expose stale registers to other shader instructions");
    auto missing = *folded;
    missing.vertexOffsetSgpr = 100;
    Expect(refused(missing, noneNamed), "offsets: a missing user word is refused");
    plan.stages.front().program.result = folded;
    s.list->result = folded;
    auto limit = replayWith(1u, 0u);
    direct.firstVertex = 0x7fffffffu;
    Expect(ApplyDrawOffsets(limit, direct) != nullptr, "offsets: signed indexed overflow refused");
    direct.firstVertex = 0xffffffffu;
    direct.indexed = false;
    Expect(ApplyDrawOffsets(limit, direct) != nullptr, "offsets: unsigned vertex overflow refused");
    direct.indexed = true;
    Expect(ApplyDrawOffsets(limit, direct) == nullptr && direct.firstVertex == 0u, "offsets: negative indexed base is signed");
    Expect(refused(*folded, indirectDraw(UserData + InstanceWord, UserData + VertexWord)), "offsets: records that write another register than the fetch adds are refused");
    auto conflict = *folded;
    conflict.vertexOffsetSgpr = -1;
    conflict.vertexOffsetConflict = true;
    Expect(refused(conflict, bothNamed) && !refused(conflict, noneNamed), "offsets: fetches that disagree on the offset register are refused only when records write one");
    auto reads = *unfolded;
    reads.userDataRegisterReads = std::uint64_t{1} << VertexWord;
    Expect(refused(reads, bothNamed) && !refused(reads, noneNamed), "offsets: a shader that reads a register the records write is refused");
    reads.userDataRegisterReads = 0u;
    Expect(!refused(reads, bothNamed), "offsets: registers nobody reads do not matter");
    Expect(!refused(reads, bothNamed, false), "offsets: a start instance nobody adds is overwritten with 0, which every device takes");
    auto shifted = bothNamed;
    shifted.indexed = false;
    shifted.indirect->indxOffset = 4u;
    Expect(refused(*folded, shifted), "offsets: an index offset beside a base vertex from each record is refused");
    shifted.indexed = true;
    Expect(!refused(*folded, shifted), "offsets: an indexed draw ignores the index offset");
    Expect(refused(*folded, bothNamed, false) && !refused(*unfolded, noneNamed, false), "offsets: a first instance is refused on a device without one in indirect draws");
}

void benchmarkTargets() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    TargetBlocks blocks;
    const Targets learned{blocks.At(0), blocks.At(1), blocks.At(2), blocks.At(3)};
    if (!LearnTargets(s, learned)) return;
    std::vector<PatchWord> same;
    std::vector<PatchWord> moved;
    static_cast<void>(StructuralKey(TargetQueue(learned), same));
    static_cast<void>(StructuralKey(TargetQueue({blocks.At(4), blocks.At(5), blocks.At(6), blocks.At(7)}), moved));
    constexpr int Rounds = 100000;
    const auto measure = [&](const std::vector<PatchWord>& patch, const char* what) {
        s.patch = patch;
        const auto live = s.Live();
        int hits = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int round = 0; round < Rounds; ++round) {
            ResolvedDraw out;
            auto check = Plans::Check::Count;
            if (Plans::Replay(*s.plan, live, out, check) == Plans::Miss::None) {
                auto resolved = std::make_shared<const ResolvedDraw>(std::move(out));
                hits += resolved->state != nullptr ? 1 : 0;
            }
        }
        Expect(hits == Rounds, std::string("benchmark: every draw round replays (") + what + ")");
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / Rounds;
    };
    static_cast<void>(measure(same, "warm"));
    const auto unchanged = measure(same, "learned targets");
    const auto relocated = measure(moved, "moved targets");
    std::printf("[replay-bench] one-stage draw with a colour target and depth, stencil and HTILE: %.0f ns a replay with the learned targets, %.0f ns with every target moved\n", unchanged, relocated);
    Expect(unchanged < 50000.0 && relocated < 50000.0, "benchmark: a draw replay takes under 50 us");
}

void benchmark() {
    auto scene = MakeScene();
    if (scene == nullptr) return;
    auto& s = *scene;
    Plans::Clear();
    Plans::Choose(*s.plan);
    Plans::Store(s.plan, 1u);
    Plans::Candidates candidates;
    constexpr int Rounds = 100000;
    const auto measure = [&](const char* what) {
        const auto start = std::chrono::steady_clock::now();
        int hits = 0;
        const auto live = s.Live();
        for (int round = 0; round < Rounds; ++round) {
            const auto found = Plans::Lookup(Key, 1u);
            Plans::Select(found, live, candidates);
            ResolvedDraw out;
            auto check = Plans::Check::Count;
            if (!candidates.empty() && Plans::Replay(**candidates[0].plan, live, out, check) == Plans::Miss::None) {
                auto resolved = std::make_shared<const ResolvedDraw>(std::move(out));
                hits += resolved->stages.size() == 1u ? 1 : 0;
            }
        }
        Expect(hits == Rounds, std::string("benchmark: every round replays (") + what + ")");
        return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / Rounds;
    };
    static_cast<void>(measure("warm"));
    const auto unchanged = measure("unchanged");
    MoveTable(s);
    const auto moved = measure("moved");
    std::printf("[replay-bench] one-stage dispatch, %zu reads: %.0f ns a replay with the learned memory, %.0f ns with a moved table\n", s.list->reads.size(), unchanged, moved);
    Expect(unchanged < 50000.0 && moved < 50000.0, "benchmark: a replay takes under 50 us");
    Plans::Clear();
}

}

int main() {
    testFillerBufferSpan();
    testLearnThenHit();
    testARecordIsFilledAgain();
    testARecordComesBackWithItsLastReader();
    testARecordBelongsToOneDraw();
    testRefilledWords();
    testResizedImage();
    testWrittenImageMoves();
    testPickedEntryReplays();
    testPickedTablesAreFoundByContent();
    testKeyChanges();
    testGpuWritten();
    testSharedInputs();
    testSync();
    testImagesAndOwners();
    testOrder();
    testRecycledObjects();
    testHeldBatch();
    testDifference();
    testEviction();
    testChoice();
    testMergedUserWords();
    testWordsFromPatch();
    testInstancePatches();
    testEquivalenceWithBuilders();
    testComputeCalleeReplacement();
    testMovedTargets();
    testTargetOverlaps();
    testIndirectDraws();
    benchmark();
    benchmarkTargets();
    if (failures != 0) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("replay: all passed\n");
    return 0;
}
