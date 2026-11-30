#include "component_runtime.hpp"

#include <exception>

namespace {

using namespace std::literals;

constexpr auto loggingInterface = "lava:editor/logging@0.1.0"sv;
constexpr auto commandInterface = "lava:editor/text-command@0.1.0"sv;
constexpr auto runName = "run"sv;
constexpr size_t maxEdits = 256;

template<class T, auto Delete>
struct Value {
    T value{};
    ~Value() { Delete(&value); }
};

using ComponentValue = Value<wasmtime_component_val_t, wasmtime_component_val_delete>;
using ComponentType = Value<wasmtime_component_valtype_t, wasmtime_component_valtype_delete>;
struct Item {
    wasmtime_component_item_t value{};
    bool present = false;
    ~Item() { if (present) wasmtime_component_item_delete(&value); }
};

bool recordField(const wasmtime_component_valtype_t& type, size_t index, std::string_view expected,
                 wasmtime_component_valtype_kind_t kind, ComponentType& field) {
    const char* name = nullptr;
    size_t length = 0;
    return wasmtime_component_record_type_field_nth(type.of.record, index, &name, &length, &field.value) &&
        std::string_view(name, length) == expected && field.value.kind == kind;
}

bool matchesRecord(const wasmtime_component_valtype_t& type,
                   std::initializer_list<std::pair<std::string_view, wasmtime_component_valtype_kind_t>> fields) {
    if (type.kind != WASMTIME_COMPONENT_VALTYPE_RECORD ||
        wasmtime_component_record_type_field_count(type.of.record) != fields.size()) return false;
    size_t i = 0;
    for (const auto& [name, kind] : fields) {
        ComponentType field;
        if (!recordField(type, i++, name, kind, field)) return false;
    }
    return true;
}

bool commandSignature(const wasmtime_component_func_type_t* function) {
    ComponentType input, result, plan, error, edits, edit;
    const char* paramName = nullptr;
    size_t nameLength = 0;
    if (wasmtime_component_func_type_async(function) || wasmtime_component_func_type_param_count(function) != 1 ||
        !wasmtime_component_func_type_param_nth(function, 0, &paramName, &nameLength, &input.value) ||
        !matchesRecord(input.value, {{"revision", WASMTIME_COMPONENT_VALTYPE_U64},
                                     {"text", WASMTIME_COMPONENT_VALTYPE_STRING}}) ||
        !wasmtime_component_func_type_result(function, &result.value) ||
        result.value.kind != WASMTIME_COMPONENT_VALTYPE_RESULT ||
        !wasmtime_component_result_type_ok(result.value.of.result, &plan.value) ||
        !matchesRecord(plan.value, {{"revision", WASMTIME_COMPONENT_VALTYPE_U64},
                                    {"edits", WASMTIME_COMPONENT_VALTYPE_LIST}}) ||
        !recordField(plan.value, 1, "edits", WASMTIME_COMPONENT_VALTYPE_LIST, edits) ||
        !wasmtime_component_result_type_err(result.value.of.result, &error.value) ||
        error.value.kind != WASMTIME_COMPONENT_VALTYPE_ENUM ||
        wasmtime_component_enum_type_names_count(error.value.of.enum_) != 2) return false;

    const std::array names{"empty-document"sv, "resource-limit"sv};
    for (size_t i = 0; i < names.size(); ++i) {
        const char* name = nullptr;
        size_t length = 0;
        if (!wasmtime_component_enum_type_names_nth(error.value.of.enum_, i, &name, &length) ||
            std::string_view(name, length) != names[i]) return false;
    }
    wasmtime_component_list_type_element(edits.value.of.list, &edit.value);
    return matchesRecord(edit.value, {{"start-byte", WASMTIME_COMPONENT_VALTYPE_U32},
                                     {"end-byte", WASMTIME_COMPONENT_VALTYPE_U32},
                                     {"replacement", WASMTIME_COMPONENT_VALTYPE_STRING}});
}

bool loggingSignature(const wasmtime_component_instance_type_t* type, const wasm_engine_t* engine) {
    Item item;
    item.present = wasmtime_component_instance_type_export_get(type, engine, "log", 3, &item.value);
    if (!item.present || item.value.kind != WASMTIME_COMPONENT_ITEM_COMPONENT_FUNC ||
        wasmtime_component_instance_type_export_count(type, engine) != 1) return false;
    const auto* function = item.value.of.component_func;
    const char* name = nullptr;
    size_t length = 0;
    ComponentType param, result;
    return !wasmtime_component_func_type_async(function) && wasmtime_component_func_type_param_count(function) == 1 &&
        wasmtime_component_func_type_param_nth(function, 0, &name, &length, &param.value) &&
        param.value.kind == WASMTIME_COMPONENT_VALTYPE_STRING &&
        !wasmtime_component_func_type_result(function, &result.value);
}

std::string_view view(const wasm_name_t& name) {
    return name.size ? std::string_view(name.data, name.size) : std::string_view{};
}

void checked(wasmtime_error_t* error, std::string status) {
    if (!error) return;
    Owned<wasmtime_error_t, wasmtime_error_delete> owned(error);
    Value<wasm_name_t, wasm_byte_vec_delete> message;
    wasmtime_error_message(error, &message.value);
    const std::string detail(view(message.value));
    // The pinned component call API returns errors for both traps and type failures.
    if (detail.find("wasm trap: interrupt") != std::string::npos) status = "timeout";
    if (detail.find("all fuel consumed") != std::string::npos) status = "resource_limit";
    if (detail.find("resource limit") != std::string::npos ||
        detail.find("exceeds memory limits") != std::string::npos ||
        detail.find("exceeds table limits") != std::string::npos) status = "resource_limit";
    throw Failure(std::move(status), detail);
}

void copy(wasm_name_t& out, std::string_view text) {
    wasm_byte_vec_new(&out, text.size(), text.data());
}

const wasmtime_component_val_t& field(const wasmtime_component_val_t& record, std::string_view name,
                                     wasmtime_component_valkind_t kind) {
    if (record.kind == WASMTIME_COMPONENT_RECORD) {
        const auto& fields = record.of.record;
        for (size_t i = 0; i < fields.size; ++i) {
            const auto& entry = fields.data[i];
            if (view(entry.name) == name && entry.val.kind == kind) return entry.val;
        }
    }
    throw Failure("guest_error", "Edit plan contains an invalid field: " + std::string(name));
}

bool isBoundary(std::string_view text, size_t offset) {
    return offset == text.size() ||
        (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xc0) != 0x80);
}

