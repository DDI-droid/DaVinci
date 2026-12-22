// Wasmi through the C API it ships.
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "engine.h"
#include "host.h"
#include "imports.h"
#include <wasm.h>
#include <wasmi/config.h>

struct Module {
    wasm_store_t* store = nullptr;
    wasm_module_t* module = nullptr;
    wasm_instance_t* instance = nullptr;
    std::vector<wasm_func_t*> imports;
    wasm_extern_vec_t exports = WASM_EMPTY_VEC;
    std::map<std::string, wasm_extern_t*> by_name;
    wasm_memory_t* memory = nullptr;
    std::string error;
};

static wasm_engine_t* engine;

static wasm_trap_t* out_of_time(Module* loaded) {
    wasm_message_t message;
    wasm_name_new_from_string_nt(&message, "out of time");
    wasm_trap_t* trap = wasm_trap_new(loaded->store, &message);
    wasm_name_delete(&message);
    return trap;
}

template <class T>
static T read(const wasm_val_t& value) {
    if constexpr (std::is_same_v<T, float>) return value.of.f32;
    else return value.of.i32;
}

static void write(wasm_val_t& to, int32_t value) {
    to.kind = WASM_I32;
    to.of.i32 = value;
}

template <class T>
static wasm_valtype_t* type_of() {
    return wasm_valtype_new(std::is_same_v<T, float> ? WASM_F32 : WASM_I32);
}

template <class R, class... A>
static wasm_functype_t* function_type() {
    std::vector<wasm_valtype_t*> given{type_of<A>()...}, returned;
    if constexpr (!std::is_void_v<R>) returned.push_back(type_of<R>());
    wasm_valtype_vec_t params, results;
    wasm_valtype_vec_new(&params, given.size(), given.data());
    wasm_valtype_vec_new(&results, returned.size(), returned.data());
    return wasm_functype_new(&params, &results);
}

template <auto F>
struct Import;

template <class R, class... A, R (*F)(A...)>
struct Import<F> {
    static wasm_trap_t* call(void* loaded, const wasm_val_vec_t* args, wasm_val_vec_t* results) {
        if (dv_late()) return out_of_time(static_cast<Module*>(loaded));
        run(args, results, std::index_sequence_for<A...>{});
        return nullptr;
    }
    template <size_t... I>
    static void run(const wasm_val_vec_t* args, wasm_val_vec_t* results, std::index_sequence<I...>) {
        if constexpr (std::is_void_v<R>) F(read<A>(args->data[I])...);
        else write(results->data[0], F(read<A>(args->data[I])...));
    }
    static wasm_func_t* make(Module* loaded) {
        wasm_functype_t* type = function_type<R, A...>();
        wasm_func_t* function = wasm_func_new_with_env(loaded->store, type, call, loaded, nullptr);
        wasm_functype_delete(type);
        return function;
    }
};

static wasm_trap_t* query_next(void* env, const wasm_val_vec_t* args, wasm_val_vec_t* results) {
    auto* loaded = static_cast<Module*>(env);
    if (dv_late()) return out_of_time(loaded);
    auto* memory = reinterpret_cast<uint8_t*>(wasm_memory_data(loaded->memory));
    write(results->data[0], dv_query_next_at(memory, wasm_memory_data_size(loaded->memory), args->data[0].of.i32, args->data[1].of.i32));
    return nullptr;
}

