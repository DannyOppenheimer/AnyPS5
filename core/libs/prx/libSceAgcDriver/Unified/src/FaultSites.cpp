#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace AgcDriver::Unified::FaultSites {

namespace {

thread_local std::uintptr_t pendingSite = 0;

void noteSite(std::uintptr_t site) {
    pendingSite = site;
}

std::string moduleOf(std::uint64_t site) {
#ifdef _WIN32
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(site), &module) == 0 || module == nullptr) return "?+" + std::to_string(site);
    char path[MAX_PATH] = {};
    const auto length = GetModuleFileNameA(module, path, MAX_PATH);
    std::string_view name(path, length);
    if (const auto slash = name.find_last_of("\\/"); slash != std::string_view::npos) name.remove_prefix(slash + 1);
    char text[160];
    std::snprintf(text, sizeof(text), "%.*s+%llx", static_cast<int>(name.size()), name.data(), static_cast<unsigned long long>(site - reinterpret_cast<std::uint64_t>(module)));
    return text;
#else
    char text[32];
    std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(site));
    return text;
#endif
}

}

void Install() {
#ifdef _WIN32
    GuestArena::GuestArenaSetGpuFaultSiteHook_nid_no_patch(noteSite);
#endif
}

std::uintptr_t PendingSite() {
    return pendingSite;
}

std::string Describe(std::uintptr_t site) {
    return moduleOf(site);
}

}
