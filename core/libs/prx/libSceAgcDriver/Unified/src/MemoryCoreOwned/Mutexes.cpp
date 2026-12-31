#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"
#ifndef _WIN32
#include "prx/libkernel/System/include/RaiseHold.hpp"
#endif

namespace AgcDriver::Unified {

namespace {

std::int64_t holdNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct HoldSite {
    std::atomic<std::uint64_t> holds{0};
    std::atomic<std::uint64_t> nanoseconds{0};
    std::atomic<std::uint64_t> longest{0};
    std::atomic<std::uint32_t> file{0};
};

std::array<HoldSite, 8192>& holdSites() {
    static auto& sites = *new std::array<HoldSite, 8192>();
    return sites;
}

#ifdef _WIN32
std::atomic<DWORD> coreMutexTlsSlot{TLS_OUT_OF_INDEXES};

DWORD ensureCoreMutexTlsSlot() noexcept {
    const DWORD existing = coreMutexTlsSlot.load(std::memory_order_acquire);
    if (existing != TLS_OUT_OF_INDEXES) return existing;
    const DWORD allocated = TlsAlloc();
    if (allocated == TLS_OUT_OF_INDEXES) return TLS_OUT_OF_INDEXES;
    DWORD expected = TLS_OUT_OF_INDEXES;
    if (coreMutexTlsSlot.compare_exchange_strong(expected, allocated, std::memory_order_acq_rel, std::memory_order_acquire)) return allocated;
    TlsFree(allocated);
    return expected;
}

std::uint32_t coreMutexDepthGet() noexcept {
    const DWORD slot = coreMutexTlsSlot.load(std::memory_order_acquire);
    if (slot == TLS_OUT_OF_INDEXES) return 0u;
    const DWORD lastError = GetLastError();
    const auto depth = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(TlsGetValue(slot)));
    SetLastError(lastError);
    return depth;
}

void coreMutexDepthSet(std::uint32_t depth) noexcept {
    const DWORD slot = ensureCoreMutexTlsSlot();
    if (slot == TLS_OUT_OF_INDEXES) return;
    const DWORD lastError = GetLastError();
    TlsSetValue(slot, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(depth)));
    SetLastError(lastError);
}
#else
thread_local std::uint32_t coreMutexDepth = 0;
#endif

}

void CoreMutex::lock() {
#ifdef _WIN32
    static_assert(sizeof(SRWLOCK) == sizeof(void*));
    turns.Take([this] { return TryAcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native)) != 0; }, [this] { AcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native)); });
    std::atomic_signal_fence(std::memory_order_seq_cst);
    coreMutexDepthSet(coreMutexDepthGet() + 1u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
#else
    KernelHoldRaises_nid_no_patch();
    turns.Take([this] { return native.try_lock(); }, [this] { native.lock(); });
    std::atomic_signal_fence(std::memory_order_seq_cst);
    ++coreMutexDepth;
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

bool CoreMutex::try_lock() {
#ifdef _WIN32
    const bool acquired = TryAcquireSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native)) != 0;
    if (acquired) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        coreMutexDepthSet(coreMutexDepthGet() + 1u);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    return acquired;
#else
    KernelHoldRaises_nid_no_patch();
    const bool acquired = native.try_lock();
    if (acquired) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        ++coreMutexDepth;
        std::atomic_signal_fence(std::memory_order_seq_cst);
    } else {
        KernelReleaseRaises_nid_no_patch();
    }
    return acquired;
#endif
}

void CoreMutex::unlock() {
#ifdef _WIN32
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (const auto depth = coreMutexDepthGet(); depth != 0u) coreMutexDepthSet(depth - 1u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    ReleaseSRWLockExclusive(reinterpret_cast<PSRWLOCK>(&native));
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (coreMutexDepth != 0u) --coreMutexDepth;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    native.unlock();
    KernelReleaseRaises_nid_no_patch();
#endif
}

bool CoreMutex::HeldByThisThread() noexcept {
#ifdef _WIN32
    return coreMutexDepthGet() != 0u;
#else
    return coreMutexDepth != 0u;
#endif
}

MemoryCoreHold::MemoryCoreHold(CoreMutex& held, std::source_location site) : mutex(held), line(site.line() % 4096u + (std::string_view(site.file_name()).find("Owned") != std::string_view::npos ? 4096u : 0u)) {
    mutex.lock();
}

MemoryCoreHold::~MemoryCoreHold() {
    if (started != 0) {
        const auto held = static_cast<std::uint64_t>(holdNow() - started);
        auto& site = holdSites()[line];
        site.holds.fetch_add(1, std::memory_order_relaxed);
        site.nanoseconds.fetch_add(held, std::memory_order_relaxed);
        auto longest = site.longest.load(std::memory_order_relaxed);
        while (held > longest && !site.longest.compare_exchange_weak(longest, held, std::memory_order_relaxed)) {
        }
    }
    mutex.unlock();
}

MemoryCoreTimedMutex::MemoryCoreTimedMutex(CoreMutex& held, std::source_location site) : mutex(held), line(site.line() % 4096u + (std::string_view(site.file_name()).find("Owned") != std::string_view::npos ? 4096u : 0u)) {
}

void MemoryCoreTimedMutex::lock() {
    mutex.lock();
    started = 0;
}

bool MemoryCoreTimedMutex::try_lock() {
    if (!mutex.try_lock()) return false;
    started = 0;
    return true;
}

void MemoryCoreTimedMutex::unlock() {
    if (started != 0) {
        const auto held = static_cast<std::uint64_t>(holdNow() - started);
        auto& site = holdSites()[line];
        site.holds.fetch_add(1, std::memory_order_relaxed);
        site.nanoseconds.fetch_add(held, std::memory_order_relaxed);
        auto longest = site.longest.load(std::memory_order_relaxed);
        while (held > longest && !site.longest.compare_exchange_weak(longest, held, std::memory_order_relaxed)) {
        }
        started = 0;
    }
    mutex.unlock();
}

std::string MemoryCoreHold::Report() {
    auto& sites = holdSites();
    std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
    for (std::uint32_t index = 0; index < sites.size(); ++index) {
        const auto total = sites[index].nanoseconds.exchange(0, std::memory_order_relaxed);
        if (total != 0) order.push_back({total, index});
    }
    std::ranges::sort(order, std::greater{});
    std::string text;
    for (std::size_t index = 0; index < std::min<std::size_t>(order.size(), 8u); ++index) {
        auto& site = sites[order[index].second];
        char part[160];
        std::snprintf(part, sizeof(part), "; %s:%u held %.1f ms over %llu holds, longest %.0f us", order[index].second >= 4096u ? "Owned" : "Core", order[index].second % 4096u, static_cast<double>(order[index].first) / 1e6, static_cast<unsigned long long>(site.holds.exchange(0, std::memory_order_relaxed)), static_cast<double>(site.longest.exchange(0, std::memory_order_relaxed)) / 1e3);
        text += part;
    }
    return text;
}

}
