#include "prx/libSceAgcDriver/Unified/include/Decoder.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawRegisterKey.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthCopyDraw.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <cstring>
#include <exception>
#include <span>
#include <stdexcept>
#include <utility>

namespace AgcDriver::Unified {

namespace {

enum Bank : std::uint8_t {
    BankContext = 1,
    BankShader = 2,
    BankUserConfig = 4,
    BankScalars = 8,
    BankAll = 15,
};

std::uint64_t join(std::uint32_t low, std::uint32_t high) {
    return low | (static_cast<std::uint64_t>(high) << 32u);
}

std::uint8_t touchedBanks(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
    switch (opcode) {
        case 0x10:
            switch ((packet[0] >> 2u) & 0x3fu) {
                case 0x09: return BankAll;
                case 0x1a: return BankContext;
                default: return 0;
            }
        case 0x11: case 0x13: case 0x26: case 0x2a: case 0x2f: return BankScalars;
        case 0x12: case 0x51: case 0x69: case 0x9f: return BankContext;
        case 0x63: case 0x76: return BankShader;
        case 0x64: case 0x79: case 0x7a: return BankUserConfig | BankScalars;
        case 0x37: return Pm4::CopyDataToRegister(packet) ? BankUserConfig | BankScalars : 0;
        default: return 0;
    }
}

constexpr std::uint32_t DbShaderControl = 0x203;
constexpr std::uint32_t PrimitiveOrderedPixelShader = 1u << 16u;

bool sealsPassWrites(std::span<const std::uint32_t> packet) {
    if (packet.size() < 2) return false;
    switch (packet[1] & 0x3fu) {
        case 0x07: case 0x0f: case 0x10: case 0x16: case 0x2a: case 0x2c: case 0x2e: case 0x31: return true;
        default: return false;
    }
}

bool executesWithoutMemory(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
    switch (opcode) {
        case 0x10: {
            const auto operation = (packet[0] >> 2u) & 0x3fu;
            return operation == 0 || operation == 0x09 || operation == 0x0b || operation == 0x0c || operation == 0x1a;
        }
        case 0x11: case 0x12: case 0x13: case 0x20: case 0x26: case 0x28: case 0x2a: case 0x2f: case 0x51: case 0x59:
        case 0x69: case 0x76: case 0x79: case 0x7a: case 0x81:
            return true;
        case 0x37: return packet.size() > 4 && Pm4::CopyDataToRegister(packet);
        case 0x46: return Pm4::SampleControl(packet);
        default: return false;
    }
}

bool plainRelease(std::span<const std::uint32_t> packet) {
    constexpr std::uint32_t CacheActions = 0x01fff000u;
    return packet.size() >= 7u && ((packet[0] >> 8u) & 0xffu) == 0x49u && (packet[1] & CacheActions) == 0u;
}

bool endsWithoutOrdering(std::span<const std::uint32_t> packet) {
    if (!plainRelease(packet)) return false;
    const auto event = packet[1] & 0x3fu;
    return event == 0x28u || event == 0x2fu || event == 0x30u;
}

bool leavesDispatchesUnordered(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
    if (Pm4::DrawOpcode(opcode)) return true;
    switch (opcode) {
        case 0x49: return endsWithoutOrdering(packet);
        case 0x10: return executesWithoutMemory(packet, opcode);
        case 0x11: case 0x12: case 0x13: case 0x15: case 0x16: case 0x26: case 0x28: case 0x2a: case 0x2f: case 0x3f: case 0x51:
        case 0x63: case 0x64: case 0x69: case 0x76: case 0x79: case 0x7a: case 0x81: case 0x9f:
            return true;
        default: return false;
    }
}

bool changesStateFromMemory(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
    switch (opcode) {
        case 0x45: case 0x91: return true;
        case 0x40: return packet.size() >= 6 && Pm4::CopyDataToRegister(packet);
        default: return false;
    }
}

DrawScalars scalarsOf(const QueueState& queue) {
    return {queue.indexBase, queue.drawIndirectBase, queue.dispatchIndirectBase, queue.indexBufferSize.value_or(0), queue.indexBufferSize.has_value(), queue.indexType, queue.instanceCount};
}

}

class Decoder {
public:
    Decoder(const DriverDetail::Submission& submission, DecodeState& state, Sink& sink) : submission(submission), state(state), sink(sink) {}

