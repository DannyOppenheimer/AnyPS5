#pragma once

#include "prx/libSceAgcDriver/Unified/include/InterpolantCache.hpp"

namespace AgcDriver::Unified::PrimStateCache {

struct Key {
    std::uintptr_t hs;
    std::uintptr_t gs;
    std::uint32_t primType;
    std::uint32_t pad;
    std::array<std::byte, sizeof(Shader)> hsHeader;
    std::array<std::byte, sizeof(Shader)> gsHeader;
    std::array<ShaderRegister, 2> contextValues;
    std::array<ShaderRegister, 3> primitiveValues;
};

class Lookup {
    Key key;
    std::optional<PreparationCache<Key>::Lookup> lookup;

public:
    Lookup(const Shader* hs, const Shader* gs, const Shader& hsShader, const Shader& gsShader, std::uint32_t primType, const std::array<ShaderRegister, 2>& contextValues, const std::array<ShaderRegister, 3>& primitiveValues) {
        if (!InterpolantCache::Enabled()) return;
        std::memset(&key, 0, sizeof(key));
        key.hs = reinterpret_cast<std::uintptr_t>(hs);
        key.gs = reinterpret_cast<std::uintptr_t>(gs);
        key.primType = primType;
        if (hs != nullptr) std::memcpy(key.hsHeader.data(), &hsShader, sizeof(Shader));
        std::memcpy(key.gsHeader.data(), &gsShader, sizeof(Shader));
        key.contextValues = contextValues;
        key.primitiveValues = primitiveValues;
        lookup.emplace(key);
    }

    Lookup(const Lookup&) = delete;
    Lookup& operator=(const Lookup&) = delete;

    [[nodiscard]] bool Known() const { return lookup.has_value() && lookup->Known(); }

    void Store() {
        if (lookup.has_value()) lookup->Store();
    }
};

}
