#include "CompiledVariant.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawInputs.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/EncodedDraws.hpp"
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
std::uint64_t checks = 3;

bool plain(std::uint64_t address, std::uint64_t bytes) {
    return std::ranges::none_of(gpuPages, [&](std::uint64_t page) { return page < address + bytes && address < page + Page; });
}

constexpr std::uint64_t Mirror = 0x700000000000ull;
constexpr std::uint64_t MirrorHandle = 0x77ull;
std::map<std::uint64_t, std::uint64_t> settledPages;
std::set<std::uint64_t> unmappedPages;
std::uint64_t removals = 1;

std::uint64_t settled(std::uint64_t address, std::uint64_t bytes, bool) {
    std::uint64_t least = 50;
    for (auto page = address & ~(Page - 1u); page < address + bytes; page += Page) {
        if (const auto found = settledPages.find(page); found != settledPages.end()) least = std::min(least, found->second);
    }
    return least;
}

bool mapped(std::uint64_t address, std::uint64_t bytes) {
    return std::ranges::none_of(unmappedPages, [&](std::uint64_t page) { return page < address + bytes && address < page + Page; });
}

bool place(std::uint64_t address, std::uint64_t bytes, DrawChain::Served& out) {
    if (!mapped(address, bytes)) return false;
    out = {Mirror + address, MirrorHandle, address - Page};
    return true;
}

constexpr DrawPacks::Memory TestMemory{&plain, [] { return changes; }, nullptr, [] { return checks; }, &settled, &mapped, &place, [] { return removals; }};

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
        const auto listed = [&](std::uint64_t address) {
            for (std::uint8_t i = 0; i < constant.pageRefsCount; ++i) {
                const auto place = pack.constantPages[constant.pageRefsBegin + i];
                if (place < entry.pagesEnd && pack.pages[place].address <= address && address < pack.pages[place].address + pack.pages[place].bytes) return true;
            }
            return false;
        };
        Expect(constant.pageRefsCount != 0u && listed(constant.address) && listed(constant.address + constant.bytes - 1u), "a copied constant names the listed pages it lies on");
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
    auto within = makeDraw(programs, 50);
    within.stages[0].program.vertexAttributes = {attributeAt(Vertices, 32, 100000)};
    setReads(within, {{Targets + 0x10000000u, 100}});
    auto inside = indexed();
    inside.indexAddress = Vertices + 0x10000u;
    Writer apart(arena, TestMemory);
    const auto third = apart.Add(within, inside);
    Expect(static_cast<bool>(third), "a draw with its indices inside its vertex buffer is packed");
    if (!third) return;
    checkDraw(third, within, inside, memory);
    const auto& spans = third.pack->spans;
    const auto& inputs = third.pack->inputs;
    Expect(third.pack->draws[0].spansEnd == 2u && spans[inputs[0].span].vertex && !spans[inputs[1].span].vertex, "indices inside a vertex buffer keep a span of their own");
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
    constexpr std::size_t LargePages = static_cast<std::size_t>(DrawPacks::CopyLimitBytes / Page) + 8u;
    PagesOf guest(LargePages);
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    const std::size_t gpuPage = static_cast<std::size_t>(DrawPacks::CopyLimitBytes / Page) + 2u;
    draw.stages[0].knownBuffers[0] = knownAt(guest.At(0), DrawPacks::CopyLimitBytes + 16u);
    draw.stages[0].knownBuffers[1] = knownAt(guest.At(gpuPage * Page), 64);
    draw.stages[1].knownBuffers[0] = knownAt(guest.At((gpuPage + 2u) * Page), 64);
    setReads(draw, {});
    gpuPages = {guest.At(gpuPage * Page)};
    const auto parameters = indexed();
    const auto packed = writer.Add(draw, parameters);
    gpuPages.clear();
    Expect(static_cast<bool>(packed), "a draw with constants the builder can't copy is packed");
    if (!packed) return;
    checkDraw(packed, draw, parameters, memory);
    const auto& entry = packed.pack->draws[0];
    Expect(entry.copiedBegin - entry.knownBegin == 2u && entry.knownEnd - entry.copiedBegin == 1u, "large constants and those on GPU pages are left to the recorder");
}