    void Run() {
        const auto& commands = submission.commands;
        std::size_t firstSpecial = commands.size();
        for (const auto& [pos, unused] : submission.renderingWaits) firstSpecial = std::min(firstSpecial, pos);
        for (const auto& [pos, unused] : submission.flips) firstSpecial = std::min(firstSpecial, pos);
        static const bool traceContextState = std::getenv("APS5_TRACE_CONTEXT_STATE") != nullptr;
        startBarrierEpoch();
        for (std::size_t cursor = 0; cursor < commands.size();) {
            const auto header = commands[cursor];
            if (Pm4::FillerPacket(header)) {
                ++cursor;
                continue;
            }
            const auto count = Pm4::PacketWords(header);
            if (count > commands.size() - cursor) {
                ++state.counts.truncated;
                return;
            }
            if ((header & 0xc00000fdu) == 0xc0000000u && ranges.empty() && state.guards.empty() && cursor >= conditionalUntil && (cursor < firstSpecial || (!submission.renderingWaits.contains(cursor) && !submission.flips.contains(cursor)))) {
                const auto opcode = (header >> 8u) & 0xffu;
                if (opcode == 0x76u && count >= 2u) {
                    const auto regWord = commands[cursor + 1u];
                    if (regWord != 0xffffffffu) {
                        const auto offset = regWord & ~0x70000000u;
                        const auto regCount = count - 2u;
                        if (offset <= 0xffffu && regCount <= 0x10000u - offset) {
                            if (state.state.shader.WriteRange(offset, commands.data() + cursor + 2u, regCount)) state.shaderDirty = true;
                            cursor += count;
                            continue;
                        }
                    }
                } else if (opcode == 0x69u && count >= 2u && !traceContextState && state.queueId == 0u) {
                    const auto regWord = commands[cursor + 1u];
                    if (regWord != 0xffffffffu) {
                        const auto offset = regWord & ~0x70000000u;
                        const auto regCount = count - 2u;
                        if (offset <= 0xffffu && regCount <= 0x10000u - offset) {
                            if (state.state.context.WriteRange(offset, commands.data() + cursor + 2u, regCount)) state.contextDirty = true;
                            cursor += count;
                            continue;
                        }
                    }
                } else if (opcode == 0x10u) {
                    cursor += count;
                    continue;
                }
            }
            decodePacket(std::span(commands).subspan(cursor, count), cursor);
            cursor += count;
        }
    }

private:
    void decodePacket(std::span<const std::uint32_t> packet, std::size_t cursor) {
        const auto header = packet[0];
        const auto opcode = (header >> 8u) & 0xffu;
        const bool predicatedPacket = Pm4::Predicated(header) && state.state.predication.operation != 0;
        const bool conditional = cursor < conditionalUntil || predicatedPacket;
        current = {cursor, opcode, conditional, packet};
        if (!ranges.empty()) std::erase_if(ranges, [cursor](const OperationGuard& guard) { return guard.end <= cursor; });
        if (!ranges.empty() || !state.guards.empty()) state.guards.assign(ranges.begin(), ranges.end());
        if (predicatedPacket) state.guards.push_back(predicationGuard(cursor, cursor + packet.size()));
        if (!leavesDispatchesUnordered(packet, opcode)) startBarrierEpoch();

        if (opcode == 0x3f || opcode == 0x22) {
            const auto end = submission.conditionalEnds.find(cursor);
            if (end != submission.conditionalEnds.end() && (opcode == 0x22 || conditional)) {
                conditionalUntil = std::max(conditionalUntil, end->second);
                if (opcode == 0x22 && packet.size() == 5u) {
                    OperationGuard guard{submission.serial, cursor, end->second, true};
                    std::copy(packet.begin(), packet.end(), guard.words.begin());
                    ranges.push_back(guard);
                } else if (opcode == 0x3f && predicatedPacket) {
                    ranges.push_back(predicationGuard(cursor, end->second));
                }
            }
            return;
        }
        if (!submission.renderingWaits.empty() && submission.renderingWaits.contains(cursor)) {
            ++state.counts.waits;
            emit(OpKind::RenderingWait, 0, 0, 0);
            return;
        }
        if (header == RenderingWaitPacketHeader) {
            ++state.counts.waits;
            emit(OpKind::Wait, 0, 0, 0);
            return;
        }
        if (!submission.flips.empty() && submission.flips.contains(cursor)) {
            if (opcode == 0x49) labelStore(packet, true);
            ++state.counts.flips;
            emit(OpKind::Flip, 0, 0, submission.flipHandles.contains(cursor) ? submission.flipHandles.at(cursor) : 0);
            return;
        }
        if (Pm4::DrawOpcode(opcode)) {
            draw(Pm4::IndirectDrawOpcode(opcode) ? OpKind::DrawIndirect : OpKind::Draw, packet);
            return;
        }
        switch (opcode) {
            case 0x76:
                if (packet.size() >= 2u && (header & 0xc00000fcu) == 0xc0000000u && packet[1] != 0xffffffffu) {
                    const auto offset = packet[1] & ~0x70000000u;
                    if (offset <= 0xffffu && packet.size() - 2u <= 0x10000u - offset) {
                        if (state.state.shader.WriteRange(offset, packet.data() + 2u, packet.size() - 2u)) state.shaderDirty = true;
                        return;
                    }
                }
                break;
            case 0x69: {
                static const bool traceContextState = std::getenv("APS5_TRACE_CONTEXT_STATE") != nullptr;
                if (!traceContextState && state.queueId == 0u && packet.size() >= 2u && (header & 0xc00000fcu) == 0xc0000000u && packet[1] != 0xffffffffu) {
                    const auto offset = packet[1] & ~0x70000000u;
                    if (offset <= 0xffffu && packet.size() - 2u <= 0x10000u - offset) {
                        if (state.state.context.WriteRange(offset, packet.data() + 2u, packet.size() - 2u)) state.contextDirty = true;
                        return;
                    }
                }
                break;
            }
            case 0x15: case 0x16: dispatch(packet, opcode); return;
            case 0x3c: case 0x93: wait(packet); return;
            case 0x39:
                if (packet.size() < 3) return;
                ++state.counts.waits;
                emit(OpKind::Wait, join(packet[1], packet[2]), 8, 0);
                return;
            case 0x49: labelStore(packet); return;
            case 0x37:
                if (!Pm4::CopyDataToRegister(packet)) {
                    labelStore(packet);
                    return;
                }
                break;
            case 0x40: case 0x50: case 0x83:
                if (!changesStateFromMemory(packet, opcode)) {
                    store(packet, opcode);
                    return;
                }
                break;
            case 0x63: case 0x64: case 0x9f: indirectRegisters(packet, opcode); return;
            case 0x46:
                if (Pm4::SampleDump(packet)) {
                    if (packet.size() == 4u) emit(OpKind::SampleDump, Pm4::SampleDumpAddress(packet), Pm4::SampleDumpBytes, 0);
                    return;
                }
                if (sealsPassWrites(packet)) emit(OpKind::Marker, 0, 0, 0);
                break;
            case 0x58:
                emit(OpKind::Marker, 0, 0, 0);
                return;
            default: break;
        }
        if (changesStateFromMemory(packet, opcode)) {
            ++state.counts.stateFromMemory;
            return;
        }
        if (!executesWithoutMemory(packet, opcode)) return;
        try {
            Pm4::Execute(packet, state.state);
        } catch (const std::exception&) {
        }
        markDirty(touchedBanks(packet, opcode));
    }

