#include "CompiledVariant.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using namespace AgcDriver;
using namespace AgcDriver::Unified;
using DrawChain::Level;
using DrawPacks::Arena;
using DrawPacks::Pack;
using DrawPacks::Reference;
using DrawPacks::Writer;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t Page = DrawPacks::Page;
constexpr std::uint64_t Alignment = 64;
constexpr std::uint64_t Zero = 0x123456780ull;
constexpr std::uint64_t Device = 0x900000000ull;
constexpr std::uint64_t Targets = 0x4000000000ull;
constexpr std::uint64_t Vertices = 0x5000000000ull;
constexpr std::uint32_t VertexKnown = 2;
constexpr std::uint32_t PixelKnown = 3;

class PagesOf {
public:
    explicit PagesOf(std::size_t pages) : held((pages + 1u) * Page), first((reinterpret_cast<std::uintptr_t>(held.data()) + Page - 1u) & ~(Page - 1u)) {}
    [[nodiscard]] std::uint64_t At(std::uint64_t offset) const { return first + offset; }
    [[nodiscard]] std::byte* Bytes(std::uint64_t offset) { return reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(first + offset)); }

private:
    std::vector<std::byte> held;
    std::uint64_t first;
};

std::set<std::uint64_t> gpuPages;
std::uint64_t changes = 5;

bool plain(std::uint64_t address, std::uint64_t bytes) {
    return std::ranges::none_of(gpuPages, [&](std::uint64_t page) { return page < address + bytes && address < page + Page; });
}

constexpr DrawPacks::Memory TestMemory{&plain, [] { return changes; }};

struct ArenaMemory {
    std::shared_ptr<std::vector<std::byte>> bytes;

    ArenaMemory(Arena& arena, std::size_t chunks) : bytes(std::make_shared<std::vector<std::byte>>(chunks * Arena::ChunkBytes)) { arena.Attach(bytes, *bytes, Device, Alignment, Zero); }
    [[nodiscard]] bool Holds(std::uint64_t device, std::uint64_t size) const { return device >= Device && device + size <= Device + bytes->size(); }
    [[nodiscard]] const std::byte* At(std::uint64_t device) const { return bytes->data() + (device - Device); }
};

struct Programs {
    std::shared_ptr<ShaderRecompiler::RecompileResult> vertex = std::make_shared<ShaderRecompiler::RecompileResult>();
    std::shared_ptr<ShaderRecompiler::RecompileResult> pixel = std::make_shared<ShaderRecompiler::RecompileResult>();
    std::shared_ptr<ShaderRecompiler::CompiledVariant> vertexVariant = std::make_shared<ShaderRecompiler::CompiledVariant>();
    std::shared_ptr<ShaderRecompiler::CompiledVariant> pixelVariant = std::make_shared<ShaderRecompiler::CompiledVariant>();
    std::shared_ptr<const Graphics::State> state;

    Programs() {
        vertex->directSlotDword = 4;
        vertex->bindings.resize(1);
        auto& pushed = vertexVariant->info.bindings;
        pushed.pushDataStartDword = 0;
        pushed.runtimeStateDwords = 4;
        pushed.directSlotCount = 4;
        pushed.knownBufferCount = VertexKnown;
        pixel->directSlotDword = 2;
        pixel->bindings.resize(3);
        pixel->bindings[1].role = ShaderRecompiler::DescriptorRole::ShaderData;
        pixel->bindings[2].role = ShaderRecompiler::DescriptorRole::BdaPagetable;
        auto& placed = pixelVariant->info.bindings;
        placed.runtimeStateDwords = 2;
        placed.directSlotCount = 3;
        placed.knownBufferCount = PixelKnown;
        state = std::make_shared<Graphics::State>(stateAt(Targets));
    }

    static Graphics::State stateAt(std::uint64_t address) {
        Graphics::State state;
        state.colors.push_back({address, {1920, 1080}, VK_FORMAT_R8G8B8A8_UNORM, 1920u * 1080u * 4u, 0});
        state.renderExtent = {1920, 1080};
        state.blends.emplace_back();
        state.blends.back().colorWriteMask = 0xfu;
        return state;
    }
};

ShaderRecompiler::VertexAttribute attributeAt(std::uint64_t address, std::uint32_t stride, std::uint32_t records) {
    ShaderRecompiler::VertexAttribute attribute{};
    attribute.components = 3;
    attribute.resource.fields[0] = static_cast<std::uint32_t>(address);
    attribute.resource.fields[1] = static_cast<std::uint32_t>(address >> 32u) | (stride << 16u);
    attribute.resource.fields[2] = records;
    attribute.resource.fields[3] = (74u << 12u) | (2u << 28u);
    return attribute;
}

Resolve::KnownBufferMemo knownAt(std::uint64_t address, std::uint64_t bytes, bool pointer = false) {
    Resolve::KnownBufferMemo known;
    known.address = address;
    known.bytes = bytes;
    known.pointer = pointer;
    known.empty = address == 0u;
    return known;
}

