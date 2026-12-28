#pragma once

#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/Unified/include/PreparationCache.hpp"
#include "prx/libc/include/General.hpp"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <span>

namespace AgcDriver::Unified::InterpolantCache {

using ValueFn = std::uint32_t (*)(std::uint32_t psWord, const ShaderSemantic* gsSemantic);

inline constexpr std::uint32_t Registers = 32;

enum class Outcome : std::uint32_t { Hit, Miss, Uncached, Stored };

struct Key {
    std::uintptr_t variant;
    std::uintptr_t gs;
    std::uintptr_t ps;
    std::uint32_t fillIdentityTail;
    std::uint32_t count;
    std::array<std::byte, sizeof(Shader)> gsHeader;
    std::array<std::byte, sizeof(Shader)> psHeader;
    std::array<ShaderRegister, Registers> values;
};

inline std::atomic<int>& Forced() {
    static std::atomic<int> forced{-1};
    return forced;
}

inline bool switchedOn(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

inline bool Enabled() {
    if (const auto forced = Forced().load(std::memory_order_relaxed); forced >= 0) return forced != 0;
    static const bool on = [] {
        const char* cache = std::getenv("APS5_RECODE_INTERPOLANT_CACHE");
        if (cache != nullptr && *cache != '\0') return std::strcmp(cache, "0") != 0;
        const char* fast = std::getenv("APS5_RECODE_FAST_HOST_WRITES");
        return fast == nullptr || *fast == '\0' || std::strcmp(fast, "0") != 0;
    }();
    return on;
}

inline void note(Outcome outcome) {
    AgcDriverNoteInterpolantMapping_nid_no_patch(static_cast<std::uint32_t>(outcome));
}

class Lookup {
    Key key;
    std::optional<PreparationCache<Key>::Lookup> lookup;

public:
    Lookup(ValueFn createValue, const Shader* gs, const Shader* ps, const Shader& pixel, bool fillIdentityTail, std::span<const ShaderRegister> values) {
        if (!Enabled() || ps == nullptr || values.size() > Registers) return;
        std::memset(&key, 0, sizeof(key));
        if (gs != nullptr && !GuestCopyIn_nid_no_patch(key.gsHeader.data(), gs, sizeof(Shader))) return;
        std::memcpy(key.psHeader.data(), &pixel, sizeof(Shader));
        key.variant = reinterpret_cast<std::uintptr_t>(createValue);
        key.gs = reinterpret_cast<std::uintptr_t>(gs);
        key.ps = reinterpret_cast<std::uintptr_t>(ps);
        key.fillIdentityTail = fillIdentityTail ? 1u : 0u;
        key.count = static_cast<std::uint32_t>(values.size());
        std::ranges::copy(values, key.values.begin());
        lookup.emplace(key);
        note(!lookup->Usable() ? Outcome::Uncached : lookup->Known() ? Outcome::Hit : Outcome::Miss);
    }

    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;

    [[nodiscard]] bool Known() const { return lookup.has_value() && lookup->Known(); }

    void Store() {
        if (lookup.has_value() && lookup->Store()) note(Outcome::Stored);
    }
};

}