    OperationGuard predicationGuard(std::size_t start, std::size_t end) const {
        OperationGuard guard{submission.serial, start, end, false};
        guard.predication = state.state.predication;
        guard.sampleDumpBlocks = state.state.sampleDumpBlocks;
        return guard;
    }

    void markDirty(std::uint8_t banks) {
        state.contextDirty |= (banks & BankContext) != 0;
        state.shaderDirty |= (banks & BankShader) != 0;
        state.userConfigDirty |= (banks & BankUserConfig) != 0;
        state.scalarsDirty |= (banks & BankScalars) != 0;
    }

    template <typename TRing, typename TValue>
    std::uint64_t take(TRing& ring, const TValue& live, bool& dirty) {
        typename TRing::View view;
        while (!ring.TryTake(live, dirty, view)) {
            ++state.counts.snapshotStalls;
            sink.MakeRoom();
        }
        return view.id;
    }

    SnapshotIds snapshot() {
        SnapshotIds ids;
        if (!state.takeSnapshots) return ids;
        ids.context = take(state.context, state.state.context, state.contextDirty);
        ids.userConfig = take(state.userConfig, state.state.userConfig, state.userConfigDirty);
        ids.shader = take(state.shader, state.state.shader, state.shaderDirty);
        ids.scalars = take(state.scalars, scalarsOf(state.state), state.scalarsDirty);
        return ids;
    }