Resolve::ResolvedDraw makeDraw(const Programs& programs, std::uint32_t seed = 0) {
    Resolve::ResolvedDraw draw;
    draw.operation.submission = 7;
    draw.operation.barrierEpoch = 3;
    draw.state = programs.state;
    draw.stages.resize(2);
    auto& vertex = draw.stages[0];
    vertex.program.stage = ShaderRecompiler::ShaderStage::Vertex;
    vertex.program.result = programs.vertex;
    vertex.program.variant = programs.vertexVariant;
    vertex.program.pushOffset = 16;
    vertex.program.words.pushConstants.resize(32);
    vertex.program.words.bindings.emplace_back(0u, std::vector<std::uint32_t>(5));
    vertex.program.vertexAttributes = {attributeAt(Vertices, 32, 100), attributeAt(Vertices + 12u, 32, 100)};
    vertex.knownBuffers.assign(VertexKnown, knownAt(0, 0));
    auto& pixel = draw.stages[1];
    pixel.program.stage = ShaderRecompiler::ShaderStage::Fragment;
    pixel.program.result = programs.pixel;
    pixel.program.variant = programs.pixelVariant;
    pixel.program.words.bindings.emplace_back(0u, std::vector<std::uint32_t>(20));
    pixel.program.words.bindings.emplace_back(1u, std::vector<std::uint32_t>(3));
    pixel.knownBuffers.assign(PixelKnown, knownAt(0, 0));
    std::uint32_t next = seed;
    for (auto& byte : vertex.program.words.pushConstants) byte = static_cast<std::byte>(++next);
    for (auto& stage : draw.stages) {
        for (auto& [index, words] : stage.program.words.bindings) {
            for (auto& word : words) word = 0x01010101u * (++next & 0xffu);
        }
    }
    const auto bind = [&](std::uint32_t set, std::uint32_t stage, std::uint32_t index, Bindings::Source source) {
        Bindings::Binding binding;
        binding.set = set;
        binding.binding = static_cast<std::uint32_t>(draw.layout.bindings.size());
        binding.stage = stage;
        binding.index = index;
        binding.source = source;
        draw.layout.bindings.push_back(binding);
    };
    bind(0, 0, 0, Bindings::Source::Words);
    bind(0, 1, 2, Bindings::Source::PageTable);
    bind(1, 1, 0, Bindings::Source::Words);
    bind(1, 1, 1, Bindings::Source::Words);
    return draw;
}

void setReads(Resolve::ResolvedDraw& draw, std::vector<std::pair<std::uint64_t, std::uint64_t>> others, std::vector<std::pair<std::uint64_t, std::uint64_t>> decode = {}) {
    draw.uses.clear();
    for (const auto& [address, bytes] : others) draw.uses.push_back({address, bytes});
    draw.imageBegin = draw.uses.size();
    draw.decodeReads = std::move(decode);
    DrawChain::CollectReadPages(draw);
}

Pm4::DrawParameters indexed(std::uint64_t address = Vertices + 0x100000u, std::uint32_t count = 300) {
    Pm4::DrawParameters parameters{};
    parameters.indexAddress = address;
    parameters.indexCount = count;
    parameters.indexSize = 2;
    parameters.instanceCount = 1;
    return parameters;
}

std::uint32_t wordAt(std::span<const std::byte> bytes, std::size_t at) {
    std::uint32_t word = 0;
    std::memcpy(&word, bytes.data() + at, sizeof(word));
    return word;
}

struct Expected {
    std::vector<std::byte> push;
    std::vector<std::pair<std::uint32_t, std::vector<std::byte>>> blocks;
    std::map<std::pair<std::size_t, std::size_t>, std::size_t> known;
};

Expected expectedOf(const Resolve::ResolvedDraw& draw) {
    Expected out;
    const auto& vertex = draw.stages[0].program;
    const auto& pixel = draw.stages[1].program;
    out.push.resize(16u + (8u + 4u + 3u) * 4u);
    std::memcpy(out.push.data() + 16, vertex.words.pushConstants.data(), vertex.words.pushConstants.size());
    for (std::size_t index = 0; index < VertexKnown; ++index) out.known[{0u, index}] = 16u + (8u + index * 4u) * 4u;
    std::size_t at = 80;
    const auto add = [&](std::uint32_t set, const std::vector<std::uint32_t>& words, std::size_t least) {
        std::vector<std::byte> bytes(std::max<std::size_t>(words.size() * 4u, least));
        std::memcpy(bytes.data(), words.data(), words.size() * 4u);
        at = (at - 80u + Alignment - 1u) / Alignment * Alignment + 80u;
        out.blocks.emplace_back(set, std::move(bytes));
        const auto begin = at;
        at += out.blocks.back().second.size();
        return begin;
    };
    static_cast<void>(add(0, vertex.words.bindings[0].second, 16));
    static_cast<void>(add(1, pixel.words.bindings[0].second, 16));
    const auto data = add(1, pixel.words.bindings[1].second, (5u + PixelKnown * 4u) * 4u);
    for (std::size_t index = 0; index < PixelKnown; ++index) out.known[{1u, index}] = data + (5u + index * 4u) * 4u;
    return out;
}

