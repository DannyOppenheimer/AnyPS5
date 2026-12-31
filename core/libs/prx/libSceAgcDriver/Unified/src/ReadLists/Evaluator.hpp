#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_READLISTS_EVALUATOR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_READLISTS_EVALUATOR_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/src/ReadLists/Shared.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

bool signedAddress(std::uint64_t base, std::int64_t offset, std::uint64_t& result) {
    if (base > AddressMask) return false;
    if (offset < 0) {
        const auto magnitude = std::uint64_t{0} - static_cast<std::uint64_t>(offset);
        if (magnitude > base) return false;
        result = base - magnitude;
        return true;
    }
    const auto magnitude = static_cast<std::uint64_t>(offset);
    if (magnitude > AddressMask - base) return false;
    result = base + magnitude;
    return true;
}

template <typename Snapshot>
auto* outputValue(Snapshot& snapshot, const Patch& patch) {
    auto* values = patch.role == Role::Buffer ? &snapshot.buffers : (patch.role == Role::KnownBuffer || patch.role == Role::KnownPointer) ? &snapshot.knownBuffers : patch.role == Role::Image ? &snapshot.images : nullptr;
    using Value = std::remove_reference_t<decltype((*values)[0])>;
    if (values == nullptr || patch.index >= values->size() || patch.dword >= (*values)[patch.index].dwords.size()) return static_cast<Value*>(nullptr);
    return &(*values)[patch.index];
}

bool outputMatches(const ShaderRecompiler::ResourceSnapshot& snapshot, const Patch& patch, std::uint32_t value) {
    if (patch.role == Role::Flat) return patch.index < snapshot.flattenedSrt.size() && snapshot.flattenedSrt[patch.index] == value;
    const auto* descriptor = outputValue(snapshot, patch);
    return descriptor != nullptr && patch.dword < descriptor->dwordCount && descriptor->dwords[patch.dword] == value;
}

float float32(std::uint64_t bits) {
    return std::bit_cast<float>(static_cast<std::uint32_t>(bits));
}

std::uint64_t float32Bits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}

