#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "../ViewedGuestBlock.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <numeric>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;
namespace Record = AgcDriver::Unified::Record;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t Texels = Width * Height;
constexpr std::uint32_t Textures = 96;
constexpr std::uint32_t TwoShaped = 32;
constexpr std::uint32_t Views = Textures + TwoShaped;
constexpr std::uint32_t Versions = 10;
constexpr std::array<std::uint32_t, 2> Records{6u, 40u};
constexpr std::uint32_t Shapes = static_cast<std::uint32_t>(Records.size());
constexpr std::uint32_t Tables = Versions * Shapes;
constexpr std::uint32_t MostRecords = 40;
constexpr std::uint32_t Cycling = 2;
constexpr std::uint32_t Phases = 10;
constexpr std::uint32_t Jobs = Tables + 24u;
constexpr std::uint32_t Rings = 3;
constexpr std::uint32_t Stride = 32;
constexpr std::size_t TextureStride = 0x4000;
constexpr std::size_t TableStride = 0x800;
constexpr std::size_t JobStride = 0x800;
constexpr std::size_t OutputAt = 0x400;
constexpr std::size_t KeysAt = 0x100;
constexpr std::size_t TablesOffset = Textures * TextureStride;
constexpr std::size_t JobsOffset = (TablesOffset + Tables * TableStride + 0xffffu) & ~std::size_t{0xffff};
constexpr std::size_t RingStride = (Jobs * JobStride + 0xffffu) & ~std::size_t{0xffff};
constexpr std::size_t BlockBytes = JobsOffset + Rings * RingStride;

enum class Kind { Look, Copy, Store };
enum class Content { Memory, Drawn, WrittenOverDrawn };

alignas(256) std::array<std::uint32_t, 64> LookCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x8f128511u, 0xf42c0802u, 0x24000000u, 0x360200bfu, 0x7e040280u, 0x7e080280u, 0x7e0a0280u,
    0x7e0c0280u, 0x7e0e02f2u, 0xf0080108u, 0x00080401u, 0xbf8c0000u, 0x7e120202u, 0x34101286u, 0x4a101100u,
    0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};
alignas(256) std::array<std::uint32_t, 64> StoreCode{
    0x7e020d00u, 0x082802f7u, 0x7e3c0300u, 0x7e3e0280u, 0xf0201108u, 0x0001141eu, 0xbf810000u,
};
alignas(256) std::array<std::uint32_t, 64> WideStoreCode{
    0x7e020d00u, 0x082802f6u, 0x7e3c0300u, 0x7e3e0280u, 0xf0201108u, 0x0001141eu, 0xbf810000u,
};
alignas(64) std::atomic<std::uint32_t> Finished{0};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};
std::array<Header, 3> Headers{};

using Picture = std::array<float, Texels>;

struct Job {
    Kind kind = Kind::Look;
    std::uint32_t table = 0;
    std::uint32_t record = 0;
    std::uint32_t view = 0;
    bool half = false;
};

struct World {
    std::array<Picture, Textures> pictures{};
    std::array<Content, Textures> contents{};
    std::array<std::uint32_t, Textures> drawnView{};
    std::array<bool, Textures> everDrawn{};
    std::array<std::array<std::uint32_t, MostRecords>, Tables> records{};
};

std::uint64_t addressOf(const void* data) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data)); }
std::uint32_t low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
std::uint32_t high(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }
std::uint32_t shapeOf(std::uint32_t table) { return table / Versions; }
std::uint32_t textureOf(std::uint32_t view) { return view < Textures ? view : view - Textures; }
bool isWide(std::uint32_t view) { return view >= Textures; }
bool cycles(std::uint32_t table) { return table % Versions < Cycling; }

void append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

void makePrograms() {
    const std::array codes{LookCode.data(), StoreCode.data(), WideStoreCode.data()};
    const std::array sizes{28u, 7u, 7u};
    for (std::size_t index = 0; index < codes.size(); ++index) {
        auto& header = Headers[index];
        header.shader.file_header = 0x34333231u;
        header.shader.version = 0x18u;
        header.shader.header_size = sizeof(Header);
        header.shader.shader_size = sizes[index] * static_cast<std::uint32_t>(sizeof(std::uint32_t));
        header.shader.code = codes[index];
        header.shader.type = 0;
        header.shader.user_data = &header.userData;
        AgcDriverRegisterShader_nid_postfix(&header.shader);
    }
}