void testRuns() {
    Arena arena;
    const ArenaMemory memory(arena, 4);
    const Programs programs;
    constexpr std::size_t SmallPageOffset = static_cast<std::size_t>(DrawPacks::CopyLimitBytes / Page) + 4u;
    PagesOf guest(SmallPageOffset + 8u);
    Writer writer(arena, TestMemory);
    const auto drawOf = [&](std::size_t page) {
        auto draw = makeDraw(programs);
        draw.stages[0].knownBuffers[0] = knownAt(guest.At(page * Page), DrawPacks::CopyLimitBytes + 16u);
        draw.stages[0].knownBuffers[1] = knownAt(guest.At((page + SmallPageOffset) * Page), 64);
        setReads(draw, {{Targets + 0x10000000u + page * Page, 100}, {Targets + 0x10000000u + (page + 1u) * Page, 100}});
        return draw;
    };
    const auto first = writer.Add(drawOf(0), indexed());
    const auto second = writer.Add(drawOf(1), indexed());
    Expect(first && second && first.pack == second.pack, "two draws share a pack");
    if (!first || first.pack != second.pack) return;
    const auto& pack = *first.pack;
    const auto held = [&](std::uint64_t address, std::uint64_t bytes, std::uint32_t runs, auto&& kind) {
        for (auto page = address & ~(Page - 1u); page < address + bytes; page += Page) {
            if (std::none_of(pack.runs.begin(), pack.runs.begin() + runs, [&](const DrawPacks::Run& run) { return run.begin <= page && page + Page <= run.end && kind(run); })) return false;
        }
        return true;
    };
    for (std::uint32_t draw = 0; draw < 2u; ++draw) {
        const auto& entry = pack.draws[draw];
        bool covered = true;
        for (std::uint32_t at = 0; at < entry.spansEnd; ++at) covered = covered && held(pack.spans[at].address, pack.spans[at].bytes, entry.runsEnd, [&](const DrawPacks::Run& run) { return run.reads == !pack.spans[at].vertex && (run.settles || pack.spans[at].bytes <= DrawInputs::InputCopyLimitBytes); });
        for (std::uint32_t at = 0; at < entry.readsEnd; ++at) covered = covered && held(pack.reads[at].address, pack.reads[at].bytes, entry.runsEnd, [&](const DrawPacks::Run& run) { return run.reads && (run.settles || pack.reads[at].level == DrawChain::Level::Ordered) && (run.decodes || !pack.reads[at].decode); });
        for (std::uint32_t at = 0; at < entry.constantsEnd; ++at) covered = covered && held(pack.constants[at].address, pack.constants[at].bytes, entry.runsEnd, [&](const DrawPacks::Run& run) { return run.reads && (run.settles || pack.constants[at].bytes <= DrawInputs::KnownCopyLimitBytes); });
        Expect(covered, "the runs up to a draw hold every page it reads, with what has to be asked about it");
    }
    const auto& entry = pack.draws[0];
    bool apart = true;
    for (std::uint32_t at = 1; at < entry.runsEnd; ++at) apart = apart && pack.runs[at - 1u].begin <= pack.runs[at].begin && (pack.runs[at - 1u].end < pack.runs[at].begin || !pack.runs[at - 1u].SameKind(pack.runs[at]));
    Expect(apart && entry.runsEnd != 0u && entry.runsEnd < entry.spansEnd + entry.readsEnd + entry.constantsEnd, "neighbouring pages of one kind are one run");
    Expect(pack.draws[1].runsEnd > entry.runsEnd, "a draw with new memory brings runs of its own");
    bool same = true;
    std::uint32_t reads = 0;
    for (std::uint32_t draw = 0, at = 0; draw < 2u; ++draw) {
        for (; at < pack.draws[draw].runsEnd; ++at) {
            const auto& run = pack.runs[at];
            same = same && pack.ranges[at] == DrawPacks::GuestRange{run.begin, run.end};
            if (run.reads) same = same && pack.readRuns[reads++] == DrawPacks::GuestRange{run.begin, run.end - run.begin};
        }
        same = same && pack.draws[draw].readRunsEnd == reads;
    }
    Expect(same && reads != 0u && reads < pack.draws[1].runsEnd, "the ranges of the runs and those that count as reads are listed as well");
}

