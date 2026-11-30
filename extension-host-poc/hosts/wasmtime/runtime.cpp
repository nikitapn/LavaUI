#include "runtime.hpp"

#include <bit>
#include <cstring>
#include <ctime>
#include <optional>
#include <set>
#include <string_view>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace std::literals;

namespace {

template<class T, auto Delete>
struct OwnedVector {
    T value{};
    ~OwnedVector() { Delete(&value); }
};

std::string copyName(const wasm_name_t* name) {
    return {name->data, name->size};
}

void checked(wasmtime_error_t* error, std::string status, wasm_trap_t* rawTrap = nullptr) {
    Owned<wasm_trap_t, wasm_trap_delete> trap(rawTrap);
    if (error) {
        Owned<wasmtime_error_t, wasmtime_error_delete> owned(error);
        OwnedVector<wasm_name_t, wasm_name_delete> text;
        wasmtime_error_message(error, &text.value);
        throw Failure(std::move(status), copyName(&text.value));
    }
    if (!trap) return;
    wasmtime_trap_code_t code;
    status = "trap";
    if (wasmtime_trap_code(trap.get(), &code)) {
        if (code == WASMTIME_TRAP_CODE_INTERRUPT) status = "timeout";
        if (code == WASMTIME_TRAP_CODE_OUT_OF_FUEL) status = "resource_limit";
    }
    OwnedVector<wasm_message_t, wasm_byte_vec_delete> text;
    wasm_trap_message(trap.get(), &text.value);
    auto diagnostic = copyName(&text.value);
    if (!diagnostic.empty() && diagnostic.back() == '\0') diagnostic.pop_back();
    throw Failure(std::move(status), diagnostic);
}

std::string signature(const wasm_functype_t* type) {
    if (!type) return "?";
    std::string result;
    const auto append = [&](const wasm_valtype_vec_t* values) {
        for (size_t i = 0; i < values->size; ++i) {
            switch (wasm_valtype_kind(values->data[i])) {
            case WASM_I32: result += 'i'; break;
            case WASM_I64: result += 'I'; break;
            default: result += '?'; break;
            }
        }
    };
    append(wasm_functype_params(type));
    result += ':';
    append(wasm_functype_results(type));
    return result;
}

wasmtime_val_t word(uint32_t value) {
    wasmtime_val_t result{};
    result.kind = WASMTIME_I32;
    result.of.i32 = std::bit_cast<int32_t>(value);
    return result;
}

struct Memory {
    uint8_t* data = nullptr;
    size_t size = 0;

    Memory() = default;
    Memory(wasmtime_context_t* context, const wasmtime_memory_t& memory)
        : data(wasmtime_memory_data(context, &memory)),
          size(wasmtime_memory_data_size(context, &memory)) {}

    bool valid(uint32_t address, uint32_t length) const {
        return uint64_t(address) + uint64_t(length) <= size;
    }
    template<class T>
    bool write(uint32_t address, T value) const {
        if (!valid(address, sizeof(value))) return false;
        for (size_t i = 0; i < sizeof(value); ++i) data[address + i] = uint8_t(value >> (8 * i));
        return true;
    }
    std::string_view string(uint32_t address, uint32_t length) const {
        if (length == 0) return {};
        return {reinterpret_cast<const char*>(data + address), length};
    }
};

} // namespace

struct Callbacks {
    struct Import {
        Callbacks* state;
        std::string module, name;
    };
    const Policy& policy;
    bool documentAllowed;
    std::vector<std::unique_ptr<Import>> imports;
    bool active = false, allowResult = false, denied = false, invalid = false;
    std::string_view document;
    std::optional<std::string> result;
    std::vector<std::string> logs;

    Callbacks(const Policy& policy, bool allowed) : policy(policy), documentAllowed(allowed) {}

