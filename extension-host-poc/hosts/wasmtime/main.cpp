#if defined(LAVA_COMPONENT_HOST)
#include "component_runtime.hpp"
#else
#include "runtime.hpp"
#endif

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <span>
#include <string_view>

using namespace std::chrono_literals;
using namespace std::literals;

namespace {

struct Entry {
    std::shared_ptr<const Runtime::Module> compiled;
    bool documentAllowed;
    std::unique_ptr<Runtime::Instance> guest;
    int64_t generation;
    std::vector<Clock::time_point> failures;
};

bool validID(std::string_view id) {
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._";
    return !id.empty() && id.size() <= 128 && id.find_first_not_of(allowed) == id.npos;
}

bool contains(const Json& values, std::string_view needle) {
    return values.is_array() && std::ranges::any_of(values, [&](const auto& value) {
        return value.is_string() && value.template get_ref<const std::string&>() == needle;
    });
}

Json failureResponse(const Failure& failure) {
    return {{"status", failure.status}, {"diagnostic", std::string(failure.what()).substr(0, 2048)}};
}

class Host {
    Runtime runtime;
    std::vector<std::pair<std::vector<uint8_t>, std::shared_ptr<const Runtime::Module>>> cache;
    std::map<std::string, Entry> entries;
    const Policy& policy;
    bool testControls;
    int64_t generations = 0;

    Json load(const std::string& id, const Json& params) {
        if (entries.contains(id)) throw Failure("validation_error", "Extension already loaded");
        if (entries.size() >= policy.maxInstances) throw Failure("resource_limit", "Instance limit reached");
        const auto& manifest = params.at("manifest");
        const auto path = manifest.value("entrypoint", ""s);
        const auto permissions = manifest.value("permissions", Json());
        const auto unsupported = [](const auto& permission) { return !Runtime::allowsPermission(permission); };
        if (manifest.value("id", ""s) != id || manifest.at("abi") != policy.abi || !path.starts_with('/') ||
            !permissions.is_array() || std::ranges::any_of(permissions, unsupported))
            throw Failure("validation_error", "Invalid manifest");

        if (!std::filesystem::is_regular_file(path)) throw Failure("validation_error", "Expected a regular module file");
        std::error_code error;
        if (std::filesystem::file_size(path, error) > policy.maxModule && !error)
            throw Failure("resource_limit", "Module exceeds policy");
        std::ifstream file(path, std::ios::binary);
        if (!file) throw Failure("host_error", "Cannot open module");
        std::vector<uint8_t> bytes;
        for (std::array<char, 16'384> chunk; file;) {
            file.read(chunk.data(), chunk.size());
            const auto count = file.gcount();
            if (bytes.size() + count > policy.maxModule) throw Failure("resource_limit", "Module exceeds policy");
            bytes.insert(bytes.end(), chunk.data(), chunk.data() + count);
        }
        if (!file.eof()) throw Failure("host_error", "Cannot read module");
        auto hit = std::ranges::find(cache, bytes, [](const auto& item) -> const auto& { return item.first; });
        const bool warm = hit != cache.end();
        std::shared_ptr<const Runtime::Module> compiled;
        if (warm) {
            compiled = hit->second;
            std::rotate(hit, hit + 1, cache.end());
        } else {
            compiled = runtime.compile(bytes);
            if (cache.size() == policy.maxCachedModules) cache.erase(cache.begin());
            cache.emplace_back(std::move(bytes), compiled);
        }
        const auto start = Clock::now();
        const bool allowed = contains(permissions, "document.read") &&
            contains(params.value("grants", Json()), "document.read");
        auto guest = runtime.instantiate(*compiled, allowed);
        const auto instantiateNS = elapsed(start);
        entries.emplace(id, Entry{compiled, allowed, std::move(guest), ++generations, {}});
        return {{"status", "ok"}, {"generation", generations}, {"cache_hit", warm},
                {"compile_ns", warm ? 0 : compiled->compileNS}, {"instantiate_ns", instantiateNS}};
    }

