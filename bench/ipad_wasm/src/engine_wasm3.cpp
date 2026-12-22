#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include "engine.h"
#include "host.h"
#include "imports.h"
#include "wasm3.h"

struct Module {
    IM3Runtime runtime;
    IM3Module module;
    std::string error;
};

static IM3Environment environment;
static const char* const kOutOfTime = "out of time";
static constexpr uint32_t kStackBytes = 64 * 1024;

template <class T>
static T read(const uint64_t* slot) {
    T value;
    std::memcpy(&value, slot, sizeof value);
    return value;
}

template <auto F>
struct Import;

template <class R, class... A, R (*F)(A...)>
struct Import<F> {
    static const void* call(IM3Runtime, IM3ImportContext, uint64_t* stack, void*) {
        return dv_late() ? kOutOfTime : run(stack, std::index_sequence_for<A...>{});
    }
    template <size_t... I>
    static const void* run(uint64_t* stack, std::index_sequence<I...>) {
        if constexpr (std::is_void_v<R>) {
            F(read<A>(stack + I)...);
        } else {
            R result = F(read<A>(stack + 1 + I)...);
            std::memcpy(stack, &result, sizeof result);
        }
        return m3Err_none;
    }
    template <class T>
    static constexpr char letter = std::is_void_v<T> ? 'v' : std::is_same_v<T, float> ? 'f' : 'i';
    static std::string signature() { return std::string{letter<R>, '(', letter<A>..., ')'}; }
};

static const void* query_next(IM3Runtime runtime, IM3ImportContext, uint64_t* stack, void* memory) {
    if (dv_late()) return kOutOfTime;
    int rows = dv_query_next_at(static_cast<uint8_t*>(memory), m3_GetMemorySize(runtime), read<uint32_t>(stack + 1), read<uint32_t>(stack + 2));
    std::memcpy(stack, &rows, sizeof rows);
    return m3Err_none;
}

static M3Result link(IM3Module module, const char* name, const std::string& signature, M3RawCall call) {
    M3Result result = m3_LinkRawFunction(module, "env", name, signature.c_str(), call);
    return result == m3Err_functionLookupFailed ? m3Err_none : result;
}

static M3Result link_all(IM3Module module) {
#define X(name) \
    if (M3Result result = link(module, #name, Import<name>::signature(), Import<name>::call)) return result;
    DV_BULK_CALLS(X)
#undef X
    return link(module, "dv_query_next", "i(ii)", query_next);
}

void engine_start(bool) { environment = m3_NewEnvironment(); }

Module* module_load(const char* name, const uint8_t* bytes, uint32_t size) {
    auto* loaded = new Module{m3_NewRuntime(environment, kStackBytes, nullptr), nullptr, {}};
    M3Result result = m3_ParseModule(environment, &loaded->module, bytes, size);
    if (!result) result = m3_LoadModule(loaded->runtime, loaded->module);
    if (!result) result = link_all(loaded->module);
    if (!result) return loaded;
    fprintf(stderr, "wasm3 can't load %s: %s\n", name, result);
    module_unload(loaded);
    return nullptr;
}

void module_unload(Module* loaded) {
    m3_FreeRuntime(loaded->runtime);
    delete loaded;
}

const Function* module_function(Module* loaded, const char* name) {
    IM3Function function = nullptr;
    return m3_FindFunction(&function, loaded->runtime, name) ? nullptr : reinterpret_cast<const Function*>(function);
}

void module_limit(Module*, double) {}
void module_pause_every(Module*, double) {}
double module_spent(Module*) { return 0; }

bool module_call(Module* loaded, const Function* handle, int32_t rows, float x, double* result) {
    auto function = reinterpret_cast<IM3Function>(const_cast<Function*>(handle));
    M3Result error = m3_CallV(function, rows, double(x));
    if (!error) error = m3_GetResultsV(function, result);
    if (error) loaded->error = error;
    return !error;
}

const char* module_error(Module* loaded) { return loaded->error.c_str(); }