void checkDraw(const Reference& reference, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, const ArenaMemory& memory, bool compares = true) {
    const auto& pack = *reference.pack;
    Expect(reference.index < pack.ready.load(std::memory_order_acquire), "a returned draw is published");
    const auto& entry = pack.draws[reference.index];
    DrawPacks::Layout layout;
    Expect(DrawPacks::LayOut(draw, Alignment, layout), "a packed draw can be laid out");
    Expect(entry.pushBytes == layout.pushBytes && entry.wordBytes == layout.wordBytes && entry.layout == layout.key, "a packed draw keeps its layout");
    const auto expected = expectedOf(draw);
    const auto data = std::span<const std::byte>(pack.data).subspan(entry.dataBegin, layout.Bytes());
    std::vector<std::byte> mine(data.begin(), data.end());
    std::map<std::size_t, std::pair<std::uint32_t, bool>> places;
    for (auto at = entry.knownBegin; at < entry.knownEnd; ++at) places[pack.known[at].at] = {pack.known[at].constant, at >= entry.copiedBegin};
    std::size_t placed = 0;
    const auto written = std::span(pack.written).subspan(entry.writtenBegin, entry.writtenEnd - entry.writtenBegin);
    std::size_t targets = 0;
    for (const auto& [where, at] : expected.known) {
        const auto& known = draw.stages[where.first].knownBuffers[where.second];
        const auto device = wordAt(mine, at) | (std::uint64_t{wordAt(mine, at + 4u)} << 32u);
        Expect(wordAt(mine, at + 8u) == known.bytes, "a known buffer's size is placed");
        if (known.written) {
            ++targets;
            Expect(device == 0u && !places.contains(at), "the place of a written buffer is left to the recorder");
            Expect(std::ranges::any_of(written, [&](const auto& target) { return target.address == known.address && target.bytes == known.bytes && std::ranges::find(target.at, at) != target.at.end(); }), "a written buffer names its range and its place");
        } else if (known.empty) {
            Expect(device == Zero && !places.contains(at), "an empty known buffer reads the zero range");
        } else {
            ++placed;
            const auto found = places.find(at);
            Expect(found != places.end(), "a known buffer names its constant");
            if (found == places.end()) continue;
            const auto& constant = pack.constants[found->second.first];
            Expect(constant.address == known.address && constant.bytes == known.bytes, "a known buffer names its own range");
            Expect(constant.owned == (where.first == 1u && !known.pointer), "a known buffer of a program with a page table may be served in place");
            Expect(found->second.second == (constant.device != 0u) && constant.device == device, "copied constants are kept apart from those left to the recorder");
            if (constant.device != 0u) {
                Expect(memory.Holds(device, known.bytes) && device % Alignment == 0u, "a copied constant lies in the arena");
                if (compares) Expect(std::memcmp(memory.At(device), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(known.address)), known.bytes) == 0, "a copied constant holds the memory's bytes");
            }
        }
        std::memset(mine.data() + at, 0, 12u);
    }
    Expect(placed == places.size() && targets == written.size(), "no other place is named");
    const auto writes = std::span(pack.writes).subspan(entry.writesBegin, entry.writesEnd - entry.writesBegin);
    std::size_t named = 0;
    for (const auto& use : draw.uses) {
        if (!use.write) continue;
        ++named;
        Expect(std::ranges::any_of(writes, [&](const auto& write) { return write.address == use.address && write.bytes == use.size; }), "a draw names every range it writes");
    }
    Expect(named == writes.size(), "and no other");
    Expect(std::equal(expected.push.begin(), expected.push.end(), mine.begin()) && layout.pushBytes == expected.push.size(), "push data is placed");
    Expect(layout.blockCount == expected.blocks.size(), "every word binding has a block");
    std::array<std::uint32_t, 2> slots{};
    for (std::size_t index = 0; index < expected.blocks.size(); ++index) {
        const auto& [set, bytes] = expected.blocks[index];
        const auto& block = layout.blocks[index];
        Expect(block.set == set && block.slot == slots[set]++, "word blocks keep the order of their set");
        Expect((block.at - layout.wordsBegin) % Alignment == 0u && block.at + bytes.size() <= mine.size() && std::equal(bytes.begin(), bytes.end(), mine.begin() + block.at), "a word block holds its words and zeros behind them");
    }
    const auto& attributes = draw.stages[0].program.vertexAttributes;
    Expect(entry.vertexCount == attributes.size() && entry.indexed == parameters.indexed, "inputs are counted");
    const auto checkInput = [&](std::uint32_t index, std::uint64_t first, std::uint64_t last) {
        const auto& input = pack.inputs[entry.inputsBegin + index];
        const auto& span = pack.spans[input.span];
        Expect(input.span < entry.spansEnd && span.address + input.offset == first && last <= span.address + span.bytes, "an input lies in its span");
    };
    for (std::uint32_t index = 0; index < attributes.size(); ++index) {
        const auto& fields = attributes[index].resource.fields;
        const auto first = fields[0] | (std::uint64_t{fields[1] & 0xffffu} << 32u);
        checkInput(index, first, first + std::uint64_t{fields[2] - 1u} * (fields[1] >> 16u) + 12u);
    }
    if (parameters.indexed) checkInput(entry.vertexCount, parameters.indexAddress, parameters.indexAddress + std::uint64_t{parameters.indexCount} * parameters.indexSize);
    std::map<std::uint64_t, int> read;
    for (std::size_t at = 0; at < Pack::Reads; ++at) {
        if ((pack.readBits[reference.index][at / 64u] >> (at % 64u) & 1u) == 0u) continue;
        Expect(at < entry.readsEnd, "a draw names only published reads");
        const auto& held = pack.reads[at];
        for (auto page = held.address & ~(Page - 1u); page < held.address + held.bytes; page += Page) read[page] = std::max(read[page], static_cast<int>(held.level) + 1);
    }
    const auto covered = [&](std::uint64_t address, std::uint64_t bytes, Level level) {
        for (auto page = address & ~(Page - 1u); page < address + bytes; page += Page) {
            if (const auto found = read.find(page); found == read.end() || found->second <= static_cast<int>(level)) return false;
        }
        return true;
    };
    for (const auto& [address, bytes] : draw.readPages.others) Expect(covered(address, bytes, Level::Ordered), "every page of the draw is among its reads");
    for (const auto& use : draw.uses) Expect(!use.write || covered(use.address, use.size, Level::Ordered), "written pages are asked for as well");
    for (const auto& [address, bytes] : draw.readPages.decode) Expect(covered(address, bytes, Level::Current), "pages the shader decodes are read as they are now");
    for (auto at = entry.copiedBegin; at < entry.knownEnd; ++at) {
        const auto& constant = pack.constants[pack.known[at].constant];
        Expect(covered(constant.address, constant.bytes, Level::Ordered), "the pages of a copied constant are among the reads");
        const auto last = std::span(pack.pages).first(entry.pagesEnd);
        const auto listed = [&](std::uint8_t place, std::uint64_t address) { return place < entry.pagesEnd && pack.pages[place].address <= address && address < pack.pages[place].address + pack.pages[place].bytes; };
        Expect(listed(constant.pages[0], constant.address) && listed(constant.pages[1], constant.address + constant.bytes - 1u), "a copied constant names the listed pages it lies on");
        for (auto page = constant.address & ~(Page - 1u); page < constant.address + constant.bytes; page += Page) {
            Expect(std::ranges::any_of(last, [&](const auto& held) { return held.address <= page && page < held.address + held.bytes; }), "the pages of a copied constant are listed for the check");
        }
    }
}

