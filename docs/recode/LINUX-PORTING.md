# Linux Porting Contributors Guide (`recode/main`)

This is the only Linux guide for the recode. It tracks every Windows-only (`_WIN32`) code path built or modified for the AnyPS5 GPU driver recode (`recode/main`) that still needs a Linux equivalent, in the order to build them, along with what is already portable or implemented on Linux.

**State:** checked against the code of `experimental` on 2026-12-27. No Windows-only path was added to the driver between `0095e3ae15` and that date.

**Maintenance rule:** Keep this file updated whenever any Windows-only (`_WIN32`) path, hook, or fallback is added, changed, or ported to Linux.

---

## Build Order

Work from the top. Wrong data comes before speed, and speed before diagnostics.

| Order | Item | Why here |
|---|---|---|
| 1 | 1.1 End of a host write | The only open item that can lose data: bytes from a file or socket may never reach the GPU. Small change. |
| 2 | 1.2 Second view for the anonymous guest heap | Speed. Lets heap pages stay on the GPU, as direct and flexible memory already do. |
| 3 | 1.3 Page hashing without probes | Speed. Small change that removes a system call before each hash. |
| 4 | 1.4 Write watch | Speed. Large change, needs Linux 6.7; only if a profile shows write faults as a real cost. |
| 5 | 1.5 Streaming pipeline cache saves | Removes a memory spike while saving; no effect on frame time. |
| 6 | 2.1 Fault sites and thread names | Diagnostics. Move it up if you need it to profile items 2 to 4. |
| 7 | 2.2 to 2.4 | Diagnostics. `perf record -g` covers most of 2.3. |

The order of items 2 to 4 is judged from the code and from Windows profiles; nobody has measured them on Linux.

---

## 1. Correctness and Performance Gaps (Windows-only today)

### 1.1 End of a host write (`GuestArenaSetGpuHostWriteDoneHook`)

