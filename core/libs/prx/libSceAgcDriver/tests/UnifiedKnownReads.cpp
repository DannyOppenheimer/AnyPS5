#include "prx/libSceAgcDriver/Unified/include/KnownReads.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

void require(bool holds, const char* text) {
    if (holds) return;
    std::fprintf(stderr, "failed: %s\n", text);
    std::exit(1);
}

}

int main() {
    using namespace AgcDriver::Unified;
    std::vector<ShaderRecompiler::KnownBuffer> buffers(2);
    buffers[0].fixedBytes = 64u;
    buffers[1].fixedBytes = 64u;
    buffers[1].written = true;
    require(KnownReads::FixedBytes(buffers, 0u) == 64u, "a read-only buffer keeps its fixed reads");
    require(KnownReads::FixedBytes(buffers, 1u) == 0u, "a written buffer has no fixed reads");
    require(KnownReads::FixedBytes(buffers, 2u) == 0u, "a buffer the shader does not list has no fixed reads");
    require(!KnownReads::EndsInsideFixedReads(0u, 64u), "an empty buffer is served by the zero block");
    require(KnownReads::EndsInsideFixedReads(63u, 64u), "one byte short needs padding");
    require(!KnownReads::EndsInsideFixedReads(64u, 64u), "an exact fit needs none");
    require(!KnownReads::EndsInsideFixedReads(4u, 0u), "no fixed reads, no padding");
    KnownReads::Block block;
    block.fill(std::byte{0xcd});
    std::vector<std::byte> data(20u, std::byte{0x11});
    const auto padded = KnownReads::ZeroPadded(data, 64u, block);
    require(padded.size() == 64u, "the padded copy covers every fixed read");
    for (std::size_t index = 0; index < padded.size(); ++index) require(padded[index] == (index < data.size() ? std::byte{0x11} : std::byte{0}), "data first, zeros behind it");
    const std::vector<std::byte> longer(80u, std::byte{0x22});
    require(KnownReads::ZeroPadded(longer, 64u, block).size() == 64u, "a longer buffer is cut at the fixed reads");
    require(KnownReads::ZeroPadded(data, ShaderRecompiler::KnownBuffer::FixedReadLimitBytes, block).size() == block.size(), "the block holds the largest fixed read");
    std::puts("known read tests passed");
    return 0;
}