    void startBarrierEpoch() {
        if (++state.barrierEpoch == 0u) state.barrierEpoch = 1u;
    }

    void emit(OpKind kind, std::uint64_t address, std::uint64_t size, std::uint64_t value, const SnapshotIds& snapshots = {}, std::uint64_t mask = ~std::uint64_t{0}, std::uint8_t function = 0) {
        Operation operation;
        operation.kind = kind;
        operation.opcode = static_cast<std::uint8_t>(current.opcode);
        operation.predicated = current.conditional;
        operation.queue = state.queueId;
        operation.sequence = ++state.sequence;
        operation.submission = submission.serial;
        operation.packetOffset = static_cast<std::uint32_t>(current.cursor);
        if (!IsDraw(kind) && !IsDispatch(kind)) startBarrierEpoch();
        operation.barrierEpoch = state.barrierEpoch;
        operation.snapshots = snapshots;
        operation.address = address;
        operation.size = size;
        operation.value = value;
        operation.mask = mask;
        operation.function = function;
        operation.plainRelease = std::exchange(pendingPlainRelease, false);
        operation.rowLabel = std::exchange(pendingRowLabel, false);
        if (resolvedKey.has_value()) {
            operation.resolved = true;
            operation.key = *resolvedKey;
            operation.draw = resolvedDraw;
            resolvedKey.reset();
        }
        if (IsDispatch(kind)) operation.dispatch = pendingDispatch;
        const bool drawsOrDispatches = IsDraw(kind) || IsDispatch(kind);
        if (drawsOrDispatches && !state.takeSnapshots) state.takeVersions();
        if (state.structure != nullptr) {
            const auto known = state.takeSnapshots ? StructKeys::VersionsOf(snapshots) : state.versions;
            if (IsDraw(kind)) state.structure->Draw(operation, current.packet, state.state, known);
            else if (IsDispatch(kind)) state.structure->Dispatch(operation, current.packet, state.state, known);
            else state.structure->Other(operation);
        }
        ++state.counts.operations;
        if (current.conditional) ++state.counts.conditional;
        sink.Emit(operation);
    }

    struct ScopedDrawRegisters {
        DecodeState& state;
        QueueState& other;

        void exchange() {
            std::swap(state.state.context, other.context);
            std::swap(state.state.shader, other.shader);
            state.contextDirty = state.shaderDirty = true;
            state.targetContext = ~std::uint64_t{0};
        }

        ScopedDrawRegisters(DecodeState& state, QueueState& other) : state(state), other(other) { exchange(); }
        ~ScopedDrawRegisters() { exchange(); }
    };

