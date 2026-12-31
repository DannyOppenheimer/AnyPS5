#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <immintrin.h>
#endif

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <fstream>
#include <atomic>
#include <sched.h>
#endif

namespace AgcDriver::Unified::CpuCacheProfile {

namespace {

#ifdef __linux__
std::atomic<std::uint64_t> pinnedStages{0};
#endif

constexpr std::uint32_t ReserveCoreMinimum = 8;

const char* isaName(NtCopyIsa isa) {
    switch (isa) {
        case NtCopyIsa::Avx2: return "avx2";
        case NtCopyIsa::Sse2: return "sse2";
        case NtCopyIsa::Memcpy: return "memcpy";
    }
    return "memcpy";
}

const char* tierName(CpuTier tier) {
    switch (tier) {
        case CpuTier::Compact: return "compact";
        case CpuTier::Hybrid: return "hybrid";
        case CpuTier::DualCcd: return "dual-ccd";
        case CpuTier::HighL3: return "high-l3";
    }
    return "compact";
}

bool forceSmallL3Enabled() {
    const char* value = std::getenv("APS5_RECODE_FORCE_SMALL_L3");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

#if defined(__x86_64__) || defined(_M_X64)
std::uint64_t xgetbv0() noexcept {
    std::uint32_t eax = 0;
    std::uint32_t edx = 0;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    return (static_cast<std::uint64_t>(edx) << 32u) | eax;
}

IsaFlags probeIsa() noexcept {
    IsaFlags flags{};
    unsigned int maxLeaf = 0;
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    if (__get_cpuid(0, &maxLeaf, &ebx, &ecx, &edx) == 0 || maxLeaf < 1u) return flags;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) != 0) {
        flags.sse2 = (edx & (1u << 26u)) != 0u;
        flags.prefetchT0 = (edx & (1u << 25u)) != 0u;
        const bool osxsave = (ecx & (1u << 27u)) != 0u;
        const bool avx = (ecx & (1u << 28u)) != 0u;
        if (osxsave && avx && (xgetbv0() & 0x6u) == 0x6u && maxLeaf >= 7u) {
            unsigned int extEax = 0;
            unsigned int extEbx = 0;
            unsigned int extEcx = 0;
            unsigned int extEdx = 0;
            if (__get_cpuid_count(7, 0, &extEax, &extEbx, &extEcx, &extEdx) != 0) {
                flags.avx2 = (extEbx & (1u << 5u)) != 0u;
            }
        }
    }
    return flags;
}
#else
IsaFlags probeIsa() noexcept {
    return {};
}
#endif

#ifdef __linux__
std::uint64_t parseSizeString(const std::string& text) {
    if (text.empty()) return 0u;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
    if (end == text.c_str()) return 0u;
    if (*end == 'K' || *end == 'k') return static_cast<std::uint64_t>(value) << 10u;
    if (*end == 'M' || *end == 'm') return static_cast<std::uint64_t>(value) << 20u;
    return static_cast<std::uint64_t>(value);
}
#endif

ProbeInput probeHost() {
    ProbeInput input{};
    input.isa = probeIsa();
#ifdef _WIN32
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &length);
    struct WinL3Mask {
        std::uint16_t group = 0;
        std::uint64_t mask = 0;
        std::uint64_t bytes = 0;
    };
    std::vector<WinL3Mask> l3Masks;
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && length != 0u) {
        std::vector<unsigned char> buffer(length);
        if (GetLogicalProcessorInformationEx(RelationCache, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &length)) {
            for (DWORD offset = 0; offset + 8 <= length;) {
                const auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
                if (entry->Size == 0 || offset + entry->Size > length) break;
                if (entry->Relationship == RelationCache) {
                    const auto& c = entry->Cache;
                    if (c.LineSize != 0u) input.cacheLineBytes = c.LineSize;
                    if (c.Level == 1 && (c.Type == CacheData || c.Type == CacheUnified) && c.CacheSize != 0u) {
                        input.l1dBytes = c.CacheSize;
                    } else if (c.Level == 2 && c.CacheSize != 0u) {
                        input.l2Bytes = c.CacheSize;
                    } else if (c.Level == 3 && c.CacheSize != 0u) {
                        const auto& gm = c.GroupMasks[0];
                        const bool seen = std::any_of(l3Masks.begin(), l3Masks.end(), [&](const WinL3Mask& m) { return m.group == gm.Group && m.mask == gm.Mask; });
                        if (!seen) l3Masks.push_back({gm.Group, static_cast<std::uint64_t>(gm.Mask), c.CacheSize});
                    }
                }
                offset += entry->Size;
            }
        }
    }
    if (!l3Masks.empty()) {
        std::uint64_t maxL3 = 0u;
        for (std::size_t i = 0; i < l3Masks.size(); ++i) {
            maxL3 = std::max(maxL3, l3Masks[i].bytes);
            input.domains.push_back({static_cast<std::uint8_t>(i), l3Masks[i].bytes, 0u});
        }
        input.l3Bytes = maxL3;
        input.l3Domains = static_cast<std::uint32_t>(l3Masks.size());
    }

    length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && length != 0u) {
        std::vector<unsigned char> buffer(length);
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &length)) {
            std::uint8_t coreIdx = 0;
            std::uint8_t minEff = 255;
            std::uint8_t maxEff = 0;
            for (DWORD offset = 0; offset + 8 <= length;) {
                const auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
                if (entry->Size == 0 || offset + entry->Size > length) break;
                if (entry->Relationship == RelationProcessorCore && entry->Processor.GroupCount >= 1) {
                    const auto group = entry->Processor.GroupMask[0].Group;
                    const auto mask = static_cast<std::uint64_t>(entry->Processor.GroupMask[0].Mask);
                    const auto eff = entry->Processor.EfficiencyClass;
                    minEff = std::min(minEff, eff);
                    maxEff = std::max(maxEff, eff);
                    std::uint32_t bits = 0;
                    for (unsigned bit = 0; bit < 64u; ++bit) {
                        if (((mask >> bit) & 1ull) == 0ull) continue;
                        ++bits;
                        if (group == 0u) {
                            std::uint8_t llc = 0;
                            for (std::size_t d = 0; d < l3Masks.size(); ++d) {
                                if (l3Masks[d].group == group && ((l3Masks[d].mask >> bit) & 1ull) != 0ull) {
                                    llc = static_cast<std::uint8_t>(d);
                                    break;
                                }
                            }
                            input.cpuSets.push_back({bit, group, static_cast<std::uint8_t>(bit), coreIdx, eff, llc, false});
                        }
                    }
                    if (bits > 1u) input.smt = true;
                    input.logicalCores += bits;
                    ++input.physicalCores;
                    if (coreIdx < 255u) ++coreIdx;
                    for (std::size_t d = 0; d < l3Masks.size(); ++d) {
                        if (l3Masks[d].group == group && (l3Masks[d].mask & mask) != 0ull) {
                            input.domains[d].physicalCores++;
                        }
                    }
                }
                offset += entry->Size;
            }
            input.hybrid = minEff < maxEff;
        }
    }
