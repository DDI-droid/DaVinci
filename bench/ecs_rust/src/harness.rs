//! bench/ecs/harness.hpp in Rust: the same board, seeds, batch sizes, order, warm-up, frames and output lines.
//! `mul_add` stands wherever the C++ compilers fuse `a + b * c`, so both sides do the same arithmetic to the bit.

use std::hint::black_box;
use std::time::Instant;

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Transform {
    pub x: f32,
    pub y: f32,
    pub z: f32,
    pub rot: f32,
    pub sx: f32,
    pub sy: f32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Bounds {
    pub minx: f32,
    pub miny: f32,
    pub maxx: f32,
    pub maxy: f32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct StrokeRef {
    pub stroke: u32,
    pub style: u32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Velocity {
    pub vx: f32,
    pub vy: f32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Mass {
    pub inv: f32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
#[allow(dead_code)]
pub struct Highlight {
    pub r: f32,
    pub g: f32,
    pub b: f32,
    pub a: f32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Spin {
    pub omega: f32,
    pub phase: f32,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct LocalT(pub Transform);

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct WorldT(pub Transform);

pub const YELLOW: Highlight = Highlight { r: 1.0, g: 1.0, b: 0.0, a: 1.0 };
pub const DT: f32 = 1.0 / 120.0;
pub const WORLD: f32 = 1000.0;

pub struct Rng(u64);

impl Rng {
    pub fn new(seed: u64) -> Self {
        Rng(seed.max(1))
    }
    #[inline]
    pub fn next(&mut self) -> u64 {
        self.0 ^= self.0 >> 12;
        self.0 ^= self.0 << 25;
        self.0 ^= self.0 >> 27;
        self.0.wrapping_mul(2685821657736338717)
    }
    #[inline]
    pub fn below(&mut self, n: u32) -> u32 {
        (((self.next() >> 32) * u64::from(n)) >> 32) as u32
    }
    #[inline]
    pub fn unit(&mut self) -> f32 {
        (self.next() >> 40) as f32 / (1u32 << 24) as f32
    }
}

pub struct Config {
    pub mode: String,
    pub variant: String,
    pub n: u32,
    pub groups: u32,
    pub frames: u32,
    pub warmup: u32,
    pub depth: u32,
    pub batch: u32,
    pub cap_seconds: f64,
}

impl Config {
    fn from_args() -> Self {
        let mut c = Config {
            mode: "main".into(),
            variant: "default".into(),
            n: 1_000_000,
            groups: 1000,
            frames: 500,
            warmup: 20,
            depth: 1,
            batch: 10_000,
            cap_seconds: 180.0,
        };
        let args: Vec<String> = std::env::args().skip(1).collect();
        for pair in args.chunks_exact(2) {
            let value = &pair[1];
            match pair[0].as_str() {
                "--mode" => c.mode = value.clone(),
                "--variant" => c.variant = value.clone(),
                "--n" => c.n = value.parse().unwrap(),
                "--frames" => c.frames = value.parse().unwrap(),
                "--depth" => c.depth = value.parse().unwrap(),
                "--cap" => c.cap_seconds = value.parse().unwrap(),
                other => panic!("unknown argument {other}"),
            }
        }
        c.batch = c.batch.min(c.n);
        c
    }
}

#[inline]
pub fn make_transform(r: &mut Rng) -> Transform {
    Transform { x: r.unit() * WORLD, y: r.unit() * WORLD, z: 0.0, rot: 0.0, sx: 1.0 + r.unit(), sy: 1.0 + r.unit() }
}

#[inline]
pub fn update_bounds(t: &Transform, b: &mut Bounds) {
    b.minx = (-0.5f32).mul_add(t.sx, t.x);
    b.miny = (-0.5f32).mul_add(t.sy, t.y);
    b.maxx = 0.5f32.mul_add(t.sx, t.x);
    b.maxy = 0.5f32.mul_add(t.sy, t.y);
}

#[inline]
pub fn bounds_of(t: &Transform) -> Bounds {
    let mut b = Bounds::default();
    update_bounds(t, &mut b);
    b
}

#[inline]
pub fn velocity_step(t: &mut Transform, v: &Velocity) {
    t.x = v.vx.mul_add(DT, t.x);
    t.y = v.vy.mul_add(DT, t.y);
}

#[inline]
pub fn mass_step(t: &mut Transform, v: &Velocity, m: &Mass) {
    t.x = (v.vx * m.inv).mul_add(DT, t.x);
}

#[inline]
pub fn move_step(t: &mut Transform) {
    t.x += 0.5;
    if t.x >= WORLD {
        t.x -= WORLD;
    }
    t.y += 0.25;
    if t.y >= WORLD {
        t.y -= WORLD;
    }
}

#[inline]
pub fn compose(p: &Transform, l: &Transform, w: &mut Transform) {
    w.x = l.x.mul_add(p.sx, p.x);
    w.y = l.y.mul_add(p.sy, p.y);
    w.z = p.z + l.z;
    w.rot = p.rot + l.rot;
    w.sx = p.sx * l.sx;
    w.sy = p.sy * l.sy;
}

#[inline]
pub fn spin_step(s: &mut Spin) {
    s.phase = s.omega.mul_add(DT, s.phase);
}

/// The same step for a type known only as eight bytes at run time.
///
/// # Safety
/// `p` points at the eight bytes of one value that nobody else is using.
#[inline]
pub unsafe fn spin_step_bytes(p: *mut u8) {
    let mut s = unsafe { p.cast::<Spin>().read_unaligned() };
    spin_step(&mut s);
    unsafe { p.cast::<Spin>().write_unaligned(s) };
}

/// The board every contender loads: 1% dynamic, 1% with mass (half overlapping), random group parents.
pub struct Board {
    pub n: u32,
    pub groups: u32,
    pub transforms: Vec<Transform>,
    pub parent: Vec<u32>,
    pub flags: Vec<u8>,
    pub dynamic: Vec<u32>,
}

pub const HAS_VELOCITY: u8 = 1;
pub const HAS_MASS: u8 = 2;

fn make_board(n: u32, groups: u32) -> Board {
    let every = (n / 10_000).max(1);
    let mut b = Board {
        n,
        groups,
        transforms: Vec::with_capacity(n as usize),
        parent: Vec::with_capacity(n as usize),
        flags: Vec::with_capacity(n as usize),
        dynamic: Vec::new(),
    };
    let mut r = Rng::new(42);
    for i in 0..n {
        b.transforms.push(make_transform(&mut r));
        b.parent.push(r.below(groups));
        let mut flags = 0;
        if i % every == 0 {
            flags |= HAS_VELOCITY;
            b.dynamic.push(i);
        }
        if every > 1 && (i % (2 * every) == 0 || i % (2 * every) == every / 2) {
            flags |= HAS_MASS;
        }
        b.flags.push(flags);
    }
    b
}

/// The velocity and mass of the board's elements, drawn in element order from their own seed.
pub struct Motion(Rng);

impl Motion {
    pub fn new() -> Self {
        Motion(Rng::new(3))
    }
    #[inline]
    pub fn velocity(&mut self) -> Velocity {
        Velocity { vx: self.0.unit(), vy: self.0.unit() }
    }
    #[inline]
    pub fn mass(&mut self) -> Mass {
        Mass { inv: 0.5 + self.0.unit() }
    }
}

/// Forest of about n nodes in breadth-first order, so parents precede children.
#[derive(Default)]
pub struct Tree {
    pub parent: Vec<i32>,
    pub local: Vec<Transform>,
}

impl Tree {
    fn add(&mut self, parent: i32, r: &mut Rng) -> i32 {
        self.parent.push(parent);
        self.local.push(Transform {
            x: r.unit() * 10.0,
            y: r.unit() * 10.0,
            z: 0.0,
            rot: r.unit(),
            sx: 0.2f32.mul_add(r.unit(), 0.9),
            sy: 0.2f32.mul_add(r.unit(), 0.9),
        });
        self.parent.len() as i32 - 1
    }
}

fn make_tree(target: u32, depth: u32) -> Tree {
    let branch = if depth == 1 { 999 } else { 1000f64.powf(1.0 / f64::from(depth)).round().max(2.0) as u32 };
    let target = target as usize;
    let mut tree = Tree::default();
    let mut r = Rng::new(17);
    while tree.parent.len() < target {
        let mut level = vec![tree.add(-1, &mut r)];
        for _ in 0..depth {
            let mut next = Vec::new();
            for &p in &level {
                for _ in 0..branch {
                    if tree.parent.len() >= target {
                        break;
                    }
                    next.push(tree.add(p, &mut r));
                }
            }
            level = next;
        }
    }
    tree
}

const DIM: i32 = 100;
const CELL: f32 = WORLD / DIM as f32;

/// The one spatial index every contender feeds: uniform grid over the board. Unchecked access, as in C++.
pub struct Grid {
    cells: Vec<Vec<u32>>,
    cell_of: Vec<u32>,
    at_in_cell: Vec<u32>,
}

#[inline]
fn cell_line(v: f32) -> i32 {
    unsafe { (v / CELL).to_int_unchecked::<i32>() }.clamp(0, DIM - 1)
}

#[inline]
fn cell_index(x: f32, y: f32) -> u32 {
    (cell_line(y) * DIM + cell_line(x)) as u32
}

impl Grid {
    fn new(positions: impl ExactSizeIterator<Item = (f32, f32)>) -> Self {
        let n = positions.len();
        let mut g = Grid { cells: vec![Vec::new(); (DIM * DIM) as usize], cell_of: vec![0; n], at_in_cell: vec![0; n] };
        for (i, (x, y)) in positions.enumerate() {
            g.insert(i as u32, cell_index(x, y));
        }
        g
    }
    #[inline]
    fn insert(&mut self, id: u32, c: u32) {
        unsafe {
            let cell = self.cells.get_unchecked_mut(c as usize);
            *self.cell_of.get_unchecked_mut(id as usize) = c;
            *self.at_in_cell.get_unchecked_mut(id as usize) = cell.len() as u32;
            cell.push(id);
        }
    }
    #[inline]
    pub fn move_to(&mut self, id: u32, x: f32, y: f32) {
        let c = cell_index(x, y);
        unsafe {
            let was = *self.cell_of.get_unchecked(id as usize);
            if c == was {
                return;
            }
            let at = *self.at_in_cell.get_unchecked(id as usize);
            let old = self.cells.get_unchecked_mut(was as usize);
            let last = *old.get_unchecked(old.len() - 1);
            *old.get_unchecked_mut(at as usize) = last;
            *self.at_in_cell.get_unchecked_mut(last as usize) = at;
            old.pop();
        }
        self.insert(id, c);
    }
    fn query(&self, x0: f32, y0: f32, x1: f32, y1: f32, out: &mut Vec<u32>) {
        out.clear();
        for cy in cell_line(y0)..=cell_line(y1) {
            for cx in cell_line(x0)..=cell_line(x1) {
                out.extend_from_slice(unsafe { self.cells.get_unchecked((cy * DIM + cx) as usize) });
            }
        }
    }
}

/// Byte buffer for replication deltas and snapshots; its pages are touched when it grows, as in C++.
#[derive(Default)]
pub struct Bytes {
    data: Vec<u8>,
    size: usize,
}

const DELTA_BYTES: usize = 28;
const SNAPSHOT_BYTES: usize = 52;

impl Bytes {
    fn clear(&mut self) {
        self.size = 0;
    }
    fn reserve(&mut self, capacity: usize) {
        if capacity > self.data.len() {
            let mut data = vec![1u8; capacity];
            data[..self.size].copy_from_slice(&self.data[..self.size]);
            self.data = data;
        }
    }
    #[inline]
    fn put<T: Copy>(&mut self, v: &T) {
        let end = self.size + size_of::<T>();
        if end > self.data.len() {
            self.reserve((self.data.len() * 2).max(end + 4096));
        }
        unsafe { self.data.as_mut_ptr().add(self.size).cast::<T>().write_unaligned(*v) };
        self.size = end;
    }
    #[inline]
    pub fn put_delta(&mut self, id: u32, t: &Transform) {
        self.put(&id);
        self.put(t);
    }
    #[inline]
    pub fn put_snap(&mut self, id: u32, t: &Transform, b: &Bounds, s: &StrokeRef) {
        self.put(&id);
        self.put(t);
        self.put(b);
        self.put(s);
    }
}

/// The list of what changed, for a library that has none: one flag per element and a list, as the prototype has.
#[derive(Default)]
pub struct ChangeList {
    marked: Vec<bool>,
    ids: Vec<u32>,
}

impl ChangeList {
    pub fn new(n: u32) -> Self {
        ChangeList { marked: vec![false; n as usize], ids: Vec::new() }
    }
    #[inline]
    pub fn mark(&mut self, id: u32) {
        let marked = &mut self.marked[id as usize];
        if !*marked {
            *marked = true;
            self.ids.push(id);
        }
    }
    #[inline]
    pub fn drain(&mut self, mut f: impl FnMut(u32)) {
        for id in self.ids.drain(..) {
            self.marked[id as usize] = false;
            f(id);
        }
    }
}

/// Distinct uniform sample of k ids from [0,n) via partial Fisher-Yates on a persistent permutation.
struct Sampler {
    permutation: Vec<u32>,
    rng: Rng,
}

impl Sampler {
    fn new(n: u32, seed: u64) -> Self {
        Sampler { permutation: (0..n).collect(), rng: Rng::new(seed) }
    }
    fn take(&mut self, k: u32) -> &[u32] {
        let n = self.permutation.len() as u32;
        for i in 0..k {
            let j = i + self.rng.below(n - i);
            self.permutation.swap(i as usize, j as usize);
        }
        &self.permutation[..k as usize]
    }
}

/// Bytes of this process in memory now.
#[cfg(not(target_os = "macos"))]
fn rss_bytes() -> f64 {
    let status = std::fs::read_to_string("/proc/self/status").unwrap();
    let kilobytes = status.lines().find_map(|l| l.strip_prefix("VmRSS:")).unwrap();
    kilobytes.trim_end_matches("kB").trim().parse::<f64>().unwrap() * 1024.0
}

#[cfg(target_os = "macos")]
fn rss_bytes() -> f64 {
    const MACH_TASK_BASIC_INFO: u32 = 20;
    #[repr(C)]
    #[derive(Default)]
    struct BasicInfo {
        virtual_size: u64,
        resident_size: u64,
        resident_size_max: u64,
        times: [i32; 4],
        policy: i32,
        suspend_count: i32,
    }
    extern "C" {
        static mach_task_self_: u32;
        fn task_info(task: u32, flavor: u32, info: *mut BasicInfo, words: *mut u32) -> i32;
    }
    let (mut info, mut words) = (BasicInfo::default(), 12);
    let failed = unsafe { task_info(mach_task_self_, MACH_TASK_BASIC_INFO, &mut info, &mut words) };
    assert_eq!(failed, 0);
    info.resident_size as f64
}

fn us(work: impl FnOnce()) -> f64 {
    let t = Instant::now();
    work();
    t.elapsed().as_nanos() as f64 / 1000.0
}

struct Stats {
    who: String,
    rows: Vec<(String, Vec<f64>)>,
}

impl Stats {
    fn add(&mut self, key: &str, us: f64) {
        match self.rows.iter().position(|(k, _)| k == key) {
            Some(i) => self.rows[i].1.push(us),
            None => self.rows.push((key.to_string(), vec![us])),
        }
    }
    fn scalar(&self, key: &str, v: f64) {
        println!("SCALAR {} {key} {v:.3}", self.who);
    }
    fn check(&self, key: &str, value: &str) {
        println!("CHECK {} {key} {value}", self.who);
    }
    fn print(&mut self) {
        for (key, v) in &mut self.rows {
            v.sort_by(f64::total_cmp);
            let (p50, p99) = (v[v.len() / 2], v[(v.len() - 1).min(v.len() * 99 / 100)]);
            println!("RESULT {} {key} p50_us={p50:.2} p99_us={p99:.2} n={}", self.who, v.len());
        }
    }
}

/// One library doing the harness's work; the functions from `transform` on answer the checks and are never timed.
pub trait Contender {
    /// Whether a component type can be made at run time.
    const RUNTIME_TYPES: bool;

    fn new(cfg: &Config) -> Self;
    fn name(&self) -> String;
    /// True when the list of what changed is `ChangeList`, not the library's own.
    fn adds_change_list(&self) -> bool;

    fn build(&mut self, board: &Board);
    fn velocity_pass(&mut self);
    fn bounds_pass(&mut self);
    fn mass_pass(&mut self);
    /// The first two passes again as an app would write them, with the library's own marks when it has them.
    fn velocity_query(&mut self);
    fn bounds_query(&mut self);
    fn forget_changes(&mut self);
    fn attach_detach(&mut self, ids: &[u32]);
    fn attach_one(&mut self, id: u32);
    fn detach_one(&mut self, id: u32);
    fn create_destroy(&mut self, k: u32, r: &mut Rng);
    fn children_sum(&mut self, group: u32) -> f32;
    fn reparent(&mut self, ids: &[u32], groups: &[u32]);
    fn random_read(&mut self, ids: &[u32]) -> f32;
    fn move_feed(&mut self, ids: &[u32], grid: &mut Grid);
    fn tracked_write(&mut self, ids: &[u32]);
    fn collect_delta(&mut self, out: &mut Bytes);
    fn snapshot(&mut self, out: &mut Bytes);
    fn runtime_register(&mut self);
    fn runtime_attach(&mut self, ids: &[u32]);
    fn runtime_iterate(&mut self);
    fn compiled_attach(&mut self, ids: &[u32]);
    fn compiled_iterate(&mut self);
    fn emit_events(&mut self, targets: &[u32], impulses: &[f32]);
    fn build_tree(&mut self, tree: &Tree);
    fn propagate(&mut self);

    fn transform(&mut self, id: u32) -> Transform;
    fn bounds(&mut self, id: u32) -> Bounds;
    fn velocity(&mut self, id: u32) -> Option<Velocity>;
    fn highlighted(&mut self, id: u32) -> bool;
    fn spin(&mut self, id: u32, runtime: bool) -> Option<Spin>;
    fn children(&mut self, group: u32) -> Vec<u32>;
    fn world_x(&mut self, node: u32) -> f32;
}

fn run_main<S: Contender>(cfg: &Config, s: &mut S, st: &mut Stats) {
    let board = make_board(cfg.n, cfg.groups);
    let before = rss_bytes();
    let load = us(|| s.build(&board));
    st.scalar("e2_bulk_load_ms", load / 1000.0);
    st.scalar("o_bytes_per_element", (rss_bytes() - before) / f64::from(cfg.n));
    let mut grid = Grid::new(board.transforms.iter().map(|t| (t.x, t.y)));

    let suffix = if s.adds_change_list() { "_added_list" } else { "" };
    let (move_feed, delta) = (format!("h_move_feed_10k{suffix}"), format!("i_delta_10k_to_bytes{suffix}"));
    let mut sampler = Sampler::new(cfg.n, 7);
    let mut rng = Rng::new(99);
    let k = cfg.batch;
    let mut pick = vec![0u32; k as usize];
    let mut group_pick = vec![0u32; k as usize];
    let mut read_ids = vec![0u32; 100_000];
    let mut view_ids = Vec::new();
    let mut targets = vec![0u32; k as usize];
    let mut impulses = vec![0f32; k as usize];
    let mut bytes = Bytes::default();
    bytes.reserve(k as usize * 32);

    let cap = Instant::now();
    let mut done = 0;
    for f in 0..cfg.warmup + cfg.frames {
        let mut row = |key: &str, took: f64| {
            if f >= cfg.warmup {
                st.add(key, took);
            }
        };
        row("a_velocity_10k_of_1M", us(|| s.velocity_pass()));
        row("b_full_pass_1M", us(|| s.bounds_pass()));
        row("api_a_velocity_query", us(|| s.velocity_query()));
        s.forget_changes();
        row("api_b_full_pass_query", us(|| s.bounds_query()));
        s.forget_changes();
        row("c_query_T_V_M", us(|| s.mass_pass()));
        pick.copy_from_slice(sampler.take(k));
        row("d_attach_detach_10k", us(|| s.attach_detach(&pick)));
        let id = rng.below(cfg.n);
        let single = us(|| s.attach_one(id));
        s.detach_one(id);
        row("d_single_attach", single);
        row("e_create_destroy_10k", us(|| s.create_destroy(k, &mut rng)));
        let parents: [u32; 100] = std::array::from_fn(|_| rng.below(cfg.groups));
        let summed = us(|| {
            let mut sum = 0.0;
            for &p in &parents {
                sum += s.children_sum(p);
            }
            black_box(sum);
        });
        row("f_children_per_parent", summed / 100.0);
        pick.copy_from_slice(sampler.take(k));
        group_pick.fill_with(|| rng.below(cfg.groups));
        row("f_reparent_10k", us(|| s.reparent(&pick, &group_pick)));
        read_ids.fill_with(|| rng.below(cfg.n));
        let read = us(|| {
            black_box(s.random_read(&read_ids));
        });
        row("g_random_read_100k", read);
        pick.copy_from_slice(sampler.take(k));
        row(&move_feed, us(|| s.move_feed(&pick, &mut grid)));
        let x = rng.unit() * (WORLD - 100.0);
        let y = rng.unit() * (WORLD - 100.0);
        grid.query(x, y, x + 100.0, y + 100.0, &mut view_ids);
        let viewed = us(|| {
            black_box(s.random_read(&view_ids));
        });
        row("h_viewport_read", viewed);
        pick.copy_from_slice(sampler.take(k));
        let sent = us(|| {
            s.tracked_write(&pick);
            bytes.clear();
            s.collect_delta(&mut bytes);
        });
        row(&delta, sent);
        for (target, impulse) in targets.iter_mut().zip(&mut impulses) {
            *target = board.dynamic[rng.below(board.dynamic.len() as u32) as usize];
            *impulse = rng.unit();
        }
        row("k_events_10k", us(|| s.emit_events(&targets, &impulses)));
        done = f + 1;
        if cap.elapsed().as_secs_f64() > cfg.cap_seconds {
            break;
        }
    }
    st.scalar("frames_done", f64::from(done.max(cfg.warmup) - cfg.warmup));
    st.scalar("delta_bytes", bytes.size as f64);

    // Grid-only reference costs; they also show whether the two harnesses cost the same.
    for _ in 0..200 {
        pick.copy_from_slice(sampler.take(k));
        let to: Vec<(f32, f32)> = pick.iter().map(|_| (rng.unit() * WORLD, rng.unit() * WORLD)).collect();
        let moved = us(|| {
            for (&id, &(x, y)) in pick.iter().zip(&to) {
                grid.move_to(id, x, y);
            }
        });
        st.add("h_ref_grid_move_only_10k", moved);
        let x = rng.unit() * (WORLD - 100.0);
        let y = rng.unit() * (WORLD - 100.0);
        st.add("h_ref_grid_query_only", us(|| grid.query(x, y, x + 100.0, y + 100.0, &mut view_ids)));
    }

    bytes.reserve(cfg.n as usize * 56);
    for _ in 0..20 {
        bytes.clear();
        st.add("i_snapshot_1M_to_bytes", us(|| s.snapshot(&mut bytes)));
    }
    st.scalar("snapshot_bytes", bytes.size as f64);

    pick.copy_from_slice(sampler.take(k));
    if S::RUNTIME_TYPES {
        st.scalar("j_runtime_register_us", us(|| s.runtime_register()));
        st.scalar("j_runtime_attach_10k_us", us(|| s.runtime_attach(&pick)));
    }
    st.scalar("j_compiletime_attach_10k_us", us(|| s.compiled_attach(&pick)));
    for _ in 0..cfg.frames {
        if S::RUNTIME_TYPES {
            st.add("j_runtime_iter_10k", us(|| s.runtime_iterate()));
        }
        st.add("j_compiletime_iter_10k", us(|| s.compiled_iterate()));
    }
    check_main(cfg, s, st);
}

fn run_scale<S: Contender>(cfg: &Config, s: &mut S, st: &mut Stats) {
    let board = make_board(cfg.n, cfg.groups);
    let before = rss_bytes();
    let load = us(|| s.build(&board));
    st.scalar("n_bulk_load_ms", load / 1000.0);
    st.scalar("n_bytes_per_element", (rss_bytes() - before) / f64::from(cfg.n));
    st.scalar("n_dynamic", board.dynamic.len() as f64);
    let velocity = format!("n_a_velocity_n{}", cfg.n);
    let bounds = format!("n_b_full_pass_n{}", cfg.n);
    let cap = Instant::now();
    for f in 0..cfg.warmup + cfg.frames {
        let a = us(|| s.velocity_pass());
        let b = us(|| s.bounds_pass());
        if f >= cfg.warmup {
            st.add(&velocity, a);
            st.add(&bounds, b);
        }
        if cap.elapsed().as_secs_f64() > cfg.cap_seconds {
            break;
        }
    }
    check_positions(cfg, s, st);
}

fn run_tree<S: Contender>(cfg: &Config, s: &mut S, st: &mut Stats) {
    let tree = make_tree(cfg.n, cfg.depth);
    let n = tree.parent.len() as u32;
    st.scalar("tree_nodes", f64::from(n));
    let build = us(|| s.build_tree(&tree));
    st.scalar("f_tree_build_ms", build / 1000.0);
    let key = format!("f_propagate_depth_{}", cfg.depth);
    let cap = Instant::now();
    for f in 0..cfg.warmup + cfg.frames {
        let took = us(|| s.propagate());
        if f >= cfg.warmup {
            st.add(&key, took);
        }
        if cap.elapsed().as_secs_f64() > cfg.cap_seconds {
            break;
        }
    }
    check_tree(&tree, s, st);
}

/// g++ may round `p + l * s` twice where this port rounds it once, so x counts as equal within 1/100,000 of the widest one.
fn check_tree<S: Contender>(tree: &Tree, s: &mut S, st: &Stats) {
    let (mut once, mut twice) = (tree.local.clone(), tree.local.clone());
    let mut widest = 0f32;
    for (i, &parent) in tree.parent.iter().enumerate() {
        if parent >= 0 {
            let (local, p1, p2) = (tree.local[i], once[parent as usize], twice[parent as usize]);
            once[i].x = local.x.mul_add(p1.sx, p1.x);
            twice[i].x = p2.x + local.x * p2.sx;
            once[i].sx = p1.sx * local.sx;
            twice[i].sx = once[i].sx;
        }
        widest = widest.max(once[i].x.abs());
    }
    let mut worlds = Fold::default();
    let (mut rounded_once, mut rounded_twice) = (0, 0);
    for i in 0..once.len() {
        let x = s.world_x(i as u32);
        rounded_once += u32::from(x == once[i].x);
        rounded_twice += u32::from(x == twice[i].x);
        worlds.add(i as u32, &if (x - once[i].x).abs() <= widest * 1e-5 { once[i].x } else { x });
    }
    st.check("tree", &worlds.print());
    st.scalar("tree_nodes_as_if_rounded_once", f64::from(rounded_once));
    st.scalar("tree_nodes_as_if_rounded_twice", f64::from(rounded_twice));
}

/// Counts records and folds them into one number whatever their order; cpp/checked.hpp does the same.
#[derive(Default)]
struct Fold {
    count: u64,
    hash: u64,
}

fn mix(mut h: u64) -> u64 {
    h ^= h >> 30;
    h = h.wrapping_mul(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    h = h.wrapping_mul(0x94d049bb133111eb);
    h ^ (h >> 31)
}

impl Fold {
    fn add<T: Copy>(&mut self, id: u32, value: &T) {
        let bytes = unsafe { std::slice::from_raw_parts(std::ptr::from_ref(value).cast::<u8>(), size_of::<T>()) };
        self.add_bytes(id, bytes);
    }
    fn add_bytes(&mut self, id: u32, bytes: &[u8]) {
        let mut h = mix(u64::from(id) + 1);
        for word in bytes.chunks_exact(4) {
            h = mix(h ^ u64::from(u32::from_ne_bytes(word.try_into().unwrap())));
        }
        self.count += 1;
        self.hash = self.hash.wrapping_add(h);
    }
    fn records(bytes: &Bytes, size: usize) -> Self {
        let mut fold = Fold::default();
        for record in bytes.data[..bytes.size].chunks_exact(size) {
            fold.add_bytes(u32::from_ne_bytes(record[..4].try_into().unwrap()), &record[4..]);
        }
        fold
    }
    fn print(&self) -> String {
        format!("{}:{:016x}", self.count, self.hash)
    }
}

fn check_positions<S: Contender>(cfg: &Config, s: &mut S, st: &Stats) {
    let mut positions = Fold::default();
    let mut bounds = Fold::default();
    for i in 0..cfg.n {
        positions.add(i, &s.transform(i));
        bounds.add(i, &s.bounds(i));
    }
    st.check("positions", &positions.print());
    st.check("bounds", &bounds.print());
}

/// The state every contender must have reached, then one known batch of each kind of work.
fn check_main<S: Contender>(cfg: &Config, s: &mut S, st: &Stats) {
    let mut bytes = Bytes::default();
    s.snapshot(&mut bytes);
    st.check("snapshot", &Fold::records(&bytes, SNAPSHOT_BYTES).print());
    check_positions(cfg, s, st);

    let mut velocities = Fold::default();
    for i in 0..cfg.n {
        if let Some(v) = s.velocity(i) {
            velocities.add(i, &v);
        }
    }
    st.check("velocities", &velocities.print());

    // Our store uses elements 0..groups as the groups themselves, so only children past them can agree.
    let mut children = Fold::default();
    for g in 0..cfg.groups {
        for c in s.children(g).into_iter().filter(|&c| c >= cfg.groups) {
            children.add(c, &g);
        }
    }
    st.check("children", &children.print());

    for (key, runtime) in [("compiled_spins", false), ("runtime_spins", true)] {
        if runtime && !S::RUNTIME_TYPES {
            continue;
        }
        let mut spins = Fold::default();
        for i in 0..cfg.n {
            if let Some(v) = s.spin(i, runtime) {
                spins.add(i, &v);
            }
        }
        st.check(key, &spins.print());
    }

    let mut r = Rng::new(11);
    let ids: Vec<u32> = (0..100_000).map(|_| r.below(cfg.n)).collect();
    st.check("reads", &format!("{:08x}", s.random_read(&ids).to_bits()));

    let mut sampler = Sampler::new(cfg.n, 13);
    let few = sampler.take(100).to_vec();
    few.iter().for_each(|&i| s.attach_one(i));
    let on = few.iter().filter(|&&i| s.highlighted(i)).count();
    few.iter().for_each(|&i| s.detach_one(i));
    let off = few.iter().filter(|&&i| s.highlighted(i)).count();
    st.check("highlights", &format!("{on}:{off}"));

    let batch = sampler.take(cfg.batch).to_vec();
    s.tracked_write(&batch);
    bytes.clear();
    s.collect_delta(&mut bytes);
    st.check("delta", &Fold::records(&bytes, DELTA_BYTES).print());

    let positions: Vec<Transform> = (0..cfg.n).map(|i| s.transform(i)).collect();
    let mut grid = Grid::new(positions.iter().map(|t| (t.x, t.y)));
    let batch = sampler.take(cfg.batch).to_vec();
    s.move_feed(&batch, &mut grid);
    let mut cells = Fold::default();
    for (i, cell) in grid.cell_of.iter().enumerate() {
        cells.add(i as u32, cell);
    }
    st.check("grid", &cells.print());
}

pub fn run<S: Contender>() {
    let cfg = Config::from_args();
    let mut s = S::new(&cfg);
    let mut st = Stats { who: s.name(), rows: Vec::new() };
    match cfg.mode.as_str() {
        "main" => run_main(&cfg, &mut s, &mut st),
        "scale" => run_scale(&cfg, &mut s, &mut st),
        "tree" => run_tree(&cfg, &mut s, &mut st),
        other => panic!("unknown mode {other}"),
    }
    st.print();
}
