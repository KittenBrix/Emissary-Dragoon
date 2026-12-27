// The launcher's log function (ppo_engine.h's set_log), given what the runtime prints, a line at a time.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace EngineLog {

using Function = void (*)(int32_t level, const char* line, void* user);
constexpr int32_t kError = 0;
constexpr int32_t kInfo = 2;

struct State {
    std::mutex mutex;  // held during a call, so that none comes after Set returns
    Function function = nullptr;
    void* user = nullptr;
    std::string partial;  // a line whose end is still to come
};

inline State& Get() {
    static State& state = *new State;  // never destroyed: the transcript's thread may outlive the statics
    return state;
}

inline void Set(Function function, void* user) {
    State& state = Get();
    std::lock_guard lock(state.mutex);
    state.function = function;
    state.user = user;
    state.partial.clear();
}

inline void Line(int32_t level, const char* line) {
    State& state = Get();
    std::lock_guard lock(state.mutex);
    if (state.function != nullptr) state.function(level, line, state.user);
}

// Printed text, cut anywhere. A line longer than kLongest comes in pieces.
inline void Output(const char* data, size_t size) {
    constexpr size_t kLongest = 4096;
    State& state = Get();
    std::lock_guard lock(state.mutex);
    if (state.function == nullptr) return;
    for (size_t i = 0; i < size; ++i) {
        const bool end = data[i] == '\n';
        if (!end) state.partial += data[i];
        if ((end && !state.partial.empty()) || state.partial.size() >= kLongest) {
            state.function(kInfo, state.partial.c_str(), state.user);
            state.partial.clear();
        }
    }
}

}  // namespace EngineLog