void testAnswers() {
    constexpr std::uint64_t Wide = Vertices + 0x4000000u;
    constexpr std::uint64_t Small = Vertices + 0x200000u;
    constexpr std::uint64_t Decoded = Targets + 0x30000000u;
    constexpr std::uint64_t Large = Targets + 0x20000000u;
    constexpr std::uint64_t Step = 0x100000u;
    Arena arena;
    const ArenaMemory memory(arena, 4);
    const Programs programs;
    PagesOf guest(64);
    Writer writer(arena, TestMemory);
    const auto drawOf = [&](std::size_t page) {
        auto draw = makeDraw(programs);
        draw.stages[0].program.vertexAttributes = {attributeAt(Small + page * Step, 32, 100), attributeAt(Wide + page * Step, 32, 4000)};
        draw.stages[0].knownBuffers[0] = knownAt(guest.At(page * Page), 64);
        draw.stages[0].knownBuffers[1] = knownAt(guest.At((36u + page * 2u) * Page), Page + 64u);
        draw.stages[1].knownBuffers[0] = knownAt(guest.At((8u + page * 4u) * Page), 2u * Page);
        draw.stages[1].knownBuffers[2] = knownAt(Large + page * Step, DrawInputs::KnownCopyLimitBytes + 64u);
        setReads(draw, {{Targets + 0x10000000u + page * Page, 100}}, {{Decoded + page * Step, 3u * Page}});
        return draw;
    };
    const auto constantOf = [&](std::size_t page) { return guest.At((8u + page * 4u) * Page); };
    for (std::size_t page = 0; page < 6u; ++page) {
        gpuPages.insert(guest.At((36u + page * 2u) * Page));
        gpuPages.insert(constantOf(page));
    }
    settledPages = {{Wide, 9}, {Small + Step, 0}, {Wide + 2u * Step + Page, 0}, {constantOf(3), 0}};
    unmappedPages = {Decoded + 2u * Step + Page, Large + 4u * Step};
    std::vector<Reference> added;
    for (std::size_t page = 0; page < 5u; ++page) added.push_back(writer.Add(drawOf(page), indexed()));
    for (const auto& reference : added) {
        Expect(reference && reference.pack == added.front().pack, "the draws share a pack");
        if (!reference || reference.pack != added.front().pack) return;
    }
    const auto& pack = *added.front().pack;
    Expect(!writer.AnswerMemory(added.front()) && pack.answered.load() == 0u, "only the newest draw is answered for");
    writer.Close();
    const auto bitOf = [](const Pack& held, std::uint32_t draw) { return (held.answered.load(std::memory_order_acquire) >> draw & 1u) != 0u; };
    const auto lackingOf = [](const Pack& held, std::uint32_t draw) {
        std::uint32_t lacking = 0;
        bool right = true;
        for (auto at = draw != 0u ? held.draws[draw - 1u].spansEnd : 0u; at < held.draws[draw].spansEnd; ++at) {
            lacking += held.served[at] == DrawChain::Served{} ? 1u : 0u;
            right = right && (held.served[at] == DrawChain::Served{} || held.served[at] == DrawChain::Served{Mirror + held.spans[at].address, MirrorHandle, held.spans[at].address - Page});
        }
        for (auto at = draw != 0u ? held.draws[draw - 1u].constantsEnd : 0u; at < held.draws[draw].constantsEnd; ++at) {
            const bool copied = held.constants[at].device != 0u;
            lacking += !copied && held.places[at] == 0u ? 1u : 0u;
            right = right && (held.places[at] == 0u || (!copied && held.places[at] == Mirror + held.constants[at].address));
        }
        Expect(right, "a place that is given is the one in the mirror");
        return lacking;
    };
    const auto answer = [&](std::size_t page) {
        const auto reference = writer.Add(drawOf(page), indexed());
        Expect(reference && writer.AnswerMemory(reference) && bitOf(*reference.pack, reference.index), "a draw is answered for once it is packed");
        return reference;
    };
    const auto first = answer(0);
    const auto& held = *first.pack;
    Expect(held.removals == removals && held.answers[0].settled == 9u && held.answers[0].openRunsEnd == 0u && !held.answers[0].leavesInputs && !held.answers[0].leavesConstants && lackingOf(held, 0) == 0u, "settled and mapped memory leaves nothing open, and the answer holds up to the oldest check it rests on");
    const auto second = answer(1);
    Expect(second.pack == first.pack && held.answers[1].openRunsEnd == 0u && held.answers[1].leavesInputs && !held.answers[1].leavesConstants && lackingOf(held, 1) == 1u && held.answers[1].settled == 50u, "a small input the game still writes is left to the recorder, the rest is answered");
    const auto third = answer(2);
    const auto open = std::span(held.openRuns).first(held.answers[2].openRunsEnd);
    const auto names = [&](std::uint64_t page) { return std::ranges::any_of(open, [&](std::uint16_t run) { return run >= held.draws[1].runsEnd && run < held.draws[2].runsEnd && held.runs[run].begin <= page && page < held.runs[run].end; }); };
    Expect(third.pack == first.pack && open.size() == 2u && names(Wide + 2u * Step + Page) && names(Decoded + 2u * Step + Page) && !held.answers[2].leavesInputs, "ranges that are still written or not mapped are named one by one");
    const auto fourth = answer(3);
    const auto fifth = answer(4);
    Expect(held.answers[3].leavesConstants && lackingOf(held, 3) == 1u && held.answers[3].openRunsEnd == open.size(), "a constant that is still written is left open");
    Expect(held.answers[4].leavesConstants && lackingOf(held, 4) == 1u && fourth.pack == fifth.pack, "and so is one without a place");
    const auto sixth = answer(3);
    Expect(sixth.pack == first.pack && held.draws[5].constantsEnd == held.draws[4].constantsEnd && held.answers[5].leavesConstants && !held.answers[5].leavesInputs, "a draw that shares such a constant says so too, although it brought none");
    const auto seventh = answer(1);
    Expect(seventh.pack == first.pack && held.draws[6].spansEnd == held.draws[5].spansEnd && held.answers[6].leavesInputs && !held.answers[6].leavesConstants, "the same goes for an input");
    ++removals;
    const auto eighth = writer.Add(drawOf(5), indexed());
    Expect(eighth.pack == first.pack && !writer.AnswerMemory(eighth) && !bitOf(held, 7) && lackingOf(held, 7) == 5u, "behind a change of the mirror nothing is answered in the same pack");
    writer.Close();
    Expect(answer(0).pack->removals == removals, "the next pack goes on");
    --removals;
    gpuPages.clear();
    settledPages.clear();
    unmappedPages.clear();
}