static wasm_func_t* make_import(Module* loaded, const std::string& name) {
#define X(call) \
    if (name == #call) return Import<call>::make(loaded);
    DV_BULK_CALLS(X)
#undef X
    wasm_functype_t* type = function_type<int, int, int>();
    wasm_func_t* function = wasm_func_new_with_env(loaded->store, type, query_next, loaded, nullptr);
    wasm_functype_delete(type);
    return function;
}

static std::string text(const wasm_name_t* name) { return {reinterpret_cast<const char*>(name->data), name->size}; }

static bool failed(Module* loaded, wasm_trap_t* trap) {
    if (!trap) return false;
    wasm_message_t message;
    wasm_trap_message(trap, &message);
    loaded->error = text(&message);
    wasm_name_delete(&message);
    wasm_trap_delete(trap);
    return true;
}

static void collect_exports(Module* loaded) {
    wasm_exporttype_vec_t types;
    wasm_module_exports(loaded->module, &types);
    wasm_instance_exports(loaded->instance, &loaded->exports);
    for (size_t i = 0; i < types.size; ++i) {
        loaded->by_name[text(wasm_exporttype_name(types.data[i]))] = loaded->exports.data[i];
        if (wasm_extern_as_memory(loaded->exports.data[i])) loaded->memory = wasm_extern_as_memory(loaded->exports.data[i]);
    }
    wasm_exporttype_vec_delete(&types);
}

void engine_start(bool limited) {
    wasm_config_t* config = wasm_config_new();
    wasmi_config_consume_fuel_set(config, limited);
    engine = wasm_engine_new_with_config(config);
}

Module* module_load(const char* name, const uint8_t* bytes, uint32_t size) {
    auto* loaded = new Module;
    loaded->store = wasm_store_new(engine);
    wasm_byte_vec_t binary;
    wasm_byte_vec_new(&binary, size, reinterpret_cast<const wasm_byte_t*>(bytes));
    loaded->module = wasm_module_new(loaded->store, &binary);
    wasm_byte_vec_delete(&binary);
    if (!loaded->module) {
        fprintf(stderr, "wasmi's C API can't load %s\n", name);
        return nullptr;
    }
    wasm_importtype_vec_t wanted;
    wasm_module_imports(loaded->module, &wanted);
    std::vector<wasm_extern_t*> given;
    for (size_t i = 0; i < wanted.size; ++i) {
        loaded->imports.push_back(make_import(loaded, text(wasm_importtype_name(wanted.data[i]))));
        given.push_back(wasm_func_as_extern(loaded->imports.back()));
    }
    wasm_importtype_vec_delete(&wanted);
    wasm_extern_vec_t imports = {given.size(), given.data()};
    wasm_trap_t* trap = nullptr;
    loaded->instance = wasm_instance_new(loaded->store, loaded->module, &imports, &trap);
    if (failed(loaded, trap) || !loaded->instance) {
        fprintf(stderr, "wasmi's C API can't start %s: %s\n", name, loaded->error.c_str());
        return nullptr;
    }
    collect_exports(loaded);
    return loaded;
}

void module_unload(Module* loaded) {
    wasm_extern_vec_delete(&loaded->exports);
    wasm_instance_delete(loaded->instance);
    for (wasm_func_t* import : loaded->imports) wasm_func_delete(import);
    wasm_module_delete(loaded->module);
    wasm_store_delete(loaded->store);
    delete loaded;
}

const Function* module_function(Module* loaded, const char* name) {
    auto found = loaded->by_name.find(name);
    return found == loaded->by_name.end() ? nullptr : reinterpret_cast<const Function*>(wasm_extern_as_func(found->second));
}

// wasmi_context_set_fuel wants a wasmi_store_t, and no call in this API loads a module into one.
void module_limit(Module*, double) {}
void module_pause_every(Module*, double) {}
double module_spent(Module*) { return 0; }

bool module_call(Module* loaded, const Function* function, int32_t rows, float x, double* result) {
    wasm_val_t given[2], returned[1];
    given[0].kind = WASM_I32;
    given[0].of.i32 = rows;
    given[1].kind = WASM_F32;
    given[1].of.f32 = x;
    returned[0].kind = WASM_F64;
    wasm_val_vec_t args = WASM_ARRAY_VEC(given), results = WASM_ARRAY_VEC(returned);
    if (failed(loaded, wasm_func_call(reinterpret_cast<const wasm_func_t*>(function), &args, &results))) return false;
    *result = returned[0].of.f64;
    return true;
}

const char* module_error(Module* loaded) { return loaded->error.c_str(); }
