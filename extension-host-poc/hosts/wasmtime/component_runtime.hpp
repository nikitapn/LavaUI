#pragma once

#include "host_support.hpp"

struct ComponentModule {
    Owned<wasmtime_component_t, wasmtime_component_delete> component;
    int64_t compileNS;
};

class ComponentInstance {
    const Policy& policy;
    bool metered;
    bool invoking = false;
    std::vector<std::string> logs;
    Owned<wasmtime_store_t, wasmtime_store_delete> store;
    wasmtime_context_t* context;
    wasmtime_component_func_t run{};

    void resetBudget();
    static wasmtime_error_t* log(void* data, wasmtime_context_t*, const wasmtime_component_func_type_t*,
                                 wasmtime_component_val_t* args, size_t nargs,
                                 wasmtime_component_val_t*, size_t nresults) noexcept;

public:
    ComponentInstance(wasm_engine_t* engine, const Policy& policy, bool metered, const ComponentModule& module);
    Json invoke(const std::string& payload, const std::string& document);
};

class Runtime {
    Owned<wasm_engine_t, wasm_engine_delete> engine;
    std::jthread watchdog;
    bool metered;

public:
    using Module = ComponentModule;
    using Instance = ComponentInstance;
    static bool allowsPermission(const Json&) { return false; }

    const Policy& policy;
    Runtime(const Policy& policy, bool metered);
    std::shared_ptr<const Module> compile(const std::vector<uint8_t>& bytes);
    std::unique_ptr<Instance> instantiate(const Module& module, bool);
};
