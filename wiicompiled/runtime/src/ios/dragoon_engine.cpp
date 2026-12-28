// The engine inside an iOS app (MKW_IOS_EMBEDDED): the launcher's C interface (ppo_engine.h, a copy of the launcher's
// engine-abi/ppo_engine.h) on EmissaryBridge.cpp, which has the game's thread and what a session's end starts over.
// An app needs ppo_engine_dragoon, and for touch controls ppo_engine_dragoon_input.
#if defined(MKW_IOS_EMBEDDED) && MKW_DRAGOON

#include "EmissaryBridge.h"
#include "dragoon_input.h"
#include "engine_log.h"
#include "ppo_engine.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdlib>

namespace {

std::atomic<bool> g_session{false};  // from start until just before on_exit
void (*g_onExit)(int32_t, void*) = nullptr;
void* g_onExitUser = nullptr;

void Ended(int code) {
    // Copied first: on_exit may start the next game.
    const auto onExit = g_onExit;
    void* const user = g_onExitUser;
    g_session.store(false);
    if (onExit != nullptr) onExit(code, user);
}

const ppo_engine_info* Info() {
    static const ppo_engine_info info{sizeof(ppo_engine_info), "dragoon",
                                      DRAGOON_ENGINE_VERSION[0] != '\0' ? DRAGOON_ENGINE_VERSION : nullptr, nullptr};
    return &info;
}

int32_t Start(const ppo_engine_start_args* args) {
    if (args == nullptr || args->size < sizeof(ppo_engine_start_args) || args->data_dir == nullptr) {
        EngineLog::Line(EngineLog::kError, "dragoon: start has no data folder, or arguments of another version");
        return PPO_ENGINE_FAILED;
    }
    if (g_session.exchange(true)) return PPO_ENGINE_BUSY;
    g_onExit = args->on_exit;
    g_onExitUser = args->user;

    // Before EmissaryBridge_Start: it reads launch.env and Config.toml in the data folder.
    setenv("WIICOMPILED_DATA_DIR", args->data_dir, 1);
    if (args->runtime_dir != nullptr) {
        setenv("WIICOMPILED_RUNTIME_DIR", args->runtime_dir, 1);
    } else {
        unsetenv("WIICOMPILED_RUNTIME_DIR");
    }
    if (!EmissaryBridge_Start(args->surface, Ended)) {
        g_session.store(false);
        EngineLog::Line(EngineLog::kError, "dragoon: the game could not be started");
        return PPO_ENGINE_FAILED;
    }
    // PPO_ENGINE_TOUCH: the app shows the controls and gives their state through ppo_engine_dragoon_input.
    if ((args->flags & PPO_ENGINE_TOUCH) == 0) EmissaryBridge_SetTouchEnabled(false);
    return PPO_ENGINE_STARTED;
}

int32_t Stop() {
    if (!g_session.load()) return 0;
    EmissaryBridge_Stop();
    return 1;
}

int32_t Running() { return g_session.load() ? 1 : 0; }

// What the runtime prints, as in its own console.log. The function must not print to stdout or stderr: while the game
// runs those are the runtime's pipe, and the line would come back to it.
void SetLog(EngineLog::Function log, void* user) { EngineLog::Set(log, user); }

int32_t ProbeDisc(const char* image) { return EmissaryBridge_ProbeDisc(image); }

void SetTouchEnabled(int32_t enabled) { EmissaryBridge_SetTouchEnabled(enabled != 0); }

int32_t TouchSelected() { return EmissaryBridge_TouchSelected() ? 1 : 0; }

int32_t PushEvent(const void* event) {
    SDL_Event copy;
    SDL_memcpy(&copy, event, sizeof(copy));
    return SDL_PushEvent(&copy) ? 1 : 0;
}

uint32_t WindowId() {
    int count = 0;
    SDL_Window** const windows = SDL_GetWindows(&count);
    const uint32_t id = windows != nullptr && count > 0 ? SDL_GetWindowID(windows[0]) : 0;
    SDL_free(windows);
    return id;
}

}  // namespace

extern "C" PPO_ENGINE_EXPORT const ppo_engine_api* ppo_engine_dragoon(void) {
    static const ppo_engine_api api{PPO_ENGINE_ABI, sizeof(ppo_engine_api), Info, Start, Stop, Running, SetLog, ProbeDisc, nullptr};
    return &api;
}

extern "C" PPO_ENGINE_EXPORT const ppo_dragoon_input* ppo_engine_dragoon_input(void) {
    static const ppo_dragoon_input input{sizeof(ppo_dragoon_input), SetTouchEnabled, TouchSelected, EmissaryBridge_SetTouchPad,
                                         PushEvent, WindowId};
    return &input;
}

#endif  // MKW_IOS_EMBEDDED && MKW_DRAGOON