Json edits(const wasmtime_component_val_t& response, uint64_t revision, std::string_view text, const Policy& policy) {
    if (response.kind != WASMTIME_COMPONENT_RESULT || !response.of.result.val)
        throw Failure("guest_error", "Expected a WIT result");
    const auto& payload = *response.of.result.val;
    if (!response.of.result.is_ok) {
        if (payload.kind == WASMTIME_COMPONENT_ENUM) {
            const auto error = view(payload.of.enumeration);
            if (error == "empty-document" || error == "resource-limit")
                return {{"status", "guest_error"}, {"guest_error", error}};
        }
        throw Failure("guest_error", "Invalid command-error");
    }
    if (field(payload, "revision", WASMTIME_COMPONENT_U64).of.u64 != revision)
        throw Failure("guest_error", "Edit plan revision does not match snapshot");

    const auto& list = field(payload, "edits", WASMTIME_COMPONENT_LIST).of.list;
    if (list.size > maxEdits) throw Failure("guest_error", "Too many edits");
    Json result = Json::array();
    uint32_t previousEnd = 0;
    size_t replacementBytes = 0;
    for (size_t i = 0; i < list.size; ++i) {
        const auto& record = list.data[i];
        const auto start = field(record, "start-byte", WASMTIME_COMPONENT_U32).of.u32;
        const auto end = field(record, "end-byte", WASMTIME_COMPONENT_U32).of.u32;
        const auto replacement = view(field(record, "replacement", WASMTIME_COMPONENT_STRING).of.string);
        if (start > end || start < previousEnd || !isBoundary(text, start) || !isBoundary(text, end))
            throw Failure("guest_error", "Invalid or overlapping UTF-8 edit range");
        if (replacement.size() > policy.maxPayload - replacementBytes)
            throw Failure("guest_error", "Edit replacements exceed policy");
        replacementBytes += replacement.size();
        previousEnd = end;
        result.push_back({{"start-byte", start}, {"end-byte", end}, {"replacement", replacement}});
    }
    return {{"status", "ok"}, {"value", {{"revision", revision}, {"edits", std::move(result)}}}};
}

} // namespace

