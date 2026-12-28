# Active Recode Environment Variables — Usage Guide (`recode/main`)

This guide documents the environment variables actively used by the `recode/main` driver configuration (matching `scripts\debug-run.ps1`, `scripts\retime.ps1`, and `scripts\retime-cycle.ps1`), plus the on-by-default performance switches (`=0` to disable for bisection) and diagnostic switches.

For the complete low-level variable reference, see [ENVIRONMENT.md](../dev/ENVIRONMENT.md). For Windows-only paths that still need Linux equivalents, see [LINUX-PORTING.md](LINUX-PORTING.md).

---

## 1. Quick Start (Copy-Paste)

All 6 performance optimization switches (`RECORD_REPLAY`, `FAST_HOST_WRITES`, `VECTOR_LOADS`, `BLOCKING_WAITS`, `GPU_IMAGE_TABLE`, `READBACK_AHEAD`) and Cycle 2–7 improvements are now **ON by default** on `recode/main`, so you only need the core route variables:

### Windows (PowerShell)
```powershell
$env:APS5_RECODE_DRAW = 'record'
$env:APS5_RECODE_DISPATCH = 'all'
$env:APS5_RECODE_IMAGES = '1'
$env:APS5_RECODE_MEMORY = 'draws'
$env:APS5_RECODE_PROOF = '1'
$env:APS5_RECODE_RECORD = '1'
$env:APS5_RECODE_TABLES = '1'
$env:APS5_RECODE_MIRROR_WRITES = '1'
$env:APS5_RECODE_EXISTING_PATH = 'drop'
$env:APS5_RECODE_MIRROR_WINDOW_GIB = '512'
```

### Linux (bash / zsh)
```bash
export APS5_RECODE_DRAW=record
export APS5_RECODE_DISPATCH=all
export APS5_RECODE_IMAGES=1
export APS5_RECODE_MEMORY=draws
export APS5_RECODE_PROOF=1
export APS5_RECODE_RECORD=1
export APS5_RECODE_TABLES=1
export APS5_RECODE_MIRROR_WRITES=1
export APS5_RECODE_EXISTING_PATH=drop
export APS5_RECODE_MIRROR_WINDOW_GIB=512
```

---

## 2. Core Route Variables

| Variable | Value | What it does |
|---|---|---|
| `APS5_RECODE_DRAW` | `record` | Routes draw calls through the unified recode draw recorder instead of the legacy graphics path. |
| `APS5_RECODE_DISPATCH` | `all` | Routes both compute dispatches and graphics draws (`compute` for compute-only; `0` / `APS5_RECODE_ROUTE=0` disables recode). |
| `APS5_RECODE_IMAGES` | `1` | Enables unified surface/image tracking (`SurfaceTable`). |
| `APS5_RECODE_MEMORY` | `draws` | Enables unified memory residency & dirty tracking for draws and dispatches. |
| `APS5_RECODE_PROOF` | `1` | Enables unified proof/read-list gating for recorded operations. |
| `APS5_RECODE_RECORD` | `1` | Enables the async record thread & command-buffer encoder. |
| `APS5_RECODE_TABLES` | `1` | Enables unified image/buffer descriptor table mirroring (`TableMirror`). |
| `APS5_RECODE_MIRROR_WRITES` | `1` | Mirrors GPU-written buffers/surfaces back to the GPU mirror; required for full-route correctness. |
| `APS5_RECODE_EXISTING_PATH` | `drop` | Action when an operation cannot be recorded (`abort` default stops with `[recode-fatal]`, `log` logs once and falls back, `drop` skips pipelined draws cleanly without falling back to the legacy path, `allow` silently falls back). |
| `APS5_RECODE_MIRROR_WINDOW_GIB` | `512` | Caps the sparse mirror virtual address window in GiB (helps avoid oversized sparse allocations on Windows). |

---

## 3. On-by-Default Performance Switches (`=0` to Disable for Bisection)

