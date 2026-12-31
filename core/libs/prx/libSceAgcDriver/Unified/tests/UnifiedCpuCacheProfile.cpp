#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

using namespace AgcDriver::Unified::CpuCacheProfile;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        return false;
    }
    return true;
}

std::vector<CpuTopology::CpuSet> makeTopology(std::uint32_t cores, std::uint32_t threadsPerCore, std::uint8_t domainId = 0, std::uint8_t eff = 0, std::uint8_t startCore = 0, std::uint8_t startLogical = 0) {
    std::vector<CpuTopology::CpuSet> sets;
    for (std::uint32_t c = 0; c < cores; ++c) {
        for (std::uint32_t t = 0; t < threadsPerCore; ++t) {
            const auto log = static_cast<std::uint8_t>(startLogical + c * threadsPerCore + t);
            sets.push_back({log, 0, log, static_cast<std::uint8_t>(startCore + c), eff, domainId, false});
        }
    }
    return sets;
}

std::vector<CpuTopology::CpuSet> withSystemIds(std::vector<CpuTopology::CpuSet> sets) {
    for (auto& set : sets) set.id += 256u;
    return sets;
}

bool testSmallQuadCoreNoAvx2() {
    ProbeInput input{};
    input.l1dBytes = 32768;
    input.l2Bytes = 262144;
    input.l3Bytes = std::uint64_t{6} << 20u;
    input.physicalCores = 4;
    input.logicalCores = 4;
    input.isa = {true, false, true};
    input.cpuSets = makeTopology(4, 1);
    input.domains = {{0, input.l3Bytes, 4}};

    const auto profile = Derive(input, true);
    return expect(!profile.canPinStages, "4-core CPU should not pin stages") &&
           expect(profile.tier == CpuTier::Compact, "4-core CPU is Compact tier") &&
           expect(profile.builderWorkers == 2u, "4-core CPU uses 2 builder workers") &&
           expect(profile.builderMostWatching == 0u, "4-core CPU disables builder spin-watching") &&
           expect(profile.checkHelpers == 1u, "4-core CPU caps check helpers to 1") &&
           expect(profile.fuseEncoderByDefault, "4-core CPU fuses encoder by default") &&
           expect(profile.nonTemporalStaging, "4-core 6 MiB L3 enables non-temporal staging") &&
           expect(profile.ntCopyIsa == NtCopyIsa::Sse2, "4-core SSE2-only should pick SSE2") &&
           expect(profile.ntCopyThresholdBytes == (std::size_t{256} << 10u), "4-core NT threshold 256 KiB") &&
           expect(profile.planCacheBudgetBytes == (std::size_t{4} << 20u), "4-core plan budget clamped to 4 MiB") &&
           expect(profile.prefetchDistance == 2u, "4-core prefetch enabled");
}

bool testSingleCcdX3d() {
    ProbeInput input{};
    input.l1dBytes = 32768;
    input.l2Bytes = std::uint64_t{1} << 20u;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.physicalCores = 8;
    input.logicalCores = 16;
    input.smt = true;
    input.isa = {true, true, true};
    input.cpuSets = makeTopology(8, 2);
    input.domains = {{0, input.l3Bytes, 8}};

    const auto profile = Derive(input, true);
    return expect(profile.canPinStages, "8-core X3D should pin stages") &&
           expect(profile.tier == CpuTier::HighL3, "8-core X3D is HighL3 tier") &&
           expect(profile.pCoreCount == 8u, "8-core X3D has 8 P-cores") &&
           expect(profile.builderWorkers == 6u, "8-core 16-thread X3D uses 6 builder workers") &&
           expect(profile.builderMostWatching == 2u, "8-core X3D allows 2 watching builders") &&
           expect(!profile.fuseEncoderByDefault, "8-core X3D does not fuse encoder by default") &&
           expect(!profile.nonTemporalStaging, "8-core 96 MiB X3D keeps cached staging") &&
           expect(profile.stageMasks[0] != 0 && profile.stageMasks[1] != 0 && profile.stageMasks[2] != 0, "X3D masks non-zero") &&
           expect((profile.stageMasks[0] & profile.stageMasks[1]) == 0 && (profile.stageMasks[1] & profile.stageMasks[2]) == 0 && (profile.stageMasks[0] & profile.stageMasks[2]) == 0, "X3D masks on distinct cores") &&
           expect((profile.stageMasks[0] & 0x3ull) == 0, "X3D avoids core 0") &&
           expect(profile.ntCopyIsa == NtCopyIsa::Avx2, "X3D picks AVX2") &&
           expect(profile.ntCopyThresholdBytes == (std::size_t{1} << 20u), "X3D NT threshold scales with L2 (1 MiB)") &&
           expect(profile.planCacheBudgetBytes == (std::size_t{24} << 20u), "X3D plan budget capped at 24 MiB");
}

