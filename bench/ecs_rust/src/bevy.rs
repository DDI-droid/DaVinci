//! bevy_ecs on the shared harness. The variants do the same work in the ways Bevy's docs offer; the report keeps the best.
//! default: one entity at a time, ticks scanned by table. batch: batched inserts and spawns, table storage for Spin,
//! an added change list. commands: Commands for structure, the Changed filter, observers for events.

mod harness;

use std::alloc::Layout;

use bevy_ecs::component::{
    Component, ComponentCloneBehavior, ComponentDescriptor, ComponentId, Mutable, StorageType,
};
use bevy_ecs::prelude::{
    Changed, ChildOf, Children, ContiguousRef, DetectChangesMut, Entity, EntityEvent, Message, MessageReader, Messages,
    On, Query, QueryBuilder, QueryState, Ref, With, Without, World,
};
use bevy_ecs::ptr::OwningPtr;
use bevy_ecs::system::SystemId;
use bevy_ecs::world::FilteredEntityMut;
use harness::*;

macro_rules! components {
    ($storage:ident: $($t:ty),+) => {
        $(impl Component for $t {
            const STORAGE_TYPE: StorageType = StorageType::$storage;
            type Mutability = Mutable;
        })+
    };
}

#[derive(Clone, Copy)]
struct TableSpin(Spin);

components!(Table: Transform, Bounds, StrokeRef, Velocity, Mass, LocalT, WorldT, TableSpin);
components!(SparseSet: Highlight, Spin);

#[derive(Message)]
struct Hit {
    target: Entity,
    impulse: f32,
}

#[derive(EntityEvent)]
struct HitOn {
    entity: Entity,
    impulse: f32,
}

fn on_hits(mut hits: MessageReader<Hit>, mut velocities: Query<&mut Velocity>) {
    for hit in hits.read() {
        if let Ok(mut v) = velocities.get_mut(hit.target) {
            v.vx += hit.impulse;
        }
    }
}