bool countsEachOnce(const Programs& programs, std::uint64_t memoryAt) {
    Arena arena;
    const ArenaMemory memory(arena, 1);
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    draw.stages[0].knownBuffers[0] = knownAt(memoryAt + 256u, 512);
    draw.stages[1].knownBuffers[0] = knownAt(memoryAt + 256u, 512, true);
    draw.stages[1].knownBuffers[2] = knownAt(memoryAt + Page - 128u, 300);
    setReads(draw, {{Targets + 0x10000000u, 100}});
    auto next = makeDraw(programs, 50);
    next.stages[0].knownBuffers[1] = knownAt(memoryAt + 256u, 512);
    next.stages[1].knownBuffers[1] = knownAt(memoryAt + 256u, 256);
    setReads(next, {{Targets + 0x10000000u, 100}});
    const auto first = writer.Add(draw, indexed());
    const auto second = writer.Add(next, indexed());
    if (!first || second.pack != first.pack) return false;
    const auto& draws = first.pack->draws;
    return draws[0].constantsEnd == 2u && draws[1].constantsEnd == 3u && draws[1].readsEnd == draws[0].readsEnd;
}

void testWordsAndInputs() {
    Arena arena;
    const ArenaMemory memory(arena, 4);
    const Programs programs;
    constexpr std::uint64_t Places = 8;
    PagesOf guest(4u * Places);
    for (std::size_t at = 0; at < 4u * Page; ++at) *guest.Bytes(at) = static_cast<std::byte>(at * 7u + at / 256u);
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    draw.stages[0].knownBuffers[0] = knownAt(guest.At(256), 512);
    draw.stages[1].knownBuffers[0] = knownAt(guest.At(256), 512, true);
    draw.stages[1].knownBuffers[2] = knownAt(guest.At(Page - 128u), 300);
    setReads(draw, {{Targets + 0x10000000u, 100}});
    const auto parameters = indexed();
    const auto first = writer.Add(draw, parameters);
    Expect(static_cast<bool>(first) && first.index == 0u, "a usual draw is packed");
    if (!first) return;
    checkDraw(first, draw, parameters, memory);
    const auto& pack = *first.pack;
    Expect(pack.draws[0].spansEnd == 2u, "two attributes of one buffer share a span");
    Expect(pack.draws[0].pagesEnd == 1u && pack.pages[0].bytes == 2u * Page, "neighbouring constant pages are one entry");
    Expect(pack.draws[0].step == 3u && pack.draws[0].decodes && pack.stamp == changes && pack.arena == arena.Generation(), "a pack keeps what its copies are checked with");
    auto next = makeDraw(programs, 50);
    next.stages[0].program.vertexAttributes = {attributeAt(Vertices + 64u, 32, 10)};
    next.stages[0].knownBuffers[1] = knownAt(guest.At(256), 512);
    next.stages[1].knownBuffers[1] = knownAt(guest.At(256), 256);
    setReads(next, {{Targets + 0x10000000u, 100}});
    Pm4::DrawParameters plainDraw{};
    plainDraw.indexed = false;
    plainDraw.indexCount = 3;
    const auto second = writer.Add(next, plainDraw);
    Expect(second.pack == first.pack && second.index == 1u, "the next draw joins the pack");
    if (!second) return;
    checkDraw(second, next, plainDraw, memory);
    checkDraw(first, draw, parameters, memory);
    Expect(pack.draws[1].spansEnd == 2u, "an input inside an earlier span takes no other");
    bool counted = false;
    for (std::uint64_t place = 0; place < Places && !counted; ++place) counted = countsEachOnce(programs, guest.At(place * 4u * Page));
    Expect(counted, "a constant range is copied once, only one of another size is copied again, and no page is read twice");
    draw.stages[0].knownBuffers[0].address = 0;
    Expect(!writer.Add(draw, parameters), "a known buffer without an address that isn't empty is refused");
}