    static std::optional<Graphics::DepthCopyPass> depthCopyOf(const QueueState& queue) {
        const auto aa = queue.context.find(0x2f8u);
        if (aa != queue.context.end() && (aa->second & 7u) != 0) return std::nullopt;
        try {
            if (Graphics::DecodeColorMetadataPass(queue)) return std::nullopt;
            return Graphics::DecodeDepthCopyPass(queue);
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }

    void draw(OpKind kind, std::span<const std::uint32_t> packet) {
        ++state.counts.draws;
        if (current.conditional) ++state.counts.conditionalDraws;
        const auto control = state.state.context.find(0x000u);
        if (state.resolve && kind == OpKind::Draw && control != state.state.context.end() && (control->second & 4u) != 0) {
            const auto copy = depthCopyOf(state.state);
            if (copy && !copy->stencil && copy->source.samples == 1u && copy->source.address != 0 && copy->color.coverageSamples == 1u) {
                auto replacement = DriverDetail::DepthCopyDraw(state.state, *copy);
                ScopedDrawRegisters scope(state, replacement);
                return emitDraw(kind, packet);
            }
        }
        emitDraw(kind, packet);
    }

    void emitDraw(OpKind kind, std::span<const std::uint32_t> packet) {
        if (const auto shaderControl = state.state.context.find(DbShaderControl); shaderControl != state.state.context.end() && (shaderControl->second & PrimitiveOrderedPixelShader) != 0u) startBarrierEpoch();
        const auto ids = snapshot();
        const std::uint64_t address = kind == OpKind::DrawIndirect && packet.size() >= 2 ? state.state.drawIndirectBase + packet[1] : 0;
        if (state.resolve && resolveDraw(kind, packet, ids)) return;
        emit(kind, address, 0, packet.size() >= 2 ? packet[1] : 0, ids);
    }

    bool resolveDraw(OpKind kind, std::span<const std::uint32_t> packet, const SnapshotIds& ids) {
        Pm4::DrawParameters draw{};
        std::uint64_t key = 0;
        try {
            draw = Pm4::ResolveDraw(packet, state.state);
            if (state.keysDraws) key = DriverDetail::RegisterStateKey(state.state);
        } catch (const std::exception&) {
            ++state.counts.resolveErrors;
            return false;
        }
        ++state.counts.resolved;
        if (state.uses) reportDrawUses(draw, ids);
        const std::uint64_t address = draw.indirect.has_value() ? draw.indirect->arguments : draw.indexAddress;
        const std::uint64_t size = draw.indirect.has_value() ? draw.indirect->RangeBytes() : draw.indexCount;
        resolvedKey = key;
        resolvedDraw = {draw.indexAddress, draw.indexCount, draw.indexSize, draw.instanceCount, draw.flags, draw.firstVertex, draw.firstInstance, draw.indexed, draw.indirect.has_value()};
        if (draw.indirect) {
            resolvedDraw.indirectAddress = draw.indirect->arguments;
            resolvedDraw.indirectBytes = draw.indirect->RangeBytes();
            if (draw.indirect->countIndirect) resolvedDraw.countAddress = draw.indirect->countAddress;
        }
        state.lastDraw = draw;
        state.lastDrawSequence = state.sequence + 1u;
        emit(kind, address, size, draw.instanceCount | (static_cast<std::uint64_t>(draw.indexSize) << 32u), ids);
        return true;
    }

    void reportDrawUses(const Pm4::DrawParameters& draw, const SnapshotIds& ids) {
        auto& buffer = state.useBuffer;
        buffer.clear();
        DrawUses(draw, buffer);
        if (ids.context != state.targetContext) {
            state.targetContext = ids.context;
            try {
                TargetUses(state.state, buffer);
            } catch (const std::exception&) {
            }
        }
        if (buffer.empty()) return;
        ++state.counts.useReports;
        state.uses(buffer);
    }

    void dispatch(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
        const bool direct = opcode == 0x15;
        if ((direct && packet.size() != 5) || (!direct && packet.size() != 3 && packet.size() != 4)) {
            return;
        }
        ++state.counts.dispatches;
        if (current.conditional) ++state.counts.conditionalDispatches;
        std::uint64_t address = 0;
        if (!direct) {
            try {
                address = Pm4::DispatchArgumentAddress(packet, state.state);
            } catch (const std::exception&) {
            }
        }
        const auto ids = snapshot();
        pendingDispatch = {};
        pendingDispatch.initiator = packet.back();
        pendingDispatch.indirect = !direct;
        pendingDispatch.indirectAddress = address;
        if (direct) {
            pendingDispatch.groupsX = packet[1];
            pendingDispatch.groupsY = packet[2];
            pendingDispatch.groupsZ = packet[3];
        }
        if (direct) emit(OpKind::Dispatch, 0, packet[3], join(packet[1], packet[2]), ids);
        else emit(OpKind::DispatchIndirect, address, 12, 0, ids);
        if (state.uses && !direct && address != 0) {
            const GuestUse use{address, 12, false};
            ++state.counts.useReports;
            state.uses(std::span(&use, 1));
        }
        noteDispatch(packet, direct);
    }

    void noteDispatch(std::span<const std::uint32_t> packet, bool direct) {
        auto& shader = state.state.shader;
        const auto holds = [&](std::uint32_t offset, std::uint32_t value) { return shader.contains(offset) && shader.at(offset) == value; };
        bool same = holds(0x200, packet.back());
        for (std::uint32_t i = 0; i < 3 && same; ++i) same = direct ? holds(0x201 + i, packet[1 + i]) : !shader.contains(0x201 + i);
        if (same) return;
        Pm4::NoteDispatchRegisters(packet, state.state);
        state.shaderDirty = true;
    }

    void wait(std::span<const std::uint32_t> packet) {
        try {
            const auto fields = Pm4::DecodeWait(packet);
            ++state.counts.waits;
            emit(OpKind::Wait, fields.address, fields.bytes, fields.reference, {}, fields.mask, static_cast<std::uint8_t>(fields.function));
        } catch (const std::exception&) {
        }
    }

    void labelStore(std::span<const std::uint32_t> packet, bool carriesFlip = false) {
        const std::uint8_t flipCarrier = carriesFlip ? 1u : 0u;
        if (current.opcode == 0x49u && packet.size() >= 7u) {
            const auto dataSelect = packet[2] >> 29u;
            const auto destination = join(packet[3], packet[4]);
            if ((dataSelect == 3u || dataSelect == 4u) && destination != 0u) {
                emit(OpKind::Copy, destination, 8u, 0u, {}, ~std::uint64_t{0}, flipCarrier);
                return;
            }
            if ((dataSelect == 1u || dataSelect == 2u) && destination != 0u) {
                const std::uint64_t value = dataSelect == 1u ? static_cast<std::uint64_t>(packet[5]) : join(packet[5], packet[6]);
                const std::uint64_t size = dataSelect == 1u ? 4u : 8u;
                pendingPlainRelease = plainRelease(packet);
                const auto interrupt = (packet[2] >> 24u) & 7u;
                pendingRowLabel = !carriesFlip && (interrupt == 0u || interrupt == 3u);
                emit(OpKind::LabelStore, destination, size, value, {}, ~std::uint64_t{0}, flipCarrier);
                return;
            }
            const auto interrupt = (packet[2] >> 24u) & 7u;
            if (!carriesFlip && packet.size() >= 8u && interrupt != 0u && interrupt != 3u) emit(OpKind::LabelStore, 0, 0, 0);
            return;
        }
        if (current.opcode == 0x37u && packet.size() > 4u) {
            const auto destinationSelect = (packet[1] >> 8u) & 0xfu;
            if (destinationSelect == 0u || destinationSelect == 4u || destinationSelect > 5u) return;
            const auto destination = join(packet[2], packet[3]);
            if (destination == 0u) return;
            const bool writeOne = (packet[1] & 0x10000u) != 0u;
            const std::size_t wordCount = writeOne ? 1u : packet.size() - 4u;
            if (wordCount <= 2u) {
                const std::uint64_t value = writeOne ? static_cast<std::uint64_t>(packet.back()) : (wordCount == 1u ? static_cast<std::uint64_t>(packet[4]) : join(packet[4], packet[5]));
                pendingRowLabel = !carriesFlip;
                emit(OpKind::LabelStore, destination, wordCount * 4u, value, {}, ~std::uint64_t{0}, flipCarrier);
                return;
            }
        }
        if (current.opcode != 0x37u) {
            if (const auto stamp = Pm4::DecodeTimestampWrite(packet)) {
                emit(OpKind::Copy, stamp->address, stamp->bytes, 0, {}, ~std::uint64_t{0}, flipCarrier);
                return;
            }
        }
        const auto label = Pm4::DecodeLabelWrite(packet);
        if (!label.has_value()) {
            const bool interrupts = !carriesFlip && ((packet[0] >> 8u) & 0xffu) == 0x49u && packet.size() >= 8u && ((packet[2] >> 24u) & 7u) != 0u && ((packet[2] >> 24u) & 7u) != 3u;
            if (interrupts) emit(OpKind::LabelStore, 0, 0, 0);
            return;
        }
        const auto bytes = label->Bytes();
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data(), std::min(bytes.size(), sizeof(value)));
        pendingPlainRelease = current.opcode == 0x49u && plainRelease(packet);
        const auto interrupt = packet.size() >= 3u ? ((packet[2] >> 24u) & 7u) : 0u;
        pendingRowLabel = !carriesFlip && !bytes.empty() && bytes.size() <= sizeof(value) && (current.opcode == 0x37u || (current.opcode == 0x49u && packet.size() >= 3u && (interrupt == 0u || interrupt == 3u)));
        emit(OpKind::LabelStore, label->address, bytes.size(), value, {}, ~std::uint64_t{0}, flipCarrier);
    }