class GuestBlock {
public:
    GuestBlock() {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(BlockBytes);
#endif
        Require(block != nullptr, "table storm: cannot allocate a guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }
    ~GuestBlock() { GuestAllocations::Mutation().Remove(block); }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint8_t* Texture(std::uint32_t texture) const { return block + texture * TextureStride; }
    [[nodiscard]] std::uint8_t* Table(std::uint32_t table) const { return block + TablesOffset + table * TableStride; }
    [[nodiscard]] std::uint8_t* Job(std::uint32_t submission, std::uint32_t job) const { return block + JobsOffset + submission % Rings * RingStride + job * JobStride; }

private:
    std::uint8_t* block = nullptr;
};

[[nodiscard]] std::array<std::uint32_t, 8> imageOf(const GuestBlock& block, std::uint32_t view) {
    constexpr std::uint32_t Format32Float = 22;
    constexpr std::uint32_t Type2D = 9;
    const auto address = addressOf(block.Texture(textureOf(view)));
    const auto width = isWide(view) ? Width * 2u : Width;
    const auto height = isWide(view) ? Height / 2u : Height;
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format32Float << 20u) | (((width - 1u) & 3u) << 30u), ((width - 1u) >> 2u) | ((height - 1u) << 14u) | (1u << 31u), 0xfacu | (Type2D << 28u), 0u, 0u, 0u, 0u};
}

[[nodiscard]] std::array<std::uint32_t, 4> bufferOf(const void* base, std::uint32_t bytes) {
    const auto address = addressOf(base);
    return {low(address), high(address) & 0xffffu, bytes, 0x31016facu};
}

void pointRecord(const GuestBlock& block, World& world, std::uint32_t table, std::uint32_t record, std::uint32_t view) {
    const auto image = imageOf(block, view);
    static_assert(sizeof(image) == Stride);
    std::memcpy(block.Table(table) + record * Stride, image.data(), sizeof(image));
    world.records[table][record] = view;
}

void paint(const GuestBlock& block, World& world, std::uint32_t texture, float value) {
    auto& picture = world.pictures[texture];
    for (std::uint32_t texel = 0; texel < Texels; ++texel) picture[texel] = value + static_cast<float>(texel);
    std::memcpy(block.Texture(texture), picture.data(), sizeof(picture));
}

[[nodiscard]] bool checksOverDrawn() {
    static const bool checks = std::getenv("AGC_STORM_OVER_DRAWN") != nullptr;
    return checks;
}

[[nodiscard]] std::uint32_t numberFrom(const char* name, std::uint32_t usual) {
    const char* value = std::getenv(name);
    return value != nullptr ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10)) : usual;
}

[[nodiscard]] Picture lookedUp(const Picture& picture) {
    Picture out{};
    for (std::uint32_t lane = 0; lane < Width; ++lane) out[lane * 4u] = picture[lane], out[lane * 4u + 3u] = 1.0f;
    return out;
}