bool testDualCcdAsymmetric() {
    ProbeInput input{};
    input.l1dBytes = 32768;
    input.l2Bytes = std::uint64_t{1} << 20u;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.physicalCores = 16;
    input.logicalCores = 32;
    input.smt = true;
    input.l3Domains = 2;
    input.isa = {true, true, true};
    auto ccd0 = makeTopology(8, 2, 0, 0, 0, 0);
    auto ccd1 = makeTopology(8, 2, 1, 0, 8, 16);
    input.cpuSets = std::move(ccd0);
    input.cpuSets.insert(input.cpuSets.end(), ccd1.begin(), ccd1.end());
    input.domains = {{0, std::uint64_t{32} << 20u, 8}, {1, std::uint64_t{96} << 20u, 8}};

    const auto profile = Derive(input, true);
    const std::uint64_t ccd0Mask = 0xffffull;
    const std::uint64_t ccd1Mask = std::uint64_t{0xffff} << 16u;
    return expect(profile.canPinStages, "16-core dual-CCD should pin") &&
           expect(profile.tier == CpuTier::DualCcd, "16-core dual-CCD is DualCcd tier") &&
           expect((profile.stageMasks[0] & ccd1Mask) != 0 && (profile.stageMasks[1] & ccd1Mask) != 0 && (profile.stageMasks[2] & ccd1Mask) != 0, "dual-CCD pins inside larger 96 MiB L3 CCD") &&
           expect(profile.builderMask != 0u && (profile.builderMask & ~ccd1Mask) == 0u, "dual-CCD pins builders inside best CCD") &&
           expect(profile.backgroundMask == ccd0Mask, "dual-CCD pins background threads onto secondary CCD");
}

bool testIntelHybrid() {
    ProbeInput input{};
    input.l1dBytes = 49152;
    input.l2Bytes = std::uint64_t{2} << 20u;
    input.l3Bytes = std::uint64_t{30} << 20u;
    input.physicalCores = 14;
    input.logicalCores = 20;
    input.smt = true;
    input.hybrid = true;
    input.isa = {true, true, true};
    auto pCores = makeTopology(6, 2, 0, 1, 0, 0);
    auto eCores = makeTopology(8, 1, 0, 0, 6, 12);
    input.cpuSets = std::move(pCores);
    input.cpuSets.insert(input.cpuSets.end(), eCores.begin(), eCores.end());
    input.domains = {{0, input.l3Bytes, 14}};

    const auto profile = Derive(input, true);
    const std::uint64_t pCoreMask = 0xfffull;
    const std::uint64_t eCoreMask = std::uint64_t{0xff} << 12u;
    if (!expect(profile.canPinStages, "Intel hybrid 6P+8E should pin") ||
        !expect(profile.tier == CpuTier::Hybrid, "Intel hybrid 6P+8E is Hybrid tier") ||
        !expect(profile.pCoreCount == 6u, "Intel hybrid 6P+8E counts 6 P-cores") ||
        !expect(profile.builderWorkers == 3u, "Intel hybrid 6P+8E uses 3 builder workers") ||
        !expect(profile.builderMostWatching == 0u, "Intel hybrid 6P+8E disables builder spin-watching") ||
        !expect(profile.nonTemporalStaging, "Intel hybrid 30 MiB L3 enables non-temporal staging") ||
        !expect((profile.stageMasks[0] & pCoreMask) != 0 && (profile.stageMasks[1] & pCoreMask) != 0 && (profile.stageMasks[2] & pCoreMask) != 0, "Intel hybrid pins only onto P-cores") ||
        !expect(profile.builderMask != 0u && (profile.builderMask & ~pCoreMask) == 0u, "Intel hybrid pins builders strictly onto P-cores") ||
        !expect(profile.backgroundMask == eCoreMask, "Intel hybrid pins background threads strictly onto E-cores") ||
        !expect(!RecorderCore(profile, withSystemIds(input.cpuSets)).has_value(), "Intel hybrid 6P+8E must not reserve a P-core")) return false;

    ProbeInput wide{};
    wide.l1dBytes = 49152;
    wide.l2Bytes = std::uint64_t{2} << 20u;
    wide.l3Bytes = std::uint64_t{36} << 20u;
    wide.physicalCores = 20;
    wide.logicalCores = 28;
    wide.smt = true;
    wide.hybrid = true;
    wide.isa = {true, true, true};
    auto wideP = makeTopology(8, 2, 0, 1, 0, 0);
    auto wideE = makeTopology(12, 1, 0, 0, 8, 16);
    wide.cpuSets = std::move(wideP);
    wide.cpuSets.insert(wide.cpuSets.end(), wideE.begin(), wideE.end());
    wide.domains = {{0, wide.l3Bytes, 20}};
    const auto wideProfile = Derive(wide, true);
    return expect(wideProfile.pCoreCount == 8u, "Intel hybrid 8P+12E counts 8 P-cores") &&
           expect(wideProfile.builderWorkers == 4u, "Intel hybrid 8P+12E uses 4 builder workers") &&
           expect(RecorderCore(wideProfile, withSystemIds(wide.cpuSets)).has_value(), "Intel hybrid 8P+12E may reserve a P-core");
}