bool combine(const GraphNode& node, const std::array<std::uint64_t, 5>& operand, std::uint64_t& result) {
    const auto a = operand[0];
    const auto b = operand[1];
    const auto c = operand[2];
    const auto d = operand[3];
    switch (node.op) {
        case NodeOp::ConvertF32U32: result = float32Bits(static_cast<float>(static_cast<std::uint32_t>(a))); return true;
        case NodeOp::ConvertU32F32: {
            const auto value = float32(a);
            if (!std::isfinite(value) || value < 0.0f || static_cast<double>(value) > 4294967295.0) return false;
            result = static_cast<std::uint32_t>(value);
            return true;
        }
        case NodeOp::FMul32: result = float32Bits(float32(a) * float32(b)); return true;
        case NodeOp::FTrunc32: result = float32Bits(std::trunc(float32(a))); return true;
        case NodeOp::FIsNan32: result = std::isnan(float32(a)) ? 1u : 0u; return true;
        case NodeOp::FOrdLessEqual32: result = float32(a) <= float32(b) ? 1u : 0u; return true;
        case NodeOp::FOrdGreaterEqual32: result = float32(a) >= float32(b) ? 1u : 0u; return true;
        case NodeOp::FUnordLessEqual32: result = !(float32(a) > float32(b)) ? 1u : 0u; return true;
        case NodeOp::FUnordGreaterEqual32: result = !(float32(a) < float32(b)) ? 1u : 0u; return true;
        case NodeOp::SMin32: result = static_cast<std::uint32_t>(std::min(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)), std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)))); return true;
        case NodeOp::UMin32: result = std::min(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b)); return true;
        case NodeOp::SMax32: result = static_cast<std::uint32_t>(std::max(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)), std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)))); return true;
        case NodeOp::UMax32: result = std::max(static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b)); return true;
        case NodeOp::Sar32: result = static_cast<std::uint32_t>(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)) >> (b & 31u)); return true;
        case NodeOp::Sar64: result = static_cast<std::uint64_t>(std::bit_cast<std::int64_t>(a) >> (b & 63u)); return true;
        case NodeOp::SExtract: {
            const auto offset = static_cast<std::uint32_t>(b);
            const auto width = static_cast<std::uint32_t>(c);
            if (offset > 32u || width > 32u - offset) return false;
            if (width == 0u) {
                result = 0;
                return true;
            }
            const auto mask = width == 32u ? 0xffffffffu : (std::uint32_t{1} << width) - 1u;
            auto bits = (static_cast<std::uint32_t>(a) >> offset) & mask;
            if (width < 32u && (bits & (std::uint32_t{1} << (width - 1u))) != 0u) bits |= ~mask;
            result = bits;
            return true;
        }
        case NodeOp::Insert: {
            const auto offset = static_cast<std::uint32_t>(c);
            const auto width = static_cast<std::uint32_t>(d);
            if (offset > 32u || width > 32u - offset) return false;
            if (width == 0u) {
                result = static_cast<std::uint32_t>(a);
                return true;
            }
            const auto mask = width == 32u ? 0xffffffffu : ((std::uint32_t{1} << width) - 1u) << offset;
            result = (static_cast<std::uint32_t>(a) & ~mask) | ((static_cast<std::uint32_t>(b) << offset) & mask);
            return true;
        }
        case NodeOp::IEqual32: result = static_cast<std::uint32_t>(a) == static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
        case NodeOp::INotEqual32: result = static_cast<std::uint32_t>(a) != static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
        case NodeOp::SLess32: result = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(a)) < std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(b)) ? 1u : 0u; return true;
        case NodeOp::ULess32: result = static_cast<std::uint32_t>(a) < static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
        case NodeOp::UGreater32: result = static_cast<std::uint32_t>(a) > static_cast<std::uint32_t>(b) ? 1u : 0u; return true;
        case NodeOp::LogicalAnd: result = a != 0u && b != 0u ? 1u : 0u; return true;
        case NodeOp::LogicalOr: result = a != 0u || b != 0u ? 1u : 0u; return true;
        case NodeOp::LogicalXor: result = (a != 0u) != (b != 0u) ? 1u : 0u; return true;
        case NodeOp::LogicalNot: result = a == 0u ? 1u : 0u; return true;
        default: break;
    }
    switch (node.op) {
        case NodeOp::And32: result = static_cast<std::uint32_t>(a & b); return true;
        case NodeOp::And64: result = a & b; return true;
        case NodeOp::Or32: result = static_cast<std::uint32_t>(a | b); return true;
        case NodeOp::Xor32: result = static_cast<std::uint32_t>(a ^ b); return true;
        case NodeOp::Not32: result = ~static_cast<std::uint32_t>(a); return true;
        case NodeOp::IAdd32: result = static_cast<std::uint32_t>(a + b); return true;
        case NodeOp::IAdd64: result = a + b; return true;
        case NodeOp::ISub32: result = static_cast<std::uint32_t>(a - b); return true;
        case NodeOp::ISub64: result = a - b; return true;
        case NodeOp::IMul32: result = static_cast<std::uint32_t>(a * b); return true;
        case NodeOp::IMul64: result = a * b; return true;
        case NodeOp::Shl32: result = static_cast<std::uint32_t>(a) << (b & 31u); return true;
        case NodeOp::Shl64: result = a << (b & 63u); return true;
        case NodeOp::Shr32: result = static_cast<std::uint32_t>(a) >> (b & 31u); return true;
        case NodeOp::Shr64: result = a >> (b & 63u); return true;
        case NodeOp::ExtractHalf: result = static_cast<std::uint32_t>(a >> (node.component * 32u)); return true;
        case NodeOp::AddCarry: {
            const auto sum = static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) + static_cast<std::uint32_t>(b);
            result = node.component == 0u ? static_cast<std::uint32_t>(sum) : static_cast<std::uint32_t>(sum >> 32u);
            return true;
        }
        case NodeOp::ConstructU64: result = static_cast<std::uint32_t>(a) | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(b)) << 32u); return true;
        case NodeOp::UExtract: {
            const auto offset = static_cast<std::uint32_t>(b);
            const auto width = static_cast<std::uint32_t>(c);
            if (offset > 32u || width > 32u - offset) return false;
            const auto mask = width == 32u ? 0xffffffffu : width == 0u ? 0u : (std::uint32_t{1} << width) - 1u;
            result = width == 0u ? 0u : (static_cast<std::uint32_t>(a) >> offset) & mask;
            return true;
        }
        case NodeOp::Select: result = a != 0u ? b : c; return true;
        default: return false;
    }
}

