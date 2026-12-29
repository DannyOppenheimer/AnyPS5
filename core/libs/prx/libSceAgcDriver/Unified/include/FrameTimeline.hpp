#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FRAMETIMELINE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_FRAMETIMELINE_HPP

#include <cstdint>

namespace AgcDriver::Unified::FrameTimeline {

enum class Point : std::uint32_t { GameFirst, GameFlip, LaneFlip, RecordFlip, Released, Count };
enum class Event : std::uint8_t { Submitted, FlipHeld, WorkHeld, LaneTakes, LaneBegins, LaneEnds, RecordBegins, RecordEnds, RecorderWaited, FlipRecorded, FlipReady, BatchSubmitted, BatchDone, LabelStored, Consumed, LongStep, HeldForEarlier, QueueParked, QueueResumed, LaneWaited, LabelRecorded };

[[nodiscard]] bool Active();
void Note(Point point);
void NoteSubmission(bool flips);
[[nodiscard]] std::int64_t Now();
void NoteSubmitted(std::uint64_t serial);
[[nodiscard]] std::int64_t SteadyNow();
[[nodiscard]] bool Tracing();
void Trace(Event event, std::uint64_t first, std::uint64_t second = 0u);
void TraceNamed(Event event, std::uint64_t first, std::uint64_t second, const char* name);

class TitleHold {
public:
    explicit TitleHold(Event event);
    ~TitleHold();
    TitleHold(const TitleHold&) = delete;
    TitleHold& operator=(const TitleHold&) = delete;

private:
    Event event;
    std::int64_t started;
};

class SubmitCost {
public:
    SubmitCost();
    ~SubmitCost();
    SubmitCost(const SubmitCost&) = delete;
    SubmitCost& operator=(const SubmitCost&) = delete;

private:
    std::int64_t started = 0;
};

}

#endif
