#pragma once

#include <wasmtime.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

inline auto elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

struct Failure : std::runtime_error {
    std::string status;
    Failure(std::string status, std::string diagnostic)
        : std::runtime_error(std::move(diagnostic)), status(std::move(status)) {}
};

struct Policy {
    int abi;
    uint32_t maxPayload, maxFrame, maxModule, maxMemory, maxTable, maxInstances, maxCachedModules;
    uint32_t maxJSONDepth, maxLogs, maxLogBytes, epochMilliseconds, deadlineMilliseconds;
    uint64_t fuel;
    std::map<std::string, std::string> exports;
    std::map<std::string, std::map<std::string, std::string>> imports;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Policy, abi, maxPayload, maxFrame, maxModule, maxMemory,
                                  maxTable, maxInstances, maxCachedModules, maxJSONDepth, maxLogs, maxLogBytes,
                                  epochMilliseconds, deadlineMilliseconds, fuel, exports, imports)

template<class T, auto Delete>
struct Deleter { void operator()(T* value) const { Delete(value); } };

template<class T, auto Delete>
using Owned = std::unique_ptr<T, Deleter<T, Delete>>;

// Bound parser recursion before passing guest-controlled bytes to JSON.
inline bool jsonDepthWithin(std::string_view data, uint32_t limit) {
    uint32_t depth = 0;
    bool quoted = false, escaped = false;
    for (const char byte : data) {
        if (quoted) {
            if (escaped) escaped = false;
            else if (byte == '\\') escaped = true;
            else if (byte == '"') quoted = false;
            continue;
        }
        switch (byte) {
            case '"': quoted = true; break;
            case '[':
            case '{': if (++depth > limit) return false; break;
            case ']':
            case '}': if (depth-- == 0) return false; break;
            default: break;
        }
    }
    return depth == 0 && !quoted;
}
