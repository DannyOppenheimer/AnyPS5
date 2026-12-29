#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_LANDINGLIST_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_LANDINGLIST_HPP

#include "prx/libSceAgcDriver/Unified/include/LandingBytes.hpp"
#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Sections.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

class LandingList {
public:
    static constexpr std::size_t MostPayload = std::size_t{1} << 20u;
    static constexpr std::uint64_t WindowPage = 4096;
    static constexpr std::uint64_t WindowBytes = std::uint64_t{1} << 18u;

    struct Stamp {
        VkQueryPool pool = VK_NULL_HANDLE;
        std::uint32_t query = 0;
        std::uint64_t serial = 0;
        Graphics::GpuClock::Mapping clock{};
        std::size_t entry = 0;
        bool read = false;
    };

    LandingList() = default;
    ~LandingList() { Clear(); }
    LandingList(const LandingList&) = delete;
    LandingList& operator=(const LandingList&) = delete;

    [[nodiscard]] static std::shared_ptr<LandingList> Make();
    [[nodiscard]] bool Takes(std::size_t bytes) const { return payload.empty() || payload.size() + bytes <= MostPayload; }
    [[nodiscard]] bool TakesSamples(const Record::SampleLanding& landing) const { return samples == nullptr || samples == landing.slots; }
    [[nodiscard]] bool TakesFirstLabel() { return !std::exchange(labels, true); }

    void AddLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode);
    void AddBytes(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode);
    void AddSamples(std::uint64_t address, const Record::SampleLanding& landing, std::uint32_t blocks);
    void AddStamp(const Graphics::Context& context, std::uint64_t address, std::uint32_t bytes, std::uint32_t opcode, Stamp stamp);
    [[nodiscard]] bool AddInterrupt(std::uint32_t queue, std::uint32_t interrupt);

    void ReadStamps();
    void Land(TickClock::time_point done);
    void Clear();

private:
    enum class Kind : std::uint8_t { Label, Bytes, Samples, Stamp, Interrupt, Gone };

    struct Entry {
        std::uint64_t address = 0;
        std::uint64_t value = 0;
        std::uint32_t length = 0;
        std::uint16_t blocks = 0;
        std::uint8_t opcode = 0;
        Kind kind = Kind::Gone;

        [[nodiscard]] bool IsData() const { return kind == Kind::Bytes || kind == Kind::Samples; }
    };
    static_assert(sizeof(Entry) == 24u);

    struct Raised {
        std::uint32_t interrupt = 0;
        std::size_t entry = 0;
        TickClock::time_point stored{};
    };

    struct Spare {
        static constexpr std::size_t Most = 8;
        static constexpr std::size_t KeptEntries = std::size_t{1} << 16u;

        SrwMutex mutex;
        std::vector<std::unique_ptr<LandingList>> lists;
    };

    static Spare& spare() {
        static auto& held = *new Spare();
        return held;
    }

    static void giveBack(LandingList* list);
    [[nodiscard]] std::span<const std::byte> bytesOf(const Entry& entry) const;
    void put(const Entry& entry);
    struct Window {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        std::size_t from = 0;
        bool stores = false;
    };
    struct Piece {
        std::uint64_t address = 0;
        std::size_t at = 0;
        std::size_t bytes = 0;
    };

    [[nodiscard]] std::size_t joinData(std::size_t from);
    void addPiece(std::uint64_t address, std::span<const std::byte> bytes, bool stores);
    [[nodiscard]] bool fits(const Entry& entry) const;
    void landWindow(std::size_t end);
    static void landAlone(std::uint64_t address, std::span<const std::byte> bytes);
    void landInterrupt(std::size_t at, TickClock::time_point done) const;
    void finishStore(const Entry& entry);
    void finishStamp(Stamp& stamp, std::optional<std::uint64_t> value) const;
    void dropSamples();

    std::vector<Entry> entries;
    std::vector<std::byte> payload;
    std::vector<Stamp> stamps;
    std::vector<Raised> raised;
    std::shared_ptr<Record::SampleSlots> samples;
    std::uint64_t dumps = 0;
    LandingBytes joined;
    Window window;
    std::vector<Piece> pieces;
    std::vector<std::byte> gathered;
    std::vector<GuestMemory::StorePiece> stores;
    std::size_t nextStamp = 0;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetQueryPoolResults results = nullptr;
    bool labels = false;
};

}

}

#endif
