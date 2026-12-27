//! Runs one WebAssembly module under a clock, through Wasmi. ../wasmi.hpp is what the C++ side sees; which calls a module may make is that side's list.
use std::ffi::{CStr, c_char, c_void};
use std::ptr::null_mut;
use std::slice::from_raw_parts;
use std::time::{Duration, Instant};
use wasmi::{
    Caller, CompilationMode, Config, Engine, Error, F32, F64, FuncType, Instance, Linker, Memory, ResumableCall, Store, StoreLimits,
    StoreLimitsBuilder, Val, ValType,
};

/// Where every import of a module comes from.
const DAVINCI: &str = "davinci";
/// How many instructions run between two looks at the clock: less than a millisecond of them.
const SLICE: u64 = 1_000_000;
/// A module that asks for more memory than this doesn't get it.
const MOST_MEMORY: usize = 256 << 20;
const PAGE: u64 = 64 << 10;
/// The most numbers one of DaVinci's calls takes.
const MOST_TAKEN: usize = 8;

#[repr(C)]
pub struct Call {
    name: *const c_char,
    takes: *const c_char,
    gives: *const c_char,
    run: unsafe extern "C" fn(app: *mut c_void, caller: *mut c_void, taken: *const u64, given: *mut u64) -> bool,
}

struct Host {
    app: *mut c_void,
    memory: Option<Memory>,
    /// The run may last this many seconds of the thread's time, of which it had used so many when it started.
    seconds: f64,
    started: f64,
    /// Before this there is no need to ask how much it has used, which is slower than reading the clock.
    until: Instant,
    /// One of DaVinci's calls ended the run, and the C++ side knows why.
    stopped: bool,
    limits: StoreLimits,
}

impl Host {
    fn start(&mut self, seconds: f64) {
        self.seconds = seconds;
        self.started = unsafe { dv_wasm_thread_seconds() };
        self.until = Instant::now() + Duration::from_secs_f64(seconds);
    }

    /// Time that the iPad spent on something else doesn't count.
    fn in_time(&mut self) -> Result<(), Error> {
        if Instant::now() < self.until {
            return Ok(());
        }
        let left = self.seconds - (unsafe { dv_wasm_thread_seconds() } - self.started);
        if left <= 0.0 {
            return Err(Error::new(format!("it ran for longer than {} s", self.seconds)));
        }
        self.until = Instant::now() + Duration::from_secs_f64(left);
        Ok(())
    }
}

pub struct Module {
    store: Store<Host>,
    instance: Instance,
}

fn types(letters: *const c_char) -> Vec<ValType> {
    let wasm_type = |letter: &u8| match letter {
        b'i' => ValType::I32,
        b'I' => ValType::I64,
        b'f' => ValType::F32,
        _ => ValType::F64,
    };
    unsafe { CStr::from_ptr(letters) }.to_bytes().iter().map(wasm_type).collect()
}

fn bits(value: &Val) -> u64 {
    match value {
        Val::I32(v) => u64::from(*v as u32),
        Val::I64(v) => *v as u64,
        Val::F32(v) => u64::from(v.to_bits()),
        Val::F64(v) => v.to_bits(),
        _ => 0,
    }
}

fn value(wasm_type: ValType, bits: u64) -> Val {
    match wasm_type {
        ValType::I32 => Val::I32(bits as i32),
        ValType::I64 => Val::I64(bits as i64),
        ValType::F32 => Val::F32(F32::from_bits(bits as u32)),
        _ => Val::F64(F64::from_bits(bits)),
    }
}

fn offer(linker: &mut Linker<Host>, call: &Call) -> Result<(), Error> {
    let run = call.run;
    let name = unsafe { CStr::from_ptr(call.name) }.to_string_lossy();
    let (takes, gives) = (types(call.takes), types(call.gives));
    linker.func_new(DAVINCI, &name, FuncType::new(takes, gives), move |mut caller: Caller<'_, Host>, args: &[Val], results: &mut [Val]| {
        caller.data_mut().in_time()?;
        let app = caller.data().app;
        let mut taken = [0; MOST_TAKEN];
        for (number, arg) in taken.iter_mut().zip(args) {
            *number = bits(arg);
        }
        let mut given = 0;
        if !unsafe { run(app, (&raw mut caller).cast(), taken.as_ptr(), &mut given) } {
            caller.data_mut().stopped = true;
            return Err(Error::new("stopped"));
        }
        if let Some(result) = results.first_mut() {
            *result = value(result.ty(), given);
        }
        Ok(())
    })?;
    Ok(())
}