- **Files:**
  - `core/libs/prx/libc/src/GuestArena.cpp` (`notifyHostWriteDone`, `GuestArenaEndHostWrite_nid_postfix`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp` (`NoteHostWriteBegin`, `FinishHostWrite`)
- **What Windows does:**
  - An overlapped read lands without a fault even after a consume has re-protected its pages, so the end of the write reopens the range when a consume ran during it. On pages the GPU shares, exactly the covered bytes are sent.
- **What Linux does today:**
  - `Unpin` calls the older host write hook at the end, which runs `PrepareHostWrite`. That sends private pages again, but on a GPU-shared page it can save the landed bytes as the "before" copy, so the upload finds no difference and skips them.
- **Linux equivalent needed:**
  - Call `NoteHostWriteBegin` when the pages are pinned and `FinishHostWrite` in `Unpin`. Not built or tested on Linux.

### 1.2 Second View for the Anonymous Guest Heap

- **Files:**
  - `core/libs/prx/libc/src/GuestArena.cpp` (the anonymous `mmap` commits, `GuestArenaViewAddress_nid_no_patch`)
  - `core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp` (`GuestViewAddress_nid_no_patch`, `BackFlexibleMapping`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp`, `core/libs/prx/libSceAgcDriver/Unified/src/MirrorHost.cpp`
- **What Linux does today:**
  - Direct memory and flexible memory are `memfd` pages with a second, always writable mapping. Heap memory the guest arena commits itself is `MAP_PRIVATE | MAP_ANONYMOUS` and has none, so its pages cannot stay owned by the GPU and command labels in it are not imported.
- **Linux equivalent needed:**
  - Commit the heap from `memfd_create` chunks, mapped `MAP_SHARED` at the guest address and once more as an always writable view, and answer for them in `GuestViewAddress_nid_no_patch`. `BackFlexibleMapping` does this for flexible memory. Give pages back with `fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)`. Labels then work without further changes.

### 1.3 Direct SEH/VEH Guarded Page Hashing (`probesBeforeGuardedHash` / `APS5_RECODE_PROBE_BEFORE_HASH`)

- **Files:**
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp` (`probesBeforeGuardedHash`, `readableHash`, `changedSinceHashed`, `ConsumeDirty`, `storeHashes`, `ConsumeDirtyIn`)
- **What Windows does:**
  - Because Windows `hashBytes()` runs `GuestArenaPageHashGuarded_nid_no_patch` under `ProbeReadGuard` (with `GuestArenaRecoverRead_nid_no_patch` catching `EXCEPTION_ACCESS_VIOLATION` / `EXCEPTION_IN_PAGE_ERROR` directly), `probesBeforeGuardedHash()` defaults to `false` on `_WIN32`, skipping `Protector::Readable` / `Protector::QueryReadableBatch` (`K32QueryWorkingSetEx` + `VirtualQuery`) kernel syscalls on non-`GpuOwned` pages. Set `APS5_RECODE_PROBE_BEFORE_HASH=1` to restore pre-hash readability probes. `MemoryCore::copiesWithoutProbe` skips the probe the same way before copying a GPU-shared page in `narrowShared`.
- **What Linux does today:**
  - `probesBeforeGuardedHash()` returns `true` on non-Windows so Linux keeps `Protector::QueryReadableBatch` (`/proc/self/maps` VMA stepping) and `Protector::probe` (`process_vm_readv`) before `hashBytes()`.
- **Linux equivalent needed:**
  - Add a `SIGSEGV` recovery PC range around Linux SSE4.2 `pageHashCrc32` (similar to `GuestArenaRecoverRead_nid_no_patch` / `GuestFaultCopy`) if `process_vm_readv` / VMA probing becomes hot on Linux.

### 1.4 `MEM_WRITE_WATCH` Core Dirty Tracking (`APS5_RECODE_WRITE_WATCH`)

- **Files:**
  - `core/libs/prx/libc/include/WindowsMappings.hpp` (`CoreWatchReset`, `CoreWatchPoll`, `coreWatchSpanEnd`)
  - `core/libs/prx/libc/src/GuestArena.cpp` (`GuestArenaCoreWatchReset_nid_no_patch`, `GuestArenaCoreWatchPoll_nid_no_patch`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp` (`writeWatchEnabled`, `pollWatchedRuns`, `tryPromoteToWatch`, `Register`, `MakeResident`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp` (`tryPromoteToWatch` across `Reclaim` paths)
- **What Windows does:**
  - Promotes `Protection::ReadOnly` changes (on consume re-arm, `Register`, `MakeResident`, and `Reclaim`) on private and watched resident `MEM_WRITE_WATCH` guest spans (`coreWatchSpanEnd` allows watched resident spans even after past host imports) into `PageTable` watched bits (`ResetWriteWatch` before lifting `CapNoAccess`/`CapReadOnly` to `CapNone` so concurrent guest writes after reclaim are never lost), and polls modified pages via `GetWriteWatch(WRITE_WATCH_FLAG_RESET)` in `ConsumeDirty` / `ConsumeDirtyIn` / `TakeForGpu` / `NoteDriverWrite` / `DemoteIdleWatched` / `CollectWrites`, eliminating `VirtualProtect` + page-fault traps on those pages.
- **What Linux does today:**
  - `writeWatchEnabled()` returns `false` on non-Windows (`GuestArenaCoreWatchReset_nid_no_patch` / `CoreWatchPoll` are `#ifdef _WIN32`-only), so Linux stays cleanly on `mprotect` + `SIGSEGV` page-fault tracking.
- **Linux equivalent needed:**
  - Asynchronous `userfaultfd` write protection read with the `PAGEMAP_SCAN` ioctl (Linux 6.7+). `core/libs/prx/libc/src/GuestWriteWatch.cpp` already uses both for its own watch, so start from it. Keep `mprotect` as the fallback for older kernels. Profile first: this is the largest piece of work here and only pays if write faults are a visible cost.

### 1.5 Streaming Pipeline Cache Saves (`MappedCacheFile`)

- **Files:** `core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp` (`saveToDisk`), `core/libs/prx/libSceAgcDriver/Graphics/src/MappedCacheFile.hpp`
- **What Windows does:**
  - Writes the cache through sliding views of a mapped temporary file and then renames it.
- **What Linux does today:**
  - Builds the whole file in one `std::vector` first, a short memory spike of the size of the cache.
- **Linux equivalent needed:**
  - `ftruncate` on a temporary file, sliding `mmap(MAP_SHARED)` windows, then `rename`.

---

## 2. Diagnostics, Profiling & Telemetry Gaps (Windows-only today)

### 2.1 GPU Fault-Site Hook, Module Symbolization & Thread Names

- **Files:**
  - `core/libs/prx/libSceAgcDriver/Unified/src/FaultSites.cpp` (`Install`, `Describe`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp` (the per-thread fault tallies)
- **What Windows does:**
  - `FaultSites::Install()` hooks `GuestArenaSetGpuFaultSiteHook_nid_no_patch(noteSite)` to capture the faulting instruction pointer (`RIP`) for `[recode-owned-sites]` and `[recode-page-fault]` diagnostics.
  - `FaultSites::Describe()` resolves `module+offset` via `GetModuleHandleExW` + `GetModuleFileNameA`.
  - `MemoryCoreOwned.cpp` logs `GetCurrentThreadId()` and `GetThreadDescription()`.
- **What Linux does today:**
  - `FaultSites::Install()` is a no-op; `FaultSites::Describe()` formats raw hex addresses; `MemoryCoreOwned.cpp` logs `thread = 0` and empty thread name.
- **Linux equivalent needed:**
  - Forward `SIGSEGV` `ucontext_t` PC/RIP into `GuestArenaSetGpuFaultSiteHook_nid_no_patch`.
  - Use `dladdr()` in `FaultSites::Describe()` to resolve `<soname>+<offset>`.
  - Use `syscall(SYS_gettid)` / `gettid()` and `pthread_getname_np(pthread_self(), ...)` in `MemoryCoreOwned.cpp`.

### 2.2 Heap Sampler (`APS5_RECODE_HEAP_SAMPLE`)

- **Files:** `core/libs/prx/libSceAgcDriver/Unified/src/HeapSampler.cpp`
- **What Windows does:**
  - Registers `HostAllocatorSetHooks(&allocated, &released)` at startup when `APS5_RECODE_HEAP_SAMPLE` is set, and walks stack frames inside PE code sections via `VirtualQuery` + DOS/NT headers.
- **What Linux does today:**
  - Stack-frame capture already has an `#else` fallback (`GuestMemory::CaptureCallerOffsets`), but `HostAllocatorSetHooks` registration is guarded by `#ifdef _WIN32` so no allocations are sampled.
- **Linux equivalent needed:**
  - Expose allocator hooks in the Linux host allocator, enable `HostAllocatorSetHooks` registration on Linux, and resolve module-relative offsets via `dl_iterate_phdr`.

### 2.3 Built-in Worker Thread Sampler (`APS5_SAMPLE_LOOP` / `LANE` / `BUILDER` / `NAMED`)

- **Files:** `core/libs/prx/libSceAgcDriver/Execution/src/WorkerSampler.cpp`
- **What Windows does:**
  - Uses `SuspendThread` + `GetThreadContext` from a sampler thread to collect collapsed call stacks for `retime.ps1 -Sample`.
- **Linux equivalent needed:**
  - Signal-based sampling (`tgkill` + `SA_SIGINFO` `ucontext_t` capture) or rely on `perf record -g` externally.

### 2.4 Fault Storm Test Switch (`APS5_FAULT_STORM`)

- **Files:** `core/libs/prx/libc/src/specifics/windows/FaultStorm.cpp`, `core/libs/prx/libc/include/FaultStorm.hpp`
- **What Windows does:**
  - Single-steps running guest threads through the trap flag and overwrites the 128 bytes below `rsp` at every step, so a leaf function that keeps data in an unframed red zone breaks at once. A test aid only; it is never on by default.
- **What Linux does today:**
  - Nothing; the switch is ignored.
- **Linux equivalent needed:**
  - Only if red-zone faults are suspected on Linux, where signal handlers normally run below the red zone. `SIGTRAP` with the trap flag set in `ucontext_t` would do the same.

---

## 3. Already Portable / Linux-Implemented in `recode/main`

These recode components already have Linux implementations or are OS-independent:

- **Linux host writes and page protection** (`ProtectionOwner.hpp`, `GuestArena.cpp`, `MemoryCore.cpp`). The owner tracks guest permissions separately from the GPU cap. Host writes pin their pages and report a refused arm again on release. Active guest thread and fiber stacks stay writable according to their guest permissions. The fast preparation hook requires this owner. Set `APS5_RECODE_FAST_HOST_WRITES=0` to test slow preparation with the same pins, or set `APS5_RECODE_NO_PROTECT_OWNER` to disable the owner and fast preparation.
- **`Protector::Open`, `protect`, `ReadableRanges`, `ReadableSpan`, `RegionKind`, `SectionBacked`, `QueryReadableBatch`** (`Protector.cpp`): Uses `mprotect` and `#elif defined(__linux__)` `linuxQueryVma` (`/proc/self/maps` VMA-extent stepping and `ENOMEM` range splitting).
- **`CoreMutex`** (`MemoryCore.hpp`, `MemoryCoreOwned.cpp`) and **`SrwMutex` / `SrwCondVar` / `FastTls` / `FastTlsScalar` / `CurrentThreadIdFast`** (`FastLock.hpp`, `FastLock.cpp`): Use native `SRWLOCK`, `CONDITION_VARIABLE`, `GetCurrentThreadId`, and Win32 TEB/FLS (`FastTls` / `FastTlsScalar`) on Windows, with portable `std::mutex`, `std::shared_mutex`, `std::condition_variable`, and `thread_local` implementations on Linux.
- **`CommandEncoder`** (`CommandEncoder.cpp`): Uses portable `std::condition_variable` (`wakeMutex`, `headCv`, `tailCv`) and `fitsInRing` direct-submission fallback for >16 MiB command payloads.
- **`LabelImports.cpp`**: Coherent Vulkan memory import (`#if defined(_WIN32) || defined(__linux__)`).
- **`BuildBudget.cpp`**: Uses `sysconf(_SC_AVPHYS_PAGES)` and `sysconf(_SC_PAGESIZE)` on non-Windows.
- **`HelperMerges.cpp`**: Background shader builds lower their priority with `SetThreadPriority` on Windows and `setpriority` (which acts on the calling thread on Linux) elsewhere.
- **`libSceSaveData.native/Export.cpp`**: `retry_while_held` tries a refused rename, flush or lock again for about half a second on Windows, where an open file blocks them. Linux renames and flushes open files, so nothing is needed there.
- **Second view of guest memory** (`libkernel/DirectMemory/GuestView.cpp`, `DirectMemory.cpp`): Windows builds it from placeholder mappings (`VirtualAlloc2`, `MapViewOfFile3`); Linux maps the same `memfd` pages a second time with `MAP_SHARED`. `GuestView.cpp` itself is Windows-only on purpose.
- **`MirrorHost.cpp`** (`FaultView`): Linux only. The `SIGSEGV` path waits a bounded time for the second view; Windows does not need it.
- **`ResidentUploads.cpp`**: Copies guest bytes with `MemoryCore::TryCopyGuest` on Windows and `process_vm_readv` on Linux.
- **Vertex page hash reuse** (`DrawRecorder.cpp`, `VertexPageHashes` in `MemoryCore.hpp`): Linux only, off unless `APS5_RECODE_VERTEX_HASH_REUSE=1`.
- **`WriteFaultMessage`** (`MemoryCoreOwned.cpp`): Writes fault lines without `stdio`, through `WriteFile` on Windows and `write` on Linux.
- **`InterfaceHistory.cpp`**: Only Windows needs `NativeCachePath_nid_no_patch` to get a native path; Linux uses the cache folder as it is.
- **`StoryWait.cpp`**: Thread ids and per-thread CPU time through `GetThreadTimes` on Windows and `gettid` with `pthread_getcpuclockid` on Linux.
- **`ReadbackAhead.cpp`**: Uses `pthread_getname_np` on non-Windows.
- **SSE4.2 CRC32C Hashing** (`MemoryCore.cpp` `PageHash` / `tryPageHash`, `GuestArena.cpp` `GuestArenaPageHashGuarded_nid_no_patch` / `GuardedPageHashCrc32`, `DrawRecorder.cpp` `digestKnownBytes`): Guarded by `#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))` with `__builtin_cpu_supports("sse4.2")`, working on both Windows and Linux.
- **`CpuCacheProfile.cpp` (`APS5_RECODE_CPU_CACHE_OPT` / `CACHE_LOCALITY` / `STAGE_PIN` / `NT_UPLOAD` / `SIMD`)**: Probes L1D/L2/L3 cache sizes and L3 domains via `GetLogicalProcessorInformationEx` on Windows and `/sys/devices/system/cpu/cpu0/cache/` + `CpuTopology::SysfsCpuSets` on Linux; CPUID ISA detection (`SSE2`, `AVX2`, `PREFETCHT0`), non-temporal streaming copies, and AVX2 `PageTable` scans (`AllBytesEqual`/`AnyBitSet64`) work on both OSes.
- **Reserved core of the record thread** (`CpuCacheProfile.cpp` `reserveCore`, `APS5_RECODE_RESERVE_CORE`): Windows only, through the default processor set of the process (`SetProcessDefaultCpuSets`). Linux has no such default; there it would take a pin of every other thread, so `rc record` is pinned but shares its core as before.
- **Core Recode Pipeline**: Structural key decode, lane replay, record tape/replay, GPU image table (`DeviceTable`/`Directory`), stream memory (`StreamMemory`), grow write faults (`growsFaults`), prefix-max interval scans (`SurfaceTable::StaleOverlappingIn`, `MetadataClears::noteWriteLocked`), and blocking wait queues (`Waits.cpp`).
- **`GuestCopyOut_nid_no_patch` / `GuestCopyOutRows_nid_no_patch`** (`core/libs/prx/libc/src/General.cpp`): On Windows (`#ifdef _WIN32`), both fall back to `WatchedWritable` on committed non-guard pages (matching `WritableRun`) so concurrent `MemoryCore::ConsumeDirty()` re-arms do not cause spurious copy-out failures; Linux already handles watched pages via `GuestFaultCopy::Copy` / `process_vm_writev`.

---

## 4. Building & Verifying on Linux

1. **Configure and build.** The recode core is only built with `ANYPS5_GPU_BACKEND=unified`; the default is `anyps5`. Packages are listed in [BUILD.md](../dev/BUILD.md).
   ```bash
   cmake -S . -B <build-dir> -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -DANYPS5_GPU_BACKEND=unified -DBUILD_TESTING=ON
   cmake --build <build-dir> --parallel
   ```
2. **Unit tests** (recode/SRT tests, including `agc_unified_cpu_cache_profile_tests`, `agc_unified_protector`, `agc_unified_host_writes_fast`, `agc_unified_gpu_owned`, `agc_unified_landing_labels`, `agc_unified_readback_ahead`):
   ```bash
   ctest --test-dir <build-dir> -R "^agc_unified|Srt" --output-on-failure
   ```
3. **Repository conventions check** (Conventional Commits, `docs/dev/ENVIRONMENT.md` sync, extension checks):
   ```bash
   python3 tools/check_conventions.py --base upstream/main
   ```
