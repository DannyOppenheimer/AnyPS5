#include "AllocationCounter.hpp"
#include <atomic>
#include <new>

extern "C" void* __real__Znwy(std::size_t bytes);

namespace {

std::atomic<int> countingThreads{0};
#if ANYPS5_UNIFIED
std::atomic<int> failingThreads{0};
#endif
thread_local bool countingAllocations = false;
thread_local std::size_t countedAllocations = 0;
thread_local int failAfter = -1;

}

extern "C" void BeginAllocationCount_nid_no_patch() noexcept {
    countedAllocations = 0;
    countingAllocations = true;
    countingThreads.fetch_add(1, std::memory_order_relaxed);
}

extern "C" std::size_t EndAllocationCount_nid_no_patch() noexcept {
    countingAllocations = false;
    countingThreads.fetch_sub(1, std::memory_order_relaxed);
    return countedAllocations;
}

extern "C" void AllocateForCount_nid_no_patch(std::size_t bytes) {
    void* (*volatile allocate)(std::size_t) = &::operator new;
    void* allocation = allocate(bytes);
    ::operator delete(allocation);
}

extern "C" void SetAllocationFailureCountdown_nid_no_patch(int countdown) noexcept {
#if ANYPS5_UNIFIED
    if ((failAfter < 0) != (countdown < 0)) failingThreads.fetch_add(countdown < 0 ? -1 : 1, std::memory_order_relaxed);
#endif
    failAfter = countdown;
}

extern "C" void* __wrap__Znwy(std::size_t bytes) {
#if ANYPS5_UNIFIED
    if (failingThreads.load(std::memory_order_relaxed) == 0) {
        if (countingThreads.load(std::memory_order_relaxed) != 0 && countingAllocations) ++countedAllocations;
        return __real__Znwy(bytes);
    }
    if (failAfter == 0) failingThreads.fetch_sub(1, std::memory_order_relaxed);
#endif
    if (failAfter == 0) {
        failAfter = -1;
        throw std::bad_alloc();
    }
    if (failAfter > 0) --failAfter;
    if (countingThreads.load(std::memory_order_relaxed) != 0 && countingAllocations) ++countedAllocations;
    return __real__Znwy(bytes);
}