#elif defined(__linux__)
    const auto& layout = CpuTopology::Get();
    input.hybrid = layout.hybrid;
    input.cpuSets = CpuTopology::SysfsCpuSets("/sys/devices/system/cpu", layout.process, layout.efficient);
    for (unsigned idx = 0; idx < 8u; ++idx) {
        const std::string base = "/sys/devices/system/cpu/cpu0/cache/index" + std::to_string(idx);
        const auto level = CpuTopology::ReadSysfsNumber(base + "/level");
        if (!level.has_value()) continue;
        std::ifstream typeFile(base + "/type");
        std::string type;
        std::getline(typeFile, type);
        std::ifstream sizeFile(base + "/size");
        std::string sizeStr;
        std::getline(sizeFile, sizeStr);
        const auto bytes = parseSizeString(sizeStr);
        if (const auto line = CpuTopology::ReadSysfsNumber(base + "/coherency_line_size")) {
            input.cacheLineBytes = static_cast<std::uint32_t>(*line);
        }
        if (*level == 1u && (type == "Data" || type == "Unified") && bytes != 0u) input.l1dBytes = bytes;
        else if (*level == 2u && bytes != 0u) input.l2Bytes = bytes;
        else if (*level == 3u && bytes != 0u) input.l3Bytes = bytes;
    }
    std::vector<std::uint8_t> seenCores;
    std::vector<std::uint8_t> seenDomains;
    for (const auto& set : input.cpuSets) {
        if (std::find(seenCores.begin(), seenCores.end(), set.core) == seenCores.end()) seenCores.push_back(set.core);
        if (std::find(seenDomains.begin(), seenDomains.end(), set.lastLevelCache) == seenDomains.end()) seenDomains.push_back(set.lastLevelCache);
    }
    input.logicalCores = static_cast<std::uint32_t>(input.cpuSets.size());
    input.physicalCores = static_cast<std::uint32_t>(seenCores.size());
    input.smt = input.logicalCores > input.physicalCores;
    input.l3Domains = std::max<std::uint32_t>(1u, static_cast<std::uint32_t>(seenDomains.size()));
    for (const auto d : seenDomains) {
        std::uint32_t domCores = 0;
        std::vector<std::uint8_t> domSeen;
        for (const auto& set : input.cpuSets) {
            if (set.lastLevelCache == d && std::find(domSeen.begin(), domSeen.end(), set.core) == domSeen.end()) {
                domSeen.push_back(set.core);
                ++domCores;
            }
        }
        input.domains.push_back({d, input.l3Bytes, domCores});
    }
