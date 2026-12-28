// Runtime glue for Emissary-Dragoon (MKW_DRAGOON=1).
// Bridges Emissary's native HLE bodies (g3d_native, g3d_calc, mtx, axfx_native, gecko_handler)
// to Dragoon's execution engine and pristine-DOL mod-patch guard tracking.

#include "abi_bridge.h"
#include "brawl_online_core.h"
#include "dragoon_backend.h"
#include "guest_code_patch.h"
#include "guest_float_abi.h"
#include "memory.h"
#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

// Forward declarations of Emissary MKW_NATIVE_BODY functions compiled into WiiCompiled.
extern "C" {
void BrawlGecko_CodeHandler(CpuContext* ctx);
void BrawlMtx_PSMTXCopy(CpuContext* ctx);
void BrawlMtx_PSMTXConcat(CpuContext* ctx);
void BrawlMtx_PSMTXConcatArray(CpuContext* ctx);
void BrawlMtx_PSMTXInverse(CpuContext* ctx);
void G3dCalc_CalcSkinning(CpuContext* ctx);
void G3dCalc_CalcViewLC(CpuContext* ctx);
void G3dCalc_LCStoreBlocks(CpuContext* ctx);
void G3dCalc_KeyFVS32(CpuContext* ctx);
void G3dCalc_KeyFVS48(CpuContext* ctx);
void G3dCalc_Mtx44Copy(CpuContext* ctx);
void G3dCalc_CameraMtx(CpuContext* ctx);
void G3dCalc_LightSettingCopy(CpuContext* ctx);
void G3dCalc_Memcpy(CpuContext* ctx);
void G3dCalc_EnvTexMtx(CpuContext* ctx);
void AxfxJoin_AXFXReverbHiInit(CpuContext* ctx);
void AxfxJoin_AXFXReverbHiShutdown(CpuContext* ctx);
void AxfxJoin_AXFXReverbHiSettings(CpuContext* ctx);
void AxfxJoin_AXFXReverbHiExpInit(CpuContext* ctx);
void AxfxJoin_AXFXReverbHiExpSettings(CpuContext* ctx);
void AxfxJoin_AXFXReverbHiExpShutdown(CpuContext* ctx);
void AxfxJoin_AXFXDelayInit(CpuContext* ctx);
void AxfxJoin_AXFXDelaySettings(CpuContext* ctx);
void AxfxJoin_AXFXDelayShutdown(CpuContext* ctx);
void AxfxJoin_AXRegisterAuxACallback(CpuContext* ctx);
void AxfxJoin_AXRegisterAuxBCallback(CpuContext* ctx);
void AxfxJoin_AXRegisterAuxCCallback(CpuContext* ctx);
void AxfxJoin_AXAuxInit(CpuContext* ctx);
}  // extern "C"

