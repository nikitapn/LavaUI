// async-extension-host-wasmtime <model.wasm>: the same host as
// async/host (WasmKit), over Wasmtime's C API, for the same guest
// (async/README.md).
//
// Every call into the guest happens on the main thread, from one event
// queue, and returns as soon as the guest has nothing left to run.
// Processes are read and written on threads of their own, and timers sleep
// on theirs; what happens comes back to the guest as events.

#include <wasi.h>
#include <wasmtime.h>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace {

using Clock = std::chrono::steady_clock;
const auto started = Clock::now();

std::string stamp() {
    char text[32];
    std::snprintf(text, sizeof text, "%7.1f ms",
                  std::chrono::duration<double, std::milli>(Clock::now() - started).count());
    return text;
}

[[noreturn]] void fail(const std::string& what, wasmtime_error_t* error = nullptr, wasm_trap_t* trap = nullptr) {
    wasm_byte_vec_t message{};
    if (error) wasmtime_error_message(error, &message);
    else if (trap) wasm_trap_message(trap, &message);
    std::fprintf(stderr, "%s  host: %s: %.*s\n", stamp().c_str(), what.c_str(), int(message.size), message.data);
    std::exit(3);
}

enum EventKind : int32_t { Stdout = 1, Stderr, Exited, Writable, Timer };

// MARK: - The event queue

/// What the main thread runs, in order: every call into the guest.
class EventQueue {
public:
    void post(std::function<void()> work) {
        {
            std::lock_guard lock(mutex);
            queue.push_back(std::move(work));
        }
        ready.notify_one();
    }

    std::function<void()> next() {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&] { return !queue.empty(); });
        auto work = std::move(queue.front());
        queue.pop_front();
        return work;
    }

private:
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> queue;
};

EventQueue events;

// MARK: - The guest

struct Guest {
    wasmtime_context_t* context = nullptr;
    wasmtime_instance_t instance{};
    wasmtime_memory_t memory{};
    std::map<std::string, wasmtime_func_t> functions;
    int calls = 0;
    std::chrono::nanoseconds busy{0};

    wasmtime_func_t function(const std::string& name) {
        if (auto found = functions.find(name); found != functions.end()) return found->second;
        wasmtime_extern_t item{};
        if (!wasmtime_instance_export_get(context, &instance, name.data(), name.size(), &item) ||
            item.kind != WASMTIME_EXTERN_FUNC)
            fail("missing export " + name);
        functions[name] = item.of.func;
        return item.of.func;
    }

    std::optional<uint32_t> call(const std::string& name, std::vector<wasmtime_val_t> arguments, bool returnsWord) {
        const auto begin = Clock::now();
        auto func = function(name);
        wasmtime_val_t result{};
        wasm_trap_t* trap = nullptr;
        auto* error = wasmtime_func_call(context, &func, arguments.data(), arguments.size(), &result,
                                         returnsWord ? 1 : 0, &trap);
        ++calls;
        busy += Clock::now() - begin;
        if (error || trap) fail("the guest trapped in " + name, error, trap);
        if (!returnsWord) return std::nullopt;
        return uint32_t(result.of.i32);
    }

    std::vector<uint8_t> bytes(wasmtime_context_t* in, wasmtime_memory_t mem, uint32_t address, uint32_t count) {
        auto* data = wasmtime_memory_data(in, &mem);
        const auto size = wasmtime_memory_data_size(in, &mem);
        if (uint64_t(address) + count > size) return {};
        return {data + address, data + address + count};
    }

    /// An event, its bytes copied into memory the guest allocated.
    void deliver(EventKind kind, int32_t handle, int64_t value = 0, const std::vector<uint8_t>& data = {}) {
        uint32_t address = 0;
        if (!data.empty()) {
            address = *call("lava_alloc", {i32(uint32_t(data.size()))}, true);
            std::memcpy(wasmtime_memory_data(context, &memory) + address, data.data(), data.size());
        }
        wasmtime_val_t value64{};
        value64.kind = WASMTIME_I64;
        value64.of.i64 = value;
        call("lava_event", {i32(uint32_t(kind)), i32(uint32_t(handle)), value64, i32(address),
                            i32(uint32_t(data.size()))}, false);
        if (address) call("lava_free", {i32(address), i32(uint32_t(data.size()))}, false);
    }

    static wasmtime_val_t i32(uint32_t value) {
        wasmtime_val_t result{};
        result.kind = WASMTIME_I32;
        result.of.i32 = int32_t(value);
        return result;
    }
};

Guest guest;