void appendJob(std::vector<std::uint32_t>& commands, const GuestBlock& block, std::uint32_t submission, std::uint32_t place, const Job& job) {
    auto* const memory = block.Job(submission, place);
    const auto code = addressOf(job.kind != Kind::Store ? LookCode.data() : isWide(job.view) ? WideStoreCode.data() : StoreCode.data());
    std::array<std::uint32_t, 16> user{};
    std::uint32_t count = 2;
    if (job.kind == Kind::Store) {
        std::ranges::copy(imageOf(block, job.view), user.begin() + 4);
        count = 16;
    } else {
        const auto records = Records[shapeOf(job.table)];
        std::array<std::uint32_t, MostRecords> keys{};
        for (std::uint32_t record = 0; record < records; ++record) keys[record] = record;
        std::swap(keys[0], keys[job.record]);
        std::array<std::uint32_t, 12> srt{};
        std::ranges::copy(bufferOf(block.Table(job.table), records * Stride), srt.begin());
        std::ranges::copy(bufferOf(memory + KeysAt, records * static_cast<std::uint32_t>(sizeof(std::uint32_t))), srt.begin() + 4);
        std::ranges::copy(bufferOf(job.kind == Kind::Copy ? block.Texture(textureOf(job.view)) : memory + OutputAt, job.kind == Kind::Copy && job.half ? sizeof(Picture) / 2u : sizeof(Picture)), srt.begin() + 8);
        std::memcpy(memory, srt.data(), sizeof(srt));
        std::memcpy(memory + KeysAt, keys.data(), sizeof(keys));
        std::ranges::fill_n(reinterpret_cast<float*>(memory + OutputAt), Texels, -1.0f);
        user[0] = low(addressOf(memory));
        user[1] = high(addressOf(memory));
    }
    append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(code >> 8u)});
    append(commands, 0x76, {0x20d, static_cast<std::uint32_t>(code >> 40u) & 0xffu});
    append(commands, 0x76, {0x207, Width});
    append(commands, 0x76, {0x208, 1u});
    append(commands, 0x76, {0x209, 1u});
    append(commands, 0x76, {0x213, (count << 1u) | 0x80u});
    for (std::uint32_t word = 0; word < count; ++word) append(commands, 0x76, {0x240 + word, user[word]});
    append(commands, 0x15, {1u, 1u, 1u, 0x41u});
}

void appendBarrier(std::vector<std::uint32_t>& commands) {
    append(commands, 0x46, {0x407u});
    append(commands, 0x58, {0x02007fc0u, 0u, 0u, 0u, 0u, 10u, 0x200u});
}

void awaitFinished(std::uint32_t submission) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (Finished.load(std::memory_order_acquire) < submission) {
        Require(std::chrono::steady_clock::now() < until, "submission " + std::to_string(submission) + " did not finish");
        std::this_thread::yield();
    }
}

class Storm {
public:
    explicit Storm(std::uint32_t seed) : random(seed) {
        for (std::uint32_t texture = 0; texture < Textures; ++texture) paint(block, world, texture, static_cast<float>(texture) * 1000.0f);
        if (const auto traced = numberFrom("AGC_STORM_TRACE", Textures); traced < Textures) std::printf("trace: picture %u at 0x%llx\n", traced, static_cast<unsigned long long>(addressOf(block.Texture(traced))));
        for (std::uint32_t table = 0; table < Tables; ++table) {
            const auto first = anyTextures();
            for (std::uint32_t record = 0; record < Records[shapeOf(table)]; ++record) pointRecord(block, world, table, record, first[record]);
            for (std::uint32_t phase = 0; cycles(table) && phase < Phases; ++phase) round[table][phase] = anyTextures();
        }
    }