bool testDisabledFlag() {
    ProbeInput input{};
    input.physicalCores = 8;
    input.logicalCores = 16;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.isa = {true, true, true};
    input.cpuSets = makeTopology(8, 2);
    input.domains = {{0, input.l3Bytes, 8}};

    const auto profile = Derive(input, false);
    return expect(!profile.canPinStages, "disabled disables pinning") &&
           expect(profile.ntCopyIsa == NtCopyIsa::Memcpy, "disabled forces memcpy") &&
           expect(profile.prefetchDistance == 0u, "disabled disables prefetch");
}

Profile profileOf(std::uint32_t cores, std::uint32_t threadsPerCore, bool enabled = true) {
    ProbeInput input{};
    input.physicalCores = cores;
    input.logicalCores = cores * threadsPerCore;
    input.smt = threadsPerCore > 1u;
    input.l3Bytes = std::uint64_t{96} << 20u;
    input.isa = {true, true, true};
    input.cpuSets = makeTopology(cores, threadsPerCore);
    input.domains = {{0, input.l3Bytes, cores}};
    return Derive(input, enabled);
}

bool testRecorderCore() {
    const auto profile = profileOf(8, 2);
    const auto kept = RecorderCore(profile, withSystemIds(makeTopology(8, 2)));
    if (!expect(kept.has_value(), "8 cores with two threads each keep one for the recorder")) return false;
    if (!expect(kept->chosen.logical == 14u && kept->chosen.id == 270u, "the recorder keeps the processor it is pinned to, by its system id")) return false;
    if (!expect(kept->others.size() == 14u, "the other threads keep seven whole cores")) return false;
    for (const auto id : kept->others) {
        if (!expect(id >= 256u && id != 270u && id != 271u, "neither thread of the recorder's core is left to the others")) return false;
    }
    const auto single = RecorderCore(profileOf(8, 1), withSystemIds(makeTopology(8, 1)));
    if (!expect(single.has_value() && single->others.size() == 7u, "8 cores with one thread each keep one for the recorder")) return false;
    auto wide = makeTopology(8, 2);
    const auto second = makeTopology(8, 2, 1, 0, 8, 16);
    wide.insert(wide.end(), second.begin(), second.end());
    const auto large = RecorderCore(profile, withSystemIds(wide));
    return expect(large.has_value() && large->others.size() == 30u, "processors outside the recorder's cache domain stay open to the others") &&
           expect(!RecorderCore(profileOf(6, 2), withSystemIds(makeTopology(6, 2))).has_value(), "6 cores share all of them") &&
           expect(!RecorderCore(profileOf(8, 2, false), withSystemIds(makeTopology(8, 2))).has_value(), "nothing is kept with the processor options off") &&
           expect(!RecorderCore(profile, {}).has_value(), "nothing is kept when the system names no processors");
}