void post(EventKind kind, int32_t handle, int64_t value = 0, std::vector<uint8_t> data = {},
          std::function<void()> then = {}) {
    events.post([=, data = std::move(data)] {
        guest.deliver(kind, handle, value, data);
        if (then) then();
    });
}

// MARK: - Processes

/// A process the guest started: its pipes are read and written here, on
/// threads of their own, and the guest is never blocked by it.
class HostedProcess {
public:
    static constexpr size_t inputLimit = 1 << 20;
    static constexpr ptrdiff_t outputWindow = 16;

    HostedProcess(int32_t handle, const std::vector<std::string>& argv) : handle(handle) {
        int in[2], out[2], err[2];
        if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC))
            throw std::runtime_error("pipe");
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, in[0], 0);
        posix_spawn_file_actions_adddup2(&actions, out[1], 1);
        posix_spawn_file_actions_adddup2(&actions, err[1], 2);
        std::vector<char*> args;
        for (auto& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
        args.push_back(nullptr);
        const int status = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        close(in[0]);
        close(out[1]);
        close(err[1]);
        if (status != 0) {
            close(in[1]);
            close(out[0]);
            close(err[0]);
            throw std::runtime_error("spawn");
        }
        input = in[1];
        readers.emplace_back([this, fd = out[0]] { read(fd, Stdout); });
        readers.emplace_back([this, fd = err[0]] { read(fd, Stderr); });
        writer = std::thread([this] { writeLoop(); });
        waiter = std::thread([this] {
            int status = 0;
            waitpid(pid, &status, 0);
            for (auto& reader : readers) reader.join();
            {
                std::lock_guard lock(mutex);
                gone = true;
            }
            wake.notify_all();
            post(Exited, this->handle, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
        });
    }

    /// From the guest: never blocks. 0, room left; 1, queued past the
    /// limit — a `writable` event follows; -1, gone.
    int32_t write(std::optional<std::vector<uint8_t>> data) {
        std::lock_guard lock(mutex);
        if (gone) return -1;
        queuedBytes += data ? data->size() : 0;
        queue.push_back(std::move(data));
        wake.notify_all();
        if (queuedBytes > inputLimit) {
            full = true;
            return 1;
        }
        return 0;
    }

private:
    void read(int fd, EventKind kind) {
        auto window = std::make_shared<std::counting_semaphore<>>(outputWindow);
        std::vector<uint8_t> buffer(65536);
        while (true) {
            const auto count = ::read(fd, buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            window->acquire();
            post(kind, handle, 0, {buffer.begin(), buffer.begin() + count}, [window] { window->release(); });
        }
        close(fd);
    }

    void writeLoop() {
        while (true) {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return !queue.empty() || gone; });
            if (queue.empty()) break;
            auto next = std::move(queue.front());
            queue.pop_front();
            lock.unlock();
            if (!next) break;
            size_t written = 0;
            while (written < next->size()) {
                const auto count = ::write(input, next->data() + written, next->size() - written);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) {
                    close(input);
                    return;
                }
                written += size_t(count);
            }
            lock.lock();
            queuedBytes -= next->size();
            const bool announce = full && queuedBytes <= inputLimit / 2;
            if (announce) full = false;
            lock.unlock();
            if (announce) post(Writable, handle);
        }
        close(input);
    }

    int32_t handle;
    pid_t pid = 0;
    int input = -1;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::optional<std::vector<uint8_t>>> queue;
    size_t queuedBytes = 0;
    bool full = false;
    bool gone = false;
    std::vector<std::thread> readers;
    std::thread writer, waiter;
};

std::map<int32_t, std::unique_ptr<HostedProcess>> processes;
int32_t nextHandle = 1;
int32_t nextTimer = 1;
int timers = 0;
std::optional<int> finished;

// MARK: - Imports

std::vector<uint8_t> callerBytes(wasmtime_caller_t* caller, uint32_t address, uint32_t count) {
    wasmtime_extern_t item{};
    if (!wasmtime_caller_export_get(caller, "memory", 6, &item) || item.kind != WASMTIME_EXTERN_MEMORY) return {};
    return guest.bytes(wasmtime_caller_context(caller), item.of.memory, address, count);
}

