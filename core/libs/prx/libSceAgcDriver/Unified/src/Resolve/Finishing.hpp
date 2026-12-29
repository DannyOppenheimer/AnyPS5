#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_FINISHING_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_FINISHING_HPP

#include "prx/libSceAgcDriver/Unified/src/Resolve/Jobs.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

struct LayoutMemo {
    static constexpr std::size_t MostStages = 4;

    struct Entry {
        std::uint32_t count = 0;
        std::array<decltype(StageProgram::stage), MostStages> stages{};
        std::array<const ShaderRecompiler::RecompileResult*, MostStages> results{};
        std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, MostStages> owners{};
        Bindings::Layout layout;
    };

    std::array<Entry, 256> entries{};
};

struct TableParts {
    std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
    std::shared_ptr<Tables::PreparedTables> prepared;
};

struct StageOutcome {
    Heap::Stamps stamps{};
    std::uint64_t storageWrittenVersion = 0;
    std::uint64_t placeholders = 0;
    std::uint64_t tablePlaceholders = 0;
    std::size_t imageUsesBegin = 0;
    std::size_t tableUsesBegin = 0;
    std::vector<std::pair<std::uint32_t, const char*>> samplerDowngrades;
    bool memoizable = false;
    bool hasTableMap = false;
    bool gpuServed = false;
};

struct Finishing {
    SrwMutex mutex;
    Totals draws;
    Totals dispatches;
    Totals* counts = &draws;
    std::uint64_t attachment = 0;
    LayoutMemo layouts;
    std::vector<Heap::ImageUse> imageUses;
    std::vector<Heap::ImageUse> tableUses;
    std::vector<Heap::SlotRequest> requests;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> held;
    std::vector<Plans::StageLearn>* learned = nullptr;
    std::uint64_t placeholders = 0;

    Totals& Begin(bool dispatch, std::uint64_t attached, std::vector<Plans::StageLearn>* into) {
        if (attachment != attached) layouts.entries.fill({});
        attachment = attached;
        counts = dispatch ? &dispatches : &draws;
        counts->draws++;
        imageUses.clear();
        tableUses.clear();
        placeholders = 0;
        learned = into;
        if (learned != nullptr) learned->clear();
        return *counts;
    }
};

}

}

#endif