    Json invoke(Entry& entry, const Json& params) {
        const auto payload = params.at("request").dump();
        const auto document = params.value("document", ""s);
        if (payload.size() > policy.maxPayload || document.size() > policy.maxPayload)
            throw Failure("resource_limit", "Payload exceeds policy");

        std::erase_if(entry.failures, [](auto time) { return Clock::now() - time > 60s; });
        if (entry.failures.size() >= 3)
            return {{"status", "resource_limit"}, {"diagnostic", "Extension restart cutoff"}, {"generation", entry.generation}};
        try {
            if (!entry.guest) {
                entry.guest = runtime.instantiate(*entry.compiled, entry.documentAllowed);
                entry.generation = ++generations;
            }
            auto response = entry.guest->invoke(payload, document);
            response["generation"] = entry.generation;
            return response;
        } catch (const Failure& failure) {
            if (failure.status == "trap" || failure.status == "timeout" || failure.status == "resource_limit") {
                entry.guest.reset();
                entry.failures.push_back(Clock::now());
            }
            auto response = failureResponse(failure);
            response["generation"] = entry.generation;
            return response;
        }
    }

public:
    Host(const Policy& policy, bool metered, bool testControls)
        : runtime(policy, metered), policy(policy), testControls(testControls) {}

    Json handle(std::string_view method, const Json& params) {
        if (method == "ping" || method == "shutdown") return {{"status", "ok"}};
        if (testControls && method == "test_abort") std::abort();
        if (method == "list") {
            auto list = Json::array();
            for (const auto& [id, entry] : entries)
                list.push_back({{"extension", id}, {"generation", entry.generation}, {"ready", bool(entry.guest)}});
            return {{"status", "ok"}, {"value", list}};
        }
        if (method != "load" && method != "unload" && method != "invoke")
            throw Failure("validation_error", "Unknown method");
        const auto id = params.at("extension").get<std::string>();
        if (!validID(id)) throw Failure("validation_error", "Invalid extension ID");
        if (method == "load") return load(id, params);
        const auto entry = entries.find(id);
        if (entry == entries.end()) throw Failure("validation_error", "Extension not loaded");
        if (method == "invoke") return invoke(entry->second, params);
        entries.erase(entry);
        return {{"status", "ok"}};
    }
};

void serve(const Policy& policy, bool metered, bool testControls) {
    Host host(policy, metered, testControls);
    for (std::array<uint8_t, 4> header; ; ) {
        std::cin.read(reinterpret_cast<char*>(header.data()), header.size());
        if (std::cin.eof() && std::cin.gcount() == 0) return;
        uint32_t size = 0;
        for (auto byte : header) size = (size << 8) | byte;
        if (!std::cin || size == 0 || size > policy.maxFrame)
            throw Failure("validation_error", "Invalid frame");
        std::string frame(size, '\0');
        if (!std::cin.read(frame.data(), frame.size()))
            throw Failure("validation_error", "Truncated frame");

        const auto start = Clock::now();
        std::string method;
        Json id = nullptr, result;
        try {
            if (!jsonDepthWithin(frame, policy.maxJSONDepth))
                throw Failure("validation_error", "Invalid JSON frame");
            const auto request = Json::parse(frame);
            if (request.at("jsonrpc") != "2.0" || !request.at("id").is_string() ||
                !request.at("params").is_object())
                throw Failure("validation_error", "Invalid JSON-RPC request");
            id = request.at("id");
            method = request.at("method").get<std::string>();
            result = host.handle(method, request.at("params"));
        } catch (const Failure& failure) { result = failureResponse(failure); }
        catch (const Json::exception&) { result = failureResponse(Failure("validation_error", "Invalid request or params")); }
        catch (const std::exception& error) { result = failureResponse(Failure("host_error", error.what())); }

        result["elapsed_ns"] = elapsed(start);
        const auto response = Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}
            .dump(-1, ' ', false, Json::error_handler_t::replace);
        size = response.size();
        for (size_t i = header.size(); i > 0; --i) {
            header[i - 1] = uint8_t(size);
            size >>= 8;
        }
        std::cout.write(reinterpret_cast<const char*>(header.data()), header.size());
        std::cout.write(response.data(), response.size()).flush();
        if (!std::cout || method == "shutdown") return;
    }
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc < 2) throw Failure("host_error", "Expected an ABI policy path");
        std::ifstream policyFile(argv[1]);
        auto policy = Json::parse(policyFile).get<Policy>();
        const std::span<char*> args(argv + 2, argc - 2);
        const auto hasOption = [&](std::string_view option) { return std::ranges::find(args, option) != args.end(); };
        const bool testControls = hasOption("--test-controls");
        if (testControls) policy.imports["host_test"] = {{"block", ":"}};
        serve(policy, !hasOption("--unmetered"), testControls);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