// Sorted ascending table of every DOL function whose pristine bytes are guarded for
// g3d_native, g3d_calc, mtx, axfx_native, and gecko_handler.
extern "C" {
extern const uint32_t g_mkwGuardedFunctionStarts[] = {
    0x800018A8u, 0x80004338u, 0x80004388u, 0x8002DC74u, 0x8002E578u, 0x8003E6DCu,
    0x8015D8BCu, 0x80162798u, 0x80162C04u,
    0x8018EDA4u, 0x8018EDF8u, 0x8018F2ECu, 0x8018F3C8u, 0x8018FF6Cu, 0x80190044u,
    0x8019092Cu, 0x80190AA8u, 0x80190AD8u, 0x80191170u, 0x80191190u, 0x8019163Cu,
    0x80191670u, 0x80191CF0u, 0x801923B0u, 0x80192710u, 0x801927E0u, 0x801928B0u,
    0x80194140u, 0x8019426Cu, 0x801943DCu, 0x8019DA9Cu, 0x8019DB1Cu, 0x8019DB4Cu,
    0x8019DBBCu, 0x8019DE54u, 0x8019DEB0u, 0x8019DF2Cu, 0x8019DFACu, 0x8019EB3Cu,
    0x8019ECA0u, 0x8019F150u, 0x8019F1C0u, 0x8019F428u, 0x8019F574u, 0x8019F740u,
    0x8019F950u, 0x8019F9FCu, 0x8019FAA8u, 0x8019FB60u, 0x8019FD30u, 0x801A045Cu,
    0x801A04ECu, 0x801A0798u, 0x801A093Cu, 0x801A0C84u, 0x801A0DD8u, 0x801A0E7Cu,
    0x801A0F7Cu, 0x801A12ACu, 0x801A1A48u, 0x801A3D68u, 0x801A4D08u, 0x801A5414u,
    0x801A56F0u, 0x801A5C0Cu, 0x801A5DD4u, 0x801A5F1Cu, 0x801A60E8u, 0x801A6208u,
    0x801A6378u, 0x801A64B0u, 0x801A66D8u, 0x801A6714u, 0x801A6778u, 0x801A6D34u,
    0x801A72F0u, 0x801A7DBCu, 0x801A7FC8u, 0x801B5DC0u, 0x801B5F34u, 0x801B6708u,
    0x801D50A0u, 0x801D7AE4u, 0x801EC158u, 0x801EC184u, 0x801EC1B8u, 0x801EC284u,
    0x801EC41Cu, 0x801ECBF0u, 0x801F45A8u, 0x801FF764u, 0x801FFE28u, 0x801FFE8Cu,
    0x801FFEF0u, 0x80202620u, 0x80202684u, 0x802026A8u, 0x80202798u, 0x80202934u,
    0x80202A04u, 0x80202A58u, 0x8020365Cu, 0x8020385Cu, 0x80203980u, 0x80203A10u,
    0x80284DB0u, 0x80284F2Cu, 0x80284FECu, 0x8028526Cu, 0x802855F0u, 0x8032EB5Cu,
    0x803FFED4u, 0x80400AB8u, 0x80400B48u,
};
constexpr uint32_t kGuardedCount = sizeof(g_mkwGuardedFunctionStarts) / sizeof(g_mkwGuardedFunctionStarts[0]);
extern const uint32_t g_mkwGuardedFunctionCount = kGuardedCount;
__attribute__((visibility("hidden"))) uint8_t g_mkwGuestCodePatched[kGuardedCount] = {};

extern const uint32_t g_mkwCodeVariantCount = 0;
extern const MkwCodeVariant g_mkwCodeVariants[1] = {};
extern const uint32_t g_mkwCodeVariantGuards[1] = {};
extern const uint32_t g_mkwCodeVariantWords[1] = {};
extern const uint32_t g_mkwCodeVariantRegionCount = 0;
extern const uint32_t g_mkwCodeVariantRegions[1] = {};
extern const MkwGuestFloatAbi g_mkwGuestFloatAbi[1] = {};
extern const uint32_t g_mkwGuestFloatAbiCount = 0;
}  // extern "C"

