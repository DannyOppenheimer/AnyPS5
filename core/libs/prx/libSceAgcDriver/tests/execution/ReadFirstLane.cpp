#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "Recompiler.hpp"
#include "VulkanTestDevice.hpp"
#include <array>
#include <cstdio>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using ShaderRecompiler::ShaderStage;

constexpr std::uint32_t MaxThreads = 64;
constexpr std::uint32_t Stride = 4;
constexpr std::uint32_t MaskStride = 8;
alignas(256) std::array<std::uint32_t, MaxThreads * MaskStride> Output{};

alignas(256) constexpr std::array<std::uint32_t, 16> ReadFirstLaneWave32Code{
    0x34020082, 0x4a0400ff, 0x00000100, 0xbe94037e, 0xbefe0380, 0x7e100502, 0xbefe03b0, 0x7e120502,
    0xbefe0314, 0x7e060208, 0x7e080209, 0xe0702000, 0x80010301, 0xe0702004, 0x80010401, 0xbf810000,
};

alignas(256) constexpr std::array<std::uint32_t, 18> ReadFirstLaneWave64Code{
    0x34020082, 0x4a0400ff, 0x00000100, 0xbe94047e, 0xbefe0480, 0x7e100502, 0xbefe0380, 0xbeff03ff,
    0x00000300, 0x7e120502, 0xbefe0414, 0x7e060208, 0x7e080209, 0xe0702000, 0x80010301, 0xe0702004,
    0x80010401, 0xbf810000,
};

alignas(256) constexpr std::array<std::uint32_t, 60> MaskSequenceCode{
    0x4a0400ff, 0x00000100, 0x34020083, 0xbe94047e, 0x7e100502, 0xbefe0380, 0xbeff03ff, 0x00000300,
    0x7e120502, 0xbefe03ff, 0x80000020, 0x7e140502, 0xbefe0480, 0x7e160502, 0xbefe0414, 0x3a060095,
    0x7d880688, 0xbefe046a, 0x7e180502, 0xbefe0414, 0x7d8200ff, 0x0000007f, 0xbefe046a, 0x7e1a0502,
    0xbefe0414, 0xbe8e0380, 0xbe900380, 0x2c060010, 0x36060681, 0x7d8a0680, 0xbefe046a, 0x7e1e0502,
    0xbefe0414, 0x8f0e810e, 0x890e0f0e, 0x80108110, 0xbf078610, 0xbf85fff5, 0x7e080208, 0x7e0a0209,
    0x7e0c020a, 0x7e0e020b, 0x7e10020c, 0x7e12020d, 0x7e14020e, 0xe0702000, 0x80010401, 0xe0702004,
    0x80010501, 0xe0702008, 0x80010601, 0xe070200c, 0x80010701, 0xe0702010, 0x80010801, 0xe0702014,
    0x80010901, 0xe0702018, 0x80010a01, 0xbf810000,
};

std::array<std::uint32_t, 4> BufferDescriptor(const void* data, std::uint32_t count) {
    const auto address = reinterpret_cast<std::uintptr_t>(data);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (4u << 16u), count, 0x11016facu};
}

void Run(AgcDriver::VulkanDevice& device, std::span<const std::uint32_t> code, std::uint32_t waveSize, bool spanned = false) {
    Output.fill(0xdeadbeefu);
    std::vector<std::uint32_t> userData(8, 0u);
    const auto output = BufferDescriptor(Output.data(), static_cast<std::uint32_t>(Output.size()));
    std::copy(output.begin(), output.end(), userData.begin() + 4);
    const std::array<ShaderRecompiler::MemoryRegion, 1> memory{{{reinterpret_cast<std::uintptr_t>(code.data()), std::as_bytes(code)}}};
    const ShaderRecompiler::ShaderComputeStageInfo compute{{waveSize, 1, 1}, 0, {false, false, false}, false, 1};
    ShaderRecompiler::RecompileRequest request{
        {ShaderStage::Compute, reinterpret_cast<std::uintptr_t>(code.data()), code, 0, {}},
        {waveSize, 0, userData, compute, std::nullopt, std::nullopt, memory},
        device.Target(),
        {0, 0, 0, 128}
    };
    request.target.spannedWaves = spanned;
    request.useCache = false;
    const auto result = ShaderRecompiler::Recompile(request);
    Require(!spanned || result.fullSubgroups, "the program did not span two host subgroups");
    device.Dispatch(result, 1, 1, 1, {}, reinterpret_cast<std::uintptr_t>(code.data()));
    device.WaitIdle();
}

void Check(std::uint32_t waveSize, std::uint32_t firstActiveLane) {
    const std::array<std::uint32_t, 2> expected{0x100u, 0x100u + firstActiveLane};
    for (std::uint32_t tid = 0; tid < waveSize; ++tid) {
        for (std::uint32_t j = 0; j < expected.size(); ++j) {
            const auto actual = Output[tid * Stride + j];
            Require(actual == expected[j], "read first lane wave" + std::to_string(waveSize) + ": lane " + std::to_string(tid) + " result " + std::to_string(j) + " is " + std::to_string(actual) + ", expected " + std::to_string(expected[j]));
        }
    }
}

void CheckMaskSequence(bool spanned) {
    std::uint32_t loop = 0;
    for (std::uint32_t bit = 0; bit < 6u; ++bit) loop = (loop << 1u) ^ (0x100u + (1u << bit));
    const std::array<std::uint32_t, 7> expected{0x100u, 0x128u, 0x105u, 0x100u, 0x110u, 0x100u, loop};
    const std::array<const char*, 7> names{"every lane", "lanes 40 and 41", "lanes 5, 31, 40 and 41", "no lane", "lanes 16 to 23", "no lane by comparison", "six-iteration loop"};
    for (std::uint32_t lane = 0; lane < 64u; ++lane) {
        for (std::uint32_t word = 0; word < expected.size(); ++word) {
            const auto actual = Output[lane * MaskStride + word];
            Require(actual == expected[word], std::string(spanned ? "spanned" : "default") + " mask sequence: lane " + std::to_string(lane) + " with " + names[word] + " read " + std::to_string(actual) + ", expected " + std::to_string(expected[word]));
        }
    }
}

}

int main() {
    try {
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        Run(*device, ReadFirstLaneWave32Code, 32);
        Check(32, 4);
        if (device->Target().subgroupSize >= 32) {
            Run(*device, ReadFirstLaneWave64Code, 64);
            Check(64, 40);
            Run(*device, MaskSequenceCode, 64);
            CheckMaskSequence(false);
        }
        const bool spannable = device->Target().subgroupSize == 32u && device->ComputeFullSubgroups();
        if (spannable) {
            Run(*device, ReadFirstLaneWave64Code, 64, true);
            Check(64, 40);
            Run(*device, MaskSequenceCode, 64, true);
            CheckMaskSequence(true);
        } else {
            std::puts("spanned mode skipped: the device has no full 32-lane compute subgroups");
        }
        std::puts("read first lane tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