All of these are **enabled by default** on `recode/main`. Set any of them to `0` (or the listed override) to isolate regressions:

| Variable | Default | Override | What it does |
|---|---|---|---|
| `APS5_RECODE_STREAM_MEMORY` | `off` | `1` (`census` counts only) | Promotes hot CPU-written streaming buffers to direct host-visible/streaming copies instead of write-faulting every lap. |
| `APS5_RECODE_RECORD_REPLAY` | `on` | `0` | Enables lane structural-key replay and record-tape replay/emit (`RecordPlans`), skipping full resolve/record on repeated draws and dispatches. |
| `APS5_RECODE_FAST_HOST_WRITES` | `on` | `0` | Uses lock-free/fast host-write preparation (`tryPrepareGuestHostWrite`) before HLE guest memory writes. |
| `APS5_RECODE_VECTOR_LOADS` | `on` | `0` | Enables vectorized/batched guest buffer and descriptor loading. |
| `APS5_RECODE_BLOCKING_WAITS` | `on` | `0` | Uses blocking condition waits on worker queues (`Waits.cpp`) instead of spinning. |
| `APS5_RECODE_GPU_IMAGE_TABLE` | `on` | `0` | Enables the GPU-resident image descriptor table (`DeviceTable`/`Directory`) so image descriptors resolve on the GPU instead of rebinding on the CPU. |
| `APS5_RECODE_GPU_IMAGE_TABLE_STAGES` | `compute` | `all` | Controls which shader stages use the GPU image table (`compute` is default; `all` opts graphics stages back in). |
| `APS5_RECODE_READBACK_AHEAD` | `on` | `0` | Prefetches/reads back GPU-written pages ahead of CPU consumption (`ReadbackAhead`). |
| `APS5_RECODE_GROW_FAULTS` | `on` | `0` | Opens the rest of a 64 KiB chunk (or up to 1 MiB sampled-image source) on a write fault next to an already-hashed page. **Set `0` for Age of Mythology** (stops submitting after frame 1 with it on). |
| `APS5_RECODE_GPU_IMAGE_FRAME_RING` | `on` | `0` | Frame-paced miss ring for GPU image table lookups. |
| `APS5_RECODE_GPU_IMAGE_COALESCE` | `on` | `0` | Coalesces GPU image table updates and narrows publication barriers. |
| `APS5_RECODE_PRECISE_TAPE_CHECKS` | `on` | `0` | Uses `StaleOverlappingIn`/`GpuNewerOverlappingIn`/`Overlapping` for record tape checks and allows `Indirect::Prepatched`. |
| `APS5_RECODE_FAST_DIGEST` | `on` | `0` | Uses SSE4.2 CRC32C (`digestKnownBytes`) + lazy `guardStream`. |
| `APS5_RECODE_FAST_CHANGELOG` | `on` | `0` | Uses non-RMW `ChangeLog::noteBucket` seqlock + 16-entry `recent` scan. |
| `APS5_RECODE_CPU_CACHE_OPT` | `on` | `0` | Master switch for runtime CPU cache & ISA capability probe (`[recode-cpu-cache]`). |
| `APS5_RECODE_CACHE_LOCALITY` | `on` | `0` | L3-proportional `LanePlans` budget, 64 B atomic alignment, and `PREFETCHT0` command emit prefetch. |
| `APS5_RECODE_STAGE_PIN` | `on` | `0` | Adaptive pinning of `rc record`, `rc lane 0`, and `rc encoder` onto distinct physical cores in the largest L3 domain (`>= 6` physical cores). |
| `APS5_RECODE_RESERVE_CORE` | `on` | `0` | Leaves the physical core of `rc record` to it alone (Windows, `>= 8` physical cores). |
| `APS5_RECODE_NT_UPLOAD` | `on` | `0` | Runtime-dispatched non-temporal (`AVX2`/`SSE2`) staging buffer uploads above the L2/L3 threshold. |
| `APS5_RECODE_SIMD` | `on` | `0` | Runtime-dispatched AVX2 SIMD scans (`AllBytesEqual`, `AnyBitSet64`) in `PageTable`. |
| `APS5_RECODE_WRITE_WATCH` | `on` | `0` | Windows `MEM_WRITE_WATCH` (`GetWriteWatch`) dirty tracking in `MemoryCore` instead of `VirtualProtect` page-fault storms on private guest pages. |
| `APS5_RECODE_INLINE_READBACK` | `on` | `0` | Record mirror-to-staging readback copies inline at batch end (`OnBeforeSubmit`) instead of a post-batch `settleQueue` submit+fence wait. |
| `APS5_RECODE_ENCODER_SUBMIT` | `on` | `0` | Queues command buffer begins, ends, and queue submissions into the `CommandEncoder` ring when the encoder thread is active instead of draining on `rc record`. |
| `APS5_RECODE_STREAM_IDLE_DEMOTE` | `on` | `0` | Demotes idle stream-memory regions after 32 quiet frames (`StreamIdleMinBytes` 4 MiB floor). |
| `APS5_RECODE_RECORD_PLANS_BY_CONTENT` | `on` | `0` | Keys record tape plans by run structural-key content instead of run ordinal. |
| `APS5_RECODE_RECORD_NEW_KEYS` | limited | `all` learns every record plan at once; by default at most 128 new keys a frame. |
| `APS5_RECODE_STREAM_FINAL_REFUSAL` | `on` | `0` | Skips stream-memory checks while no region is promoted or a candidate. |
| `APS5_RECODE_GPU_IMAGE_PREPARE_ONCE` | `on` | `0` | Deduplicates `DeviceTable::Prepare` / `Directory::Bind` work per batch/change. |
| `APS5_RECODE_NO_UNCHANGED_OPEN` | `off` (feature `on`) | presence | Disables keeping repeatedly unchanged GPU-owned fault pages open (`unchangedOpen`) for diff landing instead of `PAGE_NOACCESS`. |
| `APS5_RECODE_SUBPAGE_UNCHANGED_OPEN` | `on` | `0` | Tracks 64-byte faulted cachelines for `unchangedOpen` promotion/revocation (`0` reverts to whole-4 KiB-page checks). |
| `APS5_RECODE_LOAD_OP_CLEAR` | `on` | `0` | Fuses dynamic rendering color (`startCleared`) and depth/stencil clears into `VK_ATTACHMENT_LOAD_OP_CLEAR` (`0` uses standalone clear commands). |
| `APS5_RECODE_READBACK_AHEAD_SYNC` | `off` | presence | Restores synchronous `settleQueue` `ReadbackAhead::BeforeRelease` before label/flip releases (off by default; learned `ReadbackAhead` blocks and hot pages land inline at batch end via `RecordInlineReadBack`). |
| `APS5_RECODE_HEAP_PIPELINE_LIBRARY` | `on` | `0` | Enables `VK_EXT_graphics_pipeline_library` independent-sets linking for heap draw pipelines (with matching gap layouts for sets 2 and 3). |
| `APS5_RECODE_FUSED_FMA` | `on` (recode) | `0` | Uses native fused `GLSLstd450Fma` on NVIDIA/AMD proprietary drivers for `v_fma_mix` (`FPInterpolate`) fast path instead of split two-sum emulation. |
| `APS5_SHADER_EXACT_FP` | `off` (fast math `on`) | `1` | Disables `fastMath` SPIR-V codegen (`NoContraction` omission, `NMin`/`NMax`, native `Exp2`/`Log2`/`Sin`/`Cos`, HW FTZ, native f16 pack/unpack, inline Mirror `bda_lookup`). |
| `APS5_RECODE_TRACK_BDA_WRITES` | `off` (elision `on`) | `1` | Restores per-write device-scope `note_bda_write` atomics in Mirror-mode BDA stores/atomics (disabled by default when Mirror mode is active). |
| `APS5_RECODE_TABLE_READ_LISTS` | `off` | `1` | Experimental opt-in for Table-Aware `ReadLists` (`Role::TableSource`) on quiet CPU tables (`APS5_RECODE_NO_TABLE_READ_LISTS` overrides off). |
| `APS5_RECODE_TABLE_MAP_DELTA` | `off` | `1` | Experimental opt-in for persistent per-lineage GPU `TableMaps` delta patching via ring `vkCmdCopyBuffer`. |
| `APS5_RECODE_GATHER_PLANS` | `on` | `0` | Keeps a list of which depth record feeds which layer of a depth array instead of comparing all of them before each operation. |
| `APS5_RECODE_DRAW_CHAIN_HELD` | `64` | `1` | How many draw setups of the open pass the short draw path keeps (up to 64). |
| `APS5_RECODE_TABLE_PAGE_COMPARE` | `on` | `0`, `verify` | A descriptor table that was written again is compared in its written pages and patched, not built again. |
| `APS5_RECODE_CHANGE_PARTS` | `on` | `0`, `compare` | The change log keeps the exact parts of the last 8 changes per 64 KiB, so images are checked without walking the list of changes; `compare` checks every answer against the list. |
| `APS5_RECODE_CHANGE_WINDOWS` | `on` | `0` | Every used GiB of address space has its own change marks; `0` lets places 16 GiB apart share them. |
| `APS5_RECODE_TABLE_CHANGES` | `on` | `0`, `compare:N` | The recorder reads the change log once and asks an image table only about memory that changed since its last bind. |
| `APS5_RECODE_TABLE_TAILS` | `on` | `0`, `compare` | The slots of a bound image table are patched into a copy of the last ones instead of written again. |
| `APS5_RECODE_DEVICE_GDS` | `on` | `0` | The GDS counters shaders add to live in video memory, not in host memory. |
| `APS5_RECODE_CHAIN_COPY_ARGUMENTS` | `on` | `0` | Indirect draws on the short draw path copy arguments the processor can read. |
| `APS5_RECODE_CHAIN_COPY_INPUTS` | `on` | `0` | Small vertex and index data the processor just changed is copied on the short draw path. |
| `APS5_RECODE_CHAIN_KEEP_SETUPS` | `on` | `0` | Draws the short path has no form for leave the setups of the pass open. |
| `APS5_RECODE_CHAIN_MESH` | `on` | `0` | Direct mesh shader draws take the short draw path. |
| `APS5_RECODE_CHAIN_WRITES` | `on` | `0` | A new setup that writes buffers may open on the short draw path if the pass already wrote the same ranges. |
| `APS5_RECODE_CHAIN_RECORD_READS` | `on` | `0` | Draws that read memory under an image record with nothing unsaved keep the short draw path. |
| `APS5_RECODE_CHAIN_BESIDE_RECORDS` | `on` | `0` | Draws that only share a page with an unsaved image keep the short draw path. |
| `APS5_RECODE_CHAIN_KEEP_NOTED` | `on` | `0` | Newly written memory closes only the setups whose images lie in it. |
| `APS5_RECODE_CHAIN_CLOSE_NOTED` | `on` | `0` | Newly written memory under an image of the draw closes only the setups that use it, not all of the pass. |
| `APS5_RECODE_CHAIN_KEEP_OVER_TARGETS` | `on` | `0` | Newly written memory under a target of the pass leaves the draw setups open. |
| `APS5_RECODE_CHAIN_OPEN_IN_RUNS` | `on` | `0` | A block of draws opens missing setups itself and goes on. |
| `APS5_RECODE_CHAIN_FROM_PASS` | `on` | `0` | A setup can open on the short draw path when the pass holds no other. |
| `APS5_RECODE_ARRAY_MEMO` | `on` | `0` | Sampled depth arrays and single layers are remembered with their view. |
| `APS5_RECODE_CHAIN_FIND_PIPELINE` | `on` | `0` | The recorder finds a pipeline itself when the helper thread was too late. |
| `APS5_RECODE_TARGET_NOTES_ONCE` | `on` | `0` | Render targets are noted as written once a pass unless their memory was touched. |
| `APS5_RECODE_DRAW_PACK_INDIRECT` | `on` | `0` | Indirect draws join draw packs. |
| `APS5_RECODE_DRAW_RUNS` | `on` | `0` | Draws of one pack that follow each other are recorded in one go. |
| `APS5_RECODE_QUEUE_CHUNKS` | `on` | `0` | The recorder takes all waiting operations at once instead of locking the queue for each. |
| `APS5_RECODE_QUEUE_FLIPS_FIRST` | `on` | `0` | A submission with a flip is queued before the title is held behind the flip before it. |
| `APS5_RECODE_LOOP_TRACE` | unset | `<second>:<seconds>` | Prints every step between title, lanes, recorder and GPU for that time. |
| `APS5_RECODE_CHAIN_READ_PAGES` | `on` | `0` | The short draw path asks once per page a draw reads, from a list the builders made. |
| `APS5_RECODE_DRAW_PACK` | `on` | `0`, `compare:N` | Builders prepare up to 16 draws as one pack; the short draw path asks about them at once. |
| `APS5_RECODE_NO_COPIES_IN_MIRROR` | `off` | `1` | Makes the memory copies of the command stream on the processor, after waiting for the GPU. |
| `APS5_RECODE_PENDING_FILTER` | `on` | `0` | Answers "no upload pending here" without a lock. |
| `APS5_RECODE_PREFETCH_DRAWS` | `on` | `0` | The recorder prefetches what the next draws touch. |
| `APS5_RECODE_CHAIN_COPY_REUSE` | `on` | `0` | Draws on the short path share copies of known buffers within a submission and pass. |
| `APS5_RECODE_CHAIN_DIRECT_OPEN` | `on` | `0` | The first draw of a setup in an open pass takes the short draw path itself. |
| `APS5_RECODE_CHAIN_TABLES` | `on` | `0` | Draws with an image table open their setup on the short draw path. |
| `APS5_RECODE_CHAIN_TESSELLATION` | `on` | `0` | Tessellated draws take the short draw path. |
| `APS5_RECODE_CHAIN_UNNAMED_READS` | `on` | `0` | Draws that read memory nobody can name take the short draw path while nothing waits to be written. |
| `APS5_RECODE_CHAIN_KNOWN_MAPPED` | `on` | `0` | The short draw path reads known buffers the GPU wrote from their GPU copy. |
| `APS5_RECODE_RUNS_CROSS_PACKS` | `on` | `0` | Rows of repeated draws go on past the end of a draw pack and of a queue block. |
| `APS5_RECODE_SHORT_DISPATCH` | `on` | `0`, `compare:N` | Compute jobs are recorded from data laid out ahead. |
| `APS5_RECODE_SHORT_DISPATCH_IMAGES` | `on` | `0` | Compute jobs that write images take the short path too. |
| `APS5_RECODE_SHORT_DISPATCH_STARTS` | `on` | `0` | The first compute job after other work takes the short path too. |
| `APS5_RECODE_STORED_PAGES` | `on` | `0` | "Stored over since?" is answered per page of 4 KiB instead of 64 KiB. |
| `APS5_RECODE_BURY_IMAGES` | `on` | `0` | Images of textures whose memory the game gave to another texture are given up. |
| `APS5_RECODE_HEAP_WIDE_SLOTS` | `131072` | `0` | Places for plain 2D textures that shaders can reach at the same time. |
| `APS5_RECODE_DROP_UNUSED_TABLES` | `on` | `0` | Texture tables no draw used for 30 s give up their images when room is short. |
| `APS5_RECODE_JOB_RECYCLING` | `on` | `0` | The decode lanes use the job of a finished draw again instead of allocating a new one. |
| `APS5_RECODE_RECORDER_FIRST` | `on` | `0` | The record thread keeps trying for a taken lock instead of sleeping; the others hold back meanwhile (needs a processor core kept free for it). |
| `APS5_RECODE_FOLLOW_WRITES` | `on` | `0` | Draws that write buffers may follow in a row of repeated draws. |
| `APS5_RECODE_LAND_TOGETHER` | `on` | `0` | Labels, clock stamps and interrupts behind the same work land together. |
| `APS5_RECODE_STAMPS_IN_PASS` | `on` | `0` | GPU clock stamps no longer end the render pass. |
| `APS5_RECODE_PLAIN_RELEASES` | `on` | `0` | Releases without a cache action do not order the dispatches around them. |
| `APS5_RECODE_INDIRECT_POSITIONS` | `on` | `0` | The search for indirect draws before a pass runs only when one is near. |
| `APS5_RECODE_PASS_STEPS` | `on` | `0` | Buffer writes of draws end the render pass only for draws after the game's next synchronisation. |
| `APS5_RECODE_KEY_DATA_WORDS` | `on` | `0` | Clear colours and the base vertex of a draw are data: they no longer make a new key or a new plan. |
| `APS5_RECODE_TABLE_FOLLOW` | `on` | `0` | Bound images and the element index of an image table move with entries that only change position. |
| `APS5_RECODE_TABLE_POSITIONS` | `on` | `0` | A new version of an image table costs only the images that changed; `0` compares every image again. |
| `APS5_RECODE_AHEAD_PAST_WAITS` | `on` | `0` | The helper thread `rc ahead` looks past queued label waits and looks again at busy reads when older memory checks stop counting. |
| `APS5_RECODE_ARGUMENT_CHECKS_AHEAD` | `on` | `0` | Checks the group counts of the indirect dispatches of one barrier epoch together when a run of dispatches starts (only while `APS5_RECODE_COMPUTE_EPOCH_OVERLAP` is on). |
| `APS5_RECODE_AWAIT_PUBLISHES_ONCE` | `on` | `0` | Operations with unknown addresses wait once per submission for the memory checks of other threads instead of each time. |
| `APS5_RECODE_SKIP_LATER_WRITES` | `on` | `0` | Operations do not read again pages that the game first wrote after their submission. |
| `APS5_RECODE_COMPUTE_EPOCH_OVERLAP` | `on` | `0` | Dispatches of one guest queue with no guest barrier between them run side by side on the GPU. First switch to turn off if a device is lost. |
| `APS5_RECODE_PENDING_GHOSTS` | `on` | `0` | Defers write-only/partial-overlap/cleared-shape surface write-backs into a bounded live ghost queue (`<= 48` / `<= 384 MiB`), dropping clobbered ghosts without retiling and materializing surviving intervals via `SurfaceDetiler::WriteBackRanges` only if read or touched by an unattributed BDA access. |
| `APS5_RECODE_GHOST_BLOCKS` | `on` | `0` | Writes back only the 64 KiB blocks of a replaced image that something touches; the rest stays owed and is dropped when overwritten. |
| `APS5_RECODE_WRITEBACK_IN_PLACE` | `on` | `0` | Writes part of an image back straight into the GPU mirror instead of through a copy of the whole image. |
| `APS5_RECODE_INTERPROC_WRITE_ONLY` | `on` | `0` | Interprocedural helper and known-anchor fallback analysis in `SpirvAnalyzeKnownBuffers` / `SpirvKnownBufferWriteOnlyMask` to detect write-only buffers and unattributed BDA stores. |
| `APS5_RECODE_LAND_STAGED_AFTER_BATCH` | `off` | `1` | Experimental opt-in for eager `LandStagedPages` callbacks on the batch-reap thread. |
| `APS5_RECODE_DEPTH_OPTIMAL_LAYOUT` | `on` | `0` | Transitions `DepthRecord` images between `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` / `DEPTH_STENCIL_READ_ONLY_OPTIMAL` / `TRANSFER_*_OPTIMAL` under dynamic rendering so hardware HTILE stays active. |
| `APS5_RECODE_COLOR_OPTIMAL_LAYOUT` | `on` | `0` | Creates non-storage color surfaces without `VK_IMAGE_USAGE_STORAGE_BIT` and with narrow `VkImageFormatListCreateInfo`, using `COLOR_ATTACHMENT_OPTIMAL` / `SHADER_READ_ONLY_OPTIMAL` / `TRANSFER_*_OPTIMAL` (with lazy promotion to storage/mutable) so hardware DCC stays active. |
| `APS5_RECODE_OPTIMAL_METADATA_CLEARS` | `on` | `0` | Applies DCC and CMASK fast clears to non-storage color targets via fullscreen-triangle graphics passes in `COLOR_ATTACHMENT_OPTIMAL` without promoting targets to storage/mutable. |