bool runPickSteps(const Shape& shape, std::span<const std::uint32_t> leaves, std::array<std::uint64_t, MaxPickSteps>& results) {
    for (std::size_t index = 0; index < shape.pickSteps.size(); ++index) {
        const auto& step = shape.pickSteps[index];
        if (step.leaf != NoLeaf) {
            results[index] = leaves[step.leaf];
            continue;
        }
        if (step.node.op == NodeOp::Const) {
            results[index] = step.node.immediate;
            continue;
        }
        std::array<std::uint64_t, 5> operand{};
        for (std::uint8_t argument = 0; argument < step.node.argumentCount && argument < operand.size(); ++argument) operand[argument] = results[step.node.arguments[argument]];
        if (!combine(step.node, operand, results[index])) return false;
    }
    return true;
}

std::optional<std::uint32_t> entryDword(std::uint32_t offset, std::uint32_t immediate, std::uint64_t size) {
    const auto place = static_cast<std::uint64_t>(offset & ~3u) + (immediate & ~3u);
    if (place > 0xffffffffull || place + sizeof(std::uint32_t) > size) return std::nullopt;
    return static_cast<std::uint32_t>(place);
}

bool placeEntry(const TablePick& pick, const PickPlaces& places, const std::array<std::uint64_t, MaxPickSteps>& results, PickedEntry& entry) {
    ShaderRecompiler::ShaderBufferResource heap;
    for (std::size_t word = 0; word < places.heap.size(); ++word) heap.fields[word] = static_cast<std::uint32_t>(results[places.heap[word]]);
    const auto offset = static_cast<std::uint32_t>(results[places.selection]);
    const auto base = heap.Base48();
    if (heap.Type() != 0u || base == 0u || (offset >= pick.foldedAddend && offset > 0xffffffffu - pick.foldedCarry)) return false;
    constexpr auto Last = static_cast<std::uint32_t>((EntryWords - 1u) * sizeof(std::uint32_t));
    const auto size = heap.GetSize();
    const auto first = entryDword(offset, pick.offset, size);
    const auto last = entryDword(offset, pick.offset + Last, size);
    if (!first.has_value() || !last.has_value() || *last < *first || *last - *first != Last || ((base + *first) & 3u) != 0u) return false;
    entry.address = base + *first;
    entry.base = base + ((offset & ~3u) + (pick.offset & ~3u)) - ((pick.addend & ~3u) + (pick.offset & ~3u));
    return true;
}

ShaderRecompiler::DescriptorValue entryValue(const PickedEntry& entry) {
    ShaderRecompiler::DescriptorValue value;
    value.dwordCount = static_cast<std::uint32_t>(EntryWords);
    value.availableDwordMask = 0xffu;
    std::ranges::copy(entry.words, value.dwords.begin());
    return value;
}

struct Entry {
    StageKey key;
    std::shared_ptr<const ReadList> list;
    std::uint64_t used = 0;
};

struct Table {
    static constexpr std::size_t Sets = 4096;
    static constexpr std::size_t Stripes = 64;
    struct alignas(64) Stripe {
        SrwMutex mutex;
    };
    std::array<Stripe, Stripes> stripes;
    std::array<std::vector<Entry>, Sets> sets{};
    std::atomic<std::uint64_t> clock{1};
};

Table& table() {
    static auto* held = new Table();
    return *held;
}

void keepImageKeys(ReadList& list, const ShaderRecompiler::ResourceSnapshot* snapshot);

}

}

#endif
