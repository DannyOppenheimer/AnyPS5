#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_DIAGNOSTICS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_DIAGNOSTICS_HPP

#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Totals.hpp"

namespace AgcDriver::Unified::Record {

namespace {

struct RecordDumpRequest {
    std::uint32_t width = 0;
    std::int64_t seconds = 0;
    std::string directory;
    bool trace = false;
    std::string program;
    std::uint32_t every = 1;
};

TickClock::time_point processStart() {
    static const auto start = TickClock::now();
    return start;
}

const RecordDumpRequest& recordDumpRequest() {
    static const RecordDumpRequest request = [] {
        RecordDumpRequest parsed;
        const char* value = std::getenv("APS5_RECODE_DUMP_RECORDS");
        const char* directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (value == nullptr || directory == nullptr) return parsed;
        char* end = nullptr;
        parsed.width = static_cast<std::uint32_t>(std::strtoul(value, &end, 10));
        if (end != nullptr && *end == ':') parsed.seconds = std::strtoll(end + 1, nullptr, 10);
        parsed.directory = directory;
        parsed.trace = std::getenv("APS5_RECODE_DUMP_DRAWS") != nullptr;
        if (const char* program = nullptr) parsed.program = program;
        if (const char* every = nullptr) parsed.every = std::max<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(every, nullptr, 10)), 1u);
        return parsed;
    }();
    return request;
}

struct NanCensus {
    std::int64_t seconds = 0;
    std::uint32_t draws = 0;
};

struct FrameCapture {
    std::string directory;
    std::int64_t seconds = 0;
    std::uint32_t ops = 0;
    std::uint64_t bytes = 0;
    std::string from;
};

const FrameCapture& frameCapture() {
    static const FrameCapture capture = [] {
        FrameCapture parsed;
        const char* value = std::getenv("APS5_RECODE_FRAME_CAPTURE");
        const char* directory = std::getenv("APS5_RECODE_DUMP_DIR");
        if (value == nullptr || directory == nullptr) return parsed;
        char* end = nullptr;
        parsed.seconds = std::strtoll(value, &end, 10);
        parsed.ops = 3000u;
        parsed.bytes = std::uint64_t{8} << 30;
        if (end != nullptr && *end == ':') parsed.ops = static_cast<std::uint32_t>(std::strtoul(end + 1, &end, 10));
        if (end != nullptr && *end == ':') parsed.bytes = static_cast<std::uint64_t>(std::strtoull(end + 1, &end, 10)) << 20;
        parsed.directory = directory;
        if (const char* from = std::getenv("APS5_RECODE_FRAME_CAPTURE_FROM"); from != nullptr) parsed.from = from;
        return parsed;
    }();
    return capture;
}

struct CaptureEvents {
    std::mutex mutex;
    std::vector<std::string> lines;
};

CaptureEvents& captureEvents() {
    static CaptureEvents events;
    return events;
}

std::optional<Graphics::MeshGrid> meshGridOf(const Graphics::Context& context, const ShaderRecompiler::MeshConfiguration& mesh, const Pm4::DrawParameters& parameters) {
    const auto primitives = (parameters.indexCount - DrawChain::MeshInputSize(mesh)) / DrawChain::MeshInputStep(mesh) + 1u;
    return Graphics::MeshGridFor(context, (primitives - 1u) / mesh.primitivesPerGroup + 1u, parameters.instanceCount);
}

void placeMeshWords(const Pm4::DrawParameters& parameters, std::uint32_t layerStride, bool restarts, VkDeviceAddress arguments, std::span<std::byte> block) {
    const auto firstVertex = parameters.indirect ? parameters.indirect->vertexConstant : parameters.firstVertex;
    const auto firstInstance = parameters.indirect ? parameters.indirect->instanceConstant : parameters.firstInstance;
    const auto indexWord = parameters.indexed ? parameters.indexSize | (restarts ? ShaderRecompiler::MeshIndexRestartTable : 0u) : 0u;
    const std::array<std::uint32_t, ShaderRecompiler::MeshDrawPushBytes / 4> words{parameters.indexCount, firstVertex, firstInstance, indexWord | layerStride << ShaderRecompiler::MeshLayerStrideShift, static_cast<std::uint32_t>(arguments), static_cast<std::uint32_t>(arguments >> 32u)};
    std::memcpy(block.data() + ShaderRecompiler::MeshDrawPushOffsetBytes, words.data(), sizeof(words));
}

bool meshWordsFit(std::span<const Resolve::ResolvedStage> stages) {
    return std::ranges::none_of(stages, [](const auto& stage) {
        const auto bytes = stage.program.result->pushConstants.size();
        return bytes != 0u && stage.program.pushOffset < Graphics::PipelinePushSlotBytes && stage.program.pushOffset + bytes > ShaderRecompiler::MeshDrawPushOffsetBytes;
    });
}

const std::string& censusReads() {
    static const std::string list = [] {
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_READS");
        return std::string(value == nullptr ? "" : value);
    }();
    return list;
}

bool censusReadsOf(std::uint64_t program) {
    return !censusReads().empty() && (censusReads() == "all" || Downgrades::ListedHash(censusReads(), program));
}

const std::string& censusWriters() {
    static const std::string list = [] {
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS_WRITERS");
        return std::string(value == nullptr ? "" : value);
    }();
    return list;
}

const NanCensus& nanCensus() {
    static const NanCensus census = [] {
        NanCensus parsed;
        const char* value = std::getenv("APS5_RECODE_NAN_CENSUS");
        if (value == nullptr) return parsed;
        char* end = nullptr;
        parsed.seconds = std::strtoll(value, &end, 10);
        parsed.draws = end != nullptr && *end == ':' ? static_cast<std::uint32_t>(std::strtoul(end + 1, nullptr, 10)) : 200u;
        return parsed;
    }();
    return census;
}

}

}

#endif
