// Dragoon JIT backend for Emissary-Dragoon.
// Replaces EmissaryRecomp's static C++ recompiler and xbyak PoyoJIT with a single
// Dragoon 32-bit PowerPC engine (dragoon-capi).

#include "dragoon_backend.h"

#include "abi_bridge.h"
#include "brawl_dirty_memory.h"
#include "brawl_write_watch.h"
#include "brawl_online_core.h"
#include "brawl_online_ipc.h"
#include "brawl_rollback.h"
#include "det_clock.h"
#include "dragoon.h"
#include "fighter_outline.h"
#include "fighter_outline_runtime.h"
#include "guest_memory_map.h"
#include "hle/gx/gx_internal.h"
#include "memory.h"
#include "memory_access.h"
#include "ppc_runtime.h"
#include "runtime_log.h"
#include "system_bridge.h"

#include <aurora/gfx.h>
#include <aurora/outline.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#include <cerrno>
#endif
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(__linux__)
#include <sys/mman.h>
#endif

// Alignment guarantee required by Dragoon when uncounted=true and calls!=0.
static_assert((offsetof(CpuContext, dragoon_stop) - 7u) % 8u == 0u,
              "dragoon_stop - 7 must be 8-byte aligned");
static_assert(sizeof(CpuContext) <= 4096u,
              "CpuContext must fit within the first 4 KiB page of dragoon_sparse");

#if !defined(__EMSCRIPTEN__)
extern "C" const dragoon_interp_chain* dragoon_pplus_chains(size_t* out_count);
#endif

namespace DragoonBackend {
namespace {

constexpr uint32_t kReturnSentinel = 0xFFFFFFFCu;

#if defined(__APPLE__) && TARGET_OS_IPHONE
// iOS: no JIT (no executable memory), always dragoon-interp. A process there has too little address space for the 8 GiB
// link table of all pcs: one of 1 GiB for 0x80000000-0x9FFFFFFF, where the game's code is. Any other pc, the return
// sentinel among them, comes back as DRAGOON_INTERPRET, never as a hook.
constexpr bool kInterpOnly = true;
constexpr uint32_t kLinkStart = 0x80000000u;
constexpr uint32_t kLinkCount = 1u << 27;
constexpr uint32_t kLinkCountRam = 0x14000000u / 4u;   // both memories, 0x80000000-0x93FFFFFF
constexpr uint32_t kLinkCountMem1 = 0x01800000u / 4u;  // the first one
uint32_t g_linkCount = kLinkCount;
// Only pages in use count against the app's memory limit, so this caps what the code can grow to. Half of it is kept
// from code compiled ahead; when all is used, everything is dropped and compiled again, a stutter. Not measured on a
// device (BRAWL_DRAGOON_MEMORY_MB changes it).
constexpr uint64_t kCodeMemory = 128ull << 20;
constexpr uint64_t kLeastCodeMemory = 48ull << 20;  // the engine wants more than 4 MiB for each thread, at most 8
#else
#if defined(__x86_64__) || defined(_M_X64)
constexpr bool kInterpOnly = false;
#else
constexpr bool kInterpOnly = true;  // the JIT makes x86-64 code only (Android and other arm64 systems)
#endif
constexpr uint64_t kCodeMemory = 256ull << 20;
#endif
constexpr uint32_t kReasonReturn = 1u;
constexpr uint32_t kReasonFirstHook = 2u;

// 4 KiB hardware Write Gather Pipe buffer per thread for inline GX FIFO (0xCC008000) writes.
constexpr size_t kWgpBytes = 4096u;
alignas(64) thread_local uint8_t t_wgpBuf[kWgpBytes];

inline void FlushWgp(CpuContext& ctx) {
    uint8_t* const cur = ctx.dragoon_pipe_cur;
    if (cur > t_wgpBuf) {
        const uint32_t bytes = static_cast<uint32_t>(cur - t_wgpBuf);
        ctx.dragoon_pipe_cur = t_wgpBuf;
        GX_HLE_FIFO_WriteBurst(t_wgpBuf, bytes);
    }
}

enum class HookKind : uint8_t {
    NativeHle,
    OutlineDraw,
    PcBrawlOnlineStage,
    PcSeedCrossplayStage,
    PcRollbackLoopTop,
    PcOnlineFrameEnd,
    PcRollbackLoopEnd,
    PcRollbackLoopFix1,
    PcRollbackLoopFix2,
    PcOnlineSound,
    PcRollbackRun,
    PcRollbackUpdateSystem,
    PcRollbackAnchorPads,
    PcGeckoHandler,
    G3dNativeDraw,
};

extern "C" void BrawlGecko_CodeHandler(CpuContext* ctx);
extern "C" bool BrawlMtx_TryPSMTXCopy(CpuContext* ctx);
extern "C" bool BrawlMtx_TryPSMTXConcat(CpuContext* ctx);
extern "C" bool BrawlMtx_TryPSMTXConcatArray(CpuContext* ctx);
extern "C" bool BrawlMtx_TryPSMTXInverse(CpuContext* ctx);
extern "C" bool BrawlMtx_TryTan(CpuContext* ctx);
extern "C" bool AXFXReverbHiExpCallback_TryInline(CpuContext* ctx);
extern "C" bool AXFXDelayCallback_TryInline(CpuContext* ctx);
extern "C" bool G3dCalc_TryMemcpy(CpuContext* ctx);
extern "C" bool G3dCalc_TryFillMem(CpuContext* ctx);
extern "C" bool G3dCalc_TryMtx44Copy(CpuContext* ctx);
extern "C" bool G3dCalc_TryKeyFVS32(CpuContext* ctx);
extern "C" bool G3dCalc_TryKeyFVS48(CpuContext* ctx);
extern "C" bool G3dCalc_TryKeyFVS96(CpuContext* ctx);
extern "C" bool G3dCalc_TryCameraMtx(CpuContext* ctx);
extern "C" bool G3dCalc_TryLightSettingCopy(CpuContext* ctx);
extern "C" bool G3dCalc_TryLightSlot(CpuContext* ctx);
extern "C" bool G3dCalc_TryEnvTexMtx(CpuContext* ctx);
extern "C" bool GameNat_TryQsFromMatrix(CpuContext* ctx);
extern "C" bool GameNat_TryQsSetMul(CpuContext* ctx);
extern "C" bool GameNat_TryQsToMatrix(CpuContext* ctx);
extern "C" bool GameNat_TrySyncModelSpace(CpuContext* ctx);
extern "C" bool GameNat_TryIeeeSqrt(CpuContext* ctx);
extern "C" bool GameNat_TryQsSetInverse(CpuContext* ctx);
extern "C" bool GameNat_TryQsMulInverseMul(CpuContext* ctx);
extern "C" bool GameNat_TryMtScale(CpuContext* ctx);
extern "C" int32_t OS__DisableInterrupts_HLE();
extern "C" int32_t OS__EnableInterrupts_HLE();
extern "C" int32_t OS__RestoreInterrupts_HLE(int32_t level);

struct HookSlot {
    uint32_t addr = 0;
    uint32_t reason = 0;
    HookKind kind = HookKind::NativeHle;
    const TranslatedFunctionInfo* nativeInfo = nullptr;
    uint8_t outlinePass = 0;
    bool active = false;
    bool syncFloatCr = true;
    bool canYield = true;
};

dragoon_engine* g_engine = nullptr;
dragoon_guarded* g_guarded = nullptr;
uint8_t* g_guardedStart = nullptr;
uint32_t g_guardedLow = 0;
bool g_useGuarded = false;

constexpr size_t kMaxHookSlots = 4096u;
std::mutex g_hooksMutex;
HookSlot g_hookSlots[kMaxHookSlots]{};
std::atomic<size_t> g_hookSlotCount{0};
std::unordered_map<uint32_t, size_t> g_hookByAddr;

#if defined(__linux__)
// Per-OS-thread execution state backed by dragoon_sparse(4 KiB + 64 MiB + 4 KiB),
// with BrawlDirtyMemory::leanBlocks' MEM1 and MEM2 memfds aliased at +4096 so Dragoon
// writes dirty marks directly into Emissary's rollback WriteWatch map in guarded mode.
constexpr size_t kSparseDirtyOffset = 4096u;
constexpr size_t kSparseTotalBytes = kSparseDirtyOffset + (1ull << 26) + 4096u;

struct ThreadSparseState {
    dragoon_sparse* sparse = nullptr;
    CpuContext* ctx = nullptr;

    ~ThreadSparseState() {
        if (sparse) {
            dragoon_sparse_free(sparse);
            sparse = nullptr;
            ctx = nullptr;
        }
    }

    CpuContext* Ensure() {
        if (ctx) return ctx;
        sparse = dragoon_sparse_new(kSparseTotalBytes);
        if (!sparse) {
            throw std::runtime_error("[dragoon] dragoon_sparse_new failed");
        }
        uint8_t* const base = dragoon_sparse_start(sparse);
        uint8_t* const dirty = base + kSparseDirtyOffset;
        const auto& fds = Memory::GetDragoonBackingFds();
        const auto mapSlice = [&](size_t off, size_t len, int fd) {
            void* p = mmap(dirty + off, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            if (p != dirty + off) {
                throw std::runtime_error("[dragoon] mmap failed aliasing dirty marks into sparse state");
            }
        };
        // MEM1 cached (0x80..0x87 -> 0x000000..0x200000) and uncached (0xC0..0xC7 -> 0x01000000..0x01200000).
        constexpr size_t kMem1Marks = Memory::kMem1BankSize >> 6;  // 512 KiB
        for (size_t m = 0; m < 4u; ++m) {
            mapSlice(m * kMem1Marks, kMem1Marks, fds.mem1Dirty);
            mapSlice(0x01000000u + m * kMem1Marks, kMem1Marks, fds.mem1Dirty);
        }
        // MEM2 cached (0x90..0x94 -> 0x00400000) and uncached (0xD0..0xD4 -> 0x01400000).
        constexpr size_t kMem2Marks = Memory::kMem2Size >> 6;  // 1.25 MiB (0x140000)
        mapSlice(0x00400000u, kMem2Marks, fds.mem2Dirty);
        mapSlice(0x01400000u, kMem2Marks, fds.mem2Dirty);

        // Verify shared aliasing with BrawlDirtyMemory::leanBlocks.
        if (BrawlDirtyMemory::leanBlocks) {
            const uint8_t orig0 = BrawlDirtyMemory::leanBlocks[0];
            dirty[0] = static_cast<uint8_t>(orig0 ^ 0x5Au);
            if (BrawlDirtyMemory::leanBlocks[0] != static_cast<uint8_t>(orig0 ^ 0x5Au)) {
                throw std::runtime_error("[dragoon] MEM1 dirty marks do not alias leanBlocks");
            }
            dirty[0] = orig0;
            const uint8_t orig2 = BrawlDirtyMemory::leanBlocks[0x00400000u];
            dirty[0x00400000u] = static_cast<uint8_t>(orig2 ^ 0x5Au);
            if (BrawlDirtyMemory::leanBlocks[0x00400000u] != static_cast<uint8_t>(orig2 ^ 0x5Au)) {
                throw std::runtime_error("[dragoon] MEM2 dirty marks do not alias leanBlocks");
            }
            dirty[0x00400000u] = orig2;
        }
        ctx = reinterpret_cast<CpuContext*>(base);
        return ctx;
    }
};

thread_local ThreadSparseState t_sparseState;
#endif

struct CodeRange {
    uint32_t start;
    uint32_t size;
};
std::mutex g_rangesMutex;
std::vector<CodeRange> g_dolTextRanges;

bool g_diag = false;
std::atomic<uint64_t> g_diagInterpret{0};
std::atomic<uint64_t> g_diagHooks{0};
std::atomic<uint64_t> g_diagSlowLoads{0};
std::atomic<uint64_t> g_diagSlowStores{0};
std::atomic<uint64_t> g_diagFifoStores{0};
std::atomic<uint64_t> g_diagSlowLc{0};
std::atomic<uint64_t> g_diagSlowUncached{0};
std::atomic<uint64_t> g_diagSlowMmio{0};
std::atomic<uint64_t> g_diagSlowUnmapped{0};
std::atomic<uint64_t> g_diagCheckDirtyCalls{0};
std::atomic<uint64_t> g_diagCheckDirtyLines{0};
std::atomic<uint64_t> g_diagCheckDirtyChanged{0};
std::atomic<uint64_t> g_diagCheckDirtyNs{0};
std::atomic<uint64_t> g_diagGeckoNs{0};
std::atomic<uint64_t> g_diagGeckoCalls{0};
std::mutex g_diagInterpMutex;
std::unordered_map<uint32_t, uint64_t> g_diagInterpOps;  // key = (op << 16) | xo, value = count
std::unordered_map<uint32_t, uint32_t> g_diagInterpSamplePc;
std::unordered_map<uint32_t, uint64_t> g_diagHookCounts;

// Track 4 KiB pages that Dragoon has ever fetched instructions from, along with a 4 KiB
// shadow copy of each page's last-checked bytes. When Gecko codes rewrite the same words
// on every audio frame, memcmp(64B) rejects unchanged lines in ~1 ns without calling dragoon_check.
struct CodePage {
    uint32_t guestAddr = 0;   // 4 KiB aligned (0x80xxxxxx or 0x90xxxxxx)
    uint32_t canonAddr = 0;   // guestAddr & kLeanMask
    std::atomic<uint64_t> codeLineMask{0};  // 1 bit per 64-byte line actually fetched by Dragoon
    alignas(64) uint8_t shadow[4096];
};

constexpr uint32_t kMaxCanonicalPages = 1u << 18;  // 1 GiB / 4 KiB = 262,144 pages
struct CodePageMeta {
    uint32_t canonAddr = 0;
    uint32_t pageIdx = 0;
};
std::atomic<CodePage*> g_codePageByIdx[kMaxCanonicalPages]{};
std::mutex g_codePagesMutex;
CodePageMeta g_codePageMeta[kMaxCanonicalPages]{};
std::atomic<size_t> g_codePageCount{0};
std::vector<std::unique_ptr<CodePage>> g_codePagesOwned;
std::unordered_map<uint32_t, CodePage*> g_codePageByCanon;

// Cached subset of code pages currently tracked by rollback WriteWatch, refreshed lazily
// when either g_codePageCount or BrawlDirtyMemory::trackedEpoch changes.
std::vector<CodePageMeta> g_trackedCodeMeta;
uint32_t g_trackedCacheEpoch = 0;
size_t g_trackedCacheCount = 0;

thread_local uint32_t t_pendingRestoreSeq = 0;
thread_local bool t_hasPendingRestore = false;
thread_local bool t_inGeckoPass = false;
thread_local std::vector<uint32_t> t_deferredCodeMarks;

// Dirty code lines whose bytes actually changed at each WriteWatch consume sequence,
// so rollback restores only re-check code lines modified since the restored snapshot.
std::mutex g_dirtyHistoryMutex;
std::vector<std::pair<uint32_t, uint32_t>> g_dirtyCodeHistory;  // (consumeSeq, guestLineAddr)

inline void NoteCodePage(uint32_t guestPc) {
    if ((guestPc & 0xE0000000u) != 0x80000000u) return;
    const uint32_t pageAddr = guestPc & ~0xFFFu;
    const uint32_t canonAddr = pageAddr & MemoryInline::kLeanMask;
    const uint32_t pageIdx = canonAddr >> 12;
    const uint64_t lineBit = 1ull << ((guestPc >> 6) & 63u);
    if (CodePage* const existing = g_codePageByIdx[pageIdx].load(std::memory_order_acquire)) {
        if ((existing->codeLineMask.load(std::memory_order_relaxed) & lineBit) == 0u) {
            existing->codeLineMask.fetch_or(lineBit, std::memory_order_relaxed);
        }
        return;
    }
    std::lock_guard<std::mutex> lock(g_codePagesMutex);
    if (CodePage* const existing = g_codePageByIdx[pageIdx].load(std::memory_order_relaxed)) {
        existing->codeLineMask.fetch_or(lineBit, std::memory_order_relaxed);
        return;
    }
    auto page = std::make_unique<CodePage>();
    page->guestAddr = pageAddr;
    page->canonAddr = canonAddr;
    page->codeLineMask.store(lineBit, std::memory_order_relaxed);
    std::memcpy(page->shadow, MemoryInline::g_leanBase + canonAddr, 4096u);
    CodePage* raw = page.get();
    g_codePageByCanon[canonAddr] = raw;
    const size_t idx = g_codePageCount.load(std::memory_order_relaxed);
    g_codePageMeta[idx] = CodePageMeta{canonAddr, pageIdx};
    g_codePageCount.store(idx + 1u, std::memory_order_release);
    g_codePageByIdx[pageIdx].store(raw, std::memory_order_release);
    g_codePagesOwned.push_back(std::move(page));
}

void RefreshShadowRange(uint32_t start, uint32_t bytes) {
    if (bytes == 0u || !MemoryInline::g_leanBase) return;
    const uint32_t lo = start & ~0xFFFu;
    const uint32_t hi = (start + bytes + 0xFFFu) & ~0xFFFu;
    std::lock_guard<std::mutex> lock(g_codePagesMutex);
    for (uint32_t addr = lo; addr < hi; addr += 4096u) {
        if ((addr & 0xE0000000u) != 0x80000000u) continue;
        const uint32_t canon = addr & MemoryInline::kLeanMask;
        const auto it = g_codePageByCanon.find(canon);
        if (it != g_codePageByCanon.end()) {
            std::memcpy(it->second->shadow, MemoryInline::g_leanBase + canon, 4096u);
        }
    }
}

void CheckDirtyCodeImpl(uint32_t recordSeq) {
    if (!g_engine || !BrawlDirtyMemory::leanBlocks || !MemoryInline::g_leanBase) return;
    const auto t0 = g_diag ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint8_t* const marks = BrawlDirtyMemory::leanBlocks;
    uint8_t* const base = MemoryInline::g_leanBase;
    uint64_t linesDirty = 0;
    uint64_t linesChanged = 0;
    const size_t totalCount = g_codePageCount.load(std::memory_order_acquire);

    const CodePageMeta* list = g_codePageMeta;
    size_t count = totalCount;
    if (recordSeq != 0u) {
        const uint32_t epoch = BrawlDirtyMemory::trackedEpoch.load(std::memory_order_acquire);
        if (epoch != g_trackedCacheEpoch || totalCount != g_trackedCacheCount) {
            g_trackedCodeMeta.clear();
            for (size_t i = 0; i < totalCount; ++i) {
                const CodePageMeta m = g_codePageMeta[i];
                if (BrawlDirtyMemory::trackedPages[m.canonAddr >> 16].load(std::memory_order_relaxed) != 0) {
                    g_trackedCodeMeta.push_back(m);
                }
            }
            g_trackedCacheEpoch = epoch;
            g_trackedCacheCount = totalCount;
        }
        list = g_trackedCodeMeta.data();
        count = g_trackedCodeMeta.size();
    }

#if defined(__AVX2__)
    const __m256i zero = _mm256_setzero_si256();
#endif
    for (size_t i = 0; i < count; ++i) {
        const CodePageMeta meta = list[i];
        const uint32_t canonPage = meta.canonAddr;
        uint8_t* const pageMarks = marks + (canonPage >> 6);
        uint64_t dirtyMask = 0;
#if defined(__AVX2__)
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pageMarks));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pageMarks + 32));
        const __m256i any = _mm256_or_si256(v0, v1);
        if (_mm256_testz_si256(any, any)) continue;
        const uint32_t m0 = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v0, zero)));
        const uint32_t m1 = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v1, zero)));
        dirtyMask = uint64_t{m0} | (uint64_t{m1} << 32);