#endif
    return input;
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] void streamCopyAvx2(std::byte* dst, const std::byte* src, std::size_t bytes) noexcept {
    const std::size_t head = (32u - (reinterpret_cast<std::uintptr_t>(dst) & 31u)) & 31u;
    if (head != 0u) {
        std::memcpy(dst, src, head);
        dst += head;
        src += head;
        bytes -= head;
    }
    while (bytes >= 64u) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + 32));
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst), v0);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + 32), v1);
        src += 64;
        dst += 64;
        bytes -= 64;
    }
    while (bytes >= 32u) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst), v0);
        src += 32;
        dst += 32;
        bytes -= 32;
    }
    if (bytes != 0u) std::memcpy(dst, src, bytes);
    _mm_sfence();
}

void streamCopySse2(std::byte* dst, const std::byte* src, std::size_t bytes) noexcept {
    const std::size_t head = (16u - (reinterpret_cast<std::uintptr_t>(dst) & 15u)) & 15u;
    if (head != 0u) {
        std::memcpy(dst, src, head);
        dst += head;
        src += head;
        bytes -= head;
    }
    while (bytes >= 16u) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst), v0);
        src += 16;
        dst += 16;
        bytes -= 16;
    }
    if (bytes != 0u) std::memcpy(dst, src, bytes);
    _mm_sfence();
}
#endif

bool allBytesEqualScalar(const std::uint8_t* ptr, std::size_t bytes, std::uint8_t value) noexcept {
    const std::uint64_t pattern = 0x0101010101010101ull * value;
    while (bytes >= 8u) {
        std::uint64_t wide = 0;
        std::memcpy(&wide, ptr, sizeof(wide));
        if (wide != pattern) return false;
        ptr += 8;
        bytes -= 8;
    }
    while (bytes > 0u) {
        if (*ptr != value) return false;
        ++ptr;
        --bytes;
    }
    return true;
}

bool anyBitSet64Scalar(const std::uint64_t* words, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (words[i] != 0u) return true;
    }
    return false;
}

bool anyBitSetAndNot64Scalar(const std::uint64_t* bits, const std::uint64_t* maskOut, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if ((bits[i] & ~maskOut[i]) != 0u) return true;
    }
    return false;
}

constexpr std::size_t WordsTogether = 64;

bool changedWordsScalar(const std::byte* now, const std::byte* before, std::span<std::uint64_t> changed) noexcept {
    std::uint64_t any = 0;
    for (auto& group : changed) {
        group = 0;
        for (std::size_t word = 0; word < WordsTogether; word += 2u) {
            std::uint64_t left = 0;
            std::uint64_t right = 0;
            std::memcpy(&left, now + word * sizeof(std::uint32_t), sizeof(left));
            std::memcpy(&right, before + word * sizeof(std::uint32_t), sizeof(right));
            const auto differs = left ^ right;
            group |= ((static_cast<std::uint32_t>(differs) != 0u ? std::uint64_t{1} : 0u) | (differs >> 32u != 0u ? std::uint64_t{2} : 0u)) << word;
        }
        any |= group;
        now += WordsTogether * sizeof(std::uint32_t);
        before += WordsTogether * sizeof(std::uint32_t);
    }
    return any != 0u;
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] bool changedWordsAvx2(const std::byte* now, const std::byte* before, std::span<std::uint64_t> changed) noexcept {
    std::uint64_t any = 0;
    for (auto& group : changed) {
        std::uint64_t same = 0;
        for (std::size_t part = 0; part < 8u; ++part) {
            const __m256i left = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(now) + part);
            const __m256i right = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(before) + part);
            same |= static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(left, right))))) << (part * 8u);
        }
        group = ~same;
        any |= group;
        now += WordsTogether * sizeof(std::uint32_t);
        before += WordsTogether * sizeof(std::uint32_t);
    }
    return any != 0u;
}