// Register Emissary's MKW_NATIVE_BODY functions with TranslatedFunctionRegistry so Dragoon hooks them.
namespace {
template <uint32_t Addr, void (*Fn)(CpuContext*)>
void GuardedNativeBody(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(Addr);
    if (guard >= 0 && g_mkwGuestCodePatched[guard] != 0) [[unlikely]] {
        DragoonBackend::RunOriginal(ctx, Addr);
        return;
    }
    Fn(ctx);
}

#define DRAGOON_REGISTER_BODY(addr, fn) \
    static void DragoonWrap_##fn(CpuContext* ctx) { GuardedNativeBody<addr, fn>(ctx); } \
    REGISTER_NATIVE_FUNCTION_AS(addr, DragoonWrap_##fn, #fn)

DRAGOON_REGISTER_BODY(0x801A5414u, G3dCalc_CalcSkinning);
DRAGOON_REGISTER_BODY(0x801A3D68u, G3dCalc_CalcViewLC);
DRAGOON_REGISTER_BODY(0x80202620u, AxfxJoin_AXFXReverbHiInit);
DRAGOON_REGISTER_BODY(0x80202684u, AxfxJoin_AXFXReverbHiShutdown);
DRAGOON_REGISTER_BODY(0x802026A8u, AxfxJoin_AXFXReverbHiSettings);
DRAGOON_REGISTER_BODY(0x80202798u, AxfxJoin_AXFXReverbHiExpInit);
DRAGOON_REGISTER_BODY(0x80202934u, AxfxJoin_AXFXReverbHiExpSettings);
DRAGOON_REGISTER_BODY(0x80202A04u, AxfxJoin_AXFXReverbHiExpShutdown);
DRAGOON_REGISTER_BODY(0x8020365Cu, AxfxJoin_AXFXDelayInit);
DRAGOON_REGISTER_BODY(0x8020385Cu, AxfxJoin_AXFXDelaySettings);
DRAGOON_REGISTER_BODY(0x80203980u, AxfxJoin_AXFXDelayShutdown);
DRAGOON_REGISTER_BODY(0x801FFE28u, AxfxJoin_AXRegisterAuxACallback);
DRAGOON_REGISTER_BODY(0x801FFE8Cu, AxfxJoin_AXRegisterAuxBCallback);
DRAGOON_REGISTER_BODY(0x801FFEF0u, AxfxJoin_AXRegisterAuxCCallback);
DRAGOON_REGISTER_BODY(0x801FF764u, AxfxJoin_AXAuxInit);

#undef DRAGOON_REGISTER_BODY

struct GuardedSpan {
    uint32_t start = 0;
    uint32_t bytes = 0;
    std::vector<uint8_t> pristine;
};

std::array<GuardedSpan, kGuardedCount> g_pristineSpans{};
bool g_pristineSnapshotted = false;

int FindGuardIndex(uint32_t addr) noexcept {
    const uint32_t* const begin = g_mkwGuardedFunctionStarts;
    const uint32_t* const end = begin + kGuardedCount;
    const uint32_t* const it = std::lower_bound(begin, end, addr);
    return (it != end && *it == addr) ? static_cast<int>(it - begin) : -1;
}
}  // namespace

namespace DragoonBackend {

void SnapshotPristineDolGuards() {
    if (g_pristineSnapshotted || !MemoryInline::g_leanBase) return;
    const uint8_t* const base = MemoryInline::g_leanBase;
    for (uint32_t i = 0; i < kGuardedCount; ++i) {
        const uint32_t start = g_mkwGuardedFunctionStarts[i];
        uint32_t maxBytes = 1024u;
        if (i + 1u < kGuardedCount && g_mkwGuardedFunctionStarts[i + 1u] > start) {
            maxBytes = std::min(maxBytes, g_mkwGuardedFunctionStarts[i + 1u] - start);
        }
        // Estimate Metrowerks PPC function size: stop at the next stack-frame prologue (stwu r1, -N(r1))
        // after seeing at least one blr (0x4E800020).
        uint32_t size = 4u;
        bool sawBlr = false;
        const uint32_t canon = start & MemoryInline::kLeanMask;
        for (uint32_t off = 0; off < maxBytes; off += 4u) {
            uint32_t raw = 0;
            std::memcpy(&raw, base + canon + off, 4u);
            const uint32_t w = __builtin_bswap32(raw);
            if (off > 0u && sawBlr && ((w & 0xFFFF0000u) == 0x94210000u || w == 0x7C0802A6u || w == 0u)) {
                break;
            }
            size = off + 4u;
            if (w == 0x4E800020u) {
                sawBlr = true;
            }
        }
        auto& span = g_pristineSpans[i];
        span.start = start;
        span.bytes = size;
        span.pristine.resize(size);
        std::memcpy(span.pristine.data(), base + canon, size);
        g_mkwGuestCodePatched[i] = 0;
    }
    g_pristineSnapshotted = true;
}

void RefreshPristineDolGuards(uint32_t start, uint32_t bytes) {
    if (!g_pristineSnapshotted || !MemoryInline::g_leanBase || bytes == 0u) return;
    const uint32_t end = start + bytes;
    const uint8_t* const base = MemoryInline::g_leanBase;
    for (uint32_t i = 0; i < kGuardedCount; ++i) {
        const auto& span = g_pristineSpans[i];
        if (span.start + span.bytes <= start || span.start >= end) continue;
        const uint32_t canon = span.start & MemoryInline::kLeanMask;
        const uint8_t patched = (std::memcmp(base + canon, span.pristine.data(), span.bytes) != 0) ? 1u : 0u;
        g_mkwGuestCodePatched[i] = patched;
    }
}

void ForgetPristineDolGuards() {
    g_pristineSnapshotted = false;
    std::memset(g_mkwGuestCodePatched, 0, sizeof(g_mkwGuestCodePatched));
}

int FindGuardedFunctionIndex(uint32_t addr) noexcept {
    return FindGuardIndex(addr);
}

bool IsGuardedFunctionPatched(uint32_t addr) {
    const int idx = FindGuardIndex(addr);
    return idx >= 0 && g_mkwGuestCodePatched[idx] != 0;
}

}  // namespace DragoonBackend

// Thin extern "C" bridges for native HLE fallback/callee calls into Dragoon.
#define DRAGOON_BODY_STUB(hex) \
    extern "C" void func_##hex##_body(CpuContext* ctx) { DragoonBackend::RunOriginal(ctx, 0x##hex##u); }
#define DRAGOON_CALL_STUB(hex) \
    extern "C" void func_##hex(CpuContext* ctx) { DragoonBackend::RunCall(ctx, 0x##hex##u); }

DRAGOON_BODY_STUB(800018A8)
DRAGOON_CALL_STUB(80001E88)

DRAGOON_BODY_STUB(80004338)
DRAGOON_BODY_STUB(80004388)
DRAGOON_BODY_STUB(8015D8BC)
DRAGOON_BODY_STUB(80162C04)
DRAGOON_BODY_STUB(80194140)
DRAGOON_BODY_STUB(8019426C)
DRAGOON_BODY_STUB(801943DC)
DRAGOON_BODY_STUB(801A0DD8)
DRAGOON_BODY_STUB(801A3D68)
DRAGOON_BODY_STUB(801A5414)
DRAGOON_BODY_STUB(801A64B0)
DRAGOON_BODY_STUB(801A7DBC)
DRAGOON_BODY_STUB(801A7FC8)
DRAGOON_BODY_STUB(801B6708)

DRAGOON_BODY_STUB(801EC184)
DRAGOON_BODY_STUB(801EC1B8)
DRAGOON_BODY_STUB(801EC284)
DRAGOON_BODY_STUB(801EC41C)
DRAGOON_BODY_STUB(801ECBF0)

DRAGOON_BODY_STUB(801FF764)
DRAGOON_BODY_STUB(801FFE28)
DRAGOON_BODY_STUB(801FFE8C)
DRAGOON_BODY_STUB(801FFEF0)
DRAGOON_BODY_STUB(80202620)
DRAGOON_BODY_STUB(80202684)
DRAGOON_BODY_STUB(802026A8)
DRAGOON_BODY_STUB(80202798)
DRAGOON_BODY_STUB(80202934)
DRAGOON_BODY_STUB(80202A04)
DRAGOON_BODY_STUB(80202A58)
DRAGOON_BODY_STUB(8020365C)
DRAGOON_BODY_STUB(8020385C)
DRAGOON_BODY_STUB(80203980)
DRAGOON_BODY_STUB(80203A10)

DRAGOON_BODY_STUB(8002DC74)
DRAGOON_BODY_STUB(8002E578)
DRAGOON_BODY_STUB(8003E6DC)
DRAGOON_BODY_STUB(80284DB0)
DRAGOON_BODY_STUB(80284F2C)
DRAGOON_BODY_STUB(80284FEC)
DRAGOON_BODY_STUB(8028526C)
DRAGOON_BODY_STUB(802855F0)
DRAGOON_BODY_STUB(8032EB5C)
DRAGOON_BODY_STUB(80400B48)

DRAGOON_CALL_STUB(8002DC74)
DRAGOON_CALL_STUB(80162798)
DRAGOON_CALL_STUB(801627CC)
DRAGOON_CALL_STUB(8018ECCC)
DRAGOON_CALL_STUB(8018EDF8)
DRAGOON_CALL_STUB(801A04EC)
DRAGOON_CALL_STUB(801A093C)
DRAGOON_CALL_STUB(801A0E7C)
DRAGOON_CALL_STUB(801A6378)
DRAGOON_CALL_STUB(801A6778)
DRAGOON_CALL_STUB(801A81D4)
DRAGOON_CALL_STUB(801EC158)
DRAGOON_CALL_STUB(801EC514)
DRAGOON_CALL_STUB(80202A58)
DRAGOON_CALL_STUB(80203A10)
DRAGOON_CALL_STUB(803F6150)
DRAGOON_CALL_STUB(80400AB8)

// Direct fast-path bridges when g3d_native / g3d_calc call into LCQueueWait / mtx / LCStoreBlocks natives.
extern "C" void func_801D7AE4(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(0x801D7AE4u);
    if (guard < 0 || g_mkwGuestCodePatched[guard] == 0) [[likely]] {
        return;  // All LC DMA transfers complete synchronously here.
    }
    DragoonBackend::RunCall(ctx, 0x801D7AE4u);
}
extern "C" void func_8015D8BC(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(0x8015D8BCu);
    if (guard < 0 || g_mkwGuestCodePatched[guard] == 0) [[likely]] {
        G3dCalc_LCStoreBlocks(ctx);
        return;
    }
    DragoonBackend::RunCall(ctx, 0x8015D8BCu);
}
extern "C" void func_801EC184(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(0x801EC184u);
    if (guard < 0 || g_mkwGuestCodePatched[guard] == 0) [[likely]] {
        BrawlMtx_PSMTXCopy(ctx);
        return;
    }
    DragoonBackend::RunCall(ctx, 0x801EC184u);
}
extern "C" void func_801EC1B8(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(0x801EC1B8u);
    if (guard < 0 || g_mkwGuestCodePatched[guard] == 0) [[likely]] {
        BrawlMtx_PSMTXConcat(ctx);
        return;
    }
    DragoonBackend::RunCall(ctx, 0x801EC1B8u);
}
extern "C" void func_801EC284(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(0x801EC284u);
    if (guard < 0 || g_mkwGuestCodePatched[guard] == 0) [[likely]] {
        BrawlMtx_PSMTXConcatArray(ctx);
        return;
    }
    DragoonBackend::RunCall(ctx, 0x801EC284u);
}
extern "C" void func_801EC41C(CpuContext* ctx) {
    static const int guard = DragoonBackend::FindGuardedFunctionIndex(0x801EC41Cu);
    if (guard < 0 || g_mkwGuestCodePatched[guard] == 0) [[likely]] {
        BrawlMtx_PSMTXInverse(ctx);
        return;
    }
    DragoonBackend::RunCall(ctx, 0x801EC41Cu);
}

#undef DRAGOON_BODY_STUB
#undef DRAGOON_CALL_STUB

#if !MKW_BRAWL_ONLINE_CORE
namespace BrawlOnlineCore {
bool Enabled() { return false; }
void Start() {}
void Shutdown() {}
void RunLoop(CpuContext* ctx, Pass pass) { if (pass) pass(ctx); }
bool FrameEnd(CpuContext*) { return false; }
void LoopEnd(CpuContext*) {}
bool DrivesLoop() { return false; }
uint32_t SoundHook(CpuContext*, uint32_t pc) { return pc; }
void StageCreate(CpuContext*) {}
void StageFile(CpuContext*) {}
void PadRead(CpuContext*) {}
void PadThreadUpdated(CpuContext*) {}
void HarnessPads(void*) {}
void HarnessPeekPads(void*) {}
void HostPadsRead(void*) {}
void TracePresent(std::chrono::steady_clock::time_point, std::chrono::steady_clock::time_point, bool) {}
bool SampleForSuggestions() { return false; }
void NoteLocalPads(const void*) {}
void DrawUi(float) {}
bool UiBlocksInput() { return false; }
void ApplyDolphinControls(PADStatus*, bool) {}
bool DolphinControlsRumble(int32_t, bool) { return false; }
bool Playback() { return false; }
bool InSession() { return false; }
int32_t MotorPad(int32_t chan, uint32_t* generation) {
    if (generation) *generation = 0;
    return chan;
}
bool DolphinControlsActive() { return false; }
int DolphinControlsSiDevice(int) { return 0; }
std::string DolphinControlsDevice(int) { return {}; }
bool DolphinControlsUseKey(const char*) { return false; }
bool DolphinControllersAvailable() { return false; }
bool DolphinControllersShowing() { return false; }
bool OpenDolphinControllers() { return false; }
}  // namespace BrawlOnlineCore
#endif

// GuestCodePatch under Dragoon: Dragoon handles self-modifying code, Gecko hooks, and
// dynamically linked REL modules via dragoon_check / dragoon_invalidate.
namespace GuestCodePatch {
namespace {
std::atomic<bool> g_active{false};
}  // namespace

void Protect(uint32_t start, uint32_t end, const char*) {
    g_active.store(true, std::memory_order_release);
    if (end > start) {
        DragoonBackend::RefreshPristineDolGuards(start, end - start);
        DragoonBackend::CheckCode(start, end - start);
    }
}

bool NoteWrite(uint32_t address) {
    DragoonBackend::RefreshPristineDolGuards(address & ~3u, 8u);
    DragoonBackend::CheckCode(address & ~3u, 8u);
    return true;
}

void Sync() {
    DragoonBackend::CheckAllCode();
}

void SyncFrame() {
    // PcGeckoHandler and BrawlDirtyMemory::consumingMarks already check dirty code lines.
}

void ResetPristine(uint32_t start, uint32_t end) {
    if (end > start) {
        DragoonBackend::RefreshPristineDolGuards(start, end - start);
        DragoonBackend::InvalidateCode(start, end - start);
    }
}

void RecordPatch(uint32_t, uint32_t) {}
void Reapply(uint32_t, uint32_t) {}
bool Active() { return g_active.load(std::memory_order_acquire); }
void ForgetFillSites(uint32_t, uint32_t) {}  // no sites are kept here
void ResetForNewSession() { g_active.store(false, std::memory_order_release); }
void ReleaseBaked() {}

void RunPatched(CpuContext* ctx, uint32_t address) {
    DragoonBackend::RunOriginal(ctx, address);
}

void (*ContinuationAt(uint32_t))(CpuContext*) { return nullptr; }
bool ContinuationPossibleAt(uint32_t) { return false; }

void ModuleLinkedInPlace(uint32_t start, uint32_t end) {
    if (end > start) {
        DragoonBackend::RefreshPristineDolGuards(start, end - start);
        DragoonBackend::InvalidateCode(start, end - start);
    }
}

void InterpretFromEnvironment() {}
void InterpretReplacedModule(uint32_t start, uint32_t end, const char*) {
    if (end > start) {
        DragoonBackend::RefreshPristineDolGuards(start, end - start);
        DragoonBackend::InvalidateCode(start, end - start);
    }
}

void InterpretForHooks(uint32_t, const char*) {
    DragoonBackend::SyncRuntimeHooks();
}

void RedirectModule(uint32_t, uint32_t, uint32_t, const char*, std::vector<RedirectMove>) {}
void ClearRedirect(uint32_t) {}
void ForgetRedirectsInto(uint32_t, uint32_t) {}
std::vector<uint32_t> TranslatedFunctionsIn(uint32_t, uint32_t) { return {}; }
std::vector<uint8_t> SwitchState() { return {}; }
bool SetSwitchState(const std::vector<uint8_t>&) {
    DragoonBackend::Flush();
    return true;
}

}  // namespace GuestCodePatch
extern "C" void GuestCodePatchResetForNewSession() { GuestCodePatch::ResetForNewSession(); }