    void Submit(std::uint32_t stamp, bool changes) {
        if (changes) change();
        const auto submission = stamp - 1u;
        for (std::uint32_t table = 0; table < Tables; ++table) {
            for (std::uint32_t record = 0; cycles(table) && record < Records[shapeOf(table)]; ++record) pointRecord(block, world, table, record, round[table][submission % Phases][record]);
        }
        std::vector<Job> jobs;
        for (std::uint32_t table = 0; table < Tables; ++table) jobs.push_back({Kind::Look, table, below(Records[shapeOf(table)]), 0u});
        for (std::uint32_t extra = 0; changes && extra < Jobs - Tables; ++extra) {
            const auto table = below(Tables);
            const auto pick = below(4u);
            const Job job{pick == 0u ? Kind::Copy : pick == 1u ? Kind::Store : Kind::Look, table, below(Records[shapeOf(table)]), below(Views), below(2u) != 0u};
            jobs.insert(jobs.begin() + static_cast<std::ptrdiff_t>(below(static_cast<std::uint32_t>(jobs.size()) + 1u)), job);
        }
        auto& commands = held[submission % Rings];
        auto& wanted = expected[submission % Rings];
        commands.clear();
        wanted.clear();
        for (std::uint32_t place = 0; place < jobs.size(); ++place) {
            auto job = jobs[place];
            const auto target = textureOf(job.view);
            const auto from = world.records[job.table][job.record];
            const bool known = shows(from);
            if (job.kind == Kind::Copy && !known) job.kind = Kind::Look;
            const bool writes = job.kind != Kind::Look;
            if (const auto traced = numberFrom("AGC_STORM_TRACE", Textures); (writes && target == traced) || (job.kind != Kind::Store && textureOf(from) == traced)) {
                std::printf("trace: submission %u job %u %s table %u record %u from view %u to view %u%s%s\n", submission, place, job.kind == Kind::Look ? "look" : job.kind == Kind::Copy ? "copy" : "store", job.table, job.record, from, job.view, job.half ? " (half)" : "", known ? "" : ", not checked");
            }
            if (writes) appendBarrier(commands);
            appendJob(commands, block, submission, place, job);
            if (writes) appendBarrier(commands);
            const auto seen = job.kind == Kind::Store ? Picture{} : lookedUp(world.pictures[textureOf(from)]);
            if (job.kind == Kind::Look && known) wanted.push_back({place, job, seen});
            if (job.kind == Kind::Copy) std::copy_n(seen.begin(), job.half ? Texels / 2u : Texels, world.pictures[target].begin());
            for (std::uint32_t texel = 0; job.kind == Kind::Store && texel < Width; ++texel) world.pictures[target][texel] = (isWide(job.view) ? 4.0f : -4.0f) - static_cast<float>(texel);
            if (job.kind == Kind::Store) world.contents[target] = Content::Drawn, world.everDrawn[target] = true;
            else if (job.kind == Kind::Copy) world.contents[target] = world.everDrawn[target] ? Content::WrittenOverDrawn : Content::Memory;
            if (writes) world.drawnView[target] = job.view;
        }
        const auto label = addressOf(&Finished);
        append(commands, 0x49, {0x06200504u, 0x20000000u, low(label), high(label), stamp, 0u, 0u});
        const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
        Require(sceAgcDriverSubmitDcb(&packet) == 0, "the submission failed");
    }

    [[nodiscard]] std::size_t Check(std::uint32_t stamp) {
        std::size_t wrong = 0;
        const auto submission = stamp - 1u;
        for (const auto& [place, job, picture] : expected[submission % Rings]) {
            Picture found{};
            AgcDriver::GuestMemory::Read(addressOf(block.Job(submission, place) + OutputAt), std::as_writable_bytes(std::span(found)), 4);
            if (std::memcmp(found.data(), picture.data(), sizeof(found)) == 0) continue;
            const auto at = static_cast<std::size_t>(std::ranges::mismatch(found, picture).in1 - found.begin());
            if (wrong++ < 8u) std::printf("submission %u, job %u: table %u record %u (view %u) gave %g at %zu, not %g\n", submission, place, job.table, job.record, world.records[job.table][job.record], static_cast<double>(found[at]), at, static_cast<double>(picture[at]));
        }
        expected[submission % Rings].clear();
        return wrong;
    }

private:
    struct Wanted {
        std::uint32_t place = 0;
        Job job;
        Picture picture{};
    };
    struct Moved {
        std::uint32_t table = 0;
        std::uint32_t record = 0;
        std::uint32_t view = 0;
    };

    [[nodiscard]] std::uint32_t below(std::uint32_t end) { return static_cast<std::uint32_t>(random() % end); }

    [[nodiscard]] bool shows(std::uint32_t view) const {
        const auto content = world.contents[textureOf(view)];
        return content == Content::Memory || (content == Content::WrittenOverDrawn ? checksOverDrawn() : world.drawnView[textureOf(view)] == view);
    }

    [[nodiscard]] std::array<std::uint32_t, MostRecords> anyTextures() {
        std::array<std::uint32_t, Views> all{};
        std::iota(all.begin(), all.end(), 0u);
        std::ranges::shuffle(all, random);
        std::array<std::uint32_t, MostRecords> picked{};
        std::copy_n(all.begin(), picked.size(), picked.begin());
        return picked;
    }

    [[nodiscard]] bool holds(std::uint32_t table, std::uint32_t view) const {
        const auto held = std::span(world.records[table]).first(Records[shapeOf(table)]);
        return std::ranges::find(held, view) != held.end();
    }

