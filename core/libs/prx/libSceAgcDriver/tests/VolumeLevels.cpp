#include "SpirvBackend/SpirvModule.hpp"
#include "SpirvBackend/SpirvSpecialization.hpp"
#include <spirv/unified1/spirv.hpp>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ShaderRecompiler;

struct Shape {
    spv::Dim dimension = spv::Dim3D;
    bool used = true;
    bool loop = true;
    bool helper = false;
    bool nonUniform = false;
};

std::vector<std::uint32_t> build(const Shape& shape) {
    SpirvModule module;
    module.EmitCapability(spv::CapabilityShader);
    module.EmitCapability(spv::CapabilityImageQuery);
    const auto typeVoid = module.Type(spv::OpTypeVoid);
    const auto typeBool = module.Type(spv::OpTypeBool);
    const auto typeU32 = module.Type(spv::OpTypeInt, 32u, 0u);
    const auto typeF32 = module.Type(spv::OpTypeFloat, 32u);
    const auto typeMain = module.Type(spv::OpTypeFunction, typeVoid);
    const auto typeHelper = module.Type(spv::OpTypeFunction, typeU32);
    const auto typeImage = module.Type(spv::OpTypeImage, typeF32, shape.dimension, 0u, 0u, 0u, 1u, spv::ImageFormatUnknown);
    const auto typeImagePointer = module.Type(spv::OpTypePointer, spv::StorageClassUniformConstant, typeImage);
    const auto typeOutputPointer = module.Type(spv::OpTypePointer, spv::StorageClassPrivate, typeU32);
    const auto zero = module.Constant(spv::OpConstant, typeU32, 0u);
    const auto one = module.Constant(spv::OpConstant, typeU32, 1u);
    const auto image = module.DefineGlobalVariable(typeImagePointer, spv::StorageClassUniformConstant);
    const auto output = module.DefineGlobalVariable(typeOutputPointer, spv::StorageClassPrivate);
    const auto entry = module.AllocateId();
    const auto helper = module.AllocateId();
    module.EmitEntryPoint(spv::ExecutionModelGLCompute, entry, "main", {image, output});
    const auto query = [&] {
        const auto loaded = module.AllocateId();
        const auto levels = module.AllocateId();
        module.AddFunction(spv::OpLoad, typeImage, loaded, image);
        module.AddFunction(spv::OpImageQueryLevels, typeU32, levels, loaded);
        if (shape.nonUniform) module.AddAnnotation(spv::OpDecorate, loaded, spv::DecorationNonUniform);
        return levels;
    };
    if (shape.helper) {
        module.AddFunction(spv::OpFunction, typeU32, helper, spv::FunctionControlDontInlineMask, typeHelper);
        module.AddFunction(spv::OpLabel, module.AllocateId());
        module.AddFunction(spv::OpReturnValue, query());
        module.AddFunction(spv::OpFunctionEnd);
    }
    const auto body = [&] {
        auto levels = 0u;
        if (shape.helper) {
            levels = module.AllocateId();
            module.AddFunction(spv::OpFunctionCall, typeU32, levels, helper);
        } else {
            levels = query();
        }
        if (shape.used) module.AddFunction(spv::OpStore, output, levels);
    };
    module.AddFunction(spv::OpFunction, typeVoid, entry, spv::FunctionControlMaskNone, typeMain);
    const auto start = module.AllocateId();
    module.AddFunction(spv::OpLabel, start);
    if (shape.loop) {
        const auto header = module.AllocateId();
        const auto test = module.AllocateId();
        const auto inside = module.AllocateId();
        const auto next = module.AllocateId();
        const auto after = module.AllocateId();
        const auto index = module.AllocateId();
        const auto step = module.AllocateId();
        const auto more = module.AllocateId();
        const auto limit = module.AllocateId();
        module.AddFunction(spv::OpLoad, typeU32, limit, output);
        module.AddFunction(spv::OpBranch, header);
        module.AddFunction(spv::OpLabel, header);
        module.AddFunction(spv::OpPhi, typeU32, index, zero, start, step, next);
        module.AddFunction(spv::OpLoopMerge, after, next, spv::LoopControlMaskNone);
        module.AddFunction(spv::OpBranch, test);
        module.AddFunction(spv::OpLabel, test);
        module.AddFunction(spv::OpULessThan, typeBool, more, index, limit);
        module.AddFunction(spv::OpBranchConditional, more, inside, after);
        module.AddFunction(spv::OpLabel, inside);
        body();
        module.AddFunction(spv::OpBranch, next);
        module.AddFunction(spv::OpLabel, next);
        module.AddFunction(spv::OpIAdd, typeU32, step, index, one);
        module.AddFunction(spv::OpBranch, header);
        module.AddFunction(spv::OpLabel, after);
    } else {
        body();
    }
    module.AddFunction(spv::OpReturn);
    module.AddFunction(spv::OpFunctionEnd);
    return module.Finalize();
}