void testMapChanges() {
    Arena arena;
    const ArenaMemory memory(arena, 4);
    const Programs programs;
    PagesOf guest(static_cast<std::size_t>(DrawPacks::CopyLimitBytes / Page) + 8u);
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    draw.stages[0].knownBuffers[0] = knownAt(guest.At(0), DrawPacks::CopyLimitBytes + 16u);
    draw.stages[0].knownBuffers[1] = knownAt(guest.At(4u * Page), 64);
    setReads(draw, {{Targets + 0x10000000u, 100}});
    const auto packed = writer.Add(draw, indexed());
    Expect(static_cast<bool>(packed), "a draw is packed before the memory map changes");
    if (!packed) return;
    const auto& pack = *packed.pack;
    const auto& entry = pack.draws[0];
    const auto touches = [&](std::uint64_t begin, std::uint64_t end) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> change{{{begin, end}}};
        return DrawPacks::TouchedBy(pack, 1u, change);
    };
    Expect(!DrawPacks::TouchedBy(pack, 1u, {}) && DrawPacks::TouchedBy(pack, 0u, {}), "no change touches no block, and a block without draws is never kept");
    Expect(!touches(0x10u, 0x20u), "a change elsewhere leaves a block alone");
    bool found = true;
    const auto each = [&](const auto& ranges, std::size_t count) {
        for (std::size_t at = 0; at < count; ++at) {
            const std::uint64_t first = ranges[at].address, end = ranges[at].address + ranges[at].bytes;
            if (first != end) found = found && touches(first, first + 1u) && touches(end - 1u, end) && touches(first - 1u, end + 1u);
        }
    };
    each(pack.spans, entry.spansEnd);
    each(pack.reads, entry.readsEnd);
    each(pack.pages, entry.pagesEnd);
    each(pack.constants, entry.constantsEnd);
    Expect(found && entry.spansEnd != 0u && entry.readsEnd != 0u && entry.constantsEnd >= 2u, "a change in any memory of a block touches it, at its first and at its last byte");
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
    checks = 4;
    writer.Close();
    joins(false, "a closed pack isn't continued");
    Expect(last.pack->stamp == 9u && last.pack->epoch == 4u, "a pack notes the changes and checks before its copies");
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

std::shared_ptr<int> pipelineOwner = std::make_shared<int>(0);

void publishPipeline(const Resolve::ResolvedDraw& draw, std::uint64_t shape = 9u) {
    auto found = std::make_unique<RecordAhead::FoundPipeline>();
    found->device = 1u;
    found->heap = 2u;
    found->hash = shape;
    found->pipeline = pipelineOwner;
    found->shape = shape;
    draw.aheadPipeline.Publish(std::move(found));
}

struct Added {
    std::shared_ptr<const Resolve::ResolvedDraw> draw;
    Pm4::DrawParameters parameters;
    Reference reference;
};

Added addNoted(Writer& writer, Resolve::ResolvedDraw draw, const Pm4::DrawParameters& parameters, bool found = true) {
    auto held = std::make_shared<const Resolve::ResolvedDraw>(std::move(draw));
    if (found) publishPipeline(*held);
    Added added{held, parameters, writer.Add(*held, parameters)};
    writer.NoteCall(added.reference, held, parameters);
    return added;
}

