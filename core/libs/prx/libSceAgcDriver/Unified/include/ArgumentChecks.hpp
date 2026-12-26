#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ARGUMENTCHECKS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ARGUMENTCHECKS_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace AgcDriver::Unified::Record {

struct ArgumentCheck {
    std::uint64_t address = 0;
    std::uint64_t source = 0;
    std::uint32_t maxTotal = 0;
    std::uint64_t buffer = 0;
    std::uint64_t offset = 0;
    bool ahead = false;
};

class ArgumentChecks {
public:
    static constexpr std::size_t Limit = 64;

    void Begin(std::uint64_t serial) {
        checks.clear();
        batch = serial;
    }

    void Enter(std::uint64_t serial, bool joined) {
        if (!joined || batch != serial) Begin(serial);
    }

    [[nodiscard]] const ArgumentCheck* Find(std::uint64_t address, std::uint64_t source, std::uint32_t maxTotal) const {
        if (source == 0u) return nullptr;
        for (const auto& check : checks) {
            if (check.address == address && check.source == source && check.maxTotal == maxTotal) return &check;
        }
        return nullptr;
    }

    bool Add(const ArgumentCheck& check) {
        if (check.source == 0u || checks.size() >= Limit) return false;
        checks.push_back(check);
        return true;
    }

    [[nodiscard]] bool Full() const { return checks.size() >= Limit; }
    [[nodiscard]] std::size_t Size() const { return checks.size(); }

private:
    std::vector<ArgumentCheck> checks;
    std::uint64_t batch = 0;
};

}

#endif