    void change() {
        for (std::uint32_t count = below(4u); count != 0u; --count) {
            const auto texture = below(Textures);
            const auto value = static_cast<float>(below(1u << 20u));
            if (world.contents[texture] == Content::Drawn && !checksOverDrawn()) continue;
            paint(block, world, texture, value);
            world.contents[texture] = Content::Memory;
            if (texture == numberFrom("AGC_STORM_TRACE", Textures)) std::printf("trace: painted with %g\n", static_cast<double>(value));
        }
        if (!moved.empty() && below(2u) == 0u) {
            for (const auto& back : moved) {
                if (!holds(back.table, back.view)) pointRecord(block, world, back.table, back.record, back.view);
            }
            moved.clear();
        }
        for (std::uint32_t count = below(4u); count != 0u; --count) {
            const auto table = below(Tables);
            const auto record = below(Records[shapeOf(table)]);
            const auto view = below(Views);
            if (cycles(table) || holds(table, view)) continue;
            moved.push_back({table, record, world.records[table][record]});
            pointRecord(block, world, table, record, view);
        }
    }

    GuestBlock block;
    World world;
    std::array<std::array<std::array<std::uint32_t, MostRecords>, Phases>, Tables> round{};
    std::mt19937 random;
    std::vector<Moved> moved;
    std::array<std::vector<std::uint32_t>, Rings> held;
    std::array<std::vector<Wanted>, Rings> expected;
};

[[nodiscard]] std::uint64_t numberBefore(const std::string& line, const char* text) {
    const auto at = line.find(text);
    if (at == std::string::npos) return 0u;
    const auto from = line.find_last_not_of("0123456789", at - 1u);
    return std::strtoull(line.c_str() + from + 1u, nullptr, 10);
}

}

int main() {
    try {
        makePrograms();
        const auto laps = numberFrom("AGC_STORM_LAPS", 6u);
        const auto seed = numberFrom("AGC_STORM_SEED", 1u);
        constexpr std::uint32_t Changing = 60;
        constexpr std::uint32_t Settling = Phases + 4;
        constexpr std::uint32_t Quiet = Phases;
        std::uint32_t stamp = 0;
        std::size_t wrong = 0;
        std::uint64_t boundAgain = 0;
        std::uint64_t reused = 0;
        std::uint64_t changing = 0;
        std::vector<std::unique_ptr<Storm>> storms;
        for (std::uint32_t lap = 0; lap < laps && wrong == 0u; ++lap) {
            storms.push_back(std::make_unique<Storm>(lap * 7919u + seed));
            auto& storm = *storms.back();
            const auto run = [&](bool changes) {
                storm.Submit(++stamp, changes);
                awaitFinished(stamp);
                wrong += storm.Check(stamp);
            };
            for (std::uint32_t turn = 0; turn < Changing && wrong == 0u; ++turn) run(true);
            for (std::uint32_t turn = 0; turn < Settling && wrong == 0u; ++turn) run(false);
            Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
            const auto first = Record::RecordLine();
            changing += numberBefore(first, " bound (");
            if (std::getenv("AGC_STORM_REPORT") != nullptr) std::fprintf(stderr, "%s\n", first.c_str());
            for (std::uint32_t turn = 0; turn < Quiet && wrong == 0u; ++turn) run(false);
            Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
            const auto line = Record::RecordLine();
            boundAgain += numberBefore(line, " bound (");
            reused += numberBefore(line, " reused, ");
            if (std::getenv("AGC_STORM_REPORT") != nullptr) std::fprintf(stderr, "%s\n", line.c_str());
        }
        const auto counts = Loop::Counts();
        AgcDriverShutdown_nid_postfix();
        std::printf("%u laps, %llu dispatches, %llu refused, %zu wrong results; tables made while they changed %llu, made again while nothing changed %llu, reused %llu\n", laps, static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), wrong, static_cast<unsigned long long>(changing), static_cast<unsigned long long>(boundAgain), static_cast<unsigned long long>(reused));
        if (wrong != 0u || counts.refused != 0u || changing == 0u || boundAgain * 50u >= reused) return 1;
        std::puts("unified table storm tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}

#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