#else
        uint64_t anyOr = 0;
        uint64_t words[8];
        std::memcpy(words, pageMarks, 64u);
        for (int w = 0; w < 8; ++w) anyOr |= words[w];
        if (anyOr == 0u) continue;
        for (uint32_t idx = 0; idx < 64u; ++idx) {
            if (pageMarks[idx] != 0u) dirtyMask |= (1ull << idx);
        }
#endif
        CodePage& page = *g_codePageByIdx[meta.pageIdx].load(std::memory_order_relaxed);
        const bool tracked = (recordSeq != 0u) ||
                             (BrawlDirtyMemory::trackedPages[canonPage >> 16].load(std::memory_order_relaxed) != 0);
        uint64_t codeMask = dirtyMask & page.codeLineMask.load(std::memory_order_relaxed);
        const uint8_t* const guestPage = base + canonPage;
        while (codeMask != 0u) {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(codeMask));
            codeMask &= (codeMask - 1u);
            ++linesDirty;
            const uint32_t off = idx << 6;
#if defined(__AVX2__)
            const __m256i g0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(guestPage + off));
            const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(page.shadow + off));
            const __m256i g1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(guestPage + off + 32));
            const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(page.shadow + off + 32));
            const __m256i eq = _mm256_and_si256(_mm256_cmpeq_epi8(g0, s0), _mm256_cmpeq_epi8(g1, s1));
            const bool differs = (_mm256_movemask_epi8(eq) != -1);
            if (differs) {
                _mm256_store_si256(reinterpret_cast<__m256i*>(page.shadow + off), g0);
                _mm256_store_si256(reinterpret_cast<__m256i*>(page.shadow + off + 32), g1);
#else
            const bool differs = (std::memcmp(guestPage + off, page.shadow + off, 64u) != 0);
            if (differs) {
                std::memcpy(page.shadow + off, guestPage + off, 64u);
#endif
                const uint32_t lineAddr = page.guestAddr + off;
                RefreshPristineDolGuards(lineAddr, 64u);
                const uint64_t dropped = dragoon_check(g_engine, lineAddr, 64u);
                if (g_diag && dropped > 0u) {
                    static std::atomic<int> s_dropLogs{0};
                    if (s_dropLogs.fetch_add(1, std::memory_order_relaxed) < 25) {
                        RT_LOGF(RT_TAG_RUNTIME, "[dragoon] CheckDirtyCode dropped %llu region(s) at 0x%08X (recordSeq=%u)\n",
                                static_cast<unsigned long long>(dropped), lineAddr, recordSeq);
                    }
                }
                ++linesChanged;
                if (recordSeq != 0u && tracked) {
                    std::lock_guard<std::mutex> hlock(g_dirtyHistoryMutex);
                    g_dirtyCodeHistory.emplace_back(recordSeq, lineAddr);
                }
            }
        }
        if (!tracked) {
            if (BrawlDirtyMemory::planUntrackedMarkClearing) {
                const uint32_t pageMarkBase = canonPage >> 6;
                uint64_t m = dirtyMask;
                while (m != 0u) {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
                    m &= (m - 1u);
                    BrawlDirtyMemory::planUntrackedMarkClearing(pageMarkBase + idx);
                }
            }
#if defined(__AVX2__)
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(pageMarks), zero);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(pageMarks + 32), zero);
#else
            std::memset(pageMarks, 0, 64u);
#endif
        }
    }
    if (g_diag) {
        const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        g_diagCheckDirtyCalls.fetch_add(1, std::memory_order_relaxed);
        g_diagCheckDirtyLines.fetch_add(linesDirty, std::memory_order_relaxed);
        g_diagCheckDirtyChanged.fetch_add(linesChanged, std::memory_order_relaxed);
        g_diagCheckDirtyNs.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    }
}

void OnMarksRestored(uint32_t snapshotSeq) {
    if (!g_engine || !MemoryInline::g_leanBase) return;
    std::vector<uint32_t> toCheck;
    {
        std::lock_guard<std::mutex> lock(g_dirtyHistoryMutex);
        size_t first = g_dirtyCodeHistory.size();
        while (first > 0 && g_dirtyCodeHistory[first - 1].first > snapshotSeq) --first;
        for (size_t i = first; i < g_dirtyCodeHistory.size(); ++i) {
            toCheck.push_back(g_dirtyCodeHistory[i].second);
        }
        if (first < g_dirtyCodeHistory.size()) {
            const uint32_t now = BrawlDirtyMemory::consumeSeq.fetch_add(1, std::memory_order_acq_rel) + 1u;
            std::sort(toCheck.begin(), toCheck.end());
            toCheck.erase(std::unique(toCheck.begin(), toCheck.end()), toCheck.end());
            g_dirtyCodeHistory.resize(first);
            for (uint32_t addr : toCheck) {
                g_dirtyCodeHistory.emplace_back(now, addr);
            }
        }
    }
    if (toCheck.empty()) return;
    uint8_t* const base = MemoryInline::g_leanBase;
    for (uint32_t addr : toCheck) {
        const uint32_t canonPage = (addr & ~0xFFFu) & MemoryInline::kLeanMask;
        const uint32_t off = addr & 0xFC0u;
        {
            std::lock_guard<std::mutex> lock(g_codePagesMutex);
            const auto it = g_codePageByCanon.find(canonPage);
            if (it != g_codePageByCanon.end()) {
                std::memcpy(it->second->shadow + off, base + canonPage + off, 64u);
            }
        }
        dragoon_check(g_engine, addr, 64u);
    }
}

// Rollback main-loop recursion depth (mirrors ppc_interpreter.cpp's t_rollbackLoopDepth).
thread_local unsigned t_rollbackLoopDepth = 0;

// Sync scalar/CR/XER state between Dragoon's native layout and Emissary's CpuContext fields.
// Using dragoon_fpr_shadow[32] ensures an HLE that does not touch fpr[i] never disturbs ps0/ps1.
inline void SyncFromDragoon(CpuContext& ctx) {
    for (int i = 0; i < 32; ++i) {
        uint64_t bits = 0;
        std::memcpy(&bits, &ctx.dragoon_fpr[i][0], sizeof(bits));
        ctx.fpr[i].raw = bits;
        ctx.dragoon_fpr_shadow[i] = bits;
    }
    for (int i = 0; i < 8; ++i) {
        ctx.crv[i] = PpcCrvFromNibble(dragoon_ppc_field(ctx.dragoon_cr[i]));
    }
    if (ctx.dragoon_ca & 1u) {
        ctx.xer |= 0x20000000u;
    } else {
        ctx.xer &= ~0x20000000u;
    }
    ctx.pc = static_cast<uint32_t>(ctx.dragoon_pc);
}

inline void SyncToDragoon(CpuContext& ctx) {
    for (int i = 0; i < 32; ++i) {
        if (ctx.fpr[i].raw != ctx.dragoon_fpr_shadow[i]) {
            double d = 0.0;
            std::memcpy(&d, &ctx.fpr[i].raw, sizeof(d));
            ctx.dragoon_fpr[i][0] = d;
            ctx.dragoon_fpr_shadow[i] = ctx.fpr[i].raw;
        }
    }
    for (int i = 0; i < 8; ++i) {
        ctx.dragoon_cr[i] = dragoon_ppc_from_field(PpcCrvNibble(ctx.crv[i]));
    }
    ctx.dragoon_ca = (ctx.xer >> 29) & 1u;
}

inline void PrepareContext(CpuContext& ctx) {
    uint8_t* const memPtr = g_useGuarded ? g_guardedStart : MemoryInline::g_leanBase;
    if (!ctx.dragoon_table) {
        ctx.dragoon_table = dragoon_table(g_engine);
        ctx.dragoon_memory = memPtr;
        ctx.dragoon_next = DRAGOON_NO_NEXT;
        ctx.dragoon_reserve = DRAGOON_PPC_NONE;
        ctx.dragoon_reserved = 0;
        ctx.dragoon_irq_pending = 0;
        ctx.dragoon_cycles = 0;
        ctx.dragoon_deadline = 0;
        ctx.dragoon_stop = 0;
        ctx.dragoon_calls = 0;
        ctx.dragoon_pipe_cur = t_wgpBuf;
        ctx.dragoon_pipe_end = t_wgpBuf + kWgpBytes - 8u;
        if ((ctx.msr & 0x8000u) == 0u) {
            ctx.msr |= 0x8000u;  // EE enabled at thread startup (matches g_interrupts_enabled)
        }
        for (int i = 0; i < 32; ++i) {
            ctx.dragoon_fpr[i][0] = ctx.fpr[i].d;
            ctx.dragoon_fpr[i][1] = 0.0;
            ctx.dragoon_fpr_shadow[i] = ctx.fpr[i].raw;
        }
        for (int i = 0; i < 8; ++i) {
            ctx.dragoon_cr[i] = dragoon_ppc_from_field(PpcCrvNibble(ctx.crv[i]));
        }
        ctx.dragoon_ca = (ctx.xer >> 29) & 1u;
    } else {
        ctx.dragoon_memory = memPtr;
        ctx.dragoon_pipe_cur = t_wgpBuf;
        ctx.dragoon_pipe_end = t_wgpBuf + kWgpBytes - 8u;
        SyncToDragoon(ctx);
    }
}

// Estimates for fres / frsqrte using Emissary's exact Dolphin-matching tables.
uint64_t DragoonFres(void*, const void*, uint64_t bits, uint64_t, uint64_t, uint64_t) {
    const double res = PpcApproximateReciprocalInline(PpcBitCastToDoubleInline(bits));
    return PpcBitCastToU64Inline(res);
}

uint64_t DragoonFrsqrte(void*, const void*, uint64_t bits, uint64_t, uint64_t, uint64_t) {
    const double res = PpcApproximateReciprocalSquareRootInline(PpcBitCastToDoubleInline(bits));
    return PpcBitCastToU64Inline(res);
}

inline uint16_t BSwap16(uint16_t v) { return __builtin_bswap16(v); }
inline uint32_t BSwap32(uint32_t v) { return __builtin_bswap32(v); }
inline uint64_t BSwap64(uint64_t v) { return __builtin_bswap64(v); }

// Fetch a big-endian 32-bit PowerPC instruction from guest RAM (thread-safe).
bool DragoonFetch(void*, uint64_t pc64, uint32_t* word) {
    if ((pc64 & 3u) != 0u || pc64 >= 0x100000000ull) {
        return false;
    }
    const uint32_t pc = static_cast<uint32_t>(pc64);
    const GuestMemoryMap::Location loc = GuestMemoryMap::Decode(pc);
    if (!loc.bank || loc.offset + 4u > loc.bank->size) {
        return false;
    }
    // Only fetch from virtual cached/uncached/locked-cache views (>= 0x80000000).
    if (pc < 0x80000000u) {
        return false;
    }
    uint8_t* const base = MemoryInline::g_leanBase;
    if (!base) {
        return false;
    }
    uint32_t raw = 0;
    std::memcpy(&raw, base + (pc & MemoryInline::kLeanMask), sizeof(raw));
    *word = BSwap32(raw);
    NoteCodePage(pc);
    return true;
}