void testLeftToRecorder() {
    Arena arena;
    const ArenaMemory memory(arena, 4);
    const Programs programs;
    PagesOf guest(8);
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    draw.stages[0].knownBuffers[0] = knownAt(guest.At(0), DrawPacks::CopyLimitBytes + 16u);
    draw.stages[0].knownBuffers[1] = knownAt(guest.At(4u * Page), 64);
    draw.stages[1].knownBuffers[0] = knownAt(guest.At(6u * Page), 64);
    setReads(draw, {});
    gpuPages = {guest.At(4u * Page)};
    const auto parameters = indexed();
    const auto packed = writer.Add(draw, parameters);
    gpuPages.clear();
    Expect(static_cast<bool>(packed), "a draw with constants the builder can't copy is packed");
    if (!packed) return;
    checkDraw(packed, draw, parameters, memory);
    const auto& entry = packed.pack->draws[0];
    Expect(entry.copiedBegin - entry.knownBegin == 2u && entry.knownEnd - entry.copiedBegin == 1u, "large constants and those on GPU pages are left to the recorder");
}

void testNewPacks() {
    Arena arena;
    const ArenaMemory memory(arena, 8);
    const Programs programs;
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    setReads(draw, {});
    const auto parameters = indexed();
    auto last = writer.Add(draw, parameters);
    Expect(static_cast<bool>(last), "the first draw is packed");
    if (!last) return;
    const auto joins = [&](bool same, const char* what) {
        const auto next = writer.Add(draw, parameters);
        Expect(static_cast<bool>(next) && (next.pack == last.pack) == same && next.index == (same ? last.index + 1u : 0u), what);
        if (next) last = next;
    };
    joins(true, "an equal draw joins");
    draw.state = std::make_shared<Graphics::State>(*draw.state);
    joins(true, "an equal state at another place joins");
    draw.state = std::make_shared<Graphics::State>(Programs::stateAt(Targets + 0x1000000u));
    joins(false, "another target begins a pack");
    joins(true, "the next draw to it joins");
    draw.operation.submission = 8;
    joins(false, "another submission begins a pack");
    draw.operation.queue = 1;
    joins(false, "another queue begins a pack");
    changes = 9;
    writer.Close();
    DrawPacks::NoteCpuRelease();
    joins(false, "a closed pack isn't continued");
    Expect(last.pack->stamp == 9u && last.pack->releases == DrawPacks::CpuReleases(), "a pack notes the changes and releases before its copies");
    DrawPacks::NoteCpuRelease();
    Expect(last.pack->releases != DrawPacks::CpuReleases(), "a release after the pack's begin is seen");
    Expect(last.pack->allocations == GuestAllocations::GuestAllocationsGeneration_nid_postfix(), "a pack notes the memory map its ranges were taken from");
    changes = 5;
    for (std::size_t count = last.index + 1u; count < Pack::Draws; ++count) joins(true, "a pack takes its number of draws");
    joins(false, "a full pack is followed by another");
}

void testFullPack() {
    Arena arena;
    const ArenaMemory memory(arena, 64);
    const Programs programs;
    PagesOf guest(1024);
    Writer writer(arena, TestMemory);
    std::vector<Reference> held;
    bool earlier = false;
    std::uint64_t at = 0;
    for (std::uint32_t index = 0; index < 64u; ++index) {
        auto draw = makeDraw(programs, index);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
        for (std::uint32_t read = 0; read < 90u; ++read) reads.emplace_back(Targets + (at++ * 2u) * Page, 16u);
        setReads(draw, reads);
        const auto parameters = indexed();
        const auto packed = writer.Add(draw, parameters);
        Expect(static_cast<bool>(packed), "a draw with many reads is packed");
        if (!packed) return;
        checkDraw(packed, draw, parameters, memory);
        if (packed.index == 0u && !held.empty()) earlier = earlier || held.back().index + 1u < Pack::Draws;
        held.push_back(packed);
    }
    Expect(earlier, "a pack without room for a draw's reads is followed by another");
    auto draw = makeDraw(programs);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
    for (std::uint32_t read = 0; read < Pack::Reads + 1u; ++read) reads.emplace_back(Targets + (at++ * 2u) * Page, 16u);
    setReads(draw, reads);
    Expect(!writer.Add(draw, indexed()), "a draw that fits no pack is refused");
    setReads(draw, {});
    Expect(static_cast<bool>(writer.Add(draw, indexed())), "the draw after it is packed again");
}