bool testNonTemporalCopy() {
    constexpr std::size_t bytes = (std::size_t{256} << 10u) + 77u;
    std::vector<std::uint8_t> src(bytes + 64u);
    std::vector<std::uint8_t> dst(bytes + 64u, 0u);
    for (std::size_t i = 0; i < src.size(); ++i) src[i] = static_cast<std::uint8_t>((i * 131u + 7u) & 0xffu);

    CopyNonTemporalWith(dst.data() + 5, src.data() + 3, bytes, NtCopyIsa::Sse2, 1024u);
    for (std::size_t i = 0; i < bytes; ++i) {
        if (dst[5 + i] != src[3 + i]) return expect(false, "SSE2 non-temporal copy mismatch");
    }

    if (Current().hardware.isa.avx2) {
        std::fill(dst.begin(), dst.end(), 0u);
        CopyNonTemporalWith(dst.data() + 13, src.data() + 9, bytes, NtCopyIsa::Avx2, 1024u);
        for (std::size_t i = 0; i < bytes; ++i) {
            if (dst[13 + i] != src[9 + i]) return expect(false, "AVX2 non-temporal copy mismatch");
        }
    }
    return true;
}

bool testSimdScans() {
    constexpr std::size_t size = 259;
    std::vector<std::uint8_t> bytes(size + 32u, 0x3cu);
    for (const bool avx2 : {false, true}) {
        if (avx2 && !Current().hardware.isa.avx2) continue;
        if (!expect(AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual match")) return false;
        if (!expect(AllBytesEqualWith(bytes.data() + 7, size - 7u, 0x3cu, avx2), "AllBytesEqual unaligned match")) return false;
        bytes[0] = 0x11u;
        if (!expect(!AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual first byte mismatch")) return false;
        bytes[0] = 0x3cu;
        bytes[130] = 0x22u;
        if (!expect(!AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual middle mismatch")) return false;
        bytes[130] = 0x3cu;
        bytes[size - 1u] = 0x44u;
        if (!expect(!AllBytesEqualWith(bytes.data(), size, 0x3cu, avx2), "AllBytesEqual last byte mismatch")) return false;
        bytes[size - 1u] = 0x3cu;
    }

    std::vector<std::uint64_t> words(19, 0ull);
    for (const bool avx2 : {false, true}) {
        if (avx2 && !Current().hardware.isa.avx2) continue;
        if (!expect(!AnyBitSet64With(words.data(), words.size(), avx2), "AnyBitSet64 all zero")) return false;
        words[11] = 1ull << 42u;
        if (!expect(AnyBitSet64With(words.data(), words.size(), avx2), "AnyBitSet64 middle bit")) return false;
        words[11] = 0ull;
        words[18] = 1ull;
        if (!expect(AnyBitSet64With(words.data(), words.size(), avx2), "AnyBitSet64 tail bit")) return false;
        words[18] = 0ull;
    }
    return true;
}

bool testChangedWords() {
    std::mt19937 random(23u);
    std::vector<std::uint8_t> now(4096u + 5u);
    for (auto& byte : now) byte = static_cast<std::uint8_t>(random());
    for (std::uint32_t round = 0; round < 400u; ++round) {
        const std::size_t groups = 1u + random() % 16u;
        const std::size_t shift = random() % 5u;
        auto before = now;
        std::vector<std::uint64_t> expected(groups);
        for (std::uint32_t change = round % 4u == 0u ? 0u : random() % 200u; change != 0u; --change) {
            const auto at = random() % (groups * 256u);
            before[shift + at] ^= static_cast<std::uint8_t>(1u << (random() % 8u));
        }
        for (std::size_t word = 0; word < groups * 64u; ++word) {
            for (std::size_t byte = 0; byte < 4u; ++byte) {
                if (before[shift + word * 4u + byte] != now[shift + word * 4u + byte]) expected[word / 64u] |= std::uint64_t{1} << (word % 64u);
            }
        }
        const bool any = std::ranges::any_of(expected, [](std::uint64_t bits) { return bits != 0u; });
        for (const bool avx2 : {false, true}) {
            if (avx2 && !Current().hardware.isa.avx2) continue;
            std::vector<std::uint64_t> changed(groups, ~std::uint64_t{0});
            if (!expect(ChangedWordsWith(now.data() + shift, before.data() + shift, changed, avx2) == any && changed == expected, "ChangedWords names every changed word and no other")) return false;
        }
    }
    return true;
}

}

int main() {
    if (!testSmallQuadCoreNoAvx2()) return 1;
    if (!testSingleCcdX3d()) return 1;
    if (!testDualCcdAsymmetric()) return 1;
    if (!testIntelHybrid()) return 1;
    if (!testDisabledFlag()) return 1;
    if (!testRecorderCore()) return 1;
    if (!testNonTemporalCopy()) return 1;
    if (!testSimdScans()) return 1;
    if (!testChangedWords()) return 1;
    return 0;
}