void testCalls() {
    Arena arena;
    const ArenaMemory memory(arena, 4);
    Writer writer(arena, TestMemory);
    const Programs programs;
    PagesOf pages(4);
    const auto make = [&](std::uint32_t seed) {
        auto draw = makeDraw(programs, seed);
        setReads(draw, {{pages.At(0), 64}});
        draw.operation.structure = {seed + 100u, 4u, seed, 0u, 0u};
        return draw;
    };
    const auto callOf = [](const Added& added) { return added.reference.pack->calls[added.reference.index]; };
    auto parameters = indexed();
    parameters.firstVertex = 5;
    parameters.firstInstance = 6;
    const auto first = addNoted(writer, make(1), parameters);
    const auto second = addNoted(writer, make(2), parameters);
    Expect(first.reference.pack == second.reference.pack, "both draws share a pack");
    Expect(callOf(first).plain && !callOf(first).follows, "the first draw of a pack follows nothing");
    Expect(callOf(second).plain && callOf(second).follows, "a draw with other data follows the one before");
    const auto call = callOf(second);
    Expect(call.count == 300u && call.instances == 1u && call.indexSize == 2u && call.firstVertex == 5u && call.firstInstance == 6u, "a pack says what is drawn");
    Expect(call.run == 4u && call.position == 2u && call.key == 102u, "a pack names the place of a draw in its run");
    auto other = make(3);
    other.state = std::make_shared<Graphics::State>(*programs.state);
    const auto third = addNoted(writer, std::move(other), parameters);
    Expect(callOf(third).plain && !callOf(third).follows, "a draw with a state of its own is looked at");
    auto later = make(4);
    later.state = third.draw->state;
    ++later.operation.barrierEpoch;
    const auto fourth = addNoted(writer, std::move(later), parameters);
    Expect(callOf(fourth).plain && !callOf(fourth).follows, "a draw behind a step is looked at");
    auto kept = make(5);
    kept.state = third.draw->state;
    kept.operation.barrierEpoch = fourth.draw->operation.barrierEpoch;
    kept.stages[1].owners.push_back(std::make_shared<int>(1));
    const auto fifth = addNoted(writer, std::move(kept), parameters);
    Expect(callOf(fifth).plain && !callOf(fifth).follows, "a draw that keeps something else alive is looked at");
    auto unfound = make(6);
    unfound.state = third.draw->state;
    unfound.operation.barrierEpoch = fourth.draw->operation.barrierEpoch;
    const auto sixth = addNoted(writer, std::move(unfound), parameters, false);
    Expect(!callOf(sixth).plain, "a draw without its pipeline stays with the recorder");
    auto after = make(7);
    after.state = third.draw->state;
    after.operation.barrierEpoch = fourth.draw->operation.barrierEpoch;
    const auto seventh = addNoted(writer, std::move(after), parameters);
    Expect(callOf(seventh).plain && !callOf(seventh).follows, "and nothing follows it");
    auto writes = make(8);
    writes.state = third.draw->state;
    writes.operation.barrierEpoch = fourth.draw->operation.barrierEpoch;
    writes.uses.push_back({pages.At(Page), 32, true});
    writes.imageBegin = writes.uses.size();
    DrawChain::CollectReadPages(writes);
    const auto eighth = addNoted(writer, std::move(writes), parameters);
    Expect(!eighth.reference || !callOf(eighth).plain, "a draw that writes memory stays with the recorder");
}

struct Issued {
    char what = 0;
    std::uint32_t first = 0;
    std::uint64_t handle = 0;
    std::vector<std::uint32_t> values;
    std::vector<std::byte> bytes;
};

std::vector<Issued> issued;

VKAPI_ATTR void VKAPI_CALL takeSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, std::uint32_t first, std::uint32_t, const VkDescriptorSet* sets, std::uint32_t count, const std::uint32_t* offsets) {
    issued.push_back({'s', first, (std::uint64_t)sets[0], {offsets, offsets + count}, {}});
}

VKAPI_ATTR void VKAPI_CALL takePush(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags stages, std::uint32_t offset, std::uint32_t size, const void* values) {
    const auto* const bytes = static_cast<const std::byte*>(values);
    issued.push_back({'p', offset, stages, {}, {bytes, bytes + size}});
}

VKAPI_ATTR void VKAPI_CALL takeVertices(VkCommandBuffer, std::uint32_t first, std::uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
    Issued out{'v', first, (std::uint64_t)buffers[0], {}, {}};
    for (std::uint32_t index = 0; index < count; ++index) out.values.push_back(static_cast<std::uint32_t>(offsets[index]));
    issued.push_back(std::move(out));
}

VKAPI_ATTR void VKAPI_CALL takeIndices(VkCommandBuffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) {
    issued.push_back({'i', static_cast<std::uint32_t>(type), (std::uint64_t)buffer, {static_cast<std::uint32_t>(offset)}, {}});
}

VKAPI_ATTR void VKAPI_CALL takeDraw(VkCommandBuffer, std::uint32_t count, std::uint32_t instances, std::uint32_t first, std::uint32_t firstInstance) {
    issued.push_back({'d', 0u, 0u, {count, instances, first, firstInstance}, {}});
}

VKAPI_ATTR void VKAPI_CALL takeIndexed(VkCommandBuffer, std::uint32_t count, std::uint32_t instances, std::uint32_t firstIndex, std::int32_t first, std::uint32_t firstInstance) {
    issued.push_back({'x', firstIndex, 0u, {count, instances, static_cast<std::uint32_t>(first), firstInstance}, {}});
}

constexpr CommandEncoder::DrawCalls TakenCalls{&takeSets, &takePush, &takeVertices, &takeIndices, &takeDraw, &takeIndexed};