[[gnu::target("avx2")]] bool allBytesEqualAvx2(const std::uint8_t* ptr, std::size_t bytes, std::uint8_t value) noexcept {
    const __m256i target = _mm256_set1_epi8(static_cast<char>(value));
    while (bytes >= 32u) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        const __m256i cmp = _mm256_cmpeq_epi8(chunk, target);
        if (_mm256_movemask_epi8(cmp) != -1) return false;
        ptr += 32;
        bytes -= 32;
    }
    return allBytesEqualScalar(ptr, bytes, value);
}

[[gnu::target("avx2")]] bool anyBitSet64Avx2(const std::uint64_t* words, std::size_t count) noexcept {
    while (count >= 4u) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(words));
        if (_mm256_testz_si256(chunk, chunk) == 0) return true;
        words += 4;
        count -= 4;
    }
    return anyBitSet64Scalar(words, count);
}

[[gnu::target("avx2")]] bool anyBitSetAndNot64Avx2(const std::uint64_t* bits, const std::uint64_t* maskOut, std::size_t count) noexcept {
    while (count >= 4u) {
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(bits));
        const __m256i m = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(maskOut));
        const __m256i diff = _mm256_andnot_si256(m, b);
        if (_mm256_testz_si256(diff, diff) == 0) return true;
        bits += 4;
        maskOut += 4;
        count -= 4;
    }
    return anyBitSetAndNot64Scalar(bits, maskOut, count);
}
#endif

}