inline bool TryMapSlowRam(uint32_t ea, uint32_t bytes, uint8_t*& outPtr, bool& outIsRam) {
    // Fast path for Locked Cache (0xE0000000..0xE003FFFF), the overwhelmingly hottest slow-path target (NW4R G3D).
    if (__builtin_expect((ea - 0xE0000000u) <= (0x00040000u - bytes), 1)) {
        outPtr = MemoryInline::g_leanBase + (ea & MemoryInline::kLeanMask);
        outIsRam = false;
        if (g_diag) g_diagSlowLc.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (ea < 0x80000000u) {
        if (g_diag) g_diagSlowUnmapped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Uncached MEM1 (0xC0000000..0xC7FFFFFF) and uncached MEM2 (0xD0000000..0xD4FFFFFF).
    if (((ea - 0xC0000000u) < 0x08000000u) || ((ea - 0xD0000000u) < 0x05000000u)) {
        outPtr = MemoryInline::g_leanBase + (ea & MemoryInline::kLeanMask);
        outIsRam = true;
        if (g_diag) g_diagSlowUncached.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (g_diag) {
        if (MemoryInline::IsMmioAddress(ea)) g_diagSlowMmio.fetch_add(1, std::memory_order_relaxed);
        else g_diagSlowUnmapped.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
}

// Inline slow-path load: handles uncached MEM1/MEM2 (0xC0/0xD0), Locked Cache (0xE0),
// MMIO (0xCC/0xCD), and unmapped addresses (< 0x80000000 -> 0, matching Dolphin).
dragoon_loaded DragoonSlowLoad(void*, void* state, uint64_t address, uint32_t bytes, bool big) {
    auto& ctx = *static_cast<CpuContext*>(state);
    const uint32_t ea = static_cast<uint32_t>(address);
    if (g_diag) {
        g_diagSlowLoads.fetch_add(1, std::memory_order_relaxed);
    }

    if (ea < 0x80000000u) {
        return {0, false};
    }

    uint8_t* ptr = nullptr;
    bool isRam = false;
    if (TryMapSlowRam(ea, bytes, ptr, isRam)) {
        uint64_t v = 0;
        if (bytes == 1u) {
            v = *ptr;
        } else if (bytes == 2u) {
            uint16_t raw = 0;
            std::memcpy(&raw, ptr, 2);
            v = big ? BSwap16(raw) : raw;
        } else if (bytes == 4u) {
            uint32_t raw = 0;
            std::memcpy(&raw, ptr, 4);
            v = big ? BSwap32(raw) : raw;
        } else if (bytes == 8u) {
            uint64_t raw = 0;
            std::memcpy(&raw, ptr, 8);
            v = big ? BSwap64(raw) : raw;
        }
        return {v, false};
    }

    FlushWgp(ctx);
    if (MemoryInline::IsMmioAddress(ea)) {
        uint64_t v = 0;
        if (bytes == 1u) v = MemoryInline::Read8Slow(ea);
        else if (bytes == 2u) v = MemoryInline::Read16Slow(ea);
        else if (bytes == 4u) v = MemoryInline::Read32Slow(ea);
        else if (bytes == 8u) v = MemoryInline::Read64Slow(ea);
        if (!big) {
            if (bytes == 2u) v = BSwap16(static_cast<uint16_t>(v));
            else if (bytes == 4u) v = BSwap32(static_cast<uint32_t>(v));
            else if (bytes == 8u) v = BSwap64(v);
        }
        return {v, false};
    }

    // Any other unmapped address reads 0 (Dolphin behavior).
    return {0, false};
}

// Inline slow-path store: handles GX FIFO, MMIO, uncached RAM, Locked Cache, and unmapped drops.
bool DragoonSlowStore(void*, void* state, uint64_t address, uint64_t value, uint32_t bytes, bool big) {
    auto& ctx = *static_cast<CpuContext*>(state);
    const uint32_t ea = static_cast<uint32_t>(address);
    if (g_diag) {
        g_diagSlowStores.fetch_add(1, std::memory_order_relaxed);
    }

    if (ea < 0x80000000u) {
        return false;
    }

    uint8_t* ptr = nullptr;
    bool isRam = false;
    if (TryMapSlowRam(ea, bytes, ptr, isRam)) {
        if (bytes == 1u) {
            *ptr = static_cast<uint8_t>(value);
        } else if (bytes == 2u) {
            const uint16_t raw = big ? BSwap16(static_cast<uint16_t>(value)) : static_cast<uint16_t>(value);
            std::memcpy(ptr, &raw, 2);
        } else if (bytes == 4u) {
            const uint32_t raw = big ? BSwap32(static_cast<uint32_t>(value)) : static_cast<uint32_t>(value);
            std::memcpy(ptr, &raw, 4);
        } else if (bytes == 8u) {
            const uint64_t raw = big ? BSwap64(value) : value;
            std::memcpy(ptr, &raw, 8);
        }
        if (isRam) {
            BrawlDirtyMemory::Mark(ea, bytes);
        }
        return false;
    }

    FlushWgp(ctx);
    if (!big) {
        if (bytes == 2u) value = BSwap16(static_cast<uint16_t>(value));
        else if (bytes == 4u) value = BSwap32(static_cast<uint32_t>(value));
        else if (bytes == 8u) value = BSwap64(value);
    }
    if (MemoryInline::IsGpuFifoAddress(ea)) {
        if (g_diag) {
            g_diagFifoStores.fetch_add(1, std::memory_order_relaxed);
        }
        if (bytes == 1u) GX_HLE_FIFO_Write8(static_cast<uint8_t>(value));
        else if (bytes == 2u) GX_HLE_FIFO_Write16(static_cast<uint16_t>(value));
        else if (bytes == 4u) GX_HLE_FIFO_Write32(static_cast<uint32_t>(value));
        else if (bytes == 8u) {
            GX_HLE_FIFO_Write32(static_cast<uint32_t>(value >> 32));
            GX_HLE_FIFO_Write32(static_cast<uint32_t>(value));
        }
        return false;
    }
    if (MemoryInline::IsMmioAddress(ea)) {
        if (bytes == 1u) MemoryInline::Write8Slow(ea, static_cast<uint8_t>(value));
        else if (bytes == 2u) MemoryInline::Write16Slow(ea, static_cast<uint16_t>(value));
        else if (bytes == 4u) MemoryInline::Write32Slow(ea, static_cast<uint32_t>(value));
        else if (bytes == 8u) MemoryInline::Write64Slow(ea, value);
    }
    return false;
}

// Stateless fast slow-path store: called directly from compiled code without flushing guest registers.
uint64_t DragoonFastStore(void*, uint64_t address, uint64_t value, uint32_t acc) {
    const uint32_t ea = static_cast<uint32_t>(address);
    const uint32_t bytes = acc & 0xFFu;
    const bool big = (acc & 0x100u) != 0u;
    if (g_diag) {
        g_diagSlowStores.fetch_add(1, std::memory_order_relaxed);
    }
    if (MemoryInline::IsGpuFifoAddress(ea) && big) {
        if (g_diag) {
            g_diagFifoStores.fetch_add(1, std::memory_order_relaxed);
        }
        if (CpuContext* ctx = TryGetCpuContext()) {
            FlushWgp(*ctx);
        }
        if (bytes == 1u) GX_HLE_FIFO_Write8(static_cast<uint8_t>(value));
        else if (bytes == 2u) GX_HLE_FIFO_Write16(static_cast<uint16_t>(value));
        else if (bytes == 4u) GX_HLE_FIFO_Write32(static_cast<uint32_t>(value));
        else if (bytes == 8u) {
            GX_HLE_FIFO_Write32(static_cast<uint32_t>(value >> 32));
            GX_HLE_FIFO_Write32(static_cast<uint32_t>(value));
        }
        return 0;
    }
    if (ea < 0x80000000u) {
        return 0;
    }
    uint8_t* ptr = nullptr;
    bool isRam = false;
    if (TryMapSlowRam(ea, bytes, ptr, isRam)) {
        if (bytes == 1u) {
            *ptr = static_cast<uint8_t>(value);
        } else if (bytes == 2u) {
            const uint16_t raw = big ? BSwap16(static_cast<uint16_t>(value)) : static_cast<uint16_t>(value);
            std::memcpy(ptr, &raw, 2);
        } else if (bytes == 4u) {
            const uint32_t raw = big ? BSwap32(static_cast<uint32_t>(value)) : static_cast<uint32_t>(value);
            std::memcpy(ptr, &raw, 4);
        } else if (bytes == 8u) {
            const uint64_t raw = big ? BSwap64(value) : value;
            std::memcpy(ptr, &raw, 8);
        }
        if (isRam) {
            BrawlDirtyMemory::Mark(ea, bytes);
        }
        return 0;
    }
    if (CpuContext* ctx = TryGetCpuContext()) {
        FlushWgp(*ctx);
    }
    if (!big) {
        if (bytes == 2u) value = BSwap16(static_cast<uint16_t>(value));
        else if (bytes == 4u) value = BSwap32(static_cast<uint32_t>(value));
        else if (bytes == 8u) value = BSwap64(value);
    }
    if (MemoryInline::IsGpuFifoAddress(ea)) {
        if (bytes == 1u) GX_HLE_FIFO_Write8(static_cast<uint8_t>(value));
        else if (bytes == 2u) GX_HLE_FIFO_Write16(static_cast<uint16_t>(value));
        else if (bytes == 4u) GX_HLE_FIFO_Write32(static_cast<uint32_t>(value));
        else if (bytes == 8u) {
            GX_HLE_FIFO_Write32(static_cast<uint32_t>(value >> 32));
            GX_HLE_FIFO_Write32(static_cast<uint32_t>(value));
        }
        return 0;
    }
    if (MemoryInline::IsMmioAddress(ea)) {
        if (bytes == 1u) MemoryInline::Write8Slow(ea, static_cast<uint8_t>(value));
        else if (bytes == 2u) MemoryInline::Write16Slow(ea, static_cast<uint16_t>(value));
        else if (bytes == 4u) MemoryInline::Write32Slow(ea, static_cast<uint32_t>(value));
        else if (bytes == 8u) MemoryInline::Write64Slow(ea, value);
    }
    return 0;
}

// ============================================================================
// Single-instruction fallback for DRAGOON_INTERPRET
// ============================================================================

inline uint32_t DecodeSpr(uint32_t w) {
    const uint32_t lo = (w >> 16) & 31u;
    const uint32_t hi = (w >> 11) & 31u;
    return (hi << 5) | lo;
}

inline void SetCr0FromI32(CpuContext& ctx, int32_t res) {
    const uint32_t so = (ctx.xer >> 31) & 1u;
    uint32_t nib = so;
    if (res < 0) nib |= 8u;
    else if (res > 0) nib |= 4u;
    else nib |= 2u;
    ctx.crv[0] = PpcCrvFromNibble(nib);
}

inline void SetXerOv(CpuContext& ctx, bool ov) {
    if (ov) {
        ctx.xer |= 0xC0000000u;  // OV | SO
    } else {
        ctx.xer &= ~0x40000000u; // clear OV, keep SO
    }
}

// Quantized load/store fallback if a GQR changes >= 4 times at one instruction.
inline double Dequantize(uint32_t raw, uint32_t type, uint32_t scale) {
    const int s = (scale & 32u) ? (static_cast<int>(scale) - 64) : static_cast<int>(scale);
    const float mult = std::ldexp(1.0f, -s);
    switch (type) {
    case 0: {
        float f = 0.0f;
        std::memcpy(&f, &raw, sizeof(f));
        return static_cast<double>(f);
    }
    case 4: return static_cast<double>(static_cast<uint8_t>(raw)) * mult;
    case 5: return static_cast<double>(static_cast<uint16_t>(raw)) * mult;
    case 6: return static_cast<double>(static_cast<int8_t>(raw)) * mult;
    case 7: return static_cast<double>(static_cast<int16_t>(raw)) * mult;
    default: return 0.0;
    }
}

inline uint32_t Quantize(double val, uint32_t type, uint32_t scale) {
    const int s = (scale & 32u) ? (static_cast<int>(scale) - 64) : static_cast<int>(scale);
    const float mult = std::ldexp(1.0f, s);
    switch (type) {
    case 0: {
        const float f = static_cast<float>(val);
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        return bits;
    }
    case 4: {
        const float s = static_cast<float>(val) * mult;
        const float c = std::clamp(s, 0.0f, 255.0f);
        return static_cast<uint32_t>(static_cast<uint8_t>(c));
    }
    case 5: {
        const float s = static_cast<float>(val) * mult;
        const float c = std::clamp(s, 0.0f, 65535.0f);
        return static_cast<uint32_t>(static_cast<uint16_t>(c));
    }
    case 6: {
        const float s = static_cast<float>(val) * mult;
        const float c = std::clamp(s, -128.0f, 127.0f);
        return static_cast<uint32_t>(static_cast<uint8_t>(static_cast<int8_t>(c)));
    }
    case 7: {
        const float s = static_cast<float>(val) * mult;
        const float c = std::clamp(s, -32768.0f, 32767.0f);
        return static_cast<uint32_t>(static_cast<uint16_t>(static_cast<int16_t>(c)));
    }
    default: return 0u;
    }
}

inline uint32_t GqrElemBytes(uint32_t type) {
    switch (type) {
    case 0: return 4u;
    case 4: case 6: return 1u;
    case 5: case 7: return 2u;
    default: return 4u;
    }
}

inline uint32_t ReadGuestScalar(uint32_t ea, uint32_t bytes) {
    if (bytes == 1u) return MemoryInline::FlatRead8(ea);
    if (bytes == 2u) return MemoryInline::FlatRead16(ea);
    return MemoryInline::FlatRead32(ea);
}

inline void WriteGuestScalar(uint32_t ea, uint32_t val, uint32_t bytes) {
    if (bytes == 1u) MemoryInline::FlatStore<uint8_t>(ea, static_cast<uint8_t>(val));
    else if (bytes == 2u) MemoryInline::FlatStore<uint16_t>(ea, static_cast<uint16_t>(val));
    else MemoryInline::FlatStore<uint32_t>(ea, val);
}

// Fast path for the overwhelmingly hottest DRAGOON_INTERPRET instructions (mfspr, mtspr, mftb, dcbz_l),
// avoiding the full 32-FPR + 8-CR SyncFromDragoon / SyncToDragoon round-trip.
inline bool TryStepOneFast(CpuContext& ctx, uint32_t& pc) {
    if ((pc & 3u) != 0u || pc < 0x80000000u || !MemoryInline::g_leanBase) return false;
    uint32_t raw = 0;
    std::memcpy(&raw, MemoryInline::g_leanBase + (pc & MemoryInline::kLeanMask), sizeof(raw));
    const uint32_t w = BSwap32(raw);
    const uint32_t op = w >> 26;
    if (op == 31u) {
        const uint32_t xo = (w >> 1) & 1023u;
        const uint32_t rd = (w >> 21) & 31u;
        if (xo == 339u) {  // mfspr
            const uint32_t spr = DecodeSpr(w);
            if (g_diag) {
                const uint32_t key = (31u << 22) | (339u << 12) | spr;
                std::lock_guard<std::mutex> lock(g_diagInterpMutex);
                if (++g_diagInterpOps[key] == 1u) g_diagInterpSamplePc[key] = pc;
            }
            if (spr == 1u) {
                ctx.xer = (ctx.xer & ~0x20000000u) | ((ctx.dragoon_ca & 1u) << 29);
                ctx.gpr[rd] = ctx.xer;
            } else {
                ctx.gpr[rd] = PPC_ReadSpr(spr);
            }
            pc += 4u;
            return true;
        }
        if (xo == 467u) {  // mtspr
            const uint32_t spr = DecodeSpr(w);
            if (g_diag) {
                const uint32_t key = (31u << 22) | (467u << 12) | spr;
                std::lock_guard<std::mutex> lock(g_diagInterpMutex);
                if (++g_diagInterpOps[key] == 1u) g_diagInterpSamplePc[key] = pc;
            }
            if (spr == 1u) {
                ctx.xer = ctx.gpr[rd];
                ctx.dragoon_ca = (ctx.xer >> 29) & 1u;
            } else {
                PPC_WriteSpr(spr, ctx.gpr[rd]);
            }
            pc += 4u;
            return true;
        }
        if (xo == 371u) {  // mftb / mftbu
            const uint32_t tbr = DecodeSpr(w);
            if (g_diag) {
                const uint32_t key = (31u << 22) | (371u << 12) | tbr;
                std::lock_guard<std::mutex> lock(g_diagInterpMutex);
                if (++g_diagInterpOps[key] == 1u) g_diagInterpSamplePc[key] = pc;
            }
            if (tbr == 268u) ctx.gpr[rd] = PPC_Mftb();
            else if (tbr == 269u) ctx.gpr[rd] = PPC_Mftbu();
            else ctx.gpr[rd] = 0u;
            pc += 4u;
            return true;
        }
    }
    return false;
}

void StepOne(CpuContext& ctx, uint32_t& pc) {
    uint32_t w = 0;
    if (!DragoonFetch(nullptr, pc, &w)) {
        RT_LOG(RT_TAG_RUNTIME) << "[dragoon] FATAL: cannot fetch instruction at 0x" << std::hex << pc << std::dec
                               << std::endl;
        SystemBridge::DumpCpuState(&ctx);
        std::abort();
    }

    const uint32_t op = w >> 26;
    const uint32_t rd = (w >> 21) & 31u;
    const uint32_t ra = (w >> 16) & 31u;
    const uint32_t rb = (w >> 11) & 31u;
    const uint32_t xo = (w >> 1) & 1023u;
    const bool rc = (w & 1u) != 0u;
    if (g_diag) {
        const uint32_t key = (op << 16) | (op == 31 || op == 63 || op == 19 || op == 4 ? xo : 0u);
        std::lock_guard<std::mutex> lock(g_diagInterpMutex);
        if (++g_diagInterpOps[key] == 1u) g_diagInterpSamplePc[key] = pc;
    }

    // Default next PC.
    uint32_t nextPc = pc + 4u;

    switch (op) {
    case 3: {  // twi
        const int32_t a = static_cast<int32_t>(ctx.gpr[ra]);
        const int32_t imm = static_cast<int16_t>(w & 0xFFFFu);
        const uint32_t ua = ctx.gpr[ra];
        const uint32_t uimm = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu)));
        const bool trap = ((rd & 16u) && a < imm) || ((rd & 8u) && a > imm) || ((rd & 4u) && a == imm) ||
                          ((rd & 2u) && ua < uimm) || ((rd & 1u) && ua > uimm);
        if (trap) {
            RT_LOGF(RT_TAG_RUNTIME, "[dragoon] guest trap (twi) at 0x%08X (w=0x%08X)\n", pc, w);
            SystemBridge::DumpCpuState(&ctx);
            std::abort();
        }
        pc = nextPc;
        return;
    }

    case 4: {  // Paired-single / dcbz_l / indexed psq_l/st
        const uint32_t xo6 = (w >> 1) & 63u;
        if (xo == 1014u) {  // dcbz_l
            const uint32_t ea = ((ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb]) & ~31u;
            uint8_t* ptr = nullptr;
            bool isRam = false;
            if (TryMapSlowRam(ea, 32u, ptr, isRam)) {
                std::memset(ptr, 0, 32u);
                if (isRam) BrawlDirtyMemory::Mark(ea, 32u);
            } else if (Memory::Contains(ea, 32u)) {
                std::memset(Memory::GetPointer(ea, 32u), 0, 32u);
                BrawlDirtyMemory::Mark(ea, 32u);
            }
            pc = nextPc;
            return;
        }
        if (xo6 == 6u || xo6 == 38u || xo6 == 7u || xo6 == 39u) {  // psq_lx / psq_lux / psq_stx / psq_stux
            const bool isStore = (xo6 == 7u || xo6 == 39u);
            const bool isUpdate = (xo6 == 38u || xo6 == 39u);
            const bool W = ((w >> 10) & 1u) != 0u;
            const uint32_t I = (w >> 7) & 7u;
            const uint32_t gqr = ctx.gqr[I];
            const uint32_t ea = (ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb];
            if (!isStore) {
                const uint32_t ldType = (gqr >> 16) & 7u;
                const uint32_t ldScale = (gqr >> 24) & 63u;
                const uint32_t elem = GqrElemBytes(ldType);
                ctx.dragoon_fpr[rd][0] = Dequantize(ReadGuestScalar(ea, elem), ldType, ldScale);
                ctx.dragoon_fpr[rd][1] = W ? 1.0 : Dequantize(ReadGuestScalar(ea + elem, elem), ldType, ldScale);
                ctx.fpr[rd].d = ctx.dragoon_fpr[rd][0];
                ctx.dragoon_fpr_shadow[rd] = ctx.fpr[rd].raw;
            } else {
                const uint32_t stType = gqr & 7u;
                const uint32_t stScale = (gqr >> 8) & 63u;
                const uint32_t elem = GqrElemBytes(stType);
                WriteGuestScalar(ea, Quantize(ctx.dragoon_fpr[rd][0], stType, stScale), elem);
                if (!W) {
                    WriteGuestScalar(ea + elem, Quantize(ctx.dragoon_fpr[rd][1], stType, stScale), elem);
                }
            }
            if (isUpdate && ra != 0u) ctx.gpr[ra] = ea;
            pc = nextPc;
            return;
        }
        break;
    }

    case 17: {  // sc
        RT_LOGF(RT_TAG_RUNTIME, "[dragoon] ignoring guest sc at 0x%08X\n", pc);
        pc = nextPc;
        return;
    }

    case 19: {  // isync / rfi
        if (xo == 150u) {  // isync
            pc = nextPc;
            return;
        }
        if (xo == 50u) {  // rfi
            ctx.msr = (ctx.msr & ~0x87C0FF73u) | (ctx.srr1 & 0x87C0FF73u);
            pc = ctx.srr0 & ~3u;
            return;
        }
        break;
    }

    case 31: {
        // Check overflow-capable arithmetic (bit 10 set -> xo9 = xo & 511, oe = (xo & 512) != 0).
        const bool oe = (xo & 512u) != 0u;
        const uint32_t xo9 = xo & 511u;
        if (oe) {
            switch (xo9) {
            case 266u: {  // addo[.]
                const int64_t a = static_cast<int32_t>(ctx.gpr[ra]);
                const int64_t b = static_cast<int32_t>(ctx.gpr[rb]);
                const int64_t s = a + b;
                const int32_t r = static_cast<int32_t>(s);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                SetXerOv(ctx, s != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 40u: {  // subfo[.]
                const int64_t a = static_cast<int32_t>(ctx.gpr[ra]);
                const int64_t b = static_cast<int32_t>(ctx.gpr[rb]);
                const int64_t d = b - a;
                const int32_t r = static_cast<int32_t>(d);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                SetXerOv(ctx, d != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 104u: {  // nego[.]
                const int64_t a = static_cast<int32_t>(ctx.gpr[ra]);
                const int64_t d = -a;
                const int32_t r = static_cast<int32_t>(d);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                SetXerOv(ctx, d != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 235u: {  // mullwo[.]
                const int64_t p = int64_t{static_cast<int32_t>(ctx.gpr[ra])} * int64_t{static_cast<int32_t>(ctx.gpr[rb])};
                const int32_t r = static_cast<int32_t>(p);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                SetXerOv(ctx, p != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 491u: {  // divwo[.]
                const int32_t a = static_cast<int32_t>(ctx.gpr[ra]);
                const int32_t b = static_cast<int32_t>(ctx.gpr[rb]);
                const bool ov = (b == 0) || (a == INT32_MIN && b == -1);
                const int32_t r = ov ? 0 : (a / b);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                SetXerOv(ctx, ov);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 459u: {  // divwuo[.]
                const uint32_t a = ctx.gpr[ra];
                const uint32_t b = ctx.gpr[rb];
                const bool ov = (b == 0u);
                const uint32_t r = ov ? 0u : (a / b);
                ctx.gpr[rd] = r;
                SetXerOv(ctx, ov);
                if (rc) SetCr0FromI32(ctx, static_cast<int32_t>(r));
                pc = nextPc;
                return;
            }
            case 10u: {  // addco[.]
                const uint64_t ua = ctx.gpr[ra], ub = ctx.gpr[rb];
                const uint64_t us = ua + ub;
                const int64_t ss = int64_t{static_cast<int32_t>(ctx.gpr[ra])} + int64_t{static_cast<int32_t>(ctx.gpr[rb])};
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 8u: {  // subfco[.]
                const uint64_t ua = ~ctx.gpr[ra], ub = ctx.gpr[rb];
                const uint64_t us = ua + ub + 1ull;
                const int64_t ss = int64_t{static_cast<int32_t>(ctx.gpr[rb])} - int64_t{static_cast<int32_t>(ctx.gpr[ra])};
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 138u: {  // addeo[.]
                const uint32_t ca = (ctx.xer >> 29) & 1u;
                const uint64_t us = uint64_t{ctx.gpr[ra]} + uint64_t{ctx.gpr[rb]} + ca;
                const int64_t ss = int64_t{static_cast<int32_t>(ctx.gpr[ra])} + int64_t{static_cast<int32_t>(ctx.gpr[rb])} + int64_t{ca};
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 136u: {  // subfeo[.]
                const uint32_t ca = (ctx.xer >> 29) & 1u;
                const uint64_t us = uint64_t{~ctx.gpr[ra]} + uint64_t{ctx.gpr[rb]} + ca;
                const int64_t ss = int64_t{static_cast<int32_t>(ctx.gpr[rb])} - int64_t{static_cast<int32_t>(ctx.gpr[ra])} - (1 - int64_t{ca});
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 202u: {  // addzeo[.]
                const uint32_t ca = (ctx.xer >> 29) & 1u;
                const uint64_t us = uint64_t{ctx.gpr[ra]} + ca;
                const int64_t ss = int64_t{static_cast<int32_t>(ctx.gpr[ra])} + int64_t{ca};
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 200u: {  // subfzeo[.]
                const uint32_t ca = (ctx.xer >> 29) & 1u;
                const uint64_t us = uint64_t{~ctx.gpr[ra]} + ca;
                const int64_t ss = -int64_t{static_cast<int32_t>(ctx.gpr[ra])} - (1 - int64_t{ca});
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 234u: {  // addmeo[.]
                const uint32_t ca = (ctx.xer >> 29) & 1u;
                const uint64_t us = uint64_t{ctx.gpr[ra]} + 0xFFFFFFFFull + ca;
                const int64_t ss = int64_t{static_cast<int32_t>(ctx.gpr[ra])} - 1 + int64_t{ca};
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            case 232u: {  // subfmeo[.]
                const uint32_t ca = (ctx.xer >> 29) & 1u;
                const uint64_t us = uint64_t{~ctx.gpr[ra]} + 0xFFFFFFFFull + ca;
                const int64_t ss = -1 - int64_t{static_cast<int32_t>(ctx.gpr[ra])} - (1 - int64_t{ca});
                const int32_t r = static_cast<int32_t>(us);
                ctx.gpr[rd] = static_cast<uint32_t>(r);
                if (us >> 32) ctx.xer |= 0x20000000u; else ctx.xer &= ~0x20000000u;
                SetXerOv(ctx, ss != r);
                if (rc) SetCr0FromI32(ctx, r);
                pc = nextPc;
                return;
            }
            default:
                break;
            }
        }

        switch (xo) {
        case 4u: {  // tw
            const int32_t a = static_cast<int32_t>(ctx.gpr[ra]);
            const int32_t b = static_cast<int32_t>(ctx.gpr[rb]);
            const uint32_t ua = ctx.gpr[ra], ub = ctx.gpr[rb];
            const bool trap = ((rd & 16u) && a < b) || ((rd & 8u) && a > b) || ((rd & 4u) && a == b) ||
                              ((rd & 2u) && ua < ub) || ((rd & 1u) && ua > ub);
            if (trap) {
                RT_LOGF(RT_TAG_RUNTIME, "[dragoon] guest trap (tw) at 0x%08X (w=0x%08X)\n", pc, w);
                SystemBridge::DumpCpuState(&ctx);
                std::abort();
            }
            pc = nextPc;
            return;
        }
        case 83u:  // mfmsr
            ctx.gpr[rd] = ctx.msr;
            pc = nextPc;
            return;
        case 146u:  // mtmsr
            ctx.msr = ctx.gpr[rd];
            pc = nextPc;
            return;
        case 150u: {  // stwcx. (reservation mismatch path from Dragoon)
            const uint32_t ea = (ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb];
            const bool match = (ctx.dragoon_reserve == ea);
            uint32_t nib = (ctx.xer >> 31) & 1u;
            if (match) {
                MemoryInline::FlatStore<uint32_t>(ea, ctx.gpr[rd]);
                nib |= 2u;  // EQ = 1 (store succeeded)
            }
            ctx.dragoon_reserve = DRAGOON_PPC_NONE;
            ctx.crv[0] = PpcCrvFromNibble(nib);
            pc = nextPc;
            return;
        }
        case 371u: {  // mftb / mftbu
            const uint32_t tbr = DecodeSpr(w);
            if (tbr == 268u) ctx.gpr[rd] = PPC_Mftb();
            else if (tbr == 269u) ctx.gpr[rd] = PPC_Mftbu();
            else ctx.gpr[rd] = 0u;
            pc = nextPc;
            return;
        }
        case 339u: {  // mfspr
            ctx.gpr[rd] = PPC_ReadSpr(DecodeSpr(w));
            pc = nextPc;
            return;
        }
        case 467u: {  // mtspr
            PPC_WriteSpr(DecodeSpr(w), ctx.gpr[rd]);
            pc = nextPc;
            return;
        }
        case 512u: {  // mcrxr
            const uint32_t bf = rd >> 2;
            ctx.crv[bf] = PpcCrvFromNibble((ctx.xer >> 28) & 0xFu);
            ctx.xer &= 0x0FFFFFFFu;
            pc = nextPc;
            return;
        }
        case 533u: {  // lswx
            const uint32_t ea = (ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb];
            const uint32_t nb = ctx.xer & 0x7Fu;
            uint32_t r = rd;
            uint32_t shift = 24u;
            for (uint32_t i = 0; i < nb; ++i) {
                if (shift == 24u) ctx.gpr[r] = 0u;
                ctx.gpr[r] |= uint32_t{MemoryInline::FlatRead8(ea + i)} << shift;
                if (shift == 0u) { shift = 24u; r = (r + 1u) & 31u; }
                else { shift -= 8u; }
            }
            pc = nextPc;
            return;
        }
        case 661u: {  // stswx
            const uint32_t ea = (ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb];
            const uint32_t nb = ctx.xer & 0x7Fu;
            uint32_t r = rd;
            uint32_t shift = 24u;
            for (uint32_t i = 0; i < nb; ++i) {
                MemoryInline::FlatStore<uint8_t>(ea + i, static_cast<uint8_t>((ctx.gpr[r] >> shift) & 0xFFu));
                if (shift == 0u) { shift = 24u; r = (r + 1u) & 31u; }
                else { shift -= 8u; }
            }
            pc = nextPc;
            return;
        }
        case 982u: {  // icbi
            const uint32_t ea = ((ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb]) & ~31u;
            if (g_engine) dragoon_check(g_engine, ea, 32u);
            pc = nextPc;
            return;
        }
        case 1014u: {  // dcbz
            const uint32_t ea = ((ra ? ctx.gpr[ra] : 0u) + ctx.gpr[rb]) & ~31u;
            if (Memory::Contains(ea, 32u)) {
                std::memset(Memory::GetPointer(ea, 32u), 0, 32u);
                BrawlDirtyMemory::Mark(ea, 32u);
            }
            pc = nextPc;
            return;
        }
        case 54u:   // dcbst
        case 86u:   // dcbf
        case 246u:  // dcbtst
        case 278u:  // dcbt
        case 306u:  // tlbie
        case 470u:  // dcbi
        case 566u:  // tlbsync
        case 598u:  // sync
        case 854u:  // eieio
        case 210u:  // mtsr
        case 242u:  // mtsrin
            pc = nextPc;
            return;
        case 595u:  // mfsr
        case 659u:  // mfsrin
            ctx.gpr[rd] = 0u;
            pc = nextPc;
            return;
        default:
            break;
        }
        break;
    }

    case 56:  // psq_l
    case 57:  // psq_lu
    case 60:  // psq_st
    case 61: {  // psq_stu
        const bool isStore = (op == 60u || op == 61u);
        const bool isUpdate = (op == 57u || op == 61u);
        const bool W = ((w >> 15) & 1u) != 0u;
        const uint32_t I = (w >> 12) & 7u;
        int32_t d = static_cast<int32_t>(w & 0xFFFu);
        if (d & 0x800) d |= ~0xFFF;
        const uint32_t ea = (ra ? ctx.gpr[ra] : 0u) + static_cast<uint32_t>(d);
        const uint32_t gqr = ctx.gqr[I];
        if (!isStore) {
            const uint32_t ldType = (gqr >> 16) & 7u;
            const uint32_t ldScale = (gqr >> 24) & 63u;
            const uint32_t elem = GqrElemBytes(ldType);
            ctx.dragoon_fpr[rd][0] = Dequantize(ReadGuestScalar(ea, elem), ldType, ldScale);
            ctx.dragoon_fpr[rd][1] = W ? 1.0 : Dequantize(ReadGuestScalar(ea + elem, elem), ldType, ldScale);
            ctx.fpr[rd].d = ctx.dragoon_fpr[rd][0];
            ctx.dragoon_fpr_shadow[rd] = ctx.fpr[rd].raw;
        } else {
            const uint32_t stType = gqr & 7u;
            const uint32_t stScale = (gqr >> 8) & 63u;
            const uint32_t elem = GqrElemBytes(stType);
            WriteGuestScalar(ea, Quantize(ctx.dragoon_fpr[rd][0], stType, stScale), elem);
            if (!W) {
                WriteGuestScalar(ea + elem, Quantize(ctx.dragoon_fpr[rd][1], stType, stScale), elem);
            }
        }
        if (isUpdate && ra != 0u) ctx.gpr[ra] = ea;
        pc = nextPc;
        return;
    }

    case 63: {  // FPSCR instructions
        switch (xo) {
        case 583u: {  // mffs[.]
            const uint64_t val = 0xFFF8000000000000ull | uint64_t{ctx.fpscr};
            std::memcpy(&ctx.dragoon_fpr[rd][0], &val, sizeof(val));
            ctx.fpr[rd].raw = val;
            ctx.dragoon_fpr_shadow[rd] = val;
            if (rc) ctx.crv[1] = PpcCrvFromNibble((ctx.fpscr >> 28) & 0xFu);
            pc = nextPc;
            return;
        }
        case 711u: {  // mtfsf[.]
            const uint32_t fm = (w >> 17) & 0xFFu;
            uint64_t bits = 0;
            std::memcpy(&bits, &ctx.dragoon_fpr[rb][0], sizeof(bits));
            const uint32_t src = static_cast<uint32_t>(bits);
            uint32_t mask = 0u;
            for (int i = 0; i < 8; ++i) {
                if (fm & (1u << (7 - i))) mask |= (0xFu << (28 - i * 4));
            }
            ctx.fpscr = (ctx.fpscr & ~mask) | (src & mask);
            MkwApplyHostNiMode(ctx.fpscr);
            if (rc) ctx.crv[1] = PpcCrvFromNibble((ctx.fpscr >> 28) & 0xFu);
            pc = nextPc;
            return;
        }
        case 134u: {  // mtfsfi[.]
            const uint32_t crfd = rd >> 2;
            const uint32_t imm = (w >> 12) & 0xFu;
            const uint32_t shift = (7u - crfd) * 4u;
            ctx.fpscr = (ctx.fpscr & ~(0xFu << shift)) | (imm << shift);
            MkwApplyHostNiMode(ctx.fpscr);
            if (rc) ctx.crv[1] = PpcCrvFromNibble((ctx.fpscr >> 28) & 0xFu);
            pc = nextPc;
            return;
        }
        case 70u: {  // mtfsb0[.]
            ctx.fpscr &= ~(1u << (31u - rd));
            MkwApplyHostNiMode(ctx.fpscr);
            if (rc) ctx.crv[1] = PpcCrvFromNibble((ctx.fpscr >> 28) & 0xFu);
            pc = nextPc;
            return;
        }
        case 38u: {  // mtfsb1[.]
            ctx.fpscr |= (1u << (31u - rd));
            MkwApplyHostNiMode(ctx.fpscr);
            if (rc) ctx.crv[1] = PpcCrvFromNibble((ctx.fpscr >> 28) & 0xFu);
            pc = nextPc;
            return;
        }
        case 64u: {  // mcrfs
            const uint32_t crfd = rd >> 2;
            const uint32_t crfs = ra >> 2;
            const uint32_t shift = (7u - crfs) * 4u;
            ctx.crv[crfd] = PpcCrvFromNibble((ctx.fpscr >> shift) & 0xFu);
            // Clear sticky exception bits copied by mcrfs.
            constexpr uint32_t kClearMasks[8] = {
                0x9FF80000u, 0x00000000u, 0x00000000u, 0x00000000u,
                0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u
            };
            ctx.fpscr &= ~(kClearMasks[crfs] & (0xFu << shift));
            pc = nextPc;
            return;
        }
        default:
            break;
        }
        break;
    }

    default:
        break;
    }

    RT_LOGF(RT_TAG_RUNTIME, "[dragoon] FATAL: unhandled DRAGOON_INTERPRET instruction at 0x%08X: word=0x%08X (op=%u xo=%u)\n",
            pc, w, op, xo);
    SystemBridge::DumpCpuState(&ctx);
    std::abort();
}

// ============================================================================
// Hook Management
// ============================================================================

HookSlot& GetOrCreateSlotLocked(uint32_t addr) {
    auto it = g_hookByAddr.find(addr);
    if (it != g_hookByAddr.end()) {
        return g_hookSlots[it->second];
    }
    const size_t idx = g_hookSlotCount.load(std::memory_order_relaxed);
    if (idx >= kMaxHookSlots) {
        throw std::runtime_error("[dragoon] exceeded kMaxHookSlots");
    }
    HookSlot& slot = g_hookSlots[idx];
    slot = HookSlot{};
    slot.addr = addr;
    slot.reason = kReasonFirstHook + static_cast<uint32_t>(idx);
    g_hookByAddr[addr] = idx;
    g_hookSlotCount.store(idx + 1u, std::memory_order_release);
    return slot;
}

#if defined(__APPLE__) && TARGET_OS_IPHONE
void WarnHook(uint32_t addr) {
    if (addr - kLinkStart < g_linkCount * 4u) return;
    RT_LOGF("dragoon", "WARNING: the hook at 0x%08X is outside the interpreter's table: the game's own code runs instead\n", addr);
}
#endif

void SyncSlotLocked(const HookSlot& slot) {
    if (!g_engine) return;
    if (slot.active) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
        WarnHook(slot.addr);
#endif
        dragoon_hook_stop(g_engine, slot.addr, slot.reason);
    } else {
        dragoon_unhook(g_engine, slot.addr);
    }
}

void InstallPcHookLocked(uint32_t addr, HookKind kind, bool enable) {
    HookSlot& slot = GetOrCreateSlotLocked(addr);
    if (slot.active && slot.kind == HookKind::NativeHle) {
        return;  // never overwrite a native HLE override
    }
    slot.kind = kind;
    slot.active = enable;
    SyncSlotLocked(slot);
}

void RunEngineLoop(CpuContext* ctx, uint32_t entryAddr, bool startOriginal, bool setReturnSentinel) {
    if (!g_engine) {
        Initialize();
    }
    CpuContext& c = *(ctx ? ctx : &GetPersistentCpuContext());
    const bool needContextScope = (TryGetCpuContext() != &c);

    struct OptionalScope {
        CpuContext* prev = nullptr;
        uint32_t savedMxcsr = 0;
        bool active = false;
        OptionalScope(CpuContext* target, bool enable) : active(enable) {
            if (active) {
                prev = g_currentCpuContext;
                g_currentCpuContext = target;
                savedMxcsr = MkwGetHostFpControl();
                MkwApplyHostNiMode(target->fpscr);
            }
        }
        ~OptionalScope() {
            if (active) {
                g_currentCpuContext = prev;
                if (prev) MkwApplyHostNiMode(prev->fpscr);
                else MkwRestoreHostMxcsr(savedMxcsr);
            }
        }
    } ctxScope(&c, needContextScope);

    // Save outer Dragoon execution cursor so nested RunCall/RunOriginal calls restore cleanly.
    const uint32_t savedLr = c.lr;
    const uint64_t savedPc = c.dragoon_pc;
    const uint64_t savedNext = c.dragoon_next;
    struct RestoreScope {
        CpuContext& c;
        uint32_t lr;
        uint64_t pc;
        uint64_t next;
        bool restoreLr;
        ~RestoreScope() {
            FlushWgp(c);
            SyncFromDragoon(c);
            if (restoreLr) c.lr = lr;
            c.dragoon_pc = pc;
            c.dragoon_next = next;
        }
    } restore{c, savedLr, savedPc, savedNext, setReturnSentinel};

    PrepareContext(c);
    if (setReturnSentinel) {
        c.lr = kReturnSentinel;
    }
    c.dragoon_pc = entryAddr;
    c.dragoon_next = DRAGOON_NO_NEXT;
    c.pc = entryAddr;

    bool useOriginal = startOriginal;

#if defined(__linux__)
    CpuContext* const run = g_useGuarded ? t_sparseState.Ensure() : &c;
    const bool aliasedRun = g_useGuarded && (run != &c);
    if (aliasedRun) {
        std::memcpy(run, &c, sizeof(CpuContext));
    }
    CpuContext* const prevRunCtx = g_currentCpuContext;
    if (aliasedRun) {
        g_currentCpuContext = run;
    }
    struct GuardedRunScope {
        CpuContext* prev;
        CpuContext* runPtr;
        CpuContext* guestPtr;
        bool active;
        ~GuardedRunScope() {
            FlushWgp(*runPtr);
            if (active) {
                std::memcpy(guestPtr, runPtr, sizeof(CpuContext));
                g_currentCpuContext = prev;
            }
        }
    } guardedScope{prevRunCtx, run, &c, aliasedRun};
#else
    CpuContext* const run = &c;
    constexpr bool aliasedRun = false;
#endif

    for (;;) {
        if ((setReturnSentinel || kInterpOnly) && run->dragoon_pc == kReturnSentinel) {
            return;
        }

        const dragoon_event ev = useOriginal ? dragoon_run_original(g_engine, run)
                                             : dragoon_run(g_engine, run);
        useOriginal = false;
        FlushWgp(*run);

        if (ev.kind == DRAGOON_STOPPED || ev.kind == DRAGOON_DEADLINE) {
            continue;
        }

        if (ev.kind == DRAGOON_INTERPRET) {
            if ((setReturnSentinel || kInterpOnly) && run->dragoon_pc == kReturnSentinel) {
                return;
            }
            if (g_diag) {
                g_diagInterpret.fetch_add(1, std::memory_order_relaxed);
            }
            uint32_t pc = static_cast<uint32_t>(run->dragoon_pc);
            if (!TryStepOneFast(*run, pc)) {
                SyncFromDragoon(*run);
                StepOne(*run, pc);
                SyncToDragoon(*run);
            }
            run->dragoon_pc = pc;
            run->dragoon_next = DRAGOON_NO_NEXT;
            continue;
        }

        if (ev.kind == DRAGOON_HOOK) {
            if (ev.reason == kReasonReturn) {
                return;
            }
            if (g_diag) {
                g_diagHooks.fetch_add(1, std::memory_order_relaxed);
            }
            const size_t idx = ev.reason - kReasonFirstHook;
            if (idx >= g_hookSlotCount.load(std::memory_order_acquire)) {
                RT_LOGF(RT_TAG_RUNTIME, "[dragoon] FATAL: unknown hook reason %u at pc=0x%08X\n",
                        ev.reason, static_cast<uint32_t>(run->dragoon_pc));
                std::abort();
            }
            const HookSlot slot = g_hookSlots[idx];
            if (g_diag) {
                std::lock_guard<std::mutex> lock(g_hooksMutex);
                ++g_diagHookCounts[slot.addr];
            }

            // Only flush sparse CpuContext <-> caller CpuContext around hooks that can switch
            // host fibers (and thus share this OS thread's t_sparseState with another guest thread).
            const bool needYieldSync = aliasedRun && slot.canYield;
            if (needYieldSync) {
                std::memcpy(&c, run, sizeof(CpuContext));
                g_currentCpuContext = &c;
            }
            CpuContext& h = needYieldSync ? c : *run;
            struct YieldResync {
                CpuContext* runPtr;
                CpuContext* guestPtr;
                bool active;
                ~YieldResync() {
                    if (active) {
                        std::memcpy(runPtr, guestPtr, sizeof(CpuContext));
                        g_currentCpuContext = runPtr;
                    }
                }
            } yieldResync{run, &c, needYieldSync};

            if (slot.syncFloatCr) {
                SyncFromDragoon(h);
            } else {
                h.pc = static_cast<uint32_t>(h.dragoon_pc);
            }

            switch (slot.kind) {
            case HookKind::NativeHle: {
                const uint32_t callerLr = h.lr;
                TryDispatchResolvedCpuTarget(slot.nativeInfo, &h);
                if (slot.syncFloatCr) {
                    SyncToDragoon(h);
                }
                h.dragoon_pc = callerLr;
                h.dragoon_next = DRAGOON_NO_NEXT;
                break;
            }

            case HookKind::OutlineDraw: {
                const bool wantOutline =
                    !((slot.outlinePass == 0 && h.gpr[4] != 6 && h.gpr[4] != 7) || g3dn::IsDrawSuppressed() ||
                      (!aurora_get_outlines_on() && aurora_get_shading() == 0));
                if (wantOutline) {
                    const FighterOutline::ModelState previous = FighterOutline::current;
                    auto& cur = FighterOutline::current;
                    const uint32_t model = h.gpr[3];
                    cur.pass = slot.outlinePass ? slot.outlinePass : (h.gpr[4] == 6 ? 1 : 2);
                    cur.character = FighterOutline::IsMainFighterModel(model, Memory::TryRead32);
                    cur.metal = cur.character && FighterOutline::UsesMetalMaterial(model, Memory::TryRead32);
                    cur.flatMaterial = cur.character && FighterOutline::UsesFlatOutlineMaterial(model, Memory::TryRead32);
                    cur.teamBattle = cur.character && FighterOutline::IsTeamBattle(Memory::TryRead32);
                    cur.depthScale = cur.character ? FighterOutline::DepthScale(model, Memory::TryRead32)
                                                   : std::array<float, 4>{0.f, 0.f, 1.f, 1.f};
                    cur.worldNormals = cur.character ? FighterOutline::SingularWorldNormals(model, Memory::TryRead32) : nullptr;
                    cur.distance = cur.character ? std::abs(std::bit_cast<float>(MemoryInline::FlatRead32(model + 0x98))) : 0.0f;
                    cur.Emit();
                    struct OutlineRestore {
                        FighterOutline::ModelState prev;
                        ~OutlineRestore() { prev.Emit(); FighterOutline::current = prev; }
                    } outlineRestore{previous};
                    const uint32_t callerLr = h.lr;
                    RunOriginal(&h, slot.addr);
                    SyncToDragoon(h);
                    h.dragoon_pc = callerLr;
                    h.dragoon_next = DRAGOON_NO_NEXT;
                } else {
                    useOriginal = true;
                }
                break;
            }

            case HookKind::PcBrawlOnlineStage:
                BrawlOnline::Stage();
                SyncToDragoon(h);
                useOriginal = true;
                break;

            case HookKind::PcSeedCrossplayStage:
                BrawlRollback::SeedCrossplayStage();
                SyncToDragoon(h);
                useOriginal = true;
                break;

            case HookKind::PcRollbackLoopTop: {
                if (t_rollbackLoopDepth == 0) {
                    if (g_diag) {
                        static uint64_t s_loopCount = 0;
                        if ((++s_loopCount % 600u) == 0u) LogStats();
                    }
                    BrawlRollback::RunLoop(&h, [](CpuContext* loopCtx) {
                        ++t_rollbackLoopDepth;
                        RunEngineLoop(loopCtx, 0x800171B4u, /*startOriginal=*/true, /*setReturnSentinel=*/false);
                        --t_rollbackLoopDepth;
                    });
                    SyncToDragoon(h);
                    h.dragoon_pc = 0x800171B4u;
                    h.dragoon_next = DRAGOON_NO_NEXT;
                } else {
                    useOriginal = true;
                }
                break;
            }

            case HookKind::PcOnlineFrameEnd:
                if (t_rollbackLoopDepth > 0 && BrawlOnlineCore::Enabled() && BrawlOnlineCore::FrameEnd(&h)) {
                    SyncToDragoon(h);
                    h.dragoon_pc = 0x80017508u;
                    h.dragoon_next = DRAGOON_NO_NEXT;
                } else {
                    SyncToDragoon(h);
                    useOriginal = true;
                }
                break;

            case HookKind::PcRollbackLoopEnd:
                if (t_rollbackLoopDepth > 0) {
                    if (BrawlOnlineCore::Enabled()) {
                        BrawlOnlineCore::LoopEnd(&h);
                    }
                    return;  // ends this RunLoop pass
                }
                useOriginal = true;
                break;

            case HookKind::PcRollbackLoopFix1:
                if (t_rollbackLoopDepth > 0 && BrawlRollback::DrivesLoop()) {
                    h.gpr[20] = 1u;
                }
                useOriginal = true;
                break;

            case HookKind::PcRollbackLoopFix2:
                if (t_rollbackLoopDepth > 0 && BrawlRollback::DrivesLoop()) {
                    h.gpr[20] = 1u;
                    Memory::Write32(h.gpr[23] + 0xFCu, Memory::Read16(h.gpr[23] + 0xF8u));
                }
                useOriginal = true;
                break;

            case HookKind::PcOnlineSound: {
                if (BrawlOnlineCore::Enabled()) {
                    const uint32_t to = BrawlOnlineCore::SoundHook(&h, slot.addr);
                    if (to != slot.addr) {
                        h.dragoon_pc = to;
                        h.dragoon_next = DRAGOON_NO_NEXT;
                        break;
                    }
                }
                useOriginal = true;
                break;
            }

            case HookKind::PcRollbackRun: {
                const uint32_t callerLr = h.lr;
                BrawlRollback::Run(&h, [](CpuContext* rcCtx) { RunOriginal(rcCtx, 0x80017618u); });
                SyncToDragoon(h);
                h.dragoon_pc = callerLr;
                h.dragoon_next = DRAGOON_NO_NEXT;
                break;
            }

            case HookKind::PcRollbackUpdateSystem: {
                const uint32_t callerLr = h.lr;
                BrawlRollback::UpdateSystem(&h, [](CpuContext* rcCtx) { RunOriginal(rcCtx, 0x8002A210u); });
                SyncToDragoon(h);
                h.dragoon_pc = callerLr;
                h.dragoon_next = DRAGOON_NO_NEXT;
                break;
            }

            case HookKind::PcRollbackAnchorPads: {
                const uint32_t callerLr = h.lr;
                RunOriginal(&h, 0x80029438u);
                BrawlRollback::AnchorPads(false);
                SyncToDragoon(h);
                h.dragoon_pc = callerLr;
                h.dragoon_next = DRAGOON_NO_NEXT;
                break;
            }

            case HookKind::PcGeckoHandler: {
                const uint32_t callerLr = h.lr;
                const auto t0 = g_diag ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                static const int kGeckoGuard = FindGuardedFunctionIndex(0x800018A8u);
                if (kGeckoGuard < 0 || g_mkwGuestCodePatched[kGeckoGuard] == 0) {
                    t_inGeckoPass = true;
                    BrawlGecko_CodeHandler(&h);
                    t_inGeckoPass = false;
                    if (!t_deferredCodeMarks.empty()) {
                        std::sort(t_deferredCodeMarks.begin(), t_deferredCodeMarks.end());
                        t_deferredCodeMarks.erase(std::unique(t_deferredCodeMarks.begin(), t_deferredCodeMarks.end()),
                                                  t_deferredCodeMarks.end());
                        for (uint32_t mark : t_deferredCodeMarks) {
                            const uint32_t canonPage = (mark << 6) & ~0xFFFu;
                            const uint32_t pageIdx = canonPage >> 12;
                            if (CodePage* const page = g_codePageByIdx[pageIdx].load(std::memory_order_acquire)) {
                                const uint32_t off = (mark & 63u) << 6;
                                const uint8_t* const guest = MemoryInline::g_leanBase + canonPage + off;
                                if (std::memcmp(guest, page->shadow + off, 64u) != 0) {
                                    std::memcpy(page->shadow + off, guest, 64u);
                                    const uint32_t lineAddr = page->guestAddr + off;
                                    RefreshPristineDolGuards(lineAddr, 64u);
                                    dragoon_check(g_engine, lineAddr, 64u);
                                }
                            }
                        }
                        t_deferredCodeMarks.clear();
                    }
                } else {
                    RunOriginal(&h, 0x800018A8u);
                }
                if (g_diag) {
                    const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
                    g_diagGeckoCalls.fetch_add(1, std::memory_order_relaxed);
                    g_diagGeckoNs.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
                }
                CheckDirtyCodeImpl(0u);
                SyncToDragoon(h);
                h.dragoon_pc = callerLr;
                h.dragoon_next = DRAGOON_NO_NEXT;
                break;
            }

            case HookKind::G3dNativeDraw: {
                const uint32_t callerLr = h.lr;
                static const int kG3dGuard = FindGuardedFunctionIndex(0x801A64B0u);
                if (g_mkwNativeHook[0] && (kG3dGuard < 0 || g_mkwGuestCodePatched[kG3dGuard] == 0) && g_mkwNativeHook[0](&h)) {
                    h.dragoon_pc = callerLr;
                    h.dragoon_next = DRAGOON_NO_NEXT;
                } else {
                    useOriginal = true;
                }
                break;
            }
            }
        }
    }
}

// ============================================================================
// Direct inline dragoon_hook_call trampolines for pure leaf HLEs
// ============================================================================

uint64_t DragoonNoopHook(void*, void* state, uint64_t) {
    return static_cast<CpuContext*>(state)->lr;
}

uint64_t DragoonLeafIntHook(void* user, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    static_cast<const TranslatedFunctionInfo*>(user)->rawCpuInvoker(&c);
    return c.lr;
}

uint64_t DragoonLeafFloatHook(void* user, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    for (int i = 1; i <= 6; ++i) {
        std::memcpy(&c.fpr[i].raw, &c.dragoon_fpr[i][0], sizeof(uint64_t));
    }
    const uint64_t beforeF1 = c.fpr[1].raw;
    static_cast<const TranslatedFunctionInfo*>(user)->rawCpuInvoker(&c);
    if (c.fpr[1].raw != beforeF1) {
        std::memcpy(&c.dragoon_fpr[1][0], &c.fpr[1].raw, sizeof(double));
        c.dragoon_fpr_shadow[1] = c.fpr[1].raw;
    }
    return c.lr;
}

uint64_t DragoonOsDisableIntHook(void*, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    c.gpr[3] = static_cast<uint32_t>(OS__DisableInterrupts_HLE());
    return c.lr;
}

uint64_t DragoonOsEnableIntHook(void*, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    c.gpr[3] = static_cast<uint32_t>(OS__EnableInterrupts_HLE());
    return c.lr;
}

uint64_t DragoonOsRestoreIntHook(void*, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    c.gpr[3] = static_cast<uint32_t>(OS__RestoreInterrupts_HLE(static_cast<int32_t>(c.gpr[3])));
    return c.lr;
}

template <bool (*TryFn)(CpuContext*)>
uint64_t DragoonAxfxInlineHook(void*, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    if (!TryFn(&c)) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    return c.lr;
}

uint64_t DragoonOsGetTimeHook(void* user, void* state, uint64_t) {
    if (MemoryInline::FlatRead32(0x801E1B34u) != 0x7C6D42E6u) {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    static_cast<const TranslatedFunctionInfo*>(user)->rawCpuInvoker(&c);
    return c.lr;
}

uint64_t DragoonOsGetTickHook(void*, void* state, uint64_t) {
    if (MemoryInline::FlatRead32(0x801E1B4Cu) != 0x7C6C42E6u) {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    c.gpr[3] = PPC_Mftb();
    return c.lr;
}

uint64_t DragoonPpcMfhid2Hook(void*, void* state, uint64_t) {
    if (MemoryInline::FlatRead32(0x801D5134u) != 0x7C78E2A6u ||
        MemoryInline::FlatRead32(0x801D5138u) != 0x4E800020u) {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    c.gpr[3] = c.hid2;
    return c.lr;
}

uint64_t DragoonLcQueueWaitHook(void*, void* state, uint64_t) {
    // LCQueueWait (0x801D7AE4): loops on mfspr rX, 920 (HID2) until DMA queue length <= r3.
    // All LC DMA transfers complete synchronously here, so LCQueueWait is a pure no-op.
    const uint32_t w = MemoryInline::FlatRead32(0x801D7AE8u);
    if ((w >> 26) != 31u || ((w >> 1) & 1023u) != 339u || DecodeSpr(w) != 920u) {
        const uint32_t w0 = MemoryInline::FlatRead32(0x801D7AE4u);
        if ((w0 >> 26) != 31u || ((w0 >> 1) & 1023u) != 339u || DecodeSpr(w0) != 920u) {
            return DRAGOON_ORIGINAL;
        }
    }
    return static_cast<CpuContext*>(state)->lr;
}

// Fast inline Locked-Cache DMA load for LCLoadBlocks (0x801D7950):
// replaces two mtspr DMA_U/DMA_L DRAGOON_INTERPRET exits per call with a single direct memcpy.
uint64_t DragoonLcLoadBlocksHook(void*, void* state, uint64_t) {
    const uint32_t w1 = MemoryInline::FlatRead32(0x801D795Cu);
    const uint32_t w2 = MemoryInline::FlatRead32(0x801D796Cu);
    if ((w1 >> 26) != 31u || ((w1 >> 1) & 1023u) != 467u || DecodeSpr(w1) != 922u ||
        (w2 >> 26) != 31u || ((w2 >> 1) & 1023u) != 467u || DecodeSpr(w2) != 923u) {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    const uint32_t lcAddr = c.gpr[3] & ~0x1Fu;
    const uint32_t src = c.gpr[4] & 0x1FFFFFFFu;
    const uint32_t blocksArg = c.gpr[5];
    const uint32_t dmaU = ((blocksArg >> 2) & 31u) | src;
    const uint32_t dmaL = lcAddr | ((blocksArg << 2) & 12u) | 0x10u;
    uint32_t blocks = ((dmaU & 0x1Fu) << 2) | ((dmaL >> 2) & 3u);
    if (blocks == 0u) blocks = 128u;
    const uint32_t memAddr = dmaU & ~0x1Fu;
    const uint32_t bytes = blocks * 32u;
    uint8_t* const mem = Memory::GetPointer(memAddr, bytes);
    uint8_t* const lc = Memory::GetPointer(lcAddr, bytes);
    if (mem != nullptr && lc != nullptr) {
        std::memcpy(lc, mem, bytes);
    }
    PPC_WriteSpr(922u, dmaU);
    PPC_WriteSpr(923u, dmaL);
    c.gpr[4] = src;
    c.gpr[6] = dmaL | 2u;
    return c.lr;
}

uint64_t DragoonLcQueueLengthHook(void*, void* state, uint64_t) {
    // LCQueueLength (0x801D7AD8): mfspr r4, 920; rlwinm r3, r4, 8, 28, 31; blr
    const uint32_t w = MemoryInline::FlatRead32(0x801D7AD8u);
    if ((w >> 26) != 31u || ((w >> 1) & 1023u) != 339u || DecodeSpr(w) != 920u) {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    c.gpr[3] = 0u;
    return c.lr;
}

// Inline OSSaveContext (0x801D8034): eliminates ~65k mfxer DRAGOON_INTERPRET exits.
uint64_t DragoonOsSaveContextHook(void*, void* state, uint64_t) {
    if (MemoryInline::FlatRead32(0x801D8034u) != 0xBDA30034u ||
        MemoryInline::FlatRead32(0x801D80B0u) != 0x4E800020u) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    const uint32_t dst = c.gpr[3];
    if (dst < 0x80000000u || dst >= 0x95000000u - 0x1C8u) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    for (uint32_t r = 13u; r < 32u; ++r) {
        MemoryInline::FlatWriteRam32(dst + r * 4u, c.gpr[r]);
    }
    for (uint32_t i = 1u; i <= 7u; ++i) {
        MemoryInline::FlatWriteRam32(dst + 0x1A4u + i * 4u, c.gqr[i]);
    }
    uint32_t cr = 0u;
    for (int i = 0; i < 8; ++i) {
        cr |= static_cast<uint32_t>(dragoon_ppc_field(c.dragoon_cr[i]) & 0xFu) << (28 - i * 4);
    }
    MemoryInline::FlatWriteRam32(dst + 0x80u, cr);
    MemoryInline::FlatWriteRam32(dst + 0x84u, c.lr);
    MemoryInline::FlatWriteRam32(dst + 0x198u, c.lr);
    MemoryInline::FlatWriteRam32(dst + 0x19Cu, c.msr);
    MemoryInline::FlatWriteRam32(dst + 0x88u, c.ctr);
    const uint32_t xer = (c.xer & ~0x20000000u) | ((c.dragoon_ca & 1u) << 29);
    MemoryInline::FlatWriteRam32(dst + 0x8Cu, xer);
    MemoryInline::FlatWriteRam32(dst + 0x04u, c.gpr[1]);
    MemoryInline::FlatWriteRam32(dst + 0x08u, c.gpr[2]);
    MemoryInline::FlatWriteRam32(dst + 0x0Cu, 1u);
    c.gpr[0] = 1u;
    c.gpr[3] = 0u;
    return c.lr;
}

template <uint32_t Addr, bool (*TryFn)(CpuContext*), bool SyncCr0, bool SyncXerCa = false>
uint64_t DragoonMtxInlineHook(void*, void* state, uint64_t) {
    static const int guard = FindGuardedFunctionIndex(Addr);
    if (guard >= 0 && g_mkwGuestCodePatched[guard] != 0) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    if (!TryFn(&c)) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    if constexpr (SyncXerCa) {
        c.dragoon_ca = (c.xer >> 29) & 1u;
    }
    if constexpr (SyncCr0) {
        c.dragoon_cr[0] = dragoon_ppc_from_field(PpcCrvNibble(c.crv[0]));
    }
    return c.lr;
}

template <uint32_t Addr, bool (*TryFn)(CpuContext*), bool ReadF1, bool WriteF1, bool DupF1Ps1, bool WriteF2,
          bool SyncCr0, bool SyncXerCa, bool ReadF29_31 = false>
uint64_t DragoonFpLeafInlineHook(void*, void* state, uint64_t) {
    static const int guard = FindGuardedFunctionIndex(Addr);
    if (guard >= 0 && g_mkwGuestCodePatched[guard] != 0) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    auto& c = *static_cast<CpuContext*>(state);
    if constexpr (ReadF1) {
        c.fpr[1].d = c.dragoon_fpr[1][0];
    }
    if constexpr (ReadF29_31) {
        c.fpr[29].d = c.dragoon_fpr[29][0];
        c.fpr[30].d = c.dragoon_fpr[30][0];
        c.fpr[31].d = c.dragoon_fpr[31][0];
    }
    if (!TryFn(&c)) [[unlikely]] {
        return DRAGOON_ORIGINAL;
    }
    if constexpr (WriteF1) {
        c.dragoon_fpr[1][0] = c.fpr[1].d;
        if constexpr (DupF1Ps1) {
            c.dragoon_fpr[1][1] = c.fpr[1].d;
        }
        c.dragoon_fpr_shadow[1] = c.fpr[1].raw;
    }
    if constexpr (WriteF2) {
        c.dragoon_fpr[2][0] = c.fpr[2].d;
        c.dragoon_fpr[2][1] = c.fpr[2].d;
        c.dragoon_fpr_shadow[2] = c.fpr[2].raw;
    }
    if constexpr (SyncXerCa) {
        c.dragoon_ca = (c.xer >> 29) & 1u;
    }
    if constexpr (SyncCr0) {
        c.dragoon_cr[0] = dragoon_ppc_from_field(PpcCrvNibble(c.crv[0]));
    }
    return c.lr;
}

// Fast inline path for uncontended OSLockMutex (0x801DEBB4) and OSUnlockMutex (0x801DEC90).
// Contended cases fall back to guest code (which calls OSSleepThread / OSWakeupThread HLEs).
uint64_t DragoonOsLockMutexHook(void* user, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    const uint32_t mutexPtr = c.gpr[3];
    if (mutexPtr != 0u) {
        const uint32_t currentThread = MemoryInline::FlatRead32(0x800000E4u);
        if (currentThread != 0u) {
            const uint32_t owner = MemoryInline::FlatRead32(mutexPtr + 0x08u);
            if (owner != 0u && owner != currentThread) {
                return DRAGOON_ORIGINAL;
            }
        }
    }
    static_cast<const TranslatedFunctionInfo*>(user)->rawCpuInvoker(&c);
    return c.lr;
}

uint64_t DragoonOsUnlockMutexHook(void* user, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    FlushWgp(c);
    const uint32_t mutexPtr = c.gpr[3];
    if (mutexPtr != 0u && MemoryInline::FlatRead32(mutexPtr + 0x00u) != 0u) {
        // Wait queue is non-empty; check if this unlock will release the mutex.
        if (MemoryInline::FlatRead32(mutexPtr + 0x0Cu) <= 1u) {
            return DRAGOON_ORIGINAL;
        }
    }
    static_cast<const TranslatedFunctionInfo*>(user)->rawCpuInvoker(&c);
    return c.lr;
}

// Fast inline Locked-Cache DMA for ut::LC::StoreBlocks (0x8015D8BC) and LCStoreBlocks (0x801D7974):
// replaces two mtspr DMA_U/DMA_L DRAGOON_INTERPRET exits per call with a single direct memcpy.
uint64_t DragoonLcStoreBlocksHook(void*, void* state, uint64_t) {
    auto& c = *static_cast<CpuContext*>(state);
    const uint32_t dst = c.gpr[3] & 0x1FFFFFFFu;
    const uint32_t blocksArg = c.gpr[5];
    const uint32_t dmaU = ((blocksArg >> 2) & 31u) | dst;
    const uint32_t dmaL = c.gpr[4] | ((blocksArg << 2) & 12u);
    uint32_t blocks = ((dmaU & 0x1Fu) << 2) | ((dmaL >> 2) & 3u);
    if (blocks == 0u) blocks = 128u;
    const uint32_t memAddr = dmaU & ~0x1Fu;
    const uint32_t lcAddr = dmaL & ~0x1Fu;
    const uint32_t bytes = blocks * 32u;
    uint8_t* const mem = Memory::GetPointer(memAddr, bytes);
    uint8_t* const lc = Memory::GetPointer(lcAddr, bytes);
    if (mem != nullptr && lc != nullptr) {
        if ((dmaL & 0x10u) != 0u) {
            BrawlDirtyMemory::Mark(lcAddr, bytes);
            std::memcpy(lc, mem, bytes);
        } else {
            BrawlDirtyMemory::Mark(memAddr, bytes);
            std::memcpy(mem, lc, bytes);
            GxNotifyGuestRamDmaWrite(memAddr, bytes);
        }
    }
    PPC_WriteSpr(922u, dmaU);
    PPC_WriteSpr(923u, dmaL);
    c.gpr[3] = dst;
    c.gpr[6] = dmaL | 2u;
    return c.lr;
}

bool IsLeafNoopHle(uint32_t addr) {
    return addr == 0x801D50A0u ||  // PPCSync
           addr == 0x801D76A8u ||  // DCEnable
           addr == 0x801D7810u ||  // ICEnable
           addr == 0x801D7928u;    // LCDisable
}

bool IsLeafFloatGxHle(uint32_t addr) {
    return addr == 0x801F19E8u ||  // GXSetDispCopyYScale
           addr == 0x801F17B8u ||  // GXGetYScaleFactor
           addr == 0x801F421Cu ||  // GXSetFog
           addr == 0x801F2B44u ||  // GXInitTexObjLOD
           addr == 0x801F5448u ||  // GXSetViewportJitter
           addr == 0x801F5484u;    // GXSetViewport
}

bool IsLeafIntHle(const TranslatedFunctionInfo* info) {
    const uint32_t addr = info->address;
    if (addr == 0x801DCF10u ||  // OSDisableInterrupts
        addr == 0x801DCF24u ||  // OSEnableInterrupts
        addr == 0x801DCF38u ||  // OSRestoreInterrupts
        addr == 0x801D536Cu ||  // OS__GetConsoleType_HLE
        addr == 0x801D68F8u ||  // OSSetAlarm_HLE
        addr == 0x801D76BCu ||  // DCInvalidateRange
        addr == 0x801D76E8u ||  // DCFlushRange
        addr == 0x801D7748u ||  // DCFlushRangeNoSync
        addr == 0x801E1B54u ||  // __OSGetSystemTime
        addr == 0x801E98B0u ||  // VIFlush_HLE
        addr == 0x801FAC98u ||  // DVDGetDriveStatus
        addr == 0x801FC228u ||  // DVDCompareDiskID_HLE
        addr == 0x801FEC04u ||  // AIInitDMA_HLE
        addr == 0x801FECA8u ||  // AIGetDMABytesLeft
        addr == 0x8020981Cu ||  // DSPCheckMailToDSP
        addr == 0x80209850u ||  // DSPSendMailToDSP
        addr == 0x80215C54u ||  // PAD__Reset_HLE
        addr == 0x8021A024u ||  // WPADProbe_HLE
        addr == 0x80227728u) {  // KPAD__Read_HLE
        return true;
    }
    // Pure leaf GX state/FIFO setters only (exclude DVD at 0x801F6xxx, GXInit, CopyDisp,
    // DrawDone/FinishInterruptHandler, and GXBegin outside DetClock).
    if (addr >= 0x801ED700u && addr < 0x801F6000u && info->name &&
        (std::strncmp(info->name, "GX", 2) == 0 || std::strncmp(info->name, "__GX", 4) == 0)) {
        if (addr == 0x801ED908u ||  // GXInit
            addr == 0x801F0A30u ||  // GXDrawDone (can invoke DrawDone callback via GXFinishInterruptHandler)
            addr == 0x801F0D2Cu ||  // GXFinishInterruptHandler
            addr == 0x801F1D24u ||  // GXCopyDisp
            addr == 0x801F1088u ||  // GXBegin (promoted dynamically when DetClock::Enabled())
            IsLeafFloatGxHle(addr)) {
            return false;
        }
        return true;
    }
    return false;
}

}  // namespace

void NoteDolTextRange(uint32_t start, uint32_t size) {
    std::lock_guard<std::mutex> lock(g_rangesMutex);
    g_dolTextRanges.push_back({start, size});
}

void Initialize() {
    if (g_engine != nullptr) {
        return;
    }
    if (MemoryInline::g_leanBase == nullptr) {
        throw std::runtime_error("[dragoon] Memory::Init must run before DragoonBackend::Initialize");
    }

    g_diag = (std::getenv("BRAWL_DRAGOON_DIAG") != nullptr) || (std::getenv("BRAWL_DRAGOON_STATS") != nullptr);
    const bool useInterp = kInterpOnly || (std::getenv("BRAWL_DRAGOON_INTERP") != nullptr);

    dragoon_options opts{};
    opts.layout.cycles = static_cast<int32_t>(offsetof(CpuContext, dragoon_cycles));
    opts.layout.deadline = static_cast<int32_t>(offsetof(CpuContext, dragoon_deadline));
    opts.layout.pc = static_cast<int32_t>(offsetof(CpuContext, dragoon_pc));
    opts.layout.next = static_cast<int32_t>(offsetof(CpuContext, dragoon_next));
    opts.layout.stop = static_cast<int32_t>(offsetof(CpuContext, dragoon_stop));
    opts.layout.table = static_cast<int32_t>(offsetof(CpuContext, dragoon_table));
    opts.layout.memory = static_cast<int32_t>(offsetof(CpuContext, dragoon_memory));
    opts.layout.calls = static_cast<int32_t>(offsetof(CpuContext, dragoon_calls));
    opts.user = nullptr;
    opts.fetch = DragoonFetch;
    opts.memory = kCodeMemory;
#if defined(__APPLE__) && TARGET_OS_IPHONE
    if (const char* megabytes = std::getenv("BRAWL_DRAGOON_MEMORY_MB")) {
        const int value = std::atoi(megabytes);
        if (value >= static_cast<int>(kLeastCodeMemory >> 20) && value <= 512) opts.memory = static_cast<uint64_t>(value) << 20;
    }
#endif
    const unsigned hw = std::thread::hardware_concurrency();
    opts.threads = std::min(8u, std::max(1u, hw / 2u));
    opts.margin = false;
    opts.uncounted = true;
    opts.begin = nullptr;
    opts.isolated = (std::getenv("BRAWL_DRAGOON_NO_FORWARD") == nullptr);
    opts.liveness = DRAGOON_LIVE_REGION;
    if (const char* live = std::getenv("BRAWL_DRAGOON_LIVENESS")) {
        const int v = std::atoi(live);
        if (v >= 0 && v <= 2) opts.liveness = static_cast<uint32_t>(v);
    }

    dragoon_ppc_registers regs{};
    regs.gpr = static_cast<uint32_t>(offsetof(CpuContext, gpr));
    regs.fpr = static_cast<uint32_t>(offsetof(CpuContext, dragoon_fpr));
    regs.cr = static_cast<uint32_t>(offsetof(CpuContext, dragoon_cr));
    regs.lr = static_cast<uint32_t>(offsetof(CpuContext, lr));
    regs.ctr = static_cast<uint32_t>(offsetof(CpuContext, ctr));
    regs.ca = static_cast<uint32_t>(offsetof(CpuContext, dragoon_ca));
    regs.gqr = static_cast<uint32_t>(offsetof(CpuContext, gqr));
    regs.reserve = static_cast<uint32_t>(offsetof(CpuContext, dragoon_reserve));
    regs.reserved = static_cast<uint32_t>(offsetof(CpuContext, dragoon_reserved));

    // Guarded 512 MiB contiguous window (0x80000000..0x9FFFFFFF) placed below 2 GiB when available,
    // aliasing MEM1/MEM2/Uncached/LockedCache via shared memfds and leaving WGP/MMIO PROT_NONE.
    g_useGuarded = false;
    g_guardedStart = nullptr;
    g_guardedLow = 0;
#if defined(__linux__)
    if (!useInterp && std::getenv("BRAWL_DRAGOON_NO_GUARDED") == nullptr) {
        const auto& fds = Memory::GetDragoonBackingFds();
        if (fds.mem1Data >= 0 && fds.mem1Dirty >= 0 && fds.mem2Data >= 0 && fds.mem2Dirty >= 0 && fds.lcData >= 0) {
            g_guarded = dragoon_guarded_new(0x20000000u, 0x80000000u);
            if (g_guarded) {
                uint8_t* const start = dragoon_guarded_start(g_guarded);
                const uint32_t low = dragoon_guarded_low(g_guarded);
                // Mark the whole 512 MiB window PROT_NONE first so unmapped holes (0x88.., 0x95..) fault safely.
                bool ok = (mprotect(start, 0x20000000u, PROT_NONE) == 0);
                const auto mapBank = [&](size_t off, size_t len, int fd) {
                    if (!ok) return;
                    void* p = mmap(start + off, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
                    if (p != start + off) ok = false;
                };
                // MEM1 cached (0x80..0x87) & uncached (0xC0..0xC7): 4 x 32 MiB mirrors.
                for (size_t m = 0; m < 4u; ++m) {
                    mapBank(m * Memory::kMem1BankSize, Memory::kMem1BankSize, fds.mem1Data);
                    mapBank(0x40000000u + m * Memory::kMem1BankSize, Memory::kMem1BankSize, fds.mem1Data);
                }
                // MEM2 cached (0x90..0x94) & uncached (0xD0..0xD4): 80 MiB.
                mapBank(0x10000000u, Memory::kMem2Size, fds.mem2Data);
                mapBank(0x50000000u, Memory::kMem2Size, fds.mem2Data);
                // Locked Cache (0xE0000000..0xE003FFFF): 256 KiB (0x4C..0x4E WGP/MMIO remains PROT_NONE).
                mapBank(0x60000000u, Memory::kLockedCacheSize, fds.lcData);

                if (ok) {
                    // Sanity-check shared aliasing against Emissary's lean window.
                    const auto checkAlias = [&](size_t gOff, size_t lOff) {
                        uint8_t* const gPtr = start + gOff;
                        uint8_t* const lPtr = MemoryInline::g_leanBase + lOff;
                        const uint8_t orig = *lPtr;
                        *gPtr = static_cast<uint8_t>(orig ^ 0xA5u);
                        const bool same = (*lPtr == static_cast<uint8_t>(orig ^ 0xA5u));
                        *gPtr = orig;
                        return same;
                    };
                    ok = checkAlias(0x00000000u, 0x00000000u) &&
                         checkAlias(0x10000000u, 0x10000000u) &&
                         checkAlias(0x60000000u, 0x20000000u);
                }
                if (ok) {
                    g_guardedStart = start;
                    g_guardedLow = (std::getenv("BRAWL_DRAGOON_NO_LOW") == nullptr) ? low : 0u;
                    g_useGuarded = true;
                } else {
                    dragoon_guarded_free(g_guarded);
                    g_guarded = nullptr;
                }
            }
        }
    }
#endif

    dragoon_marks dirty{};
    if (g_useGuarded) {
#if defined(__linux__)
        dirty.table = static_cast<int32_t>(kSparseDirtyOffset);
#endif
    } else {
        dirty.table = static_cast<int32_t>(MemoryInline::kLeanDirtyOffset);
    }
    dirty.shift = 6u;
    dirty.beyond = 0u;

    dragoon_pipe wgp{};
    wgp.mask = 0xFFFFF000ull;
    wgp.value = 0xCC008000ull;
    wgp.cur = static_cast<int32_t>(offsetof(CpuContext, dragoon_pipe_cur));
    wgp.end = static_cast<int32_t>(offsetof(CpuContext, dragoon_pipe_end));
    const bool usePipe = (std::getenv("BRAWL_DRAGOON_NO_PIPE") == nullptr);

    // Contiguous single-piece window (0x80000000..0x9FFFFFFF) enables Dragoon's bias(), wrap_safe_32(),
    // range-check & dirty-mark coalescing, guarded zero-check RAM loads/stores, forward_guarded, and low-memory addressing.
    dragoon_ppc_memory mem{};
    mem.check_mask = 0xE0000000u;
    mem.check_value = 0x80000000u;
    mem.offset_mask = 0x1FFFFFFFu;
    mem.load = DragoonSlowLoad;
    mem.store = DragoonSlowStore;
    mem.fast_store = DragoonFastStore;
    mem.pipe = usePipe ? &wgp : nullptr;
#if MKW_LEAN_DIRTY_MARKS
    mem.dirty = &dirty;
    mem.dirty_in_memory = !g_useGuarded;
#else
    mem.dirty = nullptr;
    mem.dirty_in_memory = false;
#endif
    mem.has_msr = true;
    mem.msr = static_cast<uint32_t>(offsetof(CpuContext, msr));
    mem.has_pending = true;
    mem.pending = static_cast<uint32_t>(offsetof(CpuContext, dragoon_irq_pending));
    mem.guarded = g_useGuarded;
    mem.low = g_guardedLow;

    const dragoon_compute estimates[2] = {DragoonFres, DragoonFrsqrte};
    if (useInterp) {
        const dragoon_fast_window lcWindow{0xE0000000u, 0x00040000u, 0x20000000};
        size_t chainCount = 0;
        const dragoon_interp_chain* chains = nullptr;
#if !defined(__EMSCRIPTEN__)
        if (std::getenv("BRAWL_DRAGOON_NO_CHAINS") == nullptr) {
            chains = dragoon_pplus_chains(&chainCount);
        }
#endif
        const dragoon_interp_options interpOpts{
            (std::getenv("BRAWL_DRAGOON_NO_LC_FAST") == nullptr) ? &lcWindow : nullptr,
            chains,
            chainCount,
#if defined(__APPLE__) && TARGET_OS_IPHONE
            kLinkStart,
            kLinkCount,
#endif
        };
#if defined(__APPLE__) && TARGET_OS_IPHONE
        // What the system gives an app differs: less, step by step, before the game can't start at all. Code without an
        // entry in the table still runs, one instruction at a time, but a hook there is never seen (WarnHook).
        dragoon_interp_options attempt = interpOpts;
        const std::pair<uint32_t, uint64_t> steps[] = {
            {kLinkCount, opts.memory}, {kLinkCountRam, kLeastCodeMemory}, {kLinkCountMem1, kLeastCodeMemory}};
        for (const auto& [count, memory] : steps) {
            attempt.link_count = count;
            g_linkCount = count;
            opts.memory = memory;
            errno = 0;
            g_engine = dragoon_ppc_interp_memory_new_ex(&opts, &regs, estimates, &mem, &attempt);
            const int error = errno;
            RT_LOGF("dragoon", "interpreter %s: %u MiB of address space for the table of 0x%08X-0x%08X, %u MiB for code%s%s\n",
                    g_engine ? "ready" : "refused", count >> 17, kLinkStart, kLinkStart + count * 4u - 1u,
                    static_cast<unsigned>(memory >> 20), g_engine ? "" : ": ", g_engine ? "" : std::strerror(error));
            if (g_engine) break;
        }
        RT_LOGF("dragoon", "%zu MiB left before the app's memory limit\n", os_proc_available_memory() >> 20);
        if (!g_engine) {
            throw std::runtime_error("The game needs more address space than iOS gives this app (96 MiB in two pieces "
                                     "were refused). Closing other apps does not help; the app may need the entitlement "
                                     "com.apple.developer.kernel.extended-virtual-addressing.");
        }
#else
        g_engine = dragoon_ppc_interp_memory_new_ex(&opts, &regs, estimates, &mem, &interpOpts);
#endif
    } else {
        g_engine = dragoon_ppc_memory_new(&opts, &regs, estimates, &mem);
    }
    if (!g_engine) {
        throw std::runtime_error(useInterp ? "[dragoon] dragoon_ppc_interp_memory_new_ex failed"
                                           : "[dragoon] dragoon_ppc_memory_new failed");
    }

    dragoon_hook_stop(g_engine, kReturnSentinel, kReasonReturn);

    const bool noG3dCalc = (std::getenv("BRAWL_DRAGOON_NO_G3D_CALC") != nullptr);
    const bool noMtx = (std::getenv("BRAWL_DRAGOON_NO_MTX") != nullptr);
    const bool noLcHooks = (std::getenv("BRAWL_DRAGOON_NO_LC_HOOKS") != nullptr);
    const bool noMemcpy = (std::getenv("BRAWL_DRAGOON_NO_MEMCPY") != nullptr);
    const auto nativeNeedsFloatCr = [](const TranslatedFunctionInfo* info) -> bool {
        if (!info || !info->name) return true;
        const uint32_t a = info->address;
        if (a == 0x801A5414u ||  // G3dCalc_CalcSkinning (integer/memory/PSMTX only)
            a == 0x801E1364u ||  // OSResumeThread_HLE
            a == 0x801E15FCu ||  // OSSuspendThread_HLE
            a == 0x801E187Cu ||  // OSWakeupThread_HLE
            a == 0x801D68F8u ||  // OSSetAlarm_HLE
            a == 0x8020AB58u ||  // NANDWrite_HLE
            a == 0x80213090u ||  // NAND_IOS_Ioctlv_Entry_HLE
            a == 0x801F0A30u ||  // GX__DrawDone_HLE
            a == 0x801F1D24u ||  // GX__CopyDisp_HLE
            a == 0x801FEC04u ||  // AIInitDMA_HLE
            a == 0x801DE1BCu ||  // OS__ReceiveMessage_HLE
            a == 0x801DE0F4u ||  // OS__SendMessage_HLE
            a == 0x801E892Cu ||  // VIWaitForRetrace_HLE
            a == 0x801E99C4u ||  // VISetNextFrameBuffer_HLE
            a == 0x80215FC4u ||  // PAD__Read_HLE
            a == 0x801FC228u) {  // DVDCompareDiskID_HLE
            return false;
        }
        return true;
    };
    const auto nativeCanYield = [](const TranslatedFunctionInfo* info) -> bool {
        if (!info) return true;
        const uint32_t a = info->address;
        if (a == 0x801A3D68u ||  // G3dCalc_CalcViewLC
            a == 0x801A5414u ||  // G3dCalc_CalcSkinning
            a == 0x8020AB58u ||  // NANDWrite_HLE
            a == 0x80213090u ||  // NAND_IOS_Ioctlv_Entry_HLE
            a == 0x801F1D24u ||  // GX__CopyDisp_HLE
            a == 0x801FEC04u ||  // AIInitDMA_HLE
            a == 0x801E99C4u ||  // VISetNextFrameBuffer_HLE
            a == 0x80215FC4u ||  // PAD__Read_HLE
            a == 0x801FC228u) {  // DVDCompareDiskID_HLE
            return false;
        }
        return true;
    };

    // Helper to register inline hooks with explicit state read/write ranges (skips syncing untouched FPRs/CRs).
    const auto installHookRanges = [](uint32_t addr, dragoon_replacement fn, void* user,
                                      const dragoon_state_range* reads, size_t readCount,
                                      const dragoon_state_range* writes, size_t writeCount) {
#if defined(__EMSCRIPTEN__)
        (void)reads;
        (void)readCount;
        (void)writes;
        (void)writeCount;
        dragoon_hook_call(g_engine, addr, fn, user);
#else
        dragoon_hook_call_ranges(g_engine, addr, fn, user, reads, readCount, writes, writeCount);
#endif
    };
    const auto kRangeLr = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, lr)), 4u};
    const auto kRangeR3 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, gpr[3])), 4u};
    const auto kRangeR4 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, gpr[4])), 4u};
    const auto kRangeR6 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, gpr[6])), 4u};
    const auto kRangeR3_5 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, gpr[3])), 12u};
    const auto kRangeGprs = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, gpr)),
                                                static_cast<uint32_t>(sizeof(CpuContext::gpr))};
    const auto kRangeCtr = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, ctr)), 4u};
    const auto kRangeCr0 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_cr[0])), 8u};
    const auto kRangeCrs = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_cr)),
                                               static_cast<uint32_t>(sizeof(CpuContext::dragoon_cr))};
    const auto kRangeCa = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_ca)), 4u};
    const auto kRangeF1 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_fpr[1])), 16u};
    const auto kRangeF2 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_fpr[2])), 16u};
    const auto kRangeF1_6 = dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_fpr[1])), 6u * 16u};
    const auto kRangeF29_31 =
        dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, dragoon_fpr[29])), 3u * 16u};

    const dragoon_state_range kNoopReads[] = {kRangeLr};
    const dragoon_state_range kEmptyRange[] = {{0u, 0u}};
    const dragoon_state_range kRetR3Writes[] = {kRangeR3};
    const dragoon_state_range kRestoreIntReads[] = {kRangeR3, kRangeLr};
    const dragoon_state_range kLcReads[] = {kRangeR3_5, kRangeLr};
    const dragoon_state_range kLcLoadWrites[] = {kRangeR4, kRangeR6};
    const dragoon_state_range kLcStoreWrites[] = {kRangeR3, kRangeR6};
    const dragoon_state_range kIntGprReads[] = {kRangeGprs, kRangeLr, kRangeCtr};
    const dragoon_state_range kFloatGxReads[] = {kRangeGprs, kRangeLr, kRangeCtr, kRangeF1_6};
    const dragoon_state_range kFloatGxWrites[] = {kRangeGprs, kRangeLr, kRangeCtr, kRangeF1};
    const dragoon_state_range kSaveCtxReads[] = {kRangeGprs, kRangeLr, kRangeCtr, kRangeCrs, kRangeCa};
    const dragoon_state_range kSaveCtxWrites[] = {
        dragoon_state_range{static_cast<uint32_t>(offsetof(CpuContext, gpr[0])), 4u}, kRangeR3};

    const auto installMtxHook = [&](uint32_t addr, dragoon_replacement fn, bool syncCr0, bool syncCa) {
        dragoon_state_range writes[5];
        size_t wn = 0;
        writes[wn++] = kRangeGprs;
        writes[wn++] = kRangeCtr;
        if (syncCr0) writes[wn++] = kRangeCr0;
        if (syncCa) writes[wn++] = kRangeCa;
        installHookRanges(addr, fn, nullptr, kIntGprReads, 3u, writes, wn);
    };
    const auto installFpLeafHook = [&](uint32_t addr, dragoon_replacement fn, bool readF1, bool writeF1, bool writeF2,
                                       bool syncCr0, bool syncCa, bool readF29_31 = false) {
        dragoon_state_range reads[5];
        size_t rn = 0;
        reads[rn++] = kRangeGprs;
        reads[rn++] = kRangeLr;
        reads[rn++] = kRangeCtr;
        if (readF1) reads[rn++] = kRangeF1;
        if (readF29_31) reads[rn++] = kRangeF29_31;
        dragoon_state_range writes[6];
        size_t wn = 0;
        writes[wn++] = kRangeGprs;
        writes[wn++] = kRangeCtr;
        if (writeF1) writes[wn++] = kRangeF1;
        if (writeF2) writes[wn++] = kRangeF2;
        if (syncCr0) writes[wn++] = kRangeCr0;
        if (syncCa) writes[wn++] = kRangeCa;
        installHookRanges(addr, fn, nullptr, reads, rn, writes, wn);
    };

    // Install Dragoon hooks for every registered native HLE override.
    // Verified pure leaf HLEs use dragoon_hook_call_ranges (no dragoon_run exit, no mutex, minimal register sync).
    const auto natives = TranslatedFunctionRegistry::AllRegisteredNatives();
    size_t installed = 0;
    size_t inlineHooks = 0;
    {
        std::lock_guard<std::mutex> lock(g_hooksMutex);
        for (const TranslatedFunctionInfo* info : natives) {
            if (!info || !info->rawCpuInvoker) continue;
            const uint32_t addr = info->address;
            if (noG3dCalc && (addr == 0x801A3D68u || addr == 0x801A5414u)) {
                continue;
            }
            if (IsLeafNoopHle(addr)) {
                installHookRanges(addr, DragoonNoopHook, nullptr, kNoopReads, 1u, kEmptyRange, 0u);
                ++inlineHooks;
            } else if (addr == 0x801DCF10u) {
                installHookRanges(addr, DragoonOsDisableIntHook, nullptr, kNoopReads, 1u, kRetR3Writes, 1u);
                ++inlineHooks;
            } else if (addr == 0x801DCF24u) {
                installHookRanges(addr, DragoonOsEnableIntHook, nullptr, kNoopReads, 1u, kRetR3Writes, 1u);
                ++inlineHooks;
            } else if (addr == 0x801DCF38u) {
                installHookRanges(addr, DragoonOsRestoreIntHook, nullptr, kRestoreIntReads, 2u, kRetR3Writes, 1u);
                ++inlineHooks;
            } else if (addr == 0x80202A58u) {
                installHookRanges(addr, DragoonAxfxInlineHook<AXFXReverbHiExpCallback_TryInline>, nullptr, kIntGprReads,
                                  3u, kIntGprReads, 3u);
                ++inlineHooks;
            } else if (addr == 0x80203A10u) {
                installHookRanges(addr, DragoonAxfxInlineHook<AXFXDelayCallback_TryInline>, nullptr, kIntGprReads, 3u,
                                  kIntGprReads, 3u);
                ++inlineHooks;
            } else if (addr == 0x801E1B34u) {
                installHookRanges(addr, DragoonOsGetTimeHook, const_cast<TranslatedFunctionInfo*>(info), kIntGprReads,
                                  3u, kIntGprReads, 3u);
                ++inlineHooks;
            } else if (addr == 0x801DEBB4u) {
                installHookRanges(addr, DragoonOsLockMutexHook, const_cast<TranslatedFunctionInfo*>(info), kIntGprReads,
                                  3u, kIntGprReads, 3u);
                ++inlineHooks;
            } else if (addr == 0x801DEC90u) {
                installHookRanges(addr, DragoonOsUnlockMutexHook, const_cast<TranslatedFunctionInfo*>(info),
                                  kIntGprReads, 3u, kIntGprReads, 3u);
                ++inlineHooks;
            } else if (IsLeafFloatGxHle(addr)) {
                installHookRanges(addr, DragoonLeafFloatHook, const_cast<TranslatedFunctionInfo*>(info), kFloatGxReads,
                                  4u, kFloatGxWrites, 4u);
                ++inlineHooks;
            } else if (IsLeafIntHle(info)) {
                installHookRanges(addr, DragoonLeafIntHook, const_cast<TranslatedFunctionInfo*>(info), kIntGprReads, 3u,
                                  kIntGprReads, 3u);
                ++inlineHooks;
            } else {
                HookSlot& slot = GetOrCreateSlotLocked(addr);
                slot.kind = HookKind::NativeHle;
                slot.nativeInfo = info;
                slot.syncFloatCr = nativeNeedsFloatCr(info);
                slot.canYield = nativeCanYield(info);
                slot.active = true;
                SyncSlotLocked(slot);
            }
            ++installed;
        }
    }

    // Inline Locked-Cache DMA helpers (ut::LC::StoreBlocks, LCLoadBlocks, LCStoreBlocks),
    // OSGetTick, PPCMfhid2, LCQueueLength/Wait, OSSaveContext, and SIMD PSMTX* routines.
    if (!noLcHooks) {
        installHookRanges(0x8015D8BCu, DragoonLcStoreBlocksHook, nullptr, kLcReads, 2u, kLcStoreWrites, 2u);
        installHookRanges(0x801D7950u, DragoonLcLoadBlocksHook, nullptr, kLcReads, 2u, kLcLoadWrites, 2u);
        installHookRanges(0x801D7974u, DragoonLcStoreBlocksHook, nullptr, kLcReads, 2u, kLcStoreWrites, 2u);
        installHookRanges(0x801D7AD8u, DragoonLcQueueLengthHook, nullptr, kNoopReads, 1u, kRetR3Writes, 1u);
        installHookRanges(0x801D7AE4u, DragoonLcQueueWaitHook, nullptr, kNoopReads, 1u, kEmptyRange, 0u);
        inlineHooks += 5u;
    }
    installHookRanges(0x801D5134u, DragoonPpcMfhid2Hook, nullptr, kNoopReads, 1u, kRetR3Writes, 1u);
    installHookRanges(0x801E1B4Cu, DragoonOsGetTickHook, nullptr, kNoopReads, 1u, kRetR3Writes, 1u);
    installHookRanges(0x801D8034u, DragoonOsSaveContextHook, nullptr, kSaveCtxReads, 5u, kSaveCtxWrites, 2u);
    inlineHooks += 3u;
    if (!noMtx) {
        installMtxHook(0x801EC184u, DragoonMtxInlineHook<0x801EC184u, BrawlMtx_TryPSMTXCopy, false>, false, false);
        installMtxHook(0x801EC1B8u, DragoonMtxInlineHook<0x801EC1B8u, BrawlMtx_TryPSMTXConcat, false>, false, false);
        installMtxHook(0x801EC284u, DragoonMtxInlineHook<0x801EC284u, BrawlMtx_TryPSMTXConcatArray, false>, false,
                       false);
        installMtxHook(0x801EC41Cu, DragoonMtxInlineHook<0x801EC41Cu, BrawlMtx_TryPSMTXInverse, true>, true, false);
        inlineHooks += 4u;
    }
    if (!noMemcpy) {
        installMtxHook(0x80004338u, DragoonMtxInlineHook<0x80004338u, G3dCalc_TryMemcpy, true, true>, true, true);
        installMtxHook(0x80004388u, DragoonMtxInlineHook<0x80004388u, G3dCalc_TryFillMem, false, false>, false, false);
        installMtxHook(0x80162C04u, DragoonMtxInlineHook<0x80162C04u, G3dCalc_TryMtx44Copy, false, false>, false,
                       false);
        inlineHooks += 3u;
    }

    // Extra HLEs (CHR keyframe readers, Havok/Brawl game natives, fdlibm sqrt/tan, camera/light
    // helpers): left unhooked for the fast x86-64 JIT, high-ROI under the interpreter.
    const bool enableInterpHles =
        (useInterp && std::getenv("BRAWL_DRAGOON_NO_INTERP_HLES") == nullptr) ||
        (std::getenv("BRAWL_DRAGOON_INTERP_HLES") != nullptr);
    if (enableInterpHles) {
        if (!noG3dCalc) {
            installFpLeafHook(
                0x801943DCu,
                DragoonFpLeafInlineHook<0x801943DCu, G3dCalc_TryKeyFVS32, true, true, true, false, false, false>, true,
                true, false, false, false);
            installFpLeafHook(
                0x8019426Cu,
                DragoonFpLeafInlineHook<0x8019426Cu, G3dCalc_TryKeyFVS48, true, true, true, false, false, false>, true,
                true, false, false, false);
            installFpLeafHook(
                0x80194140u,
                DragoonFpLeafInlineHook<0x80194140u, G3dCalc_TryKeyFVS96, true, true, true, false, false, false>, true,
                true, false, false, false);
            installMtxHook(0x801A7DBCu, DragoonMtxInlineHook<0x801A7DBCu, G3dCalc_TryCameraMtx, false, false>, false,
                           false);
            installFpLeafHook(
                0x801B6708u,
                DragoonFpLeafInlineHook<0x801B6708u, G3dCalc_TryLightSettingCopy, false, true, false, false, false,
                                        false>,
                false, true, false, false, false);
            installMtxHook(0x801A0DD8u, DragoonMtxInlineHook<0x801A0DD8u, G3dCalc_TryLightSlot, false, false>, false,
                           false);
            installFpLeafHook(
                0x801A7FC8u,
                DragoonFpLeafInlineHook<0x801A7FC8u, G3dCalc_TryEnvTexMtx, false, true, true, true, false, false>,
                false, true, true, false, false);
            inlineHooks += 7u;
        }
        if (!noMtx) {
            installFpLeafHook(
                0x80400AB8u,
                DragoonFpLeafInlineHook<0x80400AB8u, BrawlMtx_TryTan, true, true, false, false, false, false>, true,
                true, false, false, false);
            inlineHooks += 1u;
        }
        if (std::getenv("BRAWL_DRAGOON_NO_GAME_NATIVES") == nullptr) {
            installFpLeafHook(
                0x80284F2Cu,
                DragoonFpLeafInlineHook<0x80284F2Cu, GameNat_TryQsFromMatrix, false, true, true, true, true, true>,
                false, true, true, true, true);
            installFpLeafHook(
                0x8028526Cu,
                DragoonFpLeafInlineHook<0x8028526Cu, GameNat_TryQsSetMul, false, true, true, true, false, false>, false,
                true, true, false, false);
            installFpLeafHook(
                0x80284DB0u,
                DragoonFpLeafInlineHook<0x80284DB0u, GameNat_TryQsToMatrix, false, true, true, true, false, true>,
                false, true, true, false, true);
            installFpLeafHook(
                0x8032EB5Cu,
                DragoonFpLeafInlineHook<0x8032EB5Cu, GameNat_TrySyncModelSpace, false, true, true, true, false, false>,
                false, true, true, false, false);
            installFpLeafHook(
                0x80400B48u,
                DragoonFpLeafInlineHook<0x80400B48u, GameNat_TryIeeeSqrt, true, true, false, false, false, false>, true,
                true, false, false, false);
            installFpLeafHook(
                0x80284FECu,
                DragoonFpLeafInlineHook<0x80284FECu, GameNat_TryQsSetInverse, false, true, true, true, false, false>,
                false, true, true, false, false);
            installFpLeafHook(
                0x802855F0u,
                DragoonFpLeafInlineHook<0x802855F0u, GameNat_TryQsMulInverseMul, false, true, true, true, false, true>,
                false, true, true, false, true);
            installFpLeafHook(
                0x8003E6DCu,
                DragoonFpLeafInlineHook<0x8003E6DCu, GameNat_TryMtScale, false, true, true, true, false, false, true>,
                false, true, true, false, false, true);
            inlineHooks += 8u;
        }
    }

    if (std::getenv("BRAWL_DRAGOON_SEEN") != nullptr) {
        dragoon_seen(g_engine, 0x80000000u, 0x01800000u / 4u);
    }

    SyncRuntimeHooks();

    SnapshotPristineDolGuards();

    // Ensure rollback memory saves/restores track and check only modified guest code lines.
    BrawlDirtyMemory::consumingMarks = [](uint32_t seq) { CheckDirtyCodeImpl(seq); };
    BrawlDirtyMemory::restoredMarks = [](uint32_t snapshotSeq) { OnMarksRestored(snapshotSeq); };
    BrawlDirtyMemory::restoringMarks = [](uint32_t snapshotSeq) {
        t_pendingRestoreSeq = snapshotSeq;
        t_hasPendingRestore = true;
    };
    BrawlDirtyMemory::restoredWritten = []() {
        if (t_hasPendingRestore) {
            t_hasPendingRestore = false;
            OnMarksRestored(t_pendingRestoreSeq);
        }
    };
    BrawlDirtyMemory::recheckUntrackedMark = [](uint32_t mark) {
        if (!g_engine || !MemoryInline::g_leanBase) return;
        const uint32_t canonPage = (mark << 6) & ~0xFFFu;
        const uint32_t pageIdx = canonPage >> 12;
        if (CodePage* const page = g_codePageByIdx[pageIdx].load(std::memory_order_acquire)) {
            const uint32_t lineIdx = mark & 63u;
            if ((page->codeLineMask.load(std::memory_order_relaxed) & (1ull << lineIdx)) != 0u) {
                if (t_inGeckoPass) {
                    t_deferredCodeMarks.push_back(mark);
                    return;
                }
                const uint32_t off = lineIdx << 6;
                const uint8_t* const guest = MemoryInline::g_leanBase + canonPage + off;
                if (std::memcmp(guest, page->shadow + off, 64u) != 0) {
                    std::memcpy(page->shadow + off, guest, 64u);
                    const uint32_t lineAddr = page->guestAddr + off;
                    RefreshPristineDolGuards(lineAddr, 64u);
                    dragoon_check(g_engine, lineAddr, 64u);
                }
            }
        }
    };

    // Precompile the DOL entry point so boot starts warm.
    const uint64_t entryPc = DolEntryPoint();
    const uint32_t defaultGqr[8] = {};
    dragoon_precompile(g_engine, &entryPc, 1u, defaultGqr);

    RT_LOG(RT_TAG_RUNTIME) << "[dragoon] Engine initialized (" << installed << " HLE hooks, " << inlineHooks
                           << " inline call hooks, " << (opts.memory >> 20) << " MiB code cache, " << opts.threads
                           << " compiler threads, guarded=" << (g_useGuarded ? 1 : 0)
                           << ", low=0x" << std::hex << g_guardedLow << std::dec
                           << ", liveness=" << opts.liveness
                           << ", isolated=" << (opts.isolated ? 1 : 0)
                           << ", pipe=" << (usePipe ? 1 : 0) << ")" << std::endl;
}

