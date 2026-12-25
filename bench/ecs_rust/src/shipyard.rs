//! shipyard on the shared harness: one sparse set per type. It tracks changes itself but has no hierarchy and no events,
//! so parent links and an event queue are added here. Types made at run time: can't.
//! default: Transform's own modification tracking. list: untracked, with an added list of what changed.

mod harness;

use harness::*;
use shipyard::{track, Component, Delete, EntitiesView, EntitiesViewMut, EntityId, Get, IntoIter, View, ViewMut, World};

macro_rules! components {
    ($($t:ty),+) => { $(impl Component for $t { type Tracking = track::Untracked; })+ };
}

struct Parent {
    group: EntityId,
    place: u32,
}

struct Kids(Vec<EntityId>);

struct NodeParent(Option<EntityId>);

components!(Transform, Bounds, StrokeRef, Velocity, Mass, Highlight, Spin, LocalT, WorldT, Parent, Kids, NodeParent);

type Tracked<'a> = ViewMut<'a, Transform, track::Modification>;

struct Hit {
    target: EntityId,
    impulse: f32,
}

struct Shipyard {
    world: World,
    tracked: bool,
    first: u32,
    groups: u32,
    created: Vec<EntityId>,
    changes: ChangeList,
    queue: Vec<Hit>,
    handlers: Vec<fn(&World, &[Hit])>,
}

/// A fresh world gives out ids in order at generation 0, so an element's id follows from its number, as in our store.
#[inline]
fn at(index: u32) -> EntityId {
    EntityId::new_from_index_and_gen(u64::from(index), 0)
}

#[inline]
fn link(kids: &mut ViewMut<Kids>, parents: &mut ViewMut<Parent>, e: EntityId, group: EntityId) {
    let mut list = kids.get(group).unwrap();
    *parents.get(e).unwrap() = Parent { group, place: list.0.len() as u32 };
    list.0.push(e);
}

#[inline]
fn unlink(kids: &mut ViewMut<Kids>, parents: &mut ViewMut<Parent>, e: EntityId) {
    let (group, place) = {
        let parent = (&*parents).get(e).unwrap();
        (parent.group, parent.place)
    };
    let mut list = kids.get(group).unwrap();
    let last = *list.0.last().unwrap();
    list.0[place as usize] = last;
    parents.get(last).unwrap().place = place;
    list.0.pop();
}

fn on_hits(world: &World, hits: &[Hit]) {
    let mut velocities = world.borrow::<ViewMut<Velocity>>().unwrap();
    for hit in hits {
        if let Ok(mut v) = (&mut velocities).get(hit.target) {
            v.vx += hit.impulse;
        }
    }
}

impl Contender for Shipyard {
    const RUNTIME_TYPES: bool = false;

    fn new(cfg: &Config) -> Self {
        let mut world = World::new();
        let tracked = cfg.variant != "list";
        if tracked {
            world.track_modification::<Transform>();
        }
        Shipyard {
            world,
            tracked,
            first: 0,
            groups: cfg.groups,
            created: Vec::with_capacity(cfg.batch as usize),
            changes: ChangeList::default(),
            queue: Vec::new(),
            handlers: vec![on_hits],
        }
    }

    fn name(&self) -> String {
        if self.tracked { "shipyard" } else { "shipyard_list" }.into()
    }

    fn adds_change_list(&self) -> bool {
        !self.tracked
    }

    fn build(&mut self, b: &Board) {
        self.first = b.groups;
        self.changes = ChangeList::new(b.n);
        let mut lists: Vec<Vec<EntityId>> = vec![Vec::new(); b.groups as usize];
        let mut parents = Vec::with_capacity(b.n as usize);
        for i in 0..b.n {
            let group = b.parent[i as usize];
            let list = &mut lists[group as usize];
            parents.push(Parent { group: at(group), place: list.len() as u32 });
            list.push(at(self.first + i));
        }
        self.world.bulk_add_entity(lists.into_iter().map(|list| (Kids(list),)));
        let elements = parents.into_iter().zip(&b.transforms).enumerate();
        self.world.bulk_add_entity(elements.map(|(i, (parent, t))| (*t, bounds_of(t), StrokeRef { stroke: i as u32, style: 0 }, parent)));
        let (mut velocities, mut masses) = self.world.borrow::<(ViewMut<Velocity>, ViewMut<Mass>)>().unwrap();
        let entities = self.world.borrow::<EntitiesView>().unwrap();
        assert!(entities.is_alive(at(self.first + b.n - 1)) && !entities.is_alive(at(self.first + b.n)));
        let mut motion = Motion::new();
        for i in 0..b.n {
            if b.flags[i as usize] & HAS_VELOCITY != 0 {
                entities.add_component(at(self.first + i), &mut velocities, motion.velocity());
            }
            if b.flags[i as usize] & HAS_MASS != 0 {
                entities.add_component(at(self.first + i), &mut masses, motion.mass());
            }
        }
        drop((velocities, masses, entities));
        self.world.clear_all_modified();
    }