    uint32_t host(std::string_view name, Memory memory, uint32_t ptr, uint32_t size) {
        const uint32_t rejected = name == "read_document" ? UINT32_MAX : 1;
        if (!active) return rejected;
        if (name == "read_document" && !documentAllowed) {
            denied = true;
            return rejected;
        }
        const auto limit = name == "log" ? policy.maxLogBytes : policy.maxPayload;
        if (size > limit || !memory.valid(ptr, size)) {
            invalid = true;
            return rejected;
        }
        if (name == "log") {
            if (logs.size() >= policy.maxLogs) return rejected;
            std::string line(memory.string(ptr, size));
            if (Json(line).dump(-1, ' ', false, Json::error_handler_t::ignore) !=
                Json(line).dump(-1, ' ', false, Json::error_handler_t::replace)) {
                invalid = true;
                return rejected;
            }
            logs.push_back(std::move(line));
        } else if (name == "emit_result") {
            if (!allowResult || result) {
                invalid = true;
                return rejected;
            }
            result.emplace(memory.string(ptr, size));
        } else {
            if (size < document.size()) return rejected;
            if (!document.empty()) std::memcpy(memory.data + ptr, document.data(), document.size());
            return document.size();
        }
        return 0;
    }

    uint32_t wasi(std::string_view name, Memory memory, const wasmtime_val_t* args) {
        constexpr uint32_t fault = 21, invalid = 28, notCapable = 76;
        const auto arg = [&](int i) { return uint32_t(args[i].of.i32); };
        if (name == "proc_exit")
            throw Failure("trap", "Guest exited with status " + std::to_string(arg(0)));
        if (name == "args_get" || name == "environ_get") return 0;
        if (name == "args_sizes_get" || name == "environ_sizes_get")
            return memory.write(arg(0), uint32_t(0)) && memory.write(arg(1), uint32_t(0)) ? 0 : fault;
        if (name == "clock_res_get" || name == "clock_time_get") {
            if (arg(0) > 1) return invalid;
            const auto clock = arg(0) == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
            timespec time{};
            const bool resolution = name == "clock_res_get";
            const auto rc = resolution ? clock_getres(clock, &time) : clock_gettime(clock, &time);
            if (rc != 0) return invalid;
            const uint64_t nanos = uint64_t(time.tv_sec) * 1'000'000'000 + uint64_t(time.tv_nsec);
            return memory.write(arg(resolution ? 1 : 2), nanos) ? 0 : fault;
        }
        if (name == "random_get") {
            const auto ptr = arg(0), size = arg(1);
            if (size > policy.maxPayload || !memory.valid(ptr, size)) return fault;
            for (uint32_t offset = 0; offset < size; offset += 256) {
                if (getentropy(memory.data + ptr + offset, std::min(256u, size - offset)) != 0) return 29;
            }
            return 0;
        }
        return notCapable;
    }

    static wasm_trap_t* dispatch(void* pointer, wasmtime_caller_t* caller,
                                const wasmtime_val_t* args, size_t,
                                wasmtime_val_t* results, size_t) noexcept {
        const auto& import = *static_cast<Import*>(pointer);
        try {
            if (import.module == "host_test") {
                std::this_thread::sleep_for(60s);
                return nullptr;
            }
            Memory memory;
            wasmtime_extern_t item;
            if (wasmtime_caller_export_get(caller, "memory", 6, &item)) {
                if (item.kind == WASMTIME_EXTERN_MEMORY)
                    memory = Memory(wasmtime_caller_context(caller), item.of.memory);
                wasmtime_extern_delete(&item);
            }
            auto& state = *import.state;
            const auto result = import.module == "host_v1"
                ? state.host(import.name, memory, uint32_t(args[0].of.i32), uint32_t(args[1].of.i32))
                : state.wasi(import.name, memory, args);
            // proc_exit always throws and is the only allowed import with no results.
            results[0] = word(result);
            return nullptr;
        } catch (const std::exception& error) {
            return wasmtime_trap_new(error.what(), std::strlen(error.what()));
        } catch (...) {
            constexpr std::string_view reason = "Unknown callback failure";
            return wasmtime_trap_new(reason.data(), reason.size());
        }
    }
};

