//! `src/engine.h` over Wasmi's Rust API, which is where its fuel limit can be used.
use std::ffi::{CStr, CString, c_char};
use std::ptr::{null, null_mut};
use std::sync::OnceLock;
use wasmi::{Caller, CompilationMode, Config, Engine, Error, Instance, Linker, Memory, Store, TypedFunc, TypedResumableCall};

/// What the app's calls need to reach: the module's own memory.
type Host = Option<Memory>;
type Function = TypedFunc<(i32, f32), f64>;

unsafe extern "C" {
    fn dv_late() -> bool;
    fn dv_query_next_at(memory: *mut u8, size: u64, positions: u32, velocities: u32) -> i32;
}

/// Declares the app's bulk operations and offers each one to the modules.
macro_rules! bulk_calls {
    ($($name:ident($($arg:ident: $ty:ty),*) $(-> $ret:ty)?;)*) => {
        unsafe extern "C" {
            $(fn $name($($arg: $ty),*) $(-> $ret)?;)*
        }
        #[allow(unused_parens)]
        fn offer_bulk_calls(linker: &mut Linker<Host>) {
            $(linker
                .func_wrap("env", stringify!($name), |$($arg: $ty),*| -> Result<($($ret)?), Error> {
                    in_time()?;
                    Ok(unsafe { $name($($arg),*) })
                })
                .unwrap();)*
        }
    };
}

bulk_calls! {
    dv_add_s(dst: i32, s: f32);
    dv_axpy(dst: i32, a: f32, src: i32);
    dv_sub(dst: i32, a: i32, b: i32);
    dv_add(dst: i32, a: i32, b: i32);
    dv_mul(dst: i32, a: i32, b: i32);
    dv_div(dst: i32, a: i32, b: i32);
    dv_scale(dst: i32, a: i32, s: f32);
    dv_clamp(dst: i32, lo: f32, hi: f32);
    dv_sqrt(dst: i32, a: i32);
    dv_gather(dst: i32, src: i32, idx: i32);
    dv_scatter_add(dst: i32, idx: i32, src: i32);
    dv_select_lt0(dst: i32, cond: i32, a: i32);
    dv_select_idx(out: i32, a: i32, lo: f32, hi: i32) -> i32;
    dv_grid_make(ax: i32, ay: i32, dx: i32, dy: i32) -> i32;
    dv_grid_pairs(x: i32, y: i32, r: i32, out_b: i32, out_s: i32) -> i32;
    dv_noop(a: i32) -> i32;
}

struct Runtime {
    engine: Engine,
    linker: Linker<Host>,
    limited: bool,
}

static RUNTIME: OnceLock<Runtime> = OnceLock::new();

pub struct Module {
    store: Store<Host>,
    instance: Instance,
    functions: Vec<Box<Function>>,
    limit: Option<u64>,
    pause_every: Option<u64>,
    error: CString,
}

fn in_time() -> Result<(), Error> {
    if unsafe { dv_late() } { Err(Error::new("out of time")) } else { Ok(()) }
}

fn query_next(mut caller: Caller<'_, Host>, positions: u32, velocities: u32) -> Result<i32, Error> {
    in_time()?;
    let memory = (*caller.data()).ok_or_else(|| Error::new("the module has no memory"))?;
    let bytes = memory.data_mut(&mut caller);
    Ok(unsafe { dv_query_next_at(bytes.as_mut_ptr(), bytes.len() as u64, positions, velocities) })
}

#[unsafe(no_mangle)]
pub extern "C" fn engine_start(limited: bool) {
    let mut config = Config::default();
    config.consume_fuel(limited);
    config.compilation_mode(CompilationMode::Eager);
    let engine = Engine::new(&config);
    let mut linker = Linker::new(&engine);
    offer_bulk_calls(&mut linker);
    linker.func_wrap("env", "dv_query_next", query_next).unwrap();
    let _ = RUNTIME.set(Runtime { engine, linker, limited });
}

fn load(runtime: &Runtime, wasm: &[u8]) -> Result<Module, Error> {
    let module = wasmi::Module::new(&runtime.engine, wasm)?;
    let mut store = Store::new(&runtime.engine, None);
    let limit = runtime.limited.then_some(u64::MAX);
    if let Some(fuel) = limit {
        store.set_fuel(fuel)?;
    }
    let instance = runtime.linker.instantiate_and_start(&mut store, &module)?;
    let memory = instance.get_memory(&store, "memory");
    *store.data_mut() = memory;
    Ok(Module { store, instance, functions: Vec::new(), limit, pause_every: None, error: CString::default() })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_load(name: *const c_char, bytes: *const u8, size: u32) -> *mut Module {
    let runtime = RUNTIME.get().expect("engine_start comes first");
    let wasm = unsafe { std::slice::from_raw_parts(bytes, size as usize) };
    match load(runtime, wasm) {
        Ok(module) => Box::into_raw(Box::new(module)),
        Err(error) => {
            eprintln!("wasmi can't load {}: {error}", unsafe { CStr::from_ptr(name) }.to_string_lossy());
            null_mut()
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_unload(module: *mut Module) {
    drop(unsafe { Box::from_raw(module) });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_function(module: *mut Module, name: *const c_char) -> *const Function {
    let module = unsafe { &mut *module };
    let name = unsafe { CStr::from_ptr(name) }.to_string_lossy();
    let Ok(function) = module.instance.get_typed_func::<(i32, f32), f64>(&module.store, &name) else {
        return null();
    };
    module.functions.push(Box::new(function));
    &**module.functions.last().unwrap()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_limit(module: *mut Module, units: f64) {
    unsafe { &mut *module }.limit = Some(units as u64);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_spent(module: *mut Module) -> f64 {
    let module = unsafe { &*module };
    match (module.limit, module.store.get_fuel()) {
        (Some(limit), Ok(left)) => (limit - left) as f64,
        _ => 0.0,
    }
}

fn call_in_slices(store: &mut Store<Host>, function: &Function, slice: u64, rows: i32, x: f32) -> Result<f64, Error> {
    let mut call = function.call_resumable(&mut *store, (rows, x))?;
    loop {
        call = match call {
            TypedResumableCall::Finished(value) => return Ok(value),
            TypedResumableCall::HostTrap(trap) => return Err(Error::new(trap.host_error().to_string())),
            TypedResumableCall::OutOfFuel(paused) => {
                in_time()?;
                store.set_fuel(slice.max(paused.required_fuel()))?;
                paused.resume(&mut *store)?
            }
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_pause_every(module: *mut Module, units: f64) {
    let module = unsafe { &mut *module };
    module.pause_every = Some(units as u64);
    module.limit = module.pause_every;
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_call(module: *mut Module, function: *const Function, rows: i32, x: f32, result: *mut f64) -> bool {
    let module = unsafe { &mut *module };
    if let Some(fuel) = module.limit {
        module.store.set_fuel(fuel).expect("a limited engine");
    }
    let function = unsafe { &*function };
    let outcome = match module.pause_every {
        Some(slice) => call_in_slices(&mut module.store, function, slice, rows, x),
        None => function.call(&mut module.store, (rows, x)),
    };
    match outcome {
        Ok(value) => {
            unsafe { *result = value };
            true
        }
        Err(error) => {
            module.error = CString::new(error.to_string()).unwrap_or_default();
            false
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn module_error(module: *mut Module) -> *const c_char {
    unsafe { &*module }.error.as_ptr()
}