void testArena() {
    Arena arena;
    Expect(arena.Take() == nullptr && arena.Current().generation == 0u, "an arena without memory gives nothing");
    const Programs programs;
    PagesOf guest(256);
    for (std::size_t at = 0; at < 256u * Page; ++at) *guest.Bytes(at) = static_cast<std::byte>(at / 64u);
    auto draw = makeDraw(programs);
    setReads(draw, {});
    const auto parameters = indexed();
    Writer writer(arena, TestMemory);
    Expect(!writer.Add(draw, parameters), "without an arena no draw is packed");
    auto first = std::make_unique<ArenaMemory>(arena, 2);
    const std::weak_ptr<std::vector<std::byte>> kept = first->bytes;
    std::vector<Reference> held;
    bool left = false;
    for (std::uint64_t index = 0; index < 256u && !left; ++index) {
        draw.stages[1].knownBuffers[0] = knownAt(guest.At(index * Page), Page);
        const auto packed = writer.Add(draw, parameters);
        Expect(static_cast<bool>(packed), "a draw is packed also without room for its constants");
        if (!packed) return;
        checkDraw(packed, draw, parameters, *first);
        held.push_back(packed);
        left = packed.pack->draws[packed.index].copiedBegin != packed.pack->draws[packed.index].knownBegin;
    }
    Expect(left && held.size() == 2u * Arena::ChunkBytes / Page + 1u && arena.Free() == 0u && arena.Lowest() == 0u, "constants without room are left to the recorder after the last chunk");
    auto early = held.front();
    held.clear();
    writer.Close();
    Expect(arena.Free() == 1u, "a chunk stays taken while a pack uses it");
    early = {};
    Expect(arena.Free() == 2u, "a chunk goes back with its last user");
    draw.stages[1].knownBuffers[0] = knownAt(guest.At(0), Page);
    const auto again = writer.Add(draw, parameters);
    Expect(static_cast<bool>(again), "a chunk that came back is used again");
    if (!again) return;
    checkDraw(again, draw, parameters, *first);
    const auto generation = arena.Generation();
    first->bytes.reset();
    Expect(!kept.expired(), "the arena keeps its memory");
    arena.Detach();
    Expect(kept.expired() && arena.Generation() == 0u && arena.Free() == 0u && arena.Take() == nullptr, "a detached arena lets its memory go");
    Expect(!writer.Add(draw, parameters), "a detached arena packs nothing");
    const ArenaMemory second(arena, 3);
    Expect(arena.Generation() != generation && arena.Generation() != 0u && arena.Free() == 3u, "an attached arena has another generation");
    const auto after = writer.Add(draw, parameters);
    Expect(static_cast<bool>(after) && after.pack != again.pack && after.pack->arena == arena.Generation(), "a pack belongs to one generation");
    if (!after) return;
    checkDraw(after, draw, parameters, second);
    Expect(arena.Free() == 2u, "one chunk is in use");
}

void testOldChunks() {
    Arena arena;
    const ArenaMemory first(arena, 2);
    auto old = arena.Take();
    Expect(old != nullptr && old->bytes.size() == Arena::ChunkBytes && first.Holds(old->device, Arena::ChunkBytes), "a chunk lies in the arena");
    arena.Detach();
    const ArenaMemory second(arena, 2);
    old.reset();
    Expect(arena.Free() == 2u, "a chunk of an earlier generation doesn't come back");
    std::set<std::uint64_t> places;
    std::vector<std::shared_ptr<const DrawPacks::Chunk>> taken;
    while (auto chunk = arena.Take()) {
        places.insert(chunk->device);
        taken.push_back(std::move(chunk));
    }
    Expect(places.size() == 2u && arena.Lowest() == 0u, "every chunk is given once");
}

void testDetachWaits() {
    Arena arena;
    const ArenaMemory memory(arena, 1);
    const auto seat = arena.Join();
    std::atomic<bool> detached{false};
    std::thread other;
    {
        const Arena::Visit visit(*seat);
        other = std::thread([&] {
            arena.Detach();
            detached.store(true);
        });
        while (arena.Generation() != 0u) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Expect(!detached.load(), "a detach waits for a builder that writes");
    }
    other.join();
    Expect(detached.load(), "a detach ends with the visit");
    arena.Leave(seat);
}