void Shutdown() {
    if (!g_engine) return;
    if (g_diag) {
        LogStats();
    }
    dragoon_free(g_engine);
    g_engine = nullptr;
    if (g_guarded) {
        dragoon_guarded_free(g_guarded);
        g_guarded = nullptr;
        g_guardedStart = nullptr;
        g_guardedLow = 0;
        g_useGuarded = false;
    }
}

void ResetForNewSession() {
    Shutdown();  // its compiler threads, which note code pages, end here
    {
        std::lock_guard<std::mutex> lock(g_codePagesMutex);
        const size_t count = g_codePageCount.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; ++i) {
            g_codePageByIdx[g_codePageMeta[i].pageIdx].store(nullptr, std::memory_order_release);
        }
        g_codePageCount.store(0, std::memory_order_release);
        g_codePageByCanon.clear();
        g_codePagesOwned.clear();
    }
    g_trackedCodeMeta.clear();
    g_trackedCacheEpoch = 0;
    g_trackedCacheCount = 0;
    {
        std::lock_guard<std::mutex> lock(g_dirtyHistoryMutex);
        g_dirtyCodeHistory.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_hooksMutex);
        const size_t count = g_hookSlotCount.load(std::memory_order_relaxed);
        g_hookSlotCount.store(0, std::memory_order_release);
        for (size_t i = 0; i < count; ++i) g_hookSlots[i] = HookSlot{};
        g_hookByAddr.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_rangesMutex);
        g_dolTextRanges.clear();
    }
    ForgetPristineDolGuards();
}