    fn velocity_pass(&mut self) {
        let (mut t, v) = self.world.borrow::<(ViewMut<Transform>, View<Velocity>)>().unwrap();
        (&mut t, &v).iter().for_each(|(t, v)| velocity_step(t, v));
    }

    /// Both sets gain and lose the same elements in the same order, so their arrays line up.
    fn bounds_pass(&mut self) {
        let (t, mut b) = self.world.borrow::<(View<Transform>, ViewMut<Bounds>)>().unwrap();
        t.as_slice().iter().zip((&mut b).iter()).for_each(|(t, b)| update_bounds(t, b));
    }

    fn mass_pass(&mut self) {
        let (mut t, v, m) = self.world.borrow::<(ViewMut<Transform>, View<Velocity>, View<Mass>)>().unwrap();
        (&mut t, &v, &m).iter().for_each(|(t, v, m)| mass_step(t, v, m));
    }

    fn velocity_query(&mut self) {
        if self.tracked {
            let (mut t, v) = self.world.borrow::<(Tracked, View<Velocity>)>().unwrap();
            (&mut t, &v).iter().for_each(|(mut t, v)| velocity_step(&mut t, v));
        } else {
            self.velocity_pass();
        }
    }

    fn bounds_query(&mut self) {
        let (t, mut b) = self.world.borrow::<(View<Transform>, ViewMut<Bounds>)>().unwrap();
        (&t, &mut b).iter().for_each(|(t, b)| update_bounds(t, b));
    }

    fn forget_changes(&mut self) {
        self.world.clear_all_modified();
    }

    fn attach_detach(&mut self, ids: &[u32]) {
        let (entities, mut highlights) = self.world.borrow::<(EntitiesView, ViewMut<Highlight>)>().unwrap();
        for &i in ids {
            entities.add_component(at(self.first + i), &mut highlights, YELLOW);
        }
        for &i in ids {
            highlights.delete(at(self.first + i));
        }
    }

    fn attach_one(&mut self, id: u32) {
        self.world.add_component(at(self.first + id), (YELLOW,));
    }

    fn detach_one(&mut self, id: u32) {
        self.world.delete_component::<(Highlight,)>(at(self.first + id));
    }

    fn create_destroy(&mut self, k: u32, r: &mut Rng) {
        let (mut entities, mut t, mut b, mut s, mut parents, mut kids) = self
            .world
            .borrow::<(EntitiesViewMut, ViewMut<Transform>, ViewMut<Bounds>, ViewMut<StrokeRef>, ViewMut<Parent>, ViewMut<Kids>)>()
            .unwrap();
        for i in 0..k {
            let transform = make_transform(r);
            let mut list = (&mut kids).get(at(i % self.groups)).unwrap();
            let parent = Parent { group: at(i % self.groups), place: list.0.len() as u32 };
            let e = entities.add_entity(
                (&mut t, &mut b, &mut s, &mut parents),
                (transform, bounds_of(&transform), StrokeRef::default(), parent),
            );
            list.0.push(e);
            self.created.push(e);
        }
        for e in self.created.drain(..) {
            unlink(&mut kids, &mut parents, e);
            (&mut t, &mut b, &mut s, &mut parents).delete(e);
            entities.delete_unchecked(e);
        }
    }

    fn children_sum(&mut self, group: u32) -> f32 {
        let (kids, transforms) = self.world.borrow::<(View<Kids>, View<Transform>)>().unwrap();
        let mut sum = 0.0;
        for &c in &kids.get(at(group)).unwrap().0 {
            sum += transforms.get(c).unwrap().x;
        }
        sum
    }

    fn reparent(&mut self, ids: &[u32], groups: &[u32]) {
        let (mut kids, mut parents) = self.world.borrow::<(ViewMut<Kids>, ViewMut<Parent>)>().unwrap();
        for (&i, &g) in ids.iter().zip(groups) {
            let e = at(self.first + i);
            unlink(&mut kids, &mut parents, e);
            link(&mut kids, &mut parents, e, at(g));
        }
    }

    fn random_read(&mut self, ids: &[u32]) -> f32 {
        let transforms = self.world.borrow::<View<Transform>>().unwrap();
        let mut sum = 0.0;
        for &i in ids {
            sum += transforms.get(at(self.first + i)).unwrap().x;
        }
        sum
    }

    fn move_feed(&mut self, ids: &[u32], grid: &mut Grid) {
        let mut transforms = self.world.borrow::<ViewMut<Transform>>().unwrap();
        for &i in ids {
            move_step(&mut (&mut transforms).get(at(self.first + i)).unwrap());
            if !self.tracked {
                self.changes.mark(i);
            }
        }
        if self.tracked {
            drop(transforms);
            self.each_changed(|i, t| grid.move_to(i, t.x, t.y));
        } else {
            self.changes.drain(|i| {
                let t = (&transforms).get(at(self.first + i)).unwrap();
                grid.move_to(i, t.x, t.y);
            });
        }
    }