Profile Derive(const ProbeInput& input, bool enabled) {
    Profile profile;
    profile.hardware = input;
    profile.enabled = enabled;

    std::uint64_t largestL3 = input.l3Bytes;
    std::uint8_t bestDomainId = 0;
    if (!input.domains.empty()) {
        largestL3 = 0u;
        for (const auto& dom : input.domains) {
            if (dom.bytes > largestL3 || (dom.bytes == largestL3 && dom.id < bestDomainId)) {
                largestL3 = dom.bytes;
                bestDomainId = dom.id;
            }
        }
    }

    profile.planCacheBudgetBytes = std::clamp<std::size_t>(static_cast<std::size_t>(largestL3 / 4u), std::size_t{4} << 20u, std::size_t{24} << 20u);
    if (largestL3 > (std::uint64_t{32} << 20u)) {
        profile.ntCopyThresholdBytes = std::max<std::size_t>(std::size_t{512} << 10u, static_cast<std::size_t>(input.l2Bytes));
    } else {
        profile.ntCopyThresholdBytes = std::max<std::size_t>(std::size_t{256} << 10u, static_cast<std::size_t>(input.l2Bytes / 2u));
    }

    std::uint8_t highestEff = 0;
    bool hasInDomain = false;
    for (const auto& set : input.cpuSets) {
        if (set.group == 0u && set.lastLevelCache == bestDomainId && !set.parked && set.logical < 64u) {
            highestEff = hasInDomain ? std::max(highestEff, set.efficiencyClass) : set.efficiencyClass;
            hasInDomain = true;
        }
    }
    if (hasInDomain) {
        std::vector<std::uint8_t> seenPCores;
        for (const auto& set : input.cpuSets) {
            if (set.group != 0u || set.lastLevelCache != bestDomainId || set.efficiencyClass != highestEff || set.parked || set.logical >= 64u) continue;
            if (std::find(seenPCores.begin(), seenPCores.end(), set.core) == seenPCores.end()) seenPCores.push_back(set.core);
        }
        profile.pCoreCount = static_cast<std::uint32_t>(seenPCores.size());
    } else {
        profile.pCoreCount = input.physicalCores;
    }

    if (input.hybrid) profile.tier = CpuTier::Hybrid;
    else if (input.l3Domains > 1u) profile.tier = CpuTier::DualCcd;
    else if (profile.pCoreCount >= ReserveCoreMinimum && largestL3 > (std::uint64_t{32} << 20u)) profile.tier = CpuTier::HighL3;
    else profile.tier = CpuTier::Compact;

    if (profile.tier == CpuTier::Compact && profile.pCoreCount <= 6u) {
        profile.builderWorkers = 2u;
    } else if (profile.tier == CpuTier::Hybrid || profile.tier == CpuTier::DualCcd) {
        profile.builderWorkers = std::clamp<std::uint32_t>(profile.pCoreCount > 3u ? profile.pCoreCount - 3u : 2u, 2u, 4u);
    } else if (profile.tier == CpuTier::HighL3 && profile.pCoreCount >= 8u && input.logicalCores >= 16u) {
        profile.builderWorkers = 6u;
    } else {
        profile.builderWorkers = std::clamp<std::uint32_t>(profile.pCoreCount > 4u ? profile.pCoreCount - 4u : 3u, 3u, 4u);
    }
    profile.builderMostWatching = profile.pCoreCount >= ReserveCoreMinimum ? std::size_t{2} : std::size_t{0};
    profile.checkHelpers = profile.pCoreCount <= 6u ? 1u : std::clamp<std::uint32_t>(input.logicalCores / 4u, 1u, 3u);
    profile.fuseEncoderByDefault = profile.pCoreCount <= 6u && !input.hybrid;
    profile.nonTemporalStaging = enabled && largestL3 <= (std::uint64_t{32} << 20u);

    if (!enabled) {
        profile.canPinStages = false;
        profile.ntCopyIsa = NtCopyIsa::Memcpy;
        profile.prefetchDistance = 0;
        return profile;
    }

    if (input.isa.avx2) profile.ntCopyIsa = NtCopyIsa::Avx2;
    else if (input.isa.sse2) profile.ntCopyIsa = NtCopyIsa::Sse2;
    else profile.ntCopyIsa = NtCopyIsa::Memcpy;

    profile.prefetchDistance = input.isa.prefetchT0 ? 2u : 0u;

    if (input.physicalCores >= 6u && !input.cpuSets.empty()) {
        if (hasInDomain) {
            const auto coreParked = [&](std::uint8_t core) {
                for (const auto& other : input.cpuSets) {
                    if (other.group == 0u && other.core == core && other.parked) return true;
                }
                return false;
            };
            struct CoreChoice {
                std::uint8_t core = 0;
                std::uint8_t logical = 0;
            };
            std::vector<CoreChoice> choices;
            for (const auto& set : input.cpuSets) {
                if (set.group != 0u || set.lastLevelCache != bestDomainId || set.efficiencyClass != highestEff || set.logical >= 64u || coreParked(set.core)) continue;
                auto it = std::find_if(choices.begin(), choices.end(), [&](const CoreChoice& c) { return c.core == set.core; });
                if (it == choices.end()) choices.push_back({set.core, set.logical});
                else if (set.logical < it->logical) it->logical = set.logical;
            }
            if (choices.size() >= 3u) {
                std::sort(choices.begin(), choices.end(), [](const CoreChoice& a, const CoreChoice& b) { return a.core > b.core; });
                profile.canPinStages = true;
                profile.stageMasks[0] = std::uint64_t{1} << choices[0].logical;
                profile.stageMasks[1] = std::uint64_t{1} << choices[1].logical;
                profile.stageMasks[2] = std::uint64_t{1} << choices[2].logical;
            }
            if (profile.tier == CpuTier::Hybrid || profile.tier == CpuTier::DualCcd) {
                std::uint64_t domainP = 0u;
                std::uint64_t domainNonStageP = 0u;
                const std::uint64_t stageAll = profile.stageMasks[0] | profile.stageMasks[1] | profile.stageMasks[2];
                for (const auto& set : input.cpuSets) {
                    if (set.group != 0u || set.logical >= 64u || coreParked(set.core)) continue;
                    const auto bit = std::uint64_t{1} << set.logical;
                    if (set.lastLevelCache == bestDomainId && set.efficiencyClass == highestEff) {
                        domainP |= bit;
                        bool isStageCore = false;
                        for (const auto& other : input.cpuSets) {
                            if (other.group == 0u && other.core == set.core && other.logical < 64u && ((stageAll >> other.logical) & 1ull) != 0ull) {
                                isStageCore = true;
                                break;
                            }
                        }
                        if (!isStageCore) domainNonStageP |= bit;
                    } else if ((profile.tier == CpuTier::Hybrid && set.efficiencyClass < highestEff) || (profile.tier == CpuTier::DualCcd && set.lastLevelCache != bestDomainId)) {
                        profile.backgroundMask |= bit;
                    }
                }
                profile.builderMask = std::popcount(domainNonStageP) >= 2 ? domainNonStageP : domainP;
            }
        }
    }

    return profile;
}