/// Each module has its own engine, which keeps the code of what it compiled for as long as it lives.
fn load(wasm: &[u8], calls: &[Call], app: *mut c_void) -> Result<Module, Error> {
    let mut config = Config::default();
    config.consume_fuel(true).compilation_mode(CompilationMode::Eager);
    let engine = Engine::new(&config);
    let module = wasmi::Module::new(&engine, wasm)?;
    let offered = |name: &str| calls.iter().any(|call| unsafe { CStr::from_ptr(call.name) }.to_bytes() == name.as_bytes());
    if let Some(import) = module.imports().find(|import| import.module() != DAVINCI || !offered(import.name())) {
        return Err(Error::new(format!("it calls {} of {}, and code on an iPad can only call DaVinci", import.name(), import.module())));
    }
    let mut linker = Linker::new(&engine);
    for call in calls {
        offer(&mut linker, call)?;
    }
    let limits = StoreLimitsBuilder::new().memory_size(MOST_MEMORY).build();
    let mut store = Store::new(&engine, Host { app, memory: None, seconds: 0.0, started: 0.0, until: Instant::now(), stopped: false, limits });
    store.limiter(|host| &mut host.limits);
    let instance = linker.instantiate_and_start(&mut store, &module)?;
    store.data_mut().memory = instance.get_memory(&store, "memory");
    Ok(Module { store, instance })
}

fn run(module: &mut Module, function: &str, args: &[u64], seconds: f64) -> Result<(), Error> {
    let store = &mut module.store;
    let called = module.instance.get_func(&*store, function).ok_or_else(|| Error::new(format!("it has no function {function}")))?;
    let args: Vec<Val> = called.ty(&*store).params().iter().zip(args).map(|(wasm_type, bits)| value(*wasm_type, *bits)).collect();
    store.data_mut().start(seconds);
    store.set_fuel(SLICE)?;
    let mut call = called.call_resumable(&mut *store, &args, &mut [])?;
    loop {
        call = match call {
            ResumableCall::Finished => return Ok(()),
            ResumableCall::HostTrap(trap) => return Err(trap.into_host_error()),
            ResumableCall::OutOfFuel(paused) => {
                store.data_mut().in_time()?;
                store.set_fuel(SLICE.max(paused.required_fuel()))?;
                paused.resume(&mut *store, &mut [])?
            }
        }
    }
}

unsafe extern "C" {
    fn dv_wasm_say(why: *mut c_void, text: *const c_char, size: usize);
    fn dv_wasm_thread_seconds() -> f64;
}

fn say(why: *mut c_void, error: &Error) {
    let text = error.to_string();
    unsafe { dv_wasm_say(why, text.as_ptr().cast(), text.len()) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dv_wasm_load(wasm: *const u8, size: usize, calls: *const Call, ncalls: usize, app: *mut c_void, why: *mut c_void) -> *mut Module {
    match load(unsafe { from_raw_parts(wasm, size) }, unsafe { from_raw_parts(calls, ncalls) }, app) {
        Ok(module) => Box::into_raw(Box::new(module)),
        Err(error) => {
            say(why, &error);
            null_mut()
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dv_wasm_free(module: *mut Module) {
    drop(unsafe { Box::from_raw(module) });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dv_wasm_run(module: *mut Module, function: *const c_char, args: *const u64, nargs: usize, seconds: f64, why: *mut c_void) -> bool {
    let module = unsafe { &mut *module };
    let function = unsafe { CStr::from_ptr(function) }.to_string_lossy();
    let ran = run(module, &function, unsafe { from_raw_parts(args, nargs) }, seconds);
    let stopped = std::mem::take(&mut module.store.data_mut().stopped);
    if let Err(error) = &ran
        && !stopped
    {
        say(why, error);
    }
    ran.is_ok()
}

fn bytes_of(memory: Option<&mut [u8]>, size: *mut usize) -> *mut u8 {
    unsafe { *size = memory.as_ref().map_or(0, |bytes| bytes.len()) };
    memory.map_or(null_mut(), |bytes| bytes.as_mut_ptr())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dv_wasm_memory(module: *mut Module, size: *mut usize) -> *mut u8 {
    let store = &mut unsafe { &mut *module }.store;
    let memory = store.data().memory;
    bytes_of(memory.map(|memory| memory.data_mut(store)), size)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dv_wasm_caller_memory(caller: *mut c_void, size: *mut usize) -> *mut u8 {
    let caller = unsafe { &mut *caller.cast::<Caller<'_, Host>>() };
    let memory = caller.data().memory;
    bytes_of(memory.map(|memory| memory.data_mut(caller)), size)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dv_wasm_grow(caller: *mut c_void, pages: u32) -> u32 {
    let caller = unsafe { &mut *caller.cast::<Caller<'_, Host>>() };
    let memory = caller.data().memory;
    let grown = memory.and_then(|memory| memory.grow(caller, pages.into()).ok());
    grown.map_or(0, |pages_before| (pages_before * PAGE) as u32)
}