    void store(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
        std::vector<Pm4::PacketStore> stores;
        try {
            stores = Pm4::DecodeStores(packet);
        } catch (const std::exception&) {
            return;
        }
        if (stores.empty()) {
            if (opcode == 0x50 && packet.size() == 7u && Pm4::DmaDestination(packet) == Pm4::DmaSelectGds && Pm4::DmaBytes(packet) != 0u) emit(OpKind::Copy, Pm4::GdsAddress() + packet[4], Pm4::DmaBytes(packet), 0);
            return;
        }
        const auto& first = stores.front();
        if (first.value == Pm4::PacketStore::Value::Pattern) {
            std::uint32_t value = 0;
            std::memcpy(&value, first.data.data(), std::min(first.data.size(), sizeof(value)));
            if (opcode == 0x50) {
                emit(OpKind::Fill, first.address, first.bytes, value);
            } else {
                emit(OpKind::LabelStore, first.address, first.bytes, value);
            }
            return;
        }
        std::uint64_t source = 0;
        if (const auto copy = Pm4::DecodeMemoryCopy(packet)) source = copy->source;
        else if (opcode == 0x40 && packet.size() >= 4 && Pm4::CopyDataSource(packet) != Pm4::CopyDataGpuClockSource) source = join(packet[2], packet[3]);
        emit(OpKind::Copy, first.address, first.bytes, source);
    }

