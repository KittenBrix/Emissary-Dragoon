#pragma once

#include <cstddef>
#include <cstdint>

struct CpuContext;

namespace DragoonBackend {

// Initialize the Dragoon PowerPC engine and install all registered native HLE hooks
// and runtime PC hooks. Must be called after Memory::Init(), InitializeDataSections(),
// and TranslatedFunctionRegistry::Finalize().
void Initialize();

// Tear down the Dragoon engine (optional, on clean shutdown).
void Shutdown();

// The iOS app's next game in this process: Shutdown, and everything learned about the last game's code and hooks is
// forgotten, so Initialize starts as in a new process. No guest code may run after it until then.
void ResetForNewSession();

// Record a text section loaded from main.dol (for optional precompilation / diagnostics).
void NoteDolTextRange(uint32_t start, uint32_t size);

// Entry point address loaded from main.dol's header (0x8000403C for RSBE01).
uint32_t DolEntryPoint();

// Run a guest function call starting at `target` until it returns to its caller (via LR sentinel).
void RunCall(CpuContext* ctx, uint32_t target);

// Run a guest function starting with its original guest instructions (bypassing any hook at `target`).
void RunOriginal(CpuContext* ctx, uint32_t target);

// Run a guest jump (e.g. OSLoadContext -> SRR0) without overwriting LR with a return sentinel.
void RunJump(CpuContext* ctx, uint32_t target);

// Drop any compiled regions whose instructions in [start, start + bytes) changed.
uint64_t CheckCode(uint32_t start, uint32_t bytes);

// Unconditionally drop all compiled regions overlapping [start, start + bytes).
uint64_t InvalidateCode(uint32_t start, uint32_t bytes);

// Drop all compiled regions (used on ICFlashInvalidate, save-state load, rollback restore).
void Flush();

// Check all known code ranges for modifications (e.g. after Gecko::Install / Gecko::RunVbiHook).
void CheckAllCode();

// Ensure FighterOutline hooks (0x801AE668, 0x801B21E8, 0x801B1F50, 0x801B2078) are synced with outline state.
void SyncOutlineHooks();

// Ensure BrawlRollback / BrawlOnlineCore PC hooks are installed.
void SyncRuntimeHooks();

// Log Dragoon engine statistics (called on shutdown or when BRAWL_DRAGOON_STATS=1).
void LogStats();

// Pristine DOL guard tracking for native HLE bodies (g3d_native, g3d_calc, mtx, axfx, gecko_handler).
void SnapshotPristineDolGuards();
void ForgetPristineDolGuards();
void RefreshPristineDolGuards(uint32_t start, uint32_t bytes);
int FindGuardedFunctionIndex(uint32_t addr) noexcept;
bool IsGuardedFunctionPatched(uint32_t addr);

}  // namespace DragoonBackend