void RunCall(CpuContext* ctx, uint32_t target) {
    RunEngineLoop(ctx, target, /*startOriginal=*/false, /*setReturnSentinel=*/true);
}

void RunOriginal(CpuContext* ctx, uint32_t target) {
    RunEngineLoop(ctx, target, /*startOriginal=*/true, /*setReturnSentinel=*/true);
}

void RunJump(CpuContext* ctx, uint32_t target) {
    RunEngineLoop(ctx, target, /*startOriginal=*/false, /*setReturnSentinel=*/false);
}

uint64_t CheckCode(uint32_t start, uint32_t bytes) {
    if (!g_engine || bytes == 0u) return 0;
    return dragoon_check(g_engine, start, bytes);
}

uint64_t InvalidateCode(uint32_t start, uint32_t bytes) {
    if (!g_engine || bytes == 0u) return 0;
    RefreshShadowRange(start, bytes);
    return dragoon_invalidate(g_engine, start, bytes);
}

void Flush() {
    if (!g_engine) return;
    {
        std::lock_guard<std::mutex> lock(g_codePagesMutex);
        if (MemoryInline::g_leanBase) {
            for (const auto& p : g_codePagesOwned) {
                std::memcpy(p->shadow, MemoryInline::g_leanBase + p->canonAddr, 4096u);
            }
        }
    }
    dragoon_flush(g_engine);
}