void testRefusals() {
    Arena arena;
    const ArenaMemory memory(arena, 2);
    const Programs programs;
    PagesOf guest(2);
    Writer writer(arena, TestMemory);
    const auto expect = [&](bool packs, const char* what, const auto& change) {
        auto draw = makeDraw(programs);
        draw.stages[0].knownBuffers[0] = knownAt(guest.At(0), 64);
        setReads(draw, {{Targets + 0x20000000u, 64}});
        auto parameters = indexed();
        change(draw, parameters);
        Expect(static_cast<bool>(writer.Add(draw, parameters)) == packs, what);
    };
    expect(true, "the draw itself is packed", [](auto&, auto&) {});
    expect(false, "an incomplete draw is refused", [](auto& draw, auto&) { draw.complete = false; });
    expect(false, "a draw without its read pages is refused", [](auto& draw, auto&) { draw.readPages.prepared = false; });
    expect(false, "a draw without a state is refused", [](auto& draw, auto&) { draw.state = nullptr; });
    expect(false, "a draw without a program is refused", [](auto& draw, auto&) { draw.stages[1].program.result = nullptr; });
    expect(true, "a draw that writes a named range is packed", [](auto& draw, auto&) {
        draw.uses[0].write = true;
        DrawChain::CollectReadPages(draw);
    });
    expect(false, "a written known buffer that no use names is refused", [](auto& draw, auto&) { draw.stages[0].knownBuffers[0].written = true; });
    expect(true, "one that a use names is packed", [](auto& draw, auto&) {
        auto& known = draw.stages[0].knownBuffers[0];
        known.written = true;
        draw.uses[0] = {known.address, known.bytes, true};
        DrawChain::CollectReadPages(draw);
    });
    expect(false, "a draw with more writes than a pack names is refused", [](auto& draw, auto&) {
        for (std::uint64_t index = 0; index <= DrawPacks::MaxWrites; ++index) draw.uses.push_back({Targets + index * 0x1000u, 64, true});
        draw.imageBegin = draw.uses.size();
        DrawChain::CollectReadPages(draw);
    });
    expect(false, "a missing known buffer is refused", [](auto& draw, auto&) { draw.stages[0].knownBuffers.pop_back(); });
    expect(false, "an indirect draw without arguments is refused", [](auto&, auto& parameters) { parameters.indirect.emplace(); });
    const auto argumentsAt = [](std::uint64_t address) {
        Pm4::DrawParameters::IndirectDraw args{};
        args.arguments = address;
        args.recordBytes = 20;
        args.stride = 20;
        args.count = 2;
        return args;
    };
    expect(true, "an indirect draw whose arguments lie in memory is packed", [&](auto&, auto& parameters) { parameters.indirect = argumentsAt(Targets + 0x5000u); });
    expect(false, "one that reads its count from memory is refused", [&](auto&, auto& parameters) {
        parameters.indirect = argumentsAt(Targets + 0x5000u);
        parameters.indirect->countIndirect = true;
    });
    expect(false, "a vertex input without a descriptor is refused", [](auto& draw, auto&) { draw.stages[0].program.vertexAttributes[1].resource.fields = {}; });
    expect(false, "a vertex input without records is refused", [](auto& draw, auto&) { draw.stages[0].program.vertexAttributes[1].resource.fields[2] = 0u; });
    expect(false, "indices of one byte are refused", [](auto&, auto& parameters) { parameters.indexSize = 1; });
    expect(false, "indices without an address are refused", [](auto&, auto& parameters) { parameters.indexAddress = 0; });
    expect(false, "a binding with several descriptors is refused", [](auto& draw, auto&) { draw.layout.bindings[0].count = 2; });
    expect(false, "words past the limit are refused", [](auto& draw, auto&) { draw.stages[1].program.words.bindings[0].second.resize(DrawPacks::DrawDataBytes / 4u); });
    expect(false, "push data past the limit is refused", [](auto& draw, auto&) { draw.stages[0].program.pushOffset = 240; });
    expect(true, "the draw itself is packed after the refusals", [](auto&, auto&) {});
}

void testLayoutKey() {
    const Programs programs;
    const auto keyOf = [&](const auto& change) {
        auto draw = makeDraw(programs);
        change(draw);
        DrawPacks::Layout layout;
        Expect(DrawPacks::LayOut(draw, Alignment, layout), "the draw can be laid out");
        return layout.key;
    };
    const auto usual = keyOf([](auto&) {});
    Expect(usual == keyOf([](auto& draw) { draw.stages[1].program.words.bindings[0].second[3] = 77u; }), "other values keep the layout");
    Expect(usual != keyOf([](auto& draw) { draw.stages[1].program.words.bindings[0].second.resize(40); }), "a longer block is another layout");
    Expect(usual != keyOf([](auto& draw) { draw.stages[0].program.pushOffset = 32; }), "another push offset is another layout");
    Expect(usual != keyOf([](auto& draw) { draw.layout.bindings[2].set = 0; }), "a block in another set is another layout");
    Expect(usual != keyOf([](auto& draw) { std::swap(draw.layout.bindings[2], draw.layout.bindings[3]); }), "blocks in another order are another layout");
}