const Profile& Current() {
    static const Profile profile = [] {
        auto input = probeHost();
        const bool smallL3 = forceSmallL3Enabled();
        if (smallL3) {
            constexpr std::uint64_t ForcedL3 = std::uint64_t{16} << 20u;
            input.l3Bytes = std::min(input.l3Bytes, ForcedL3);
            for (auto& dom : input.domains) dom.bytes = std::min(dom.bytes, ForcedL3);
        }
        const auto derived = Derive(input, true);
        std::fprintf(stderr,
            "[recode-cpu-cache] opt=%d tier=%s l1d=%lluKiB l2=%lluKiB l3=%lluMiB(%u domains%s) line=%uB phys=%u p=%u log=%u smt=%d hybrid=%d builders=%u watch=%zu nt=%s@%zuKiB(stage=%d) pin=%d masks=0x%llx/0x%llx/0x%llx bld=0x%llx bg=0x%llx prefetch=%u planBudget=%zuMiB\n",
            derived.enabled ? 1 : 0,
            tierName(derived.tier),
            static_cast<unsigned long long>(derived.hardware.l1dBytes >> 10u),
            static_cast<unsigned long long>(derived.hardware.l2Bytes >> 10u),
            static_cast<unsigned long long>(derived.hardware.l3Bytes >> 20u),
            derived.hardware.l3Domains,
            smallL3 ? ",forced" : "",
            derived.hardware.cacheLineBytes,
            derived.hardware.physicalCores,
            derived.pCoreCount,
            derived.hardware.logicalCores,
            derived.hardware.smt ? 1 : 0,
            derived.hardware.hybrid ? 1 : 0,
            derived.builderWorkers,
            derived.builderMostWatching,
            isaName(derived.ntCopyIsa),
            derived.ntCopyThresholdBytes >> 10u,
            derived.nonTemporalStaging ? 1 : 0,
            derived.canPinStages ? 1 : 0,
            static_cast<unsigned long long>(derived.stageMasks[0]),
            static_cast<unsigned long long>(derived.stageMasks[1]),
            static_cast<unsigned long long>(derived.stageMasks[2]),
            static_cast<unsigned long long>(derived.builderMask),
            static_cast<unsigned long long>(derived.backgroundMask),
            derived.prefetchDistance,
            derived.planCacheBudgetBytes >> 20u);
        return derived;
    }();
    return profile;
}

std::optional<CpuTopology::CoreReservation> RecorderCore(const Profile& profile, const std::vector<CpuTopology::CpuSet>& sets) {
    const auto mask = profile.stageMasks[static_cast<std::size_t>(StageThread::Record)];
    if (!profile.canPinStages || !std::has_single_bit(mask) || profile.pCoreCount < ReserveCoreMinimum) return std::nullopt;
    return CpuTopology::ChooseReservedCore(sets, {}, static_cast<unsigned>(std::countr_zero(mask)));
}

namespace {

std::atomic<bool> recordCoreReserved{false};

}

bool RecordCoreReserved() {
    return recordCoreReserved.load(std::memory_order_acquire);
}

#ifdef _WIN32
namespace {

std::vector<CpuTopology::CpuSet> systemCpuSets() {
    using GetInformation = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
    const auto getInformation = ThreadName::Resolve<GetInformation>("GetSystemCpuSetInformation");
    std::vector<CpuTopology::CpuSet> sets;
    if (getInformation == nullptr) return sets;
    ULONG bytes = 0;
    getInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<unsigned char> buffer(bytes);
    if (bytes == 0u || !getInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), bytes, &bytes, GetCurrentProcess(), 0)) return sets;
    const auto process = CpuTopology::Get().process;
    for (ULONG offset = 0; offset + sizeof(SYSTEM_CPU_SET_INFORMATION) <= bytes;) {
        const auto* entry = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
        if (entry->Size == 0u || offset + entry->Size > bytes) break;
        offset += entry->Size;
        if (entry->Type != CpuSetInformation) continue;
        const auto& set = entry->CpuSet;
        if (set.Group == 0u && process != 0u && (set.LogicalProcessorIndex >= 64u || ((process >> set.LogicalProcessorIndex) & 1u) == 0u)) continue;
        sets.push_back({set.Id, set.Group, set.LogicalProcessorIndex, set.CoreIndex, set.EfficiencyClass, set.LastLevelCacheIndex, set.Parked != 0});
    }
    return sets;
}