void CheckAllCode() {
    if (!g_engine) return;
    CheckDirtyCodeImpl(0u);
}

void SyncOutlineHooks() {
    if (!g_engine) return;
    const bool enable = aurora_get_outlines_on() || aurora_get_shading() != 0;
    struct Entry { uint32_t addr; uint8_t pass; };
    static constexpr Entry kEntries[4] = {
        {0x801AE668u, 0u},
        {0x801B21E8u, 0u},
        {0x801B1F50u, 1u},
        {0x801B2078u, 2u},
    };
    std::lock_guard<std::mutex> lock(g_hooksMutex);
    for (const auto& e : kEntries) {
        HookSlot& slot = GetOrCreateSlotLocked(e.addr);
        if (slot.active && slot.kind == HookKind::NativeHle) continue;
        slot.kind = HookKind::OutlineDraw;
        slot.outlinePass = e.pass;
        slot.active = enable;
        SyncSlotLocked(slot);
    }
}

void SyncRuntimeHooks() {
    if (!g_engine) return;
    const bool core = BrawlOnlineCore::Enabled();
    const bool rollback = core || (std::getenv("BRAWL_ROLLBACK_INPUT") != nullptr) ||
                          (std::getenv("BRAWL_ROLLBACK_LIVE") != nullptr) ||
                          (std::getenv("BRAWL_ONLINE_IPC") != nullptr);
    std::lock_guard<std::mutex> lock(g_hooksMutex);
    InstallPcHookLocked(0x80949BC0u, HookKind::PcBrawlOnlineStage, rollback);
    InstallPcHookLocked(0x809435F0u, HookKind::PcSeedCrossplayStage, rollback);
    InstallPcHookLocked(0x800171B4u, HookKind::PcRollbackLoopTop, rollback);
    InstallPcHookLocked(0x80017504u, HookKind::PcOnlineFrameEnd, core);
    InstallPcHookLocked(0x80017508u, HookKind::PcRollbackLoopEnd, rollback);
    InstallPcHookLocked(0x800172D0u, HookKind::PcRollbackLoopFix1, rollback);
    InstallPcHookLocked(0x8001730Cu, HookKind::PcRollbackLoopFix2, rollback);
    InstallPcHookLocked(0x801C9AACu, HookKind::PcOnlineSound, core);
    InstallPcHookLocked(0x801C9B54u, HookKind::PcOnlineSound, core);
    InstallPcHookLocked(0x801C9BFCu, HookKind::PcOnlineSound, core);
    InstallPcHookLocked(0x801C9C70u, HookKind::PcOnlineSound, core);
    InstallPcHookLocked(0x801BC684u, HookKind::PcOnlineSound, core);
    InstallPcHookLocked(0x80017618u, HookKind::PcRollbackRun, rollback && !core);
    InstallPcHookLocked(0x8002A210u, HookKind::PcRollbackUpdateSystem, rollback && !core);
    InstallPcHookLocked(0x80029438u, HookKind::PcRollbackAnchorPads, rollback);
    InstallPcHookLocked(0x800018A8u, HookKind::PcGeckoHandler, true);
    InstallPcHookLocked(0x801A64B0u, HookKind::G3dNativeDraw, g_mkwNativeHook[0] != nullptr);
    if (auto it = g_hookByAddr.find(0x800018A8u); it != g_hookByAddr.end()) {
        g_hookSlots[it->second].canYield = false;
    }
    for (uint32_t fastPc : {0x801A64B0u, 0x800172D0u, 0x8001730Cu,
                            0x801C9AACu, 0x801C9B54u, 0x801C9BFCu, 0x801C9C70u, 0x801BC684u}) {
        if (auto it = g_hookByAddr.find(fastPc); it != g_hookByAddr.end()) {
            g_hookSlots[it->second].syncFloatCr = false;
            g_hookSlots[it->second].canYield = false;
        }
    }
    // In deterministic mode, GXBegin never pumps deferred VI callbacks and is a pure leaf HLE.
    if (DetClock::Enabled()) {
        if (const auto* info = TranslatedFunctionRegistry::FindByAddressPtr(0x801F1088u);
            info && info->rawCpuInvoker) {
            dragoon_hook_call(g_engine, 0x801F1088u, DragoonLeafIntHook, const_cast<TranslatedFunctionInfo*>(info));
        }
    }
}