---

## 4. Opt-In & Diagnostic / Telemetry Switches

| Variable | Example Value | What it does |
|---|---|---|
| `APS5_RECODE_INDIRECT_COUNT_GUARD` | `1` | Opt-in GPU indirect draw count guard (`> 2^24` elements x instances clamped to 0 instances); off by default (`APS5_RECODE_NO_INDIRECT_COUNT_GUARD` also disables). |
| `APS5_RECODE_WAIT_SUBMIT_US` | `8000` | Microseconds between open-batch submits triggered by non-urgent label stores or parked waits (`0`/unset keeps `8000`). |
| `APS5_RECODE_URGENT_LABEL_DEADLINE_US` | `250` | Microseconds before `keepRecorderMoving()` submits an open batch with a pending urgent EOP interrupt completion (`0`/unset keeps `250`). |
| `APS5_RECODE_URGENT_INTERVAL_US` | `4000` | Microseconds between two early submits for an end-of-pipe interrupt (`0` submits for every one). |
| `APS5_RECODE_LABEL_DEADLINE_US` | `3000` | Microseconds before `keepRecorderMoving()` submits an open batch with a pending non-urgent completion label (`0`/unset keeps `3000`). |
| `APS5_RECODE_PASS_LABEL_DEADLINE_US` | `8000` | Microseconds `keepRecorderMoving()` defers a non-urgent pending-label submit while a render pass is open (`0`/unset keeps `8000`). |
| `APS5_RECODE_IDLE_SUBMIT_US` | `1500` | Microseconds `settleIdle()` defers submitting an open batch when no urgent EOP interrupt is pending (`0`/unset keeps `1500`). |
| `APS5_RECODE_POOL_WORKERS` | `4` | Builder pool worker thread count (`1–16`). |
| `APS5_RECODE_POOL_REPLAYS` | `16` | Draws handed to a builder thread at once to replay their lane plans; `0` replays on the decode thread. |
| `APS5_RECODE_PENDING_LIMIT` | `2048` | Maximum unfinished pooled builds per queue before the resolve lane waits. |
| `APS5_RECODE_LANE_ROOM_WAIT` | `on` | `0` | A lane that is too far ahead waits for room, not for the lock of the commit thread. |
| `APS5_RECODE_PASSES_BEHIND_BUILDS` | `on` | `0` | Metadata and depth expand passes no longer make the decode lane wait for the draws before them. |
| `APS5_RECODE_NO_KNOWN_FORMATS` | `off` | any value | Buffer descriptors are decoded while the shader runs instead of being constants of the pipeline. |
| `APS5_RECODE_NO_SHORT_SCALAR_LOADS` | `off` | any value | Constant buffer reads at moving offsets check every dword against the descriptor in the shader, as before. |
| `APS5_RECODE_SLEEPING_PAGES` | `on` | `0` | Written pages nobody reads are compared and uploaded in every frame again. |
| `APS5_RECODE_SLEEP_CYCLES` | `on` | `0` | Memory the game rewrites every second or third frame may sleep too, if only copies are taken from it. |
| `APS5_RECODE_SLEEP_VERIFY` | `off` | any value | Checks for every draw and dispatch that none of its memory sleeps. |
| `APS5_RECODE_UPLOAD_SCATTER` | `on` | `0` | Changed memory goes over as one block and a compute job spreads it. |
| `APS5_RECODE_SHARED_RUN_WORDS` | `on` | `0` | Changed runs of pages that both sides write are uploaded as whole words. |
| `APS5_RECODE_PREPARE_ON_BUILDERS` | `on` | `0` | The builder that replayed a draw also takes its changed memory and finds its pipeline. |
| `APS5_RECODE_POOL_RESET_LOCKED` | `off` | any value | Resets finished descriptor pools under the lock of the command pools, as before. |
| `APS5_RECODE_PLAN_TAKES_SIZES` | `on` | `0` | A stored plan serves draws whose constant buffers have other lengths. |
| `APS5_RECODE_PLAN_TAKES_IMAGE_SIZES` | `on` | `0` | A stored plan serves draws whose plain 2D textures have other sizes. |
| `APS5_RECODE_KEEP_REGISTER_KEYS` | `on` | `0`, `compare` | A command lane computes the register parts of a draw's key only after they changed. |
| `APS5_RECODE_OPEN_TAKE_LOCKED` | `0` | `1`, `compare` | GPU writes that take over no page are noted without the memory core's lock. |
| `APS5_RECODE_PARKED_RECORDS` / `PARKED_MIB` | `256` / `384` | Caps unused parked retired device images by record count and total MiB (lowered from `512` / `1024`). |
| `APS5_RECODE_VIDEO_MB` | `12800` | Most video memory the game process should use; idle images, buffers and parked images are released to stay below it. A card smaller than about 12 GB uses its size less 1 GiB. `0` = only when the card is 92 % full. |
| `APS5_RECODE_DETILE_SCRATCH_MB` | `64` | Temporary memory per command batch for unpacking images; reused behind a barrier when full. `0` = one buffer per image. |
| `APS5_RECODE_MIRROR_IDLE_FRAMES` | `180` | Idle frames before an untouched 2 MiB mirror granule is unbound (lowered from `300`). |
| `APS5_RECODE_SPLIT_TIMERS` | `1` | Opt-in fine-grained per-substage `steady_clock` timers inside `DrawRecorder` hot loops (off by default). |
| `APS5_RECODE_INDIRECT_GROUP_COUNTS` | `1` | Opt-in GPU readback of indirect dispatch group counts when `APS5_RECODE_DOWNGRADES` is active (off by default to avoid per-dispatch GPU drains). |
| `APS5_TRACE_SUMMARY_EVERY` | `10` | Prints `[recode-stages]`, `[recode-frame]`, and `[recode-replay]` summaries every `N` seconds. |
| `APS5_RECODE_DOWNGRADES` | `10` | Prints the per-program downgrade/refusal table every `N` seconds. |
| `APS5_RECODE_REPLAY_VERIFY` | `30` | Verifies every `N`-th replayed operation against the full path (`record-replay-mismatch` / `record-emit-mismatch`). |
| `APS5_RECODE_HEAP_SAMPLE` | `C:\path\heap.txt` | Samples `operator new` allocations and prints `[recode-heap-sample]` (Windows-only today). |
| `APS5_SAMPLE_LOOP` / `LANE` / `BUILDER` / `NAMED` | `<stem>.stacks` | Built-in worker thread collapsed stack sampling (Windows-only today; used by `retime.ps1 -Sample`). |