void reserveCore(const Profile& profile, const char* name) {
    using SetCpuSets = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    const auto setDefault = ThreadName::Resolve<SetCpuSets>("SetProcessDefaultCpuSets");
    const auto setSelected = ThreadName::Resolve<SetCpuSets>("SetThreadSelectedCpuSets");
    if (setDefault == nullptr || setSelected == nullptr) return;
    const auto reservation = RecorderCore(profile, systemCpuSets());
    if (!reservation.has_value()) return;
    const ULONG own = reservation->chosen.id;
    const std::vector<ULONG> others(reservation->others.begin(), reservation->others.end());
    const bool kept = setSelected(GetCurrentThread(), &own, 1u) != 0 && setDefault(GetCurrentProcess(), others.data(), static_cast<ULONG>(others.size())) != 0;
    recordCoreReserved.store(kept, std::memory_order_release);
    std::fprintf(stderr, "[recode-cpu-cache] %s keeps the core of logical processor %u to itself, %zu processors for the other threads%s\n", name, static_cast<unsigned>(reservation->chosen.logical), others.size(), kept ? "" : " (refused)");
}

}
#endif

std::uint64_t PinStageThread(StageThread role, const char* name) {
    const auto& profile = Current();
    if (!profile.canPinStages) return 0u;
    const auto index = static_cast<std::size_t>(role);
    if (index >= profile.stageMasks.size() || profile.stageMasks[index] == 0u) return 0u;
    const auto applied = CpuTopology::PinTraced(name, nullptr, profile.stageMasks[index]);
#ifdef __linux__
    if (applied) pinnedStages.fetch_or(applied, std::memory_order_release);
#elif defined(_WIN32)
    if (applied != 0u && role == StageThread::Record) reserveCore(profile, name);
#endif
    return applied;
}

void PinBuilderWorker(const char* name) {
    const auto& profile = Current();
    if (!profile.enabled || profile.builderMask == 0u) return;
    auto mask = profile.builderMask & CpuTopology::Get().process;
    if (const auto free = CpuTopology::UnreservedMask().load(std::memory_order_acquire)) mask &= free;
    if (mask != 0u) CpuTopology::PinTraced(name, nullptr, mask);
}

void PinBackgroundThread(const char* name) {
    const auto& profile = Current();
    if (!profile.enabled) return;
    if (profile.backgroundMask != 0u) {
        auto mask = profile.backgroundMask & CpuTopology::Get().process;
        if (const auto free = CpuTopology::UnreservedMask().load(std::memory_order_acquire)) mask &= free;
        if (const auto requested = CpuTopology::MaskFromEnvironment("APS5_HELPER_AFFINITY_MASK")) mask &= requested;
        if (mask != 0u) {
            CpuTopology::PinTraced(name, nullptr, mask);
            return;
        }
    }
#ifdef __linux__
    const auto pinned = pinnedStages.load(std::memory_order_acquire);
    if (!pinned) return;
    cpu_set_t inherited;
    CPU_ZERO(&inherited);
    if (sched_getaffinity(0, sizeof(inherited), &inherited) != 0 || CPU_COUNT(&inherited) != 1) return;
    bool inheritedStage = false;
    for (unsigned cpu = 0; cpu < 64; ++cpu) {
        if (CPU_ISSET(cpu, &inherited) && ((pinned >> cpu) & 1u)) inheritedStage = true;
    }
    if (!inheritedStage) return;
    const auto& masks = profile.stageMasks;
    const auto stages = masks[0] | masks[1] | masks[2];
    auto allowed = CpuTopology::Get().process & ~stages;
    for (const auto& stage : profile.hardware.cpuSets) {
        if (stage.group || stage.logical >= 64 || !((stages >> stage.logical) & 1u)) continue;
        for (const auto& cpu : profile.hardware.cpuSets) {
            if (!cpu.group && cpu.core == stage.core && cpu.logical < 64) allowed &= ~(std::uint64_t{1} << cpu.logical);
        }
    }
    if (const auto free = CpuTopology::UnreservedMask().load(std::memory_order_acquire)) allowed &= free;
    if (const auto requested = CpuTopology::MaskFromEnvironment("APS5_HELPER_AFFINITY_MASK")) allowed &= requested;
    if (allowed) CpuTopology::PinTraced(name, nullptr, allowed);
#else
    static_cast<void>(name);
#endif
}