Runtime::Runtime(const Policy& policy, bool metered) : metered(metered), policy(policy) {
    auto* config = wasm_config_new();
    wasmtime_config_wasm_component_model_set(config, true);
    wasmtime_config_consume_fuel_set(config, metered);
    wasmtime_config_epoch_interruption_set(config, true);
    wasmtime_config_wasm_threads_set(config, false);
    wasmtime_config_wasm_memory64_set(config, false);
    wasmtime_config_wasm_multi_memory_set(config, false);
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

std::shared_ptr<const ComponentModule> Runtime::compile(const std::vector<uint8_t>& bytes) {
    const auto start = Clock::now();
    wasmtime_component_t* raw = nullptr;
    checked(wasmtime_component_new(engine.get(), bytes.data(), bytes.size(), &raw), "validation_error");
    Owned<wasmtime_component_t, wasmtime_component_delete> component(raw);
    Owned<wasmtime_component_type_t, wasmtime_component_type_delete> type(wasmtime_component_type(raw));
    const auto imports = wasmtime_component_type_import_count(type.get(), engine.get());
    for (size_t i = 0; i < imports; ++i) {
        const char* name = nullptr;
        size_t length = 0;
        Item item;
        item.present = wasmtime_component_type_import_nth(type.get(), engine.get(), i, &name, &length, &item.value);
        if (!item.present) throw Failure("validation_error", "Unable to inspect component imports");
        if (std::string_view(name, length) != loggingInterface ||
            item.value.kind != WASMTIME_COMPONENT_ITEM_COMPONENT_INSTANCE)
            throw Failure("denied", "Import is outside the extension world: " + std::string(name, length));
        if (!loggingSignature(item.value.of.component_instance, engine.get()))
            throw Failure("validation_error", "Invalid logging interface");
    }

    Item exported;
    exported.present = wasmtime_component_type_export_get(type.get(), engine.get(), commandInterface.data(),
                                                           commandInterface.size(), &exported.value);
    if (wasmtime_component_type_export_count(type.get(), engine.get()) != 1 ||
        !exported.present || exported.value.kind != WASMTIME_COMPONENT_ITEM_COMPONENT_INSTANCE)
        throw Failure("validation_error", "Expected the versioned text-command export");
    Item function;
    function.present = wasmtime_component_instance_type_export_get(exported.value.of.component_instance,
        engine.get(), runName.data(), runName.size(), &function.value);
    if (!function.present || function.value.kind != WASMTIME_COMPONENT_ITEM_COMPONENT_FUNC)
        throw Failure("validation_error", "Expected the text-command run function");
    if (!commandSignature(function.value.of.component_func))
        throw Failure("validation_error", "Invalid text-command run signature");

    return std::make_shared<ComponentModule>(ComponentModule{std::move(component), elapsed(start)});
}

std::unique_ptr<ComponentInstance> Runtime::instantiate(const ComponentModule& module, bool) {
    return std::make_unique<ComponentInstance>(engine.get(), policy, metered, module);
}

ComponentInstance::ComponentInstance(wasm_engine_t* engine, const Policy& policy, bool metered,
                                     const ComponentModule& module)
    : policy(policy), metered(metered), store(wasmtime_store_new(engine, nullptr, nullptr)),
      context(wasmtime_store_context(store.get())) {
    // Component adapters can instantiate several internal core modules. The store
    // admits only one linear memory, keeping maxMemory a per-extension ceiling.
    wasmtime_store_limiter(store.get(), policy.maxMemory, policy.maxTable, 16, 8, 1);
    Owned<wasmtime_component_linker_t, wasmtime_component_linker_delete> linker(
        wasmtime_component_linker_new(engine));
    {
        using LinkerScope = Owned<wasmtime_component_linker_instance_t, wasmtime_component_linker_instance_delete>;
        LinkerScope root(wasmtime_component_linker_root(linker.get()));
        wasmtime_component_linker_instance_t* raw = nullptr;
        checked(wasmtime_component_linker_instance_add_instance(root.get(), loggingInterface.data(),
                                                                 loggingInterface.size(), &raw), "host_error");
        LinkerScope logging(raw);
        checked(wasmtime_component_linker_instance_add_func(logging.get(), "log", 3, log, this, nullptr), "host_error");
    }
    resetBudget();
    wasmtime_component_instance_t instance{};
    checked(wasmtime_component_linker_instantiate(linker.get(), context, module.component.get(), &instance),
            "validation_error");

    using Index = Owned<wasmtime_component_export_index_t, wasmtime_component_export_index_delete>;
    Index api(wasmtime_component_instance_get_export_index(&instance, context, nullptr, commandInterface.data(),
                                                           commandInterface.size()));
    if (!api) throw Failure("validation_error", "Missing text-command export");
    Index entry(wasmtime_component_instance_get_export_index(&instance, context, api.get(), runName.data(), runName.size()));
    if (!entry || !wasmtime_component_instance_get_func(&instance, context, entry.get(), &run))
        throw Failure("validation_error", "Missing text-command run function");
}

void ComponentInstance::resetBudget() {
    if (metered) checked(wasmtime_context_set_fuel(context, policy.fuel), "host_error");
    wasmtime_context_set_epoch_deadline(context, policy.deadlineMilliseconds / policy.epochMilliseconds + 1);
}

wasmtime_error_t* ComponentInstance::log(void* data, wasmtime_context_t*, const wasmtime_component_func_type_t*,
                                         wasmtime_component_val_t* args, size_t nargs,
                                         wasmtime_component_val_t*, size_t nresults) noexcept {
    auto& instance = *static_cast<ComponentInstance*>(data);
    if (nargs != 1 || nresults != 0 || args[0].kind != WASMTIME_COMPONENT_STRING)
        return wasmtime_error_new("Invalid logging signature");
    const auto message = view(args[0].of.string);
    if (!instance.invoking || instance.logs.size() >= instance.policy.maxLogs ||
        message.size() > instance.policy.maxLogBytes) return nullptr;
    try { instance.logs.emplace_back(message); }
    catch (...) { return wasmtime_error_new("Log allocation failed"); }
    return nullptr;
}

Json ComponentInstance::invoke(const std::string& payload, const std::string&) {
    const auto request = Json::parse(payload);
    if (!request.is_object() || !request.contains("revision") || !request["revision"].is_number_unsigned() ||
        !request.contains("text") || !request["text"].is_string())
        throw Failure("validation_error", "Expected a snapshot with an unsigned revision and UTF-8 text");
    const auto revision = request["revision"].get<uint64_t>();
    const auto& text = request["text"].get_ref<const std::string&>();

    ComponentValue argument;
    argument.value.kind = WASMTIME_COMPONENT_RECORD;
    auto& record = argument.value.of.record;
    wasmtime_component_valrecord_new_uninit(&record, 2);
    record.data[0] = {};
    record.data[1] = {};
    copy(record.data[0].name, "revision");
    record.data[0].val.kind = WASMTIME_COMPONENT_U64;
    record.data[0].val.of.u64 = revision;
    copy(record.data[1].name, "text");
    record.data[1].val.kind = WASMTIME_COMPONENT_STRING;
    copy(record.data[1].val.of.string, text);

    resetBudget();
    struct Reset {
        ComponentInstance& instance;
        ~Reset() { instance.invoking = false; instance.logs.clear(); }
    } reset{*this};
    invoking = true;
    ComponentValue returned;
    checked(wasmtime_component_func_call(&run, context, &argument.value, 1, &returned.value, 1), "trap");
    Json response;
    std::exception_ptr parseFailure;
    try { response = edits(returned.value, revision, text, policy); }
    catch (...) { parseFailure = std::current_exception(); }
    // Canonical ABI cleanup may execute guest code. Use the same invocation budget.
    checked(wasmtime_component_func_post_return(&run, context), "trap");
    if (parseFailure) std::rethrow_exception(parseFailure);
    response["logs"] = logs;
    return response;
}
