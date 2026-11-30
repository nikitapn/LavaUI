#pragma once

#include "host_support.hpp"

#include <span>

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
    using Module = Compiled;
    using Instance = Guest;
    static bool allowsPermission(const Json& permission) { return permission == "document.read"; }

    const Policy& policy;
    Runtime(const Policy& policy, bool metered);
    std::shared_ptr<const Compiled> compile(const std::vector<uint8_t>& bytes);
    std::unique_ptr<Guest> instantiate(const Compiled& compiled, bool documentAllowed);
};