void PinPipelineBuilder(const char* name) {
    PinBackgroundThread(name);
}

void CopyNonTemporalWith(void* dst, const void* src, std::size_t bytes, NtCopyIsa isa, std::size_t thresholdBytes) {
    if (bytes == 0u) return;
    if (bytes < thresholdBytes || isa == NtCopyIsa::Memcpy || bytes < 64u) {
        std::memcpy(dst, src, bytes);
        return;
    }
#if defined(__x86_64__) || defined(_M_X64)
    auto* d = static_cast<std::byte*>(dst);
    const auto* s = static_cast<const std::byte*>(src);
    if (isa == NtCopyIsa::Avx2) streamCopyAvx2(d, s, bytes);
    else streamCopySse2(d, s, bytes);
#else
    std::memcpy(dst, src, bytes);
#endif
}

void CopyNonTemporal(void* dst, const void* src, std::size_t bytes) {
    if (bytes == 0u) return;
    const auto& profile = Current();
    CopyNonTemporalWith(dst, src, bytes, profile.ntCopyIsa, profile.ntCopyThresholdBytes);
}

void CopyStaging(void* dst, const void* src, std::size_t bytes) {
    if (bytes == 0u) return;
    const auto& profile = Current();
    if (profile.nonTemporalStaging && bytes >= 256u) {
        CopyNonTemporalWith(dst, src, bytes, profile.ntCopyIsa, 256u);
        return;
    }
    CopyNonTemporalWith(dst, src, bytes, profile.ntCopyIsa, profile.ntCopyThresholdBytes);
}

bool AllBytesEqualWith(const void* data, std::size_t bytes, std::uint8_t value, bool avx2) noexcept {
    if (bytes == 0u) return true;
    const auto* ptr = static_cast<const std::uint8_t*>(data);
#if defined(__x86_64__) || defined(_M_X64)
    if (avx2 && bytes >= 32u) return allBytesEqualAvx2(ptr, bytes, value);
#else
    static_cast<void>(avx2);
#endif
    return allBytesEqualScalar(ptr, bytes, value);
}

bool AnyBitSet64With(const std::uint64_t* words, std::size_t count, bool avx2) noexcept {
    if (count == 0u) return false;
#if defined(__x86_64__) || defined(_M_X64)
    if (avx2 && count >= 4u) return anyBitSet64Avx2(words, count);
#else
    static_cast<void>(avx2);
#endif
    return anyBitSet64Scalar(words, count);
}

bool AnyBitSetAndNot64With(const std::uint64_t* bits, const std::uint64_t* maskOut, std::size_t count, bool avx2) noexcept {
    if (count == 0u) return false;
#if defined(__x86_64__) || defined(_M_X64)
    if (avx2 && count >= 4u) return anyBitSetAndNot64Avx2(bits, maskOut, count);
#else
    static_cast<void>(avx2);
#endif
    return anyBitSetAndNot64Scalar(bits, maskOut, count);
}

bool ChangedWordsWith(const void* now, const void* before, std::span<std::uint64_t> changed, bool avx2) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (avx2) return changedWordsAvx2(static_cast<const std::byte*>(now), static_cast<const std::byte*>(before), changed);
#else
    static_cast<void>(avx2);
#endif
    return changedWordsScalar(static_cast<const std::byte*>(now), static_cast<const std::byte*>(before), changed);
}

bool ChangedWords(const void* now, const void* before, std::span<std::uint64_t> changed) noexcept {
    static const bool useAvx2 = Current().hardware.isa.avx2;
    return ChangedWordsWith(now, before, changed, useAvx2);
}

bool AllBytesEqual(const void* data, std::size_t bytes, std::uint8_t value) noexcept {
    static const bool useAvx2 = Current().hardware.isa.avx2;
    return AllBytesEqualWith(data, bytes, value, useAvx2);
}

bool AnyBitSet64(const std::uint64_t* words, std::size_t count) noexcept {
    static const bool useAvx2 = Current().hardware.isa.avx2;
    return AnyBitSet64With(words, count, useAvx2);
}

bool AnyBitSetAndNot64(const std::uint64_t* bits, const std::uint64_t* maskOut, std::size_t count) noexcept {
    static const bool useAvx2 = Current().hardware.isa.avx2;
    return AnyBitSetAndNot64With(bits, maskOut, count, useAvx2);
}

}