fn on_hit(hit: On<HitOn>, mut velocities: Query<&mut Velocity>) {
    if let Ok(mut v) = velocities.get_mut(hit.entity) {
        v.vx += hit.impulse;
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Way {
    Direct,
    Batch,
    Commands,
}

struct Bevy {
    way: Way,
    world: World,
    first_group: u32,
    first: u32,
    groups: u32,
    created: Vec<Entity>,
    changes: ChangeList,
    runtime_type: Option<ComponentId>,
    on_hits: Option<SystemId>,
    moving: QueryState<(&'static mut Transform, &'static Velocity)>,
    bounded: QueryState<(&'static Transform, &'static mut Bounds)>,
    heavy: QueryState<(&'static mut Transform, &'static Velocity, &'static Mass)>,
    read: QueryState<&'static Transform>,
    write: QueryState<&'static mut Transform>,
    ticks: QueryState<(Entity, Ref<'static, Transform>)>,
    changed: QueryState<(Entity, &'static Transform), Changed<Transform>>,
    records: QueryState<(Entity, &'static Transform, &'static Bounds, &'static StrokeRef)>,
    parents: QueryState<&'static Children>,
    spins: QueryState<&'static mut Spin>,
    table_spins: QueryState<&'static mut TableSpin>,
    runtime_spins: Option<QueryState<FilteredEntityMut<'static, 'static>>>,
    roots: QueryState<Entity, (With<LocalT>, Without<ChildOf>)>,
    nodes: QueryState<(&'static LocalT, &'static mut WorldT, Option<&'static Children>)>,
    root_list: Vec<Entity>,
}

/// A fresh world gives out indices in order, so an element's id is its number plus the first one's, as in our store.
#[inline]
fn at(index: u32) -> Entity {
    Entity::from_raw_u32(index).unwrap()
}

impl Bevy {
    /// Calls f for every element whose Transform changed since the last call, then starts a new period.
    #[inline]
    fn each_changed(&mut self, mut f: impl FnMut(u32, &Transform)) {
        let first = self.first;
        if self.way == Way::Commands {
            for (e, t) in self.changed.iter(&self.world) {
                f(e.index_u32() - first, t);
            }
        } else {
            for (entities, transforms) in self.ticks.contiguous_iter(&self.world).unwrap() {
                let (values, ticks) = ContiguousRef::split(transforms);
                for ((e, t), changed) in entities.iter().zip(values).zip(ticks.is_changed_iter()) {
                    if changed {
                        f(e.index_u32() - first, t);
                    }
                }
            }
        }
        self.world.clear_trackers();
    }

    fn load_one_by_one(&mut self, b: &Board) {
        let mut motion = Motion::new();
        for i in 0..b.n {
            let t = b.transforms[i as usize];
            let common = (t, bounds_of(&t), StrokeRef { stroke: i, style: 0 }, ChildOf(at(self.first_group + b.parent[i as usize])));
            let e = match b.flags[i as usize] {
                0 => self.world.spawn(common).id(),
                HAS_VELOCITY => self.world.spawn((common, motion.velocity())).id(),
                HAS_MASS => self.world.spawn((common, motion.mass())).id(),
                _ => {
                    let v = motion.velocity();
                    self.world.spawn((common, v, motion.mass())).id()
                }
            };
            assert_eq!(e.index_u32(), self.first + i);
        }
    }

    /// Runs of elements with the same components, each spawned as one batch.
    fn load_in_batches(&mut self, b: &Board) {
        let mut motion = Motion::new();
        let first_group = self.first_group;
        let common = |i: u32| {
            let t = b.transforms[i as usize];
            (t, bounds_of(&t), StrokeRef { stroke: i, style: 0 }, ChildOf(at(first_group + b.parent[i as usize])))
        };
        let mut i = 0;
        while i < b.n {
            let flags = b.flags[i as usize];
            let end = (i..b.n).find(|&j| b.flags[j as usize] != flags).unwrap_or(b.n);
            let last = match flags {
                0 => self.world.spawn_batch((i..end).map(common)).last(),
                HAS_VELOCITY => self.world.spawn_batch((i..end).map(|j| (common(j), motion.velocity()))).last(),
                HAS_MASS => self.world.spawn_batch((i..end).map(|j| (common(j), motion.mass()))).last(),
                _ => {
                    let both = (i..end).map(|j| {
                        let v = motion.velocity();
                        (common(j), v, motion.mass())
                    });
                    self.world.spawn_batch(both).last()
                }
            };
            assert_eq!(last.unwrap().index_u32(), self.first + end - 1);
            i = end;
        }
    }
}

impl Contender for Bevy {
    const RUNTIME_TYPES: bool = true;

    fn new(cfg: &Config) -> Self {
        let mut world = World::new();
        Bevy {
            way: match cfg.variant.as_str() {
                "batch" => Way::Batch,
                "commands" => Way::Commands,
                _ => Way::Direct,
            },
            first_group: 0,
            first: 0,
            groups: cfg.groups,
            created: Vec::with_capacity(cfg.batch as usize),
            changes: ChangeList::default(),
            runtime_type: None,
            on_hits: None,
            moving: world.query(),
            bounded: world.query(),
            heavy: world.query(),
            read: world.query(),
            write: world.query(),
            ticks: world.query(),
            changed: world.query_filtered(),
            records: world.query(),
            parents: world.query(),
            spins: world.query(),
            table_spins: world.query(),
            runtime_spins: None,
            roots: world.query_filtered(),
            nodes: world.query(),
            root_list: Vec::new(),
            world,
        }
    }

    fn name(&self) -> String {
        match self.way {
            Way::Direct => "bevy_ecs",
            Way::Batch => "bevy_ecs_batch",
            Way::Commands => "bevy_ecs_commands",
        }
        .into()
    }

    fn adds_change_list(&self) -> bool {
        self.way == Way::Batch
    }

    fn build(&mut self, b: &Board) {
        self.first_group = self.world.spawn_empty().id().index_u32();
        for _ in 1..b.groups {
            self.world.spawn_empty();
        }
        self.first = self.first_group + b.groups;
        if self.way == Way::Batch {
            self.changes = ChangeList::new(b.n);
            self.load_in_batches(b);
        } else {
            self.load_one_by_one(b);
        }
        if self.way == Way::Commands {
            self.world.add_observer(on_hit);
        } else {
            self.world.init_resource::<Messages<Hit>>();
            self.on_hits = Some(self.world.register_system(on_hits));
        }
        self.world.clear_trackers();
    }

    fn velocity_pass(&mut self) {
        for (mut t, v) in self.moving.contiguous_iter_mut(&mut self.world).unwrap() {
            for (t, v) in t.bypass_change_detection().iter_mut().zip(v) {
                velocity_step(t, v);
            }
        }
    }

    fn bounds_pass(&mut self) {
        for (t, mut b) in self.bounded.contiguous_iter_mut(&mut self.world).unwrap() {
            for (t, b) in t.iter().zip(b.bypass_change_detection()) {
                update_bounds(t, b);
            }
        }
    }

    fn mass_pass(&mut self) {
        for (mut t, v, m) in self.heavy.contiguous_iter_mut(&mut self.world).unwrap() {
            for ((t, v), m) in t.bypass_change_detection().iter_mut().zip(v).zip(m) {
                mass_step(t, v, m);
            }
        }
    }

    fn velocity_query(&mut self) {
        if self.way == Way::Batch {
            for (t, v) in self.moving.contiguous_iter_mut(&mut self.world).unwrap() {
                for (t, v) in t.into_iter().zip(v) {
                    velocity_step(t, v);
                }
            }
        } else {
            for (mut t, v) in self.moving.iter_mut(&mut self.world) {
                velocity_step(&mut t, v);
            }
        }
    }

    fn bounds_query(&mut self) {
        if self.way == Way::Batch {
            for (t, b) in self.bounded.contiguous_iter_mut(&mut self.world).unwrap() {
                for (t, b) in t.iter().zip(b) {
                    update_bounds(t, b);
                }
            }
        } else {
            for (t, mut b) in self.bounded.iter_mut(&mut self.world) {
                update_bounds(t, &mut b);
            }
        }
    }

    fn forget_changes(&mut self) {
        self.world.clear_trackers();
    }

    fn attach_detach(&mut self, ids: &[u32]) {
        let first = self.first;
        match self.way {
            Way::Direct => {
                for &i in ids {
                    self.world.entity_mut(at(first + i)).insert(YELLOW);
                }
                for &i in ids {
                    self.world.entity_mut(at(first + i)).remove::<Highlight>();
                }
            }
            Way::Batch => {
                self.world.insert_batch(ids.iter().map(|&i| (at(first + i), YELLOW)));
                for &i in ids {
                    self.world.entity_mut(at(first + i)).remove::<Highlight>();
                }
            }
            Way::Commands => {
                let mut commands = self.world.commands();
                for &i in ids {
                    commands.entity(at(first + i)).insert(YELLOW);
                }
                self.world.flush();
                let mut commands = self.world.commands();
                for &i in ids {
                    commands.entity(at(first + i)).remove::<Highlight>();
                }
                self.world.flush();
            }
        }
    }

    fn attach_one(&mut self, id: u32) {
        self.world.entity_mut(at(self.first + id)).insert(YELLOW);
    }

    fn detach_one(&mut self, id: u32) {
        self.world.entity_mut(at(self.first + id)).remove::<Highlight>();
    }

    fn create_destroy(&mut self, k: u32, r: &mut Rng) {
        let (first_group, groups) = (self.first_group, self.groups);
        let element = |i: u32| {
            let t = make_transform(r);
            (t, bounds_of(&t), StrokeRef::default(), ChildOf(at(first_group + i % groups)))
        };
        match self.way {
            Way::Direct => {
                for bundle in (0..k).map(element) {
                    self.created.push(self.world.spawn(bundle).id());
                }
                for e in self.created.drain(..) {
                    self.world.despawn(e);
                }
            }
            Way::Batch => {
                self.created.extend(self.world.spawn_batch((0..k).map(element)));
                for e in self.created.drain(..) {
                    self.world.despawn(e);
                }
            }
            Way::Commands => {
                let mut commands = self.world.commands();
                for bundle in (0..k).map(element) {
                    self.created.push(commands.spawn(bundle).id());
                }
                self.world.flush();
                let mut commands = self.world.commands();
                for e in self.created.drain(..) {
                    commands.entity(e).despawn();
                }
                self.world.flush();
            }
        }
    }

    fn children_sum(&mut self, group: u32) -> f32 {
        let parents = self.parents.query(&self.world);
        let transforms = self.read.query(&self.world);
        let mut sum = 0.0;
        if let Ok(children) = parents.get(at(self.first_group + group)) {
            for &c in &children[..] {
                sum += transforms.get(c).unwrap().x;
            }
        }
        sum
    }

    fn reparent(&mut self, ids: &[u32], groups: &[u32]) {
        let (first, first_group) = (self.first, self.first_group);
        let moves = ids.iter().zip(groups).map(|(&i, &g)| (at(first + i), ChildOf(at(first_group + g))));
        match self.way {
            Way::Direct => {
                for (e, parent) in moves {
                    self.world.entity_mut(e).insert(parent);
                }
            }
            Way::Batch => self.world.insert_batch(moves),
            Way::Commands => {
                let mut commands = self.world.commands();
                for (e, parent) in moves {
                    commands.entity(e).insert(parent);
                }
                self.world.flush();
            }
        }
    }

    fn random_read(&mut self, ids: &[u32]) -> f32 {
        let transforms = self.read.query(&self.world);
        let mut sum = 0.0;
        for &i in ids {
            sum += transforms.get(at(self.first + i)).unwrap().x;
        }
        sum
    }

    fn move_feed(&mut self, ids: &[u32], grid: &mut Grid) {
        let first = self.first;
        let mut transforms = self.write.query_mut(&mut self.world);
        if self.way == Way::Batch {
            for &i in ids {
                move_step(transforms.get_mut(at(first + i)).unwrap().bypass_change_detection());
                self.changes.mark(i);
            }
            let transforms = self.read.query(&self.world);
            self.changes.drain(|i| {
                let t = transforms.get(at(first + i)).unwrap();
                grid.move_to(i, t.x, t.y);
            });
        } else {
            for &i in ids {
                move_step(&mut transforms.get_mut(at(first + i)).unwrap());
            }
            self.each_changed(|i, t| grid.move_to(i, t.x, t.y));
        }
    }

    fn tracked_write(&mut self, ids: &[u32]) {
        let first = self.first;
        let mut transforms = self.write.query_mut(&mut self.world);
        if self.way == Way::Batch {
            for &i in ids {
                transforms.get_mut(at(first + i)).unwrap().bypass_change_detection().x += 1.0;
                self.changes.mark(i);
            }
        } else {
            for &i in ids {
                transforms.get_mut(at(first + i)).unwrap().x += 1.0;
            }
        }
    }

    fn collect_delta(&mut self, out: &mut Bytes) {
        if self.way == Way::Batch {
            let transforms = self.read.query(&self.world);
            let first = self.first;
            self.changes.drain(|i| out.put_delta(i, transforms.get(at(first + i)).unwrap()));
        } else {
            self.each_changed(|i, t| out.put_delta(i, t));
        }
    }

    fn snapshot(&mut self, out: &mut Bytes) {
        for (entities, t, b, s) in self.records.contiguous_iter(&self.world).unwrap() {
            for (((e, t), b), s) in entities.iter().zip(t).zip(b).zip(s) {
                out.put_snap(e.index_u32() - self.first, t, b, s);
            }
        }
    }

    fn runtime_register(&mut self) {
        let storage = if self.way == Way::Batch { StorageType::Table } else { StorageType::SparseSet };
        let layout = Layout::from_size_align(8, 4).unwrap();
        let descriptor = unsafe {
            ComponentDescriptor::new_with_layout(
                "RSpin",
                storage,
                layout,
                None,
                true,
                false,
                ComponentCloneBehavior::Default,
                None,
            )
        };
        self.runtime_type = Some(self.world.register_component_with_descriptor(descriptor));
    }

    fn runtime_attach(&mut self, ids: &[u32]) {
        let id = self.runtime_type.unwrap();
        for &i in ids {
            let e = at(self.first + i);
            OwningPtr::make(Spin { omega: 1.0, phase: 0.0 }, |value| unsafe {
                self.world.entity_mut(e).insert_by_id(id, value);
            });
        }
        self.runtime_spins = Some(QueryBuilder::<FilteredEntityMut>::new(&mut self.world).mut_id(id).build());
    }

    fn runtime_iterate(&mut self) {
        let id = self.runtime_type.unwrap();
        if self.way == Way::Batch {
            for table in self.world.storages().tables.iter() {
                if let Some(column) = unsafe { table.get_data_slice_for::<Spin>(id) } {
                    for value in column {
                        unsafe { spin_step_bytes(value.get().cast()) };
                    }
                }
            }
        } else {
            for mut e in self.runtime_spins.as_mut().unwrap().iter_mut(&mut self.world) {
                let mut value = e.get_mut_by_id(id).unwrap();
                unsafe { spin_step_bytes(value.bypass_change_detection().as_ptr()) };
            }
        }
    }

    fn compiled_attach(&mut self, ids: &[u32]) {
        let first = self.first;
        let spin = Spin { omega: 1.0, phase: 0.0 };
        if self.way == Way::Batch {
            self.world.insert_batch(ids.iter().map(|&i| (at(first + i), TableSpin(spin))));
        } else {
            for &i in ids {
                self.world.entity_mut(at(first + i)).insert(spin);
            }
        }
    }

    fn compiled_iterate(&mut self) {
        if self.way == Way::Batch {
            for mut spins in self.table_spins.contiguous_iter_mut(&mut self.world).unwrap() {
                for s in spins.bypass_change_detection() {
                    spin_step(&mut s.0);
                }
            }
        } else {
            for mut s in self.spins.iter_mut(&mut self.world) {
                spin_step(s.bypass_change_detection());
            }
        }
    }

    fn emit_events(&mut self, targets: &[u32], impulses: &[f32]) {
        let first = self.first;
        let hits = targets.iter().zip(impulses).map(|(&i, &impulse)| (at(first + i), impulse));
        if self.way == Way::Commands {
            for (entity, impulse) in hits {
                self.world.trigger(HitOn { entity, impulse });
            }
        } else {
            self.world.write_message_batch(hits.map(|(target, impulse)| Hit { target, impulse }));
            self.world.run_system(self.on_hits.unwrap()).unwrap();
            self.world.resource_mut::<Messages<Hit>>().update();
        }
    }

    fn build_tree(&mut self, tree: &Tree) {
        for (i, (&parent, &local)) in tree.parent.iter().zip(&tree.local).enumerate() {
            let node = (LocalT(local), WorldT::default());
            let e = if parent < 0 {
                self.world.spawn(node).id()
            } else {
                self.world.spawn((node, ChildOf(at(self.first + parent as u32)))).id()
            };
            if i == 0 {
                self.first = e.index_u32();
            }
            assert_eq!(e.index_u32(), self.first + i as u32);
        }
        self.world.clear_trackers();
    }

    /// Top down through Children, as Bevy's own transform crate does it.
    fn propagate(&mut self) {
        self.root_list.clear();
        self.root_list.extend(self.roots.iter(&self.world));
        let nodes = self.nodes.query_mut(&mut self.world);
        let mut open: Vec<(Transform, &Children)> = Vec::new();
        for &root in &self.root_list {
            let (local, mut world, children) = unsafe { nodes.get_unchecked(root) }.unwrap();
            world.bypass_change_detection().0 = local.0;
            open.extend(children.map(|c| (local.0, c)));
            while let Some((parent, children)) = open.pop() {
                for &child in &children[..] {
                    let (local, mut world, below) = unsafe { nodes.get_unchecked(child) }.unwrap();
                    let world = &mut world.bypass_change_detection().0;
                    compose(&parent, &local.0, world);
                    open.extend(below.map(|c| (*world, c)));
                }
            }
        }
    }

    fn transform(&mut self, id: u32) -> Transform {
        *self.world.get::<Transform>(at(self.first + id)).unwrap()
    }

    fn bounds(&mut self, id: u32) -> Bounds {
        *self.world.get::<Bounds>(at(self.first + id)).unwrap()
    }

    fn velocity(&mut self, id: u32) -> Option<Velocity> {
        self.world.get::<Velocity>(at(self.first + id)).copied()
    }

    fn highlighted(&mut self, id: u32) -> bool {
        self.world.get::<Highlight>(at(self.first + id)).is_some()
    }

    fn spin(&mut self, id: u32, runtime: bool) -> Option<Spin> {
        let e = at(self.first + id);
        if runtime {
            return self.world.get_by_id(e, self.runtime_type?).map(|p| unsafe { *p.deref::<Spin>() });
        }
        self.world.get::<Spin>(e).copied().or_else(|| self.world.get::<TableSpin>(e).map(|s| s.0))
    }

    fn children(&mut self, group: u32) -> Vec<u32> {
        let children = self.world.get::<Children>(at(self.first_group + group));
        children.map_or(Vec::new(), |c| c[..].iter().map(|e| e.index_u32() - self.first).collect())
    }

    fn world_x(&mut self, node: u32) -> f32 {
        self.world.get::<WorldT>(at(self.first + node)).unwrap().0.x
    }
}

fn main() {
    run::<Bevy>();
}