void testBlocks() {
    constexpr std::uint32_t Count = 5;
    constexpr std::uint64_t Large = 0x770000000ull;
    constexpr std::uint64_t Input = 0x660000000ull;
    constexpr std::uint32_t WordsAt = 0x4000;
    Arena arena;
    ArenaMemory memory(arena, 8);
    Writer writer(arena, TestMemory);
    const Programs programs;
    constexpr std::size_t LargeBytes = static_cast<std::size_t>(DrawPacks::CopyLimitBytes) + 64u;
    constexpr std::size_t LargePages = static_cast<std::size_t>(DrawPacks::CopyLimitBytes / Page) + 2u;
    PagesOf pages(16u + 2u * LargePages);
    std::vector<Added> draws;
    for (std::uint32_t index = 0; index < Count; ++index) {
        auto draw = makeDraw(programs, 1000u * std::min(index, 3u));
        for (std::uint32_t at = 0; at < VertexKnown; ++at) draw.stages[0].knownBuffers[at] = knownAt(pages.At(index * 512u + at * 256u), 200u);
        draw.stages[1].knownBuffers[0] = knownAt(pages.At((8u + (index % 2u) * LargePages) * Page), LargeBytes);
        draw.stages[1].knownBuffers[2] = knownAt(pages.At(5u * Page + index * 128u), 100u, true);
        setReads(draw, {{pages.At(0), Page}});
        auto parameters = indexed(Vertices + 0x100000u + (index / 2u) * 0x1000u, 300u + index);
        parameters.firstInstance = index;
        if (index == 4u) parameters.indexed = false;
        draws.push_back(addNoted(writer, std::move(draw), parameters));
    }
    const auto pack = draws.front().reference.pack;
    for (std::uint32_t index = 0; index < Count; ++index) Expect(draws[index].reference.pack == pack && draws[index].reference.index == index && pack->calls[index].plain && pack->calls[index].follows == (index != 0u), "the draws of a block stand behind each other in one pack");
    EncodedDraws::Setup setup;
    Expect(DrawPacks::LayOut(*draws.front().draw, Alignment, setup.layout), "a block can be laid out");
    setup.sets = {(VkDescriptorSet)0x100ull, (VkDescriptorSet)0x200ull};
    setup.setCount = 2u;
    for (std::uint32_t index = 0; index < setup.layout.blockCount; ++index) ++setup.offsets[setup.layout.blocks[index].set];
    setup.pushCount = 2u;
    setup.pushes = {VkPushConstantRange{VK_SHADER_STAGE_VERTEX_BIT, 0, 128}, VkPushConstantRange{VK_SHADER_STAGE_FRAGMENT_BIT, 128, 128}};
    const std::vector<std::uint32_t> slots{0xa1u, 0xa2u, 0xa3u, 0xa4u, 0xb1u, 0xb2u};
    setup.slots = {4u, 2u, 0u, 0u};
    auto expander = std::make_unique<EncodedDraws::Expander>();
    expander->Open(3, setup, slots);
    expander->Take(1, pack);
    std::vector<EncodedDraws::Place> places;
    std::vector<EncodedDraws::Input> inputs;
    for (std::uint32_t index = 0; index < Count; ++index) {
        const auto& entry = pack->draws[index];
        for (auto at = entry.knownBegin; at < entry.copiedBegin; ++at) places.push_back({pack->known[at].constant, Large + pack->known[at].constant * 0x10000ull});
        for (std::uint32_t at = 0; at < entry.vertexCount + (entry.indexed ? 1u : 0u); ++at) {
            const auto span = pack->inputs[entry.inputsBegin + at].span;
            inputs.push_back({span, Input + span * 0x100ull, span * 0x1000ull});
        }
    }
    Expect(!places.empty(), "large constants are left to the recorder");
    expander->Put(1, places, inputs);
    const auto stride = static_cast<std::uint32_t>((setup.layout.wordBytes + Alignment - 1u) / Alignment * Alignment);
    std::vector<std::byte> ring(WordsAt + stride * Count);
    const auto bytesOf = [&](std::uint32_t index) {
        std::vector<std::byte> bytes(setup.layout.Bytes());
        DrawPacks::FillWords(*draws[index].draw, setup.layout, bytes);
        std::memcpy(bytes.data() + setup.layout.stages[0].slots, slots.data(), 16u);
        std::memcpy(bytes.data() + setup.layout.stages[1].slots, slots.data() + 4u, 8u);
        for (std::size_t stage = 0; stage < 2u; ++stage) {
            const auto& known = draws[index].draw->stages[stage].knownBuffers;
            for (std::size_t at = 0; at < known.size(); ++at) {
                const auto found = std::ranges::find_if(pack->constants, [&](const auto& constant) { return constant.address == known[at].address && constant.bytes == known[at].bytes; });
                const auto constant = static_cast<std::uint32_t>(found - pack->constants.begin());
                const auto device = known[at].empty ? Zero : found->device != 0u ? found->device : Large + constant * 0x10000ull;
                const std::array<std::uint32_t, 3> words{static_cast<std::uint32_t>(device), static_cast<std::uint32_t>(device >> 32u), static_cast<std::uint32_t>(known[at].bytes)};
                for (const auto place : setup.layout.stages[stage].known) {
                    if (place != DrawPacks::NoPlace) std::memcpy(bytes.data() + place + at * 16u, words.data(), sizeof(words));
                }
            }
        }
        return bytes;
    };
    EncodedDraws::Block block;
    block.commands = (VkCommandBuffer)0x5;
    block.words = ring.data() + WordsAt;
    block.wordsAt = WordsAt;
    block.stride = stride;
    block.setup = 3;
    block.pack = 1;
    block.first = 0;
    block.count = Count;
    issued.clear();
    expander->Draw(block, TakenCalls);
    std::size_t at = 0;
    const auto next = [&](char what) -> const Issued* { return at < issued.size() && issued[at].what == what ? &issued[at++] : nullptr; };
    std::vector<std::byte> lastPush;
    std::pair<std::uint64_t, std::uint64_t> lastIndex{};
    std::uint32_t pushed = 0;
    for (std::uint32_t index = 0; index < Count; ++index) {
        const auto bytes = bytesOf(index);
        const auto& entry = pack->draws[index];
        Expect(std::equal(bytes.begin() + setup.layout.wordsBegin, bytes.end(), ring.begin() + WordsAt + index * stride), "the words of every draw lie in the ring");
        std::array<std::vector<std::uint32_t>, 2> offsets;
        for (std::uint32_t slot = 0; slot < setup.layout.blockCount; ++slot) offsets[setup.layout.blocks[slot].set].push_back(WordsAt + index * stride + setup.layout.blocks[slot].at - setup.layout.wordsBegin);
        for (std::uint32_t set = 0; set < 2u; ++set) {
            const auto* bound = next('s');
            Expect(bound != nullptr && bound->handle == (set == 0u ? 0x100u : 0x200u) && bound->values == offsets[set], "every draw reads its own words");
        }
        std::vector<std::byte> push(256);
        std::copy_n(bytes.begin(), setup.layout.pushBytes, push.begin());
        for (std::uint32_t range = 0; range < 2u; ++range) {
            if (index != 0u && std::equal(push.begin() + range * 128, push.begin() + (range + 1u) * 128, lastPush.begin() + range * 128)) continue;
            const auto* made = next('p');
            Expect(made != nullptr && made->first == range * 128u && std::equal(made->bytes.begin(), made->bytes.end(), push.begin() + range * 128), "changed push data is pushed");
            ++pushed;
        }
        lastPush = push;
        if (index == 0u) {
            const auto* bound = next('v');
            Expect(bound != nullptr && bound->values.size() == 2u && bound->values[1] == bound->values[0] + 12u, "vertex buffers are bound once");
        }
        const auto& call = pack->calls[index];
        if (entry.indexed) {
            const auto& input = pack->inputs[entry.inputsBegin + entry.vertexCount];
            const std::pair<std::uint64_t, std::uint64_t> place{Input + input.span * 0x100ull, input.span * 0x1000ull + input.offset};
            if (index == 0u || place != lastIndex) {
                const auto* bound = next('i');
                Expect(bound != nullptr && bound->handle == place.first && bound->values.front() == place.second && bound->first == VK_INDEX_TYPE_UINT16, "an index buffer is bound when it changes");
            }
            lastIndex = place;
        }
        const auto* made = next(entry.indexed ? 'x' : 'd');
        Expect(made != nullptr && made->values == std::vector<std::uint32_t>{300u + index, 1u, call.firstVertex, index}, "every draw is made with its own numbers");
    }
    Expect(at == issued.size(), "nothing else is issued");
    Expect(pushed < 2u * Count, "unchanged push data isn't pushed again");
    issued.clear();
    expander->Take(1, pack);
    expander->Put(1, {}, inputs);
    block.first = 1;
    block.count = 1;
    block.patched = true;
    expander->Draw(block, TakenCalls);
    const auto alone = bytesOf(1);
    const auto known = setup.layout.stages[1].known[0] - setup.layout.wordsBegin;
    Expect(wordAt(std::span<const std::byte>(ring).subspan(WordsAt), known) == 0u && wordAt(alone, setup.layout.stages[1].known[0]) != 0u, "places of a pack taken anew are forgotten");
    const auto copied = pack->known[pack->draws[1].copiedBegin];
    const EncodedDraws::Place moved{copied.constant, 0x5500000000ull};
    expander->Put(1, std::span(&moved, 1u), {});
    issued.clear();
    expander->Draw(block, TakenCalls);
    const auto found = std::ranges::find(issued, 'p', &Issued::what);
    Expect(copied.at < 128u && found != issued.end() && wordAt(found->bytes, copied.at + 4u) == 0x55u, "a constant that changed after its copy is read from its new place");
    Expect(expander->Compared() == 0u, "nothing is compared unasked");
    EncodedDraws::Drawn drawn;
    std::copy_n(found->bytes.begin(), found->bytes.size(), drawn.push.begin());
    drawn.vertexCount = 2;
    const auto& entry = pack->draws[1];
    for (std::uint32_t input = 0; input < 3u; ++input) {
        const auto& held = pack->inputs[entry.inputsBegin + input];
        const auto buffer = (VkBuffer)(Input + held.span * 0x100ull);
        const auto offset = held.span * 0x1000ull + held.offset;
        if (input < 2u) {
            drawn.vertexBuffers[input] = buffer;
            drawn.vertexOffsets[input] = offset;
        } else {
            drawn.indexBuffer = buffer;
            drawn.indexOffset = offset;
            drawn.indexType = VK_INDEX_TYPE_UINT16;
        }
    }
    const auto words = std::span<const std::byte>(ring).subspan(WordsAt, setup.layout.wordBytes);
    const std::vector<std::byte> copy(words.begin(), words.end());
    block.compared = true;
    expander->Expect(drawn, copy);
    expander->Draw(block, TakenCalls);
    Expect(expander->Compared() == 1u && expander->Differed() == 0u, "a block equal to the usual way isn't reported");
    ++drawn.indexOffset;
    expander->Expect(drawn, copy);
    expander->Draw(block, TakenCalls);
    Expect(expander->Compared() == 2u && expander->Differed() == 1u, "a difference is counted");
}