struct Found {
    std::uint32_t queries = 0;
    std::uint32_t apart = 0;
    std::uint32_t nonUniform = 0;
};

Found look(std::span<const std::uint32_t> words) {
    Found found;
    std::map<std::uint32_t, std::uint32_t> loadedFrom;
    std::map<std::uint32_t, bool> nonUniform;
    std::uint32_t parameter = 0;
    bool keptApart = false;
    for (std::size_t at = 5; at < words.size() && (words[at] >> 16u) != 0u; at += words[at] >> 16u) {
        const auto op = words[at] & 0xffffu;
        if (op == spv::OpDecorate && words[at + 2] == spv::DecorationNonUniform) nonUniform[words[at + 1]] = true;
        if (op == spv::OpFunction) {
            keptApart = (words[at + 3] & spv::FunctionControlDontInlineMask) != 0u;
            parameter = 0;
        }
        if (op == spv::OpFunctionParameter) parameter = words[at + 2];
        if (op == spv::OpLoad) loadedFrom[words[at + 2]] = words[at + 3];
        if (op != spv::OpImageQueryLevels) continue;
        ++found.queries;
        if (keptApart && parameter != 0u && loadedFrom[words[at + 3]] == parameter) ++found.apart;
        if (nonUniform[words[at + 3]]) ++found.nonUniform;
    }
    return found;
}

void expect(const char* name, const Shape& shape, std::uint32_t queries, std::uint32_t apart) {
    const auto specialized = SpecializeSpirv(build(shape));
    const auto found = look(specialized);
    if (found.queries != queries || found.apart != apart) throw std::runtime_error(std::string(name) + ": " + std::to_string(found.queries) + " level queries, " + std::to_string(found.apart) + " in a function of their own; expected " + std::to_string(queries) + " and " + std::to_string(apart));
    if (shape.nonUniform && found.nonUniform != found.queries) throw std::runtime_error(std::string(name) + ": the moved query lost its non-uniform image");
    if (SpecializeSpirv(specialized) != specialized) throw std::runtime_error(std::string(name) + ": specializing the module again changed it");
    std::printf("%s: %u level queries, %u in a function of their own\n", name, found.queries, found.apart);
}

}

int main() {
    try {
        expect("a volume's levels nobody uses", {.used = false}, 0u, 0u);
        expect("a plane's levels nobody uses", {.dimension = spv::Dim2D, .used = false}, 0u, 0u);
        expect("a volume's levels in a loop", {}, 1u, 1u);
        expect("a volume's levels in a function a loop calls", {.helper = true}, 1u, 1u);
        expect("the levels of a volume picked per lane, in a loop", {.nonUniform = true}, 1u, 1u);
        expect("a volume's levels outside a loop", {.loop = false}, 1u, 0u);
        expect("a plane's levels in a loop", {.dimension = spv::Dim2D}, 1u, 0u);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