// Bound parser recursion before passing guest-controlled bytes to JSON.
bool jsonDepthWithin(std::string_view data, uint32_t limit) {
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

Runtime::Runtime(const Policy& policy, bool metered) : metered(metered), policy(policy) {
    auto* config = wasm_config_new();
    wasmtime_config_consume_fuel_set(config, metered);
    wasmtime_config_epoch_interruption_set(config, true);
    wasmtime_config_wasm_threads_set(config, false);
    wasmtime_config_wasm_memory64_set(config, false);
    wasmtime_config_wasm_multi_memory_set(config, false);
    wasmtime_config_wasm_exceptions_set(config, false);
    wasmtime_config_wasm_tail_call_set(config, false);
    wasmtime_config_wasm_simd_set(config, false);
    wasmtime_config_wasm_relaxed_simd_set(config, false);
    wasmtime_config_wasm_reference_types_set(config, true);
    wasmtime_config_wasm_function_references_set(config, false);
    wasmtime_config_wasm_gc_set(config, false);
    wasmtime_config_wasm_wide_arithmetic_set(config, false);
    wasmtime_config_wasm_custom_page_sizes_set(config, false);
    wasmtime_config_wasm_stack_switching_set(config, false);
    wasmtime_config_memory_reservation_set(config, policy.maxMemory);
    engine.reset(wasm_engine_new_with_config(config));
    if (!engine) throw Failure("host_error", "Wasmtime engine construction failed");
    watchdog = std::jthread([engine = engine.get(), tick = policy.epochMilliseconds](std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(tick));
            wasmtime_engine_increment_epoch(engine);
        }
    });
}