    fn tracked_write(&mut self, ids: &[u32]) {
        let mut transforms = self.world.borrow::<ViewMut<Transform>>().unwrap();
        for &i in ids {
            (&mut transforms).get(at(self.first + i)).unwrap().x += 1.0;
            if !self.tracked {
                self.changes.mark(i);
            }
        }
    }

    fn collect_delta(&mut self, out: &mut Bytes) {
        if self.tracked {
            self.each_changed(|i, t| out.put_delta(i, t));
        } else {
            let transforms = self.world.borrow::<View<Transform>>().unwrap();
            self.changes.drain(|i| out.put_delta(i, transforms.get(at(self.first + i)).unwrap()));
        }
    }

    fn snapshot(&mut self, out: &mut Bytes) {
        let (t, b, s) = self.world.borrow::<(View<Transform>, View<Bounds>, View<StrokeRef>)>().unwrap();
        for (((e, t), b), s) in (&t).iter().with_id().zip(b.as_slice()).zip(s.as_slice()) {
            out.put_snap(e.index() as u32 - self.first, t, b, s);
        }
    }

    fn runtime_register(&mut self) {
        unreachable!()
    }
    fn runtime_attach(&mut self, _: &[u32]) {
        unreachable!()
    }
    fn runtime_iterate(&mut self) {
        unreachable!()
    }

    fn compiled_attach(&mut self, ids: &[u32]) {
        let (entities, mut spins) = self.world.borrow::<(EntitiesView, ViewMut<Spin>)>().unwrap();
        for &i in ids {
            entities.add_component(at(self.first + i), &mut spins, Spin { omega: 1.0, phase: 0.0 });
        }
    }

    fn compiled_iterate(&mut self) {
        let mut spins = self.world.borrow::<ViewMut<Spin>>().unwrap();
        (&mut spins).iter().for_each(spin_step);
    }

    fn emit_events(&mut self, targets: &[u32], impulses: &[f32]) {
        let first = self.first;
        self.queue.extend(targets.iter().zip(impulses).map(|(&i, &impulse)| Hit { target: at(first + i), impulse }));
        for handler in &self.handlers {
            handler(&self.world, &self.queue);
        }
        self.queue.clear();
    }

    fn build_tree(&mut self, tree: &Tree) {
        let nodes = tree.parent.iter().zip(&tree.local);
        self.world.bulk_add_entity(nodes.map(|(&parent, &local)| {
            (LocalT(local), WorldT::default(), NodeParent((parent >= 0).then(|| at(parent as u32))))
        }));
    }

    /// The sets are in creation order, parents first, so one pass over them is enough.
    fn propagate(&mut self) {
        let (locals, parents, mut worlds) = self.world.borrow::<(View<LocalT>, View<NodeParent>, ViewMut<WorldT>)>().unwrap();
        for (e, (local, parent)) in (&locals, &parents).iter().with_id() {
            let mut world = local.0;
            if let Some(p) = parent.0 {
                compose(&(&worlds).get(p).unwrap().0, &local.0, &mut world);
            }
            (&mut worlds).get(e).unwrap().0 = world;
        }
    }

    fn transform(&mut self, id: u32) -> Transform {
        *self.world.borrow::<View<Transform>>().unwrap().get(at(self.first + id)).unwrap()
    }

    fn bounds(&mut self, id: u32) -> Bounds {
        *self.world.borrow::<View<Bounds>>().unwrap().get(at(self.first + id)).unwrap()
    }

    fn velocity(&mut self, id: u32) -> Option<Velocity> {
        self.world.borrow::<View<Velocity>>().unwrap().get(at(self.first + id)).ok().copied()
    }

    fn highlighted(&mut self, id: u32) -> bool {
        self.world.borrow::<View<Highlight>>().unwrap().get(at(self.first + id)).is_ok()
    }

    fn spin(&mut self, id: u32, _: bool) -> Option<Spin> {
        self.world.borrow::<View<Spin>>().unwrap().get(at(self.first + id)).ok().copied()
    }

    fn children(&mut self, group: u32) -> Vec<u32> {
        let kids = self.world.borrow::<View<Kids>>().unwrap();
        let list = &kids.get(at(group)).unwrap().0;
        list.iter().map(|c| c.index() as u32 - self.first).collect()
    }

    fn world_x(&mut self, node: u32) -> f32 {
        self.world.borrow::<View<WorldT>>().unwrap().get(at(node)).unwrap().0.x
    }
}

impl Shipyard {
    /// Calls f for every element whose Transform changed since the last call, then starts a new period.
    #[inline]
    fn each_changed(&self, mut f: impl FnMut(u32, &Transform)) {
        let transforms = self.world.borrow::<Tracked>().unwrap();
        for (e, t) in transforms.modified().iter().with_id() {
            f(e.index() as u32 - self.first, t);
        }
        transforms.clear_all_modified();
    }
}

fn main() {
    run::<Shipyard>();
}