Resolve::ResolvedDraw randomDraw(const Programs& programs, const PagesOf& guest, std::mt19937& random, std::uint64_t pages) {
    const auto below = [&](std::uint64_t limit) { return std::uniform_int_distribution<std::uint64_t>(0, limit - 1u)(random); };
    auto draw = makeDraw(programs, static_cast<std::uint32_t>(random()));
    auto& attributes = draw.stages[0].program.vertexAttributes;
    attributes.clear();
    const auto count = below(6);
    for (std::uint64_t index = 0; index < count; ++index) attributes.push_back(attributeAt(Vertices + below(40) * 1500u, 24, static_cast<std::uint32_t>(1u + below(8) * below(700))));
    for (auto& stage : draw.stages) {
        for (auto& known : stage.knownBuffers) {
            if (below(5) == 0u) continue;
            const auto bytes = 16u * (1u + below(below(4) == 0u ? 400u : 20u));
            known = knownAt(guest.At(below(pages * 8u) * (Page / 8u)), bytes, below(3) == 0u);
        }
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> others;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> decode;
    for (auto reads = below(8); reads > 0u; --reads) others.emplace_back(Targets + below(200) * 1000u, 1u + below(below(4) == 0u ? 90000u : 3000u));
    for (auto reads = below(4); reads > 0u; --reads) decode.emplace_back(Targets + below(200) * 1000u, 1u + below(2000));
    setReads(draw, std::move(others), std::move(decode));
    if (below(4) == 0u) {
        for (auto& known : draw.stages[below(2)].knownBuffers) {
            if (known.empty || below(2) == 0u) continue;
            known.written = true;
            draw.uses.push_back({known.address, known.bytes, true});
        }
        draw.imageBegin = draw.uses.size();
        DrawChain::CollectReadPages(draw);
    }
    draw.operation.submission = 7u + below(40) / 39u;
    return draw;
}

void testRandom() {
    Arena arena;
    const ArenaMemory memory(arena, 6);
    const Programs programs;
    constexpr std::uint64_t GuestPages = 40;
    PagesOf guest(GuestPages + 2u);
    std::mt19937 random(11);
    for (std::size_t at = 0; at < (GuestPages + 2u) * Page; ++at) *guest.Bytes(at) = static_cast<std::byte>(random());
    Writer writer(arena, TestMemory);
    std::vector<std::pair<Reference, std::pair<Resolve::ResolvedDraw, Pm4::DrawParameters>>> held;
    for (std::uint32_t round = 0; round < 3000u && failures < 20; ++round) {
        if (random() % 50u == 0u) {
            for (const auto& [reference, made] : held) checkDraw(reference, made.first, made.second, memory);
            held.clear();
            *guest.Bytes(random() % (GuestPages * Page)) = static_cast<std::byte>(random());
            gpuPages = {guest.At(random() % GuestPages * Page)};
            writer.Close();
        }
        auto draw = randomDraw(programs, guest, random, GuestPages);
        auto parameters = indexed(Vertices + random() % 50000u * 2u, 1u + static_cast<std::uint32_t>(random() % 3000u));
        parameters.indexed = random() % 4u != 0u;
        const auto packed = writer.Add(draw, parameters);
        Expect(static_cast<bool>(packed), "a random draw is packed");
        if (!packed) return;
        held.emplace_back(packed, std::pair{std::move(draw), parameters});
        checkDraw(packed, held.back().second.first, parameters, memory);
    }
    gpuPages.clear();
}

void testReader() {
    Arena arena;
    const ArenaMemory memory(arena, 8);
    const Programs programs;
    PagesOf guest(16);
    std::mt19937 random(5);
    for (std::size_t at = 0; at < 16u * Page; ++at) *guest.Bytes(at) = static_cast<std::byte>(random());
    constexpr std::size_t Total = 4000;
    constexpr std::size_t Room = 64;
    struct Handed {
        Reference reference;
        Resolve::ResolvedDraw draw;
        Pm4::DrawParameters parameters;
    };
    std::vector<Handed> ring(Room);
    std::atomic<std::size_t> made{0};
    std::atomic<std::size_t> read{0};
    std::thread builder([&] {
        Writer writer(arena, TestMemory);
        for (std::size_t index = 0; index < Total; ++index) {
            while (index - read.load(std::memory_order_acquire) >= Room) std::this_thread::yield();
            auto& slot = ring[index % Room];
            slot.draw = randomDraw(programs, guest, random, 14);
            slot.parameters = indexed();
            slot.reference = writer.Add(slot.draw, slot.parameters);
            made.store(index + 1u, std::memory_order_release);
        }
    });
    for (std::size_t index = 0; index < Total; ++index) {
        while (made.load(std::memory_order_acquire) <= index) std::this_thread::yield();
        auto& slot = ring[index % Room];
        Expect(static_cast<bool>(slot.reference), "a draw from another thread is packed");
        if (slot.reference && failures < 20) checkDraw(slot.reference, slot.draw, slot.parameters, memory);
        slot.reference = {};
        read.store(index + 1u, std::memory_order_release);
    }
    builder.join();
    ring.clear();
    Expect(arena.Free() == 8u, "every chunk comes back at the end");
}

}

int main() {
    testWordsAndInputs();
    testLeftToRecorder();
    testNewPacks();
    testFullPack();
    testArena();
    testOldChunks();
    testDetachWaits();
    testRefusals();
    testLayoutKey();
    testRandom();
    testReader();
    if (failures == 0) std::puts("draw packs: all passed");
    return failures == 0 ? 0 : 1;
}