void testPlacesOfThePack() {
    Arena arena;
    const ArenaMemory memory(arena, 4);
    const Programs programs;
    constexpr std::size_t LargeBytes = static_cast<std::size_t>(DrawPacks::CopyLimitBytes) + 64u;
    PagesOf guest(static_cast<std::size_t>(DrawPacks::CopyLimitBytes / Page) + 8u);
    Writer writer(arena, TestMemory);
    auto draw = makeDraw(programs);
    draw.stages[0].knownBuffers[0] = knownAt(guest.At(0), 64);
    draw.stages[1].knownBuffers[0] = knownAt(guest.At(4u * Page), LargeBytes);
    setReads(draw, {});
    const auto added = addNoted(writer, std::move(draw), indexed());
    Expect(added.reference && writer.AnswerMemory(added.reference), "a draw with constants in the mirror is answered");
    if (!added.reference) return;
    const auto& pack = *added.reference.pack;
    EncodedDraws::Setup setup;
    Expect(DrawPacks::LayOut(*added.draw, Alignment, setup.layout), "it can be laid out");
    setup.pushCount = 1u;
    setup.pushes[0] = VkPushConstantRange{VK_SHADER_STAGE_VERTEX_BIT, 0, 128};
    auto expander = std::make_unique<EncodedDraws::Expander>();
    expander->Open(0, setup, {});
    expander->Take(2, added.reference.pack);
    const auto stride = static_cast<std::uint32_t>((setup.layout.wordBytes + Alignment - 1u) / Alignment * Alignment);
    std::vector<std::byte> ring(stride);
    EncodedDraws::Block block;
    block.words = ring.data();
    block.stride = stride;
    block.pack = 2;
    block.count = 1;
    const auto drawn = [&](std::uint64_t handle, std::uint64_t vertices, std::uint64_t constant) {
        issued.clear();
        expander->Draw(block, TakenCalls);
        const auto bound = std::ranges::find(issued, 'v', &Issued::what);
        const auto at = setup.layout.stages[1].known[0] - setup.layout.wordsBegin;
        return bound != issued.end() && bound->values.front() == static_cast<std::uint32_t>(vertices) && (handle == 0u || std::ranges::find(issued, 'i', &Issued::what)->handle == handle) && (wordAt(ring, at) | (std::uint64_t{wordAt(ring, at + 4u)} << 32u)) == constant;
    };
    const auto span = pack.inputs[0].span;
    Expect(drawn(MirrorHandle, pack.spans[span].address + pack.inputs[0].offset - Page, Mirror + guest.At(4u * Page)), "the encoder takes places nobody sent from the pack");
    const EncodedDraws::Input input{span, 0x88u, 0x4000u};
    const auto constant = pack.known[pack.draws[0].knownBegin].constant;
    const EncodedDraws::Place place{constant, 0x990000000ull};
    expander->Put(2, std::span(&place, 1u), std::span(&input, 1u));
    Expect(drawn(0u, 0x4000u + pack.inputs[0].offset, 0x990000000ull), "a place that was sent comes first");
}

int main() {
    testCalls();
    testBlocks();
    testPlacesOfThePack();
    testWordsAndInputs();
    testLeftToRecorder();
    testRuns();
    testAnswers();
    testMapChanges();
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
