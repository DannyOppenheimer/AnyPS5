#include "BdaAbi.hpp"
#include "Recompiler.hpp"
#include <spirv/unified1/spirv.hpp>
#include <array>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace ShaderRecompiler;

constexpr std::uint32_t Wave = 64u;
constexpr std::uint32_t StoreOp[] = {0xe0701000u, 0x05000103u};
constexpr std::uint32_t LoadOp[] = {0xe0301000u, 0x05000104u};
constexpr std::uint32_t StoreWait = 0xbbfd0000u;
constexpr std::uint32_t GroupBarrier = 0xbf8a0000u;
constexpr std::uint32_t ScalarBranchInside[] = {0x7e020300u, 0x34060282u, 0x7e120501u, 0x4a040209u, 0x7d820290u, 0xbe8a246au, 0xbf880008u, 0xbf068004u, 0xbf850006u, 0x7d8202a0u, 0xbe8c246au, 0xbf880002u, 0xe0701000u, 0x80000203u, 0xbefe040cu, 0xbefe040au, 0xbf810000u};
constexpr std::uint32_t WaitInside[] = {0x7e020300u, 0x34060282u, 0x3a0a02a0u, 0x340c0a82u, 0x7e080280u, 0x7d820290u, 0xbe8a246au, 0xbf880008u, 0xe0701000u, 0x80000103u, 0xbbfd0000u, 0xe0301000u, 0x80000406u, 0xbf8c3f70u, 0xe0701100u, 0x80000403u, 0xbefe040au, 0xbf810000u};

std::vector<std::uint32_t> loopOver(std::initializer_list<std::span<const std::uint32_t>> steps) {
    std::vector<std::uint32_t> code{0x7e020300u, 0x3a0400a0u, 0x34060082u, 0x34080482u, 0xbe840380u, 0xbe850380u};
    const auto start = code.size();
    for (const auto step : steps) code.insert(code.end(), step.begin(), step.end());
    code.insert(code.end(), {0xbf8c3f70u, 0x4a020281u, 0x8005ff05u, 0x00000100u, 0x80048104u, 0xbf0aff04u, 0x00000200u});
    code.push_back(0xbf850000u | static_cast<std::uint16_t>(start - code.size() - 1u));
    code.push_back(0xbf810000u);
    return code;
}

RecompileResult compile(std::span<const std::uint32_t> code, std::uint32_t threads) {
    static constexpr std::array<std::uint32_t, 7> capabilities{spv::CapabilityShader, spv::CapabilityGroupNonUniform, spv::CapabilityGroupNonUniformBallot, spv::CapabilityGroupNonUniformShuffle, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess};
    static constexpr std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    static constexpr std::array<std::uint32_t, 5> userData{0x00100000u, 0u, 0x00100000u, 0x31016facu, 1u};
    RecompileRequest request{};
    request.shader = {ShaderStage::Compute, 0x20000u, code, 0, {}};
    request.context.waveSize = Wave;
    request.context.userData = userData;
    request.context.compute = ShaderComputeStageInfo{{threads, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    request.target.vulkanVersion = 0x00403000u;
    request.target.spirvVersion = 0x00010600u;
    request.target.subgroupSize = 32u;
    request.target.bdaAbiVersion = BdaAbi::Version;
    request.target.supportedCapabilities = capabilities;
    request.target.supportedExtensions = extensions;
    request.target.maxWorkgroupSize = {1024u, 1024u, 64u};
    request.target.maxWorkgroupInvocations = 1024u;
    request.target.maxWorkgroupSharedMemoryBytes = 32768u;
    request.target.spannedWaves = true;
    request.layout = {0, 0, 0, 128};
    request.useCache = false;
    return Recompile(request);
}

void expect(const char* name, std::span<const std::uint32_t> code, std::uint32_t threads, bool spanned) {
    if (compile(code, threads).fullSubgroups != spanned) throw std::runtime_error(std::string(name) + (spanned ? ": its lanes run apart" : ": its lanes are kept together"));
    std::printf("%s: %s\n", name, spanned ? "one wave over two subgroups" : "independent lanes");
}

}

int main() {
    try {
        const std::span<const std::uint32_t> wait(&StoreWait, 1u);
        const std::span<const std::uint32_t> barrier(&GroupBarrier, 1u);
        const auto waited = loopOver({StoreOp, wait, LoadOp});
        expect("a load behind the wait for its wave's stores", waited, Wave, true);
        expect("the same load in a group of two waves", waited, 2u * Wave, true);
        expect("a load behind the wait and a group barrier", loopOver({StoreOp, wait, barrier, LoadOp}), Wave, false);
        expect("a load no wait orders", loopOver({StoreOp, LoadOp}), Wave, false);
        expect("a scalar branch in a block the lanes enter on their own", ScalarBranchInside, Wave, true);
        expect("a wait for stores in a block only some lanes enter", WaitInside, Wave, true);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