void LogStats() {
    if (!g_engine) return;
    const dragoon_stats s = dragoon_get_stats(g_engine);
    RT_LOGF(RT_TAG_RUNTIME,
            "[dragoon] stats: regions=%llu insns=%llu code=%.2f MiB tables=%.2f MiB "
            "compile=%.1f ms longest=%.2f ms entered=%llu late=%llu (%.1f ms) "
            "changed=%llu context=%llu flushes=%llu interpret=%llu hooks=%llu "
            "slowLoad=%llu slowStore=%llu fifoSlow=%llu\n",
            static_cast<unsigned long long>(s.regions),
            static_cast<unsigned long long>(s.instructions),
            s.code / (1024.0 * 1024.0),
            s.tables / (1024.0 * 1024.0),
            s.nanoseconds / 1e6,
            s.longest / 1e6,
            static_cast<unsigned long long>(s.entered),
            static_cast<unsigned long long>(s.late),
            s.late_nanoseconds / 1e6,
            static_cast<unsigned long long>(s.changed),
            static_cast<unsigned long long>(s.context),
            static_cast<unsigned long long>(s.flushes),
            static_cast<unsigned long long>(g_diagInterpret.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_diagHooks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_diagSlowLoads.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_diagSlowStores.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_diagFifoStores.load(std::memory_order_relaxed)));
    if (g_diag) {
        RT_LOGF(RT_TAG_RUNTIME,
                "[dragoon] gecko=%llu (%.1f ms) checkDirty=%llu (dirtyLines=%llu, changed=%llu, %.1f ms, pages=%zu) "
                "slow[lc=%llu uncached=%llu mmio=%llu unmapped=%llu]\n",
                static_cast<unsigned long long>(g_diagGeckoCalls.load(std::memory_order_relaxed)),
                g_diagGeckoNs.load(std::memory_order_relaxed) / 1e6,
                static_cast<unsigned long long>(g_diagCheckDirtyCalls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_diagCheckDirtyLines.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_diagCheckDirtyChanged.load(std::memory_order_relaxed)),
                g_diagCheckDirtyNs.load(std::memory_order_relaxed) / 1e6,
                g_codePageCount.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(g_diagSlowLc.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_diagSlowUncached.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_diagSlowMmio.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_diagSlowUnmapped.load(std::memory_order_relaxed)));
        {
            std::lock_guard<std::mutex> lock(g_diagInterpMutex);
            std::vector<std::pair<uint64_t, uint32_t>> top;
            for (const auto& [key, count] : g_diagInterpOps) top.emplace_back(count, key);
            std::sort(top.rbegin(), top.rend());
            for (size_t i = 0; i < std::min<size_t>(15, top.size()); ++i) {
                const uint32_t key = top[i].second;
                if (key >= (1u << 22)) {
                    RT_LOGF(RT_TAG_RUNTIME, "[dragoon] interp op=%u xo=%u spr=%u count=%llu sample_pc=0x%08X\n",
                            key >> 22, (key >> 12) & 1023u, key & 0xFFFu, static_cast<unsigned long long>(top[i].first),
                            g_diagInterpSamplePc[key]);
                } else {
                    RT_LOGF(RT_TAG_RUNTIME, "[dragoon] interp op=%u xo=%u count=%llu sample_pc=0x%08X\n",
                            key >> 16, key & 0xFFFFu, static_cast<unsigned long long>(top[i].first),
                            g_diagInterpSamplePc[key]);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_hooksMutex);
            std::vector<std::pair<uint64_t, uint32_t>> top;
            for (const auto& [addr, count] : g_diagHookCounts) top.emplace_back(count, addr);
            std::sort(top.rbegin(), top.rend());
            for (size_t i = 0; i < std::min<size_t>(20, top.size()); ++i) {
                const auto it = g_hookByAddr.find(top[i].second);
                const char* name = (it != g_hookByAddr.end() && g_hookSlots[it->second].nativeInfo &&
                                    g_hookSlots[it->second].nativeInfo->name)
                                       ? g_hookSlots[it->second].nativeInfo->name
                                       : "pc_hook";
                RT_LOGF(RT_TAG_RUNTIME, "[dragoon] hook 0x%08X (%s) count=%llu\n",
                        top[i].second, name, static_cast<unsigned long long>(top[i].first));
            }
        }
    }
}

}  // namespace DragoonBackend