std::shared_ptr<const Compiled> Runtime::compile(const std::vector<uint8_t>& bytes) {
    const auto start = Clock::now();
    wasmtime_module_t* module = nullptr;
    checked(wasmtime_module_new(engine.get(), bytes.data(), bytes.size(), &module), "validation_error");
    auto compiled = std::make_shared<Compiled>(Compiled{
        Owned<wasmtime_module_t, wasmtime_module_delete>(module), 0
    });

    OwnedVector<wasm_importtype_vec_t, wasm_importtype_vec_delete> imports;
    wasmtime_module_imports(module, &imports.value);
    for (size_t i = 0; i < imports.value.size; ++i) {
        const auto* item = imports.value.data[i];
        const auto ns = copyName(wasm_importtype_module(item));
        const auto name = copyName(wasm_importtype_name(item));
        if (!policy.imports.contains(ns) || !policy.imports.at(ns).contains(name))
            throw Failure("denied", "Import " + ns + "." + name + " is outside ABI v1");
        if (signature(wasm_externtype_as_functype_const(wasm_importtype_type(item))) != policy.imports.at(ns).at(name))
            throw Failure("validation_error", "Wrong signature for " + ns + "." + name);
    }
    OwnedVector<wasm_exporttype_vec_t, wasm_exporttype_vec_delete> exports;
    wasmtime_module_exports(module, &exports.value);
    std::set<std::string> missing{"memory"};
    for (const auto& [name, _] : policy.exports) {
        if (name != "_initialize") missing.insert(name);
    }
    for (size_t i = 0; i < exports.value.size; ++i) {
        const auto* item = exports.value.data[i];
        const auto name = copyName(wasm_exporttype_name(item));
        missing.erase(name);
        const auto* type = wasm_exporttype_type(item);
        if (name == "memory") {
            const auto* memory = wasm_externtype_as_memorytype_const(type);
            if (!memory || wasmtime_memorytype_is64(memory) || wasmtime_memorytype_isshared(memory) ||
                wasmtime_memorytype_page_size(memory) != 65'536)
                throw Failure("validation_error", "One unshared wasm32 memory is required");
            if (wasmtime_memorytype_minimum(memory) > policy.maxMemory / 65'536)
                throw Failure("resource_limit", "Initial memory exceeds policy");
        } else if (!policy.exports.contains(name) ||
                   signature(wasm_externtype_as_functype_const(type)) != policy.exports.at(name)) {
            throw Failure("validation_error", "Unexpected export or signature: " + name);
        }
    }
    if (!missing.empty()) throw Failure("validation_error", "Missing required export: " + *missing.begin());
    compiled->compileNS = elapsed(start);
    return compiled;
}

std::unique_ptr<Guest> Runtime::instantiate(const Compiled& compiled, bool documentAllowed) {
    return std::make_unique<Guest>(engine.get(), policy, metered, compiled, documentAllowed);
}

Guest::Guest(wasm_engine_t* engine, const Policy& policy, bool metered,
             const Compiled& compiled, bool documentAllowed)
    : callbacks(std::make_unique<Callbacks>(policy, documentAllowed)),
      store(wasmtime_store_new(engine, nullptr, nullptr)),
      context(wasmtime_store_context(store.get())), policy(policy), metered(metered) {
    wasmtime_store_limiter(store.get(), policy.maxMemory, policy.maxTable, 1, 1, 1);
    Owned<wasmtime_linker_t, wasmtime_linker_delete> linker(wasmtime_linker_new(engine));
    OwnedVector<wasm_importtype_vec_t, wasm_importtype_vec_delete> imports;
    wasmtime_module_imports(compiled.module.get(), &imports.value);
    std::set<std::pair<std::string, std::string>> linked;
    for (size_t i = 0; i < imports.value.size; ++i) {
        const auto* item = imports.value.data[i];
        const auto ns = copyName(wasm_importtype_module(item));
        const auto name = copyName(wasm_importtype_name(item));
        if (!linked.emplace(ns, name).second) continue;
        callbacks->imports.push_back(std::make_unique<Callbacks::Import>(Callbacks::Import{callbacks.get(), ns, name}));
        checked(wasmtime_linker_define_func(
            linker.get(), ns.data(), ns.size(), name.data(), name.size(),
            wasm_externtype_as_functype_const(wasm_importtype_type(item)),
            Callbacks::dispatch, callbacks->imports.back().get(), nullptr), "host_error");
    }
    resetBudget();
    wasm_trap_t* trap = nullptr;
    auto* error = wasmtime_linker_instantiate(linker.get(), context, compiled.module.get(), &instance, &trap);
    checked(error, "resource_limit", trap);
    auto initialize = getExport("_initialize");
    if (initialize.kind == WASMTIME_EXTERN_FUNC && initialize.of.func.store_id != 0)
        call(initialize.of.func, {}, false);
    memory = getExport("memory").of.memory;
    allocate = getExport("extension_alloc").of.func;
    run = getExport("extension_run").of.func;
    release = getExport("extension_free").of.func;
    if (call(getExport("extension_init").of.func, {}, true) != 0)
        throw Failure("guest_error", "extension_init returned nonzero");
}

Guest::~Guest() = default;

void Guest::resetBudget() {
    if (metered) checked(wasmtime_context_set_fuel(context, policy.fuel), "host_error");
    wasmtime_context_set_epoch_deadline(context, policy.deadlineMilliseconds / policy.epochMilliseconds + 1);
}

wasmtime_extern_t Guest::getExport(std::string_view name) {
    wasmtime_extern_t value{};
    if (wasmtime_instance_export_get(context, &instance, name.data(), name.size(), &value))
        wasmtime_extern_delete(&value);
    return value;
}

uint32_t Guest::call(wasmtime_func_t function, std::span<const wasmtime_val_t> args, bool returnsWord) {
    wasm_trap_t* trap = nullptr;
    wasmtime_val_t result{};
    auto* error = wasmtime_func_call(context, &function, args.data(), args.size(), &result, returnsWord, &trap);
    checked(error, "trap", trap);
    return uint32_t(result.of.i32);
}

Json Guest::invoke(const std::string& payload, const std::string& document) {
    resetBudget();
    auto& state = *callbacks;
    struct Reset {
        Callbacks& state;
        ~Reset() {
            state.active = state.allowResult = state.denied = state.invalid = false;
            state.document = {};
            state.result.reset();
            state.logs.clear();
        }
    } reset{state};
    state.active = true;
    state.document = document;
    const uint32_t length = payload.size();
    const std::array size{word(length)};
    const auto address = call(allocate, size, true);
    {
        const Memory region(context, memory);
        if (address == 0 || !region.valid(address, length))
            throw Failure("trap", "Guest allocator returned an invalid range");
        std::memcpy(region.data + address, payload.data(), length);
    }
    const std::array args{word(address), size[0]};
    state.allowResult = true;
    const auto status = call(run, args, true);
    state.allowResult = false;
    call(release, args, false);
    if (state.denied) throw Failure("denied", "Document read was not granted");
    if (state.invalid) throw Failure("guest_error", "Guest sent an invalid callback");
    Json response{{"status", status == 0 ? "ok" : "guest_error"},
                  {"guest_status", status}, {"logs", state.logs}};
    if (status == 0) {
        if (!state.result || !jsonDepthWithin(*state.result, policy.maxJSONDepth))
            throw Failure("guest_error", "Guest did not emit valid JSON");
        auto value = Json::parse(*state.result, nullptr, false);
        if (value.is_discarded()) throw Failure("guest_error", "Guest did not emit valid JSON");
        response["value"] = std::move(value);
    }
    return response;
}