    void indirectRegisters(std::span<const std::uint32_t> packet, std::uint32_t opcode) {
        const auto listed = submission.registerLists.find(current.cursor);
        if (listed == nullptr) {
            ++state.counts.stateFromMemory;
            return;
        }
        const auto pairs = std::span<const std::uint32_t>(*listed);
        static const bool traceContextState = std::getenv("APS5_TRACE_CONTEXT_STATE") != nullptr;
        if (!traceContextState && packet.size() == 5u && pairs.size() == static_cast<std::size_t>(packet[4]) * 2u) {
            for (std::size_t i = 0; i < pairs.size(); i += 2u) {
                if (pairs[i] == 0xffffffffu || (pairs[i] & ~0x70000000u) > 0xffffu) {
                    ++state.counts.stateFromMemory;
                    return;
                }
            }
            auto& bank = opcode == 0x63u ? state.state.shader : opcode == 0x9fu ? state.state.context : state.state.userConfig;
            bool changed = false;
            bool scalarChanged = false;
            for (std::size_t i = 0; i < pairs.size(); i += 2u) {
                const auto offset = pairs[i] & ~0x70000000u;
                const auto value = pairs[i + 1u];
                changed |= bank.Write(offset, value);
                if (opcode == 0x64u && offset == 0x243u) {
                    const auto nextType = value & 3u;
                    if (state.state.indexType != nextType) {
                        state.state.indexType = nextType;
                        scalarChanged = true;
                    }
                }
            }
            if (changed || scalarChanged) {
                if (opcode == 0x63u) state.shaderDirty = true;
                else if (opcode == 0x9fu) state.contextDirty = true;
                else {
                    if (changed) state.userConfigDirty = true;
                    if (scalarChanged) state.scalarsDirty = true;
                }
            }
            return;
        }
        if (!Pm4::IndirectRegistersValid(*listed)) {
            ++state.counts.stateFromMemory;
            return;
        }
        try {
            Pm4::ExecuteIndirectRegisters(packet, *listed, state.state);
        } catch (const std::exception&) {
        }
        markDirty(touchedBanks(packet, opcode));
    }

    struct Current {
        std::size_t cursor = 0;
        std::uint32_t opcode = 0;
        bool conditional = false;
        std::span<const std::uint32_t> packet;
    };

    const DriverDetail::Submission& submission;
    DecodeState& state;
    Sink& sink;
    std::size_t conditionalUntil = 0;
    std::vector<OperationGuard> ranges;
    Current current;
    std::optional<std::uint64_t> resolvedKey;
    bool pendingPlainRelease = false;
    bool pendingRowLabel = false;
    DispatchFacts pendingDispatch;
    DrawFacts resolvedDraw;
};

void DecodeState::RetireBefore(const SnapshotIds& ids) {
    if (ids.context > 1) context.Retire(ids.context - 1);
    if (ids.userConfig > 1) userConfig.Retire(ids.userConfig - 1);
    if (ids.shader > 1) shader.Retire(ids.shader - 1);
    if (ids.scalars > 1) scalars.Retire(ids.scalars - 1);
}

void DecodeSubmission(const DriverDetail::Submission& submission, DecodeState& state, Sink& sink) {
    state.submission = &submission;
    try {
        Decoder(submission, state, sink).Run();
    } catch (...) {
        state.submission = nullptr;
        throw;
    }
    state.submission = nullptr;
}

}
