#pragma once

#include <wasmtime.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <map>
#include <stdexcept>
#include <span>
#include <string>
#include <thread>
#include <vector>

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

inline auto elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

bool jsonDepthWithin(std::string_view data, uint32_t limit);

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

struct Compiled {
    Owned<wasmtime_module_t, wasmtime_module_delete> module;
    int64_t compileNS;
};

struct Callbacks;

class Guest {
    // Store/linker callback references must be destroyed before the context they reference.
    std::unique_ptr<Callbacks> callbacks;
    Owned<wasmtime_store_t, wasmtime_store_delete> store;
    wasmtime_context_t* context;
    wasmtime_instance_t instance{};
    wasmtime_memory_t memory{};
    wasmtime_func_t allocate{}, run{}, release{};
    const Policy& policy;
    bool metered;

    void resetBudget();
    wasmtime_extern_t getExport(std::string_view name);
    uint32_t call(wasmtime_func_t function, std::span<const wasmtime_val_t> args, bool returnsWord);

public:
    Guest(wasm_engine_t* engine, const Policy& policy, bool metered,
          const Compiled& compiled, bool documentAllowed);
    ~Guest();
    Json invoke(const std::string& payload, const std::string& document);
};

class Runtime {
    Owned<wasm_engine_t, wasm_engine_delete> engine;
    std::jthread watchdog;
    bool metered;

public:
    const Policy& policy;
    Runtime(const Policy& policy, bool metered);
    std::shared_ptr<const Compiled> compile(const std::vector<uint8_t>& bytes);
    std::unique_ptr<Guest> instantiate(const Compiled& compiled, bool documentAllowed);
};
