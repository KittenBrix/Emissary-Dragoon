// The engine inside an iOS app (MKW_IOS_EMBEDDED): the launcher's C interface (ppo_engine.h, a copy of the launcher's
// engine-abi/ppo_engine.h) on RuntimeMain. The one name an app needs is ppo_engine_dragoon.
//
// One game per process for now: the runtime keeps state in many places that a second game would find as the first left
// it (Emissary's own iOS port resets them one by one; Dragoon has no such reset yet). A second start returns
// PPO_ENGINE_UNAVAILABLE.
#if defined(MKW_IOS_EMBEDDED)

#include "engine_log.h"
#include "ppo_engine.h"

#include "aurora_events.h"
#include "audio_backend.h"
#include "dvd_root.h"
#include "platform/host_platform.h"
#include "runtime_config.h"

#include <SDL3/SDL.h>
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#include <aurora/aurora.h>

#include <dispatch/dispatch.h>
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

int RuntimeMain(int argc, char** argv);                            // main.cpp
extern "C" void Aurora_SetIOSHostWindowScene(void* window_scene);  // aurora-main/lib/window.cpp

namespace {

std::atomic<bool> g_used{false};
std::atomic<bool> g_running{false};
pthread_t g_gameThread{};
void (*g_onExit)(int32_t, void*) = nullptr;
void* g_onExitUser = nullptr;

// The launcher's NAME=value lines, as it writes them for the other clients.
void ApplyLaunchEnvironment(const std::filesystem::path& file) {
    std::ifstream lines(file);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto equals = line.find('=');
        if (line.empty() || line[0] == '#' || equals == std::string::npos || equals == 0) continue;
        setenv(line.substr(0, equals).c_str(), line.c_str() + equals + 1, 1);
    }
}

void Ended(int code) {
    g_running.store(false);
    if (g_onExit != nullptr) g_onExit(code, g_onExitUser);
}

void* GameThread(void*) {
    static char name[] = "WiiCompiled";
    char* argv[] = {name, nullptr};
    const int code = RuntimeMain(1, argv);  // closes its window itself
    FinishRunForClose();
    AudioBackend::Instance().Shutdown();
    Ended(code);
    return nullptr;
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
    if (g_running.load()) return PPO_ENGINE_BUSY;
    if (g_used.load()) {
        EngineLog::Line(EngineLog::kError, "dragoon: one game was played already; the app has to be started again first");
        return PPO_ENGINE_UNAVAILABLE;
    }

    setenv("WIICOMPILED_DATA_DIR", args->data_dir, 1);
    if (args->runtime_dir != nullptr) setenv("WIICOMPILED_RUNTIME_DIR", args->runtime_dir, 1);
    ApplyLaunchEnvironment(std::filesystem::path(args->data_dir) / "launch.env");
    // Static initialisers may have read the settings before the data directory was known.
    RuntimeConfigFile::Mutable() = RuntimeConfigFile::LoadConfigFile();
    // PPO_ENGINE_TOUCH is ignored: this branch has no touch controls.

    SDL_SetMainReady();  // the app has main() and UIApplicationMain
    Aurora_SetIOSHostWindowScene(args->surface);
    g_onExit = args->on_exit;
    g_onExitUser = args->user;
    g_running.store(true);

    // Not a std::thread: those have stacks of 512 KiB on iOS, and guest calls nest on this one.
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 8u << 20);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INTERACTIVE, 0);
    const int failed = pthread_create(&g_gameThread, &attributes, GameThread, nullptr);
    pthread_attr_destroy(&attributes);
    if (failed != 0) {
        g_running.store(false);
        EngineLog::Line(EngineLog::kError, "dragoon: no thread for the game");
        return PPO_ENGINE_FAILED;
    }
    g_used.store(true);
    return PPO_ENGINE_STARTED;
}

int32_t Stop() {
    if (!g_running.load()) return 0;
    SDL_Event event{};
    event.type = SDL_EVENT_QUIT;  // as a window's close button; any thread may push it
    SDL_PushEvent(&event);
    return 1;
}

int32_t Running() { return g_running.load() ? 1 : 0; }

// What the runtime prints, as in its own console.log. The function must not print to stdout or stderr: while the game
// runs those are the runtime's pipe, and the line would come back to it.
void SetLog(EngineLog::Function log, void* user) { EngineLog::Set(log, user); }

int32_t ProbeDisc(const char* image) { return image == nullptr ? 4 : DvdRoot::Probe(std::filesystem::path(image)); }

}  // namespace

// ExitForAuroraWindowClose, on the game's thread: the session's work is done. The process is the app's, so the window
// goes, the app hears of it, and this thread, deep in the guest's calls, stays here.
extern "C" [[noreturn]] void DragoonEngine_EndSession(int code) {
    AudioBackend::Instance().Shutdown();
    if (pthread_main_np() != 0) {
        aurora_shutdown();
    } else {
        dispatch_sync_f(dispatch_get_main_queue(), nullptr, [](void*) { aurora_shutdown(); });
    }
    Ended(code);
    for (;;) pause();
}

// os_reset.cpp: the game did not shut down in time. Its own thread closes it, unless it takes no events any more.
extern "C" void DragoonEngine_RequestClose() { Stop(); }

extern "C" PPO_ENGINE_EXPORT const ppo_engine_api* ppo_engine_dragoon(void) {
    static const ppo_engine_api api{PPO_ENGINE_ABI, sizeof(ppo_engine_api), Info, Start, Stop, Running, SetLog, ProbeDisc, nullptr};
    return &api;
}

#endif  // MKW_IOS_EMBEDDED