wasm_trap_t* dispatch(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t,
                      wasmtime_val_t* results, size_t nresults) {
    const std::string name = static_cast<const char*>(env);
    auto word = [&](int32_t value) {
        if (nresults) {
            results[0].kind = WASMTIME_I32;
            results[0].of.i32 = value;
        }
    };
    if (name == "log") {
        auto text = callerBytes(caller, uint32_t(args[0].of.i32), uint32_t(args[1].of.i32));
        std::printf("%s  %.*s\n", stamp().c_str(), int(text.size()), reinterpret_cast<const char*>(text.data()));
        std::fflush(stdout);
    } else if (name == "process_start") {
        auto bytes = callerBytes(caller, uint32_t(args[0].of.i32), uint32_t(args[1].of.i32));
        std::vector<std::string> argv(1);
        for (auto byte : bytes) {
            if (byte == 0) argv.emplace_back();
            else argv.back().push_back(char(byte));
        }
        const auto handle = nextHandle++;
        try {
            processes[handle] = std::make_unique<HostedProcess>(handle, argv);
            word(handle);
        } catch (...) {
            word(-1);
        }
    } else if (name == "process_write") {
        auto found = processes.find(args[0].of.i32);
        auto bytes = callerBytes(caller, uint32_t(args[1].of.i32), uint32_t(args[2].of.i32));
        word(found == processes.end() ? -1 : found->second->write(std::move(bytes)));
    } else if (name == "process_close_input") {
        if (auto found = processes.find(args[0].of.i32); found != processes.end()) found->second->write(std::nullopt);
    } else if (name == "timer_start") {
        const auto id = nextTimer++;
        ++timers;
        std::thread([id, delay = std::chrono::nanoseconds(uint64_t(args[0].of.i64))] {
            std::this_thread::sleep_for(delay);
            post(Timer, id);
        }).detach();
        word(id);
    } else if (name == "finish") {
        finished = args[0].of.i32;
    }
    return nullptr;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: async-extension-host-wasmtime <model.wasm>\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    std::ifstream file(argv[1], std::ios::binary);
    std::vector<uint8_t> wasm{std::istreambuf_iterator<char>(file), {}};

    // WASMTIME_CACHE_CONFIG names a cache configuration (a TOML file with a
    // [cache] directory): the compiled module is kept there, and the next
    // start skips Cranelift.
    auto* config = wasm_config_new();
    if (const char* cache = std::getenv("WASMTIME_CACHE_CONFIG"))
        if (auto* error = wasmtime_config_cache_config_load(config, cache)) fail("cache", error);
    auto* engine = wasm_engine_new_with_config(config);
    wasmtime_module_t* module = nullptr;
    if (auto* error = wasmtime_module_new(engine, wasm.data(), wasm.size(), &module)) fail("compile", error);
    std::printf("%s  host: compiled\n", stamp().c_str());

    auto* store = wasmtime_store_new(engine, nullptr, nullptr);
    guest.context = wasmtime_store_context(store);
    auto* wasi = wasi_config_new();
    wasi_config_inherit_stdout(wasi);
    wasi_config_inherit_stderr(wasi);
    if (auto* error = wasmtime_context_set_wasi(guest.context, wasi)) fail("wasi", error);
    auto* linker = wasmtime_linker_new(engine);
    if (auto* error = wasmtime_linker_define_wasi(linker)) fail("wasi", error);

    // The guest's own imports, by the types it declared.
    wasm_importtype_vec_t imports;
    wasmtime_module_imports(module, &imports);
    static std::vector<std::string> names;
    names.reserve(imports.size);
    for (size_t i = 0; i < imports.size; ++i) {
        const auto* module_name = wasm_importtype_module(imports.data[i]);
        if (std::string(module_name->data, module_name->size) != "lava_async_v1") continue;
        const auto* item = wasm_importtype_name(imports.data[i]);
        names.emplace_back(item->data, item->size);
        if (auto* error = wasmtime_linker_define_func(
                linker, "lava_async_v1", 13, item->data, item->size,
                wasm_externtype_as_functype_const(wasm_importtype_type(imports.data[i])),
                dispatch, const_cast<char*>(names.back().c_str()), nullptr))
            fail("define", error);
    }
    wasm_importtype_vec_delete(&imports);

    wasm_trap_t* trap = nullptr;
    if (auto* error = wasmtime_linker_instantiate(linker, guest.context, module, &guest.instance, &trap); error || trap)
        fail("instantiate", error, trap);
    wasmtime_extern_t memory{};
    wasmtime_instance_export_get(guest.context, &guest.instance, "memory", 6, &memory);
    guest.memory = memory.of.memory;
    guest.call("_initialize", {}, false);
    std::printf("%s  host: instantiated\n", stamp().c_str());

    events.post([] { guest.call("lava_start", {}, true); });
    while (!finished) events.next()();
    std::printf("%s  host: the guest finished with %d after %d calls into it, %.1f ms inside them; %d timers\n",
                stamp().c_str(), *finished, guest.calls,
                std::chrono::duration<double, std::milli>(guest.busy).count(), timers);
    std::fflush(stdout);
    std::_Exit(*finished);
}
