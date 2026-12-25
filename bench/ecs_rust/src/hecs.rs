//! hecs on the shared harness. It has archetype columns, views and nothing else, so three things are added here:
//! parent links as components, the list of what changed, and an event queue. Types made at run time: can't.

mod harness;

use harness::*;
use hecs::{Entity, ViewBorrow, World};

struct Parent {
    group: Entity,
    place: u32,
}

struct Kids(Vec<Entity>);

struct NodeParent(Option<Entity>);

struct Hit {
    target: Entity,
    impulse: f32,
}

struct Hecs {
    world: World,
    first: u32,
    groups: u32,
    created: Vec<Entity>,
    changes: ChangeList,
    queue: Vec<Hit>,
    handlers: Vec<fn(&mut World, &[Hit])>,
}

/// A fresh world gives out ids in order at generation 1, so an element's id follows from its number, as in our store.
#[inline]
fn at(index: u32) -> Entity {
    Entity::from_bits((1 << 32) | u64::from(index)).unwrap()
}

#[inline]
fn link(kids: &mut ViewBorrow<&mut Kids>, parents: &mut ViewBorrow<&mut Parent>, e: Entity, group: Entity) {
    let list = &mut kids.get_mut(group).unwrap().0;
    *parents.get_mut(e).unwrap() = Parent { group, place: list.len() as u32 };
    list.push(e);
}

#[inline]
fn unlink(kids: &mut ViewBorrow<&mut Kids>, parents: &mut ViewBorrow<&mut Parent>, e: Entity) {
    let Parent { group, place } = *parents.get_mut(e).unwrap();
    let list = &mut kids.get_mut(group).unwrap().0;
    let last = *list.last().unwrap();
    list[place as usize] = last;
    parents.get_mut(last).unwrap().place = place;
    list.pop();
}

fn on_hits(world: &mut World, hits: &[Hit]) {
    let mut velocities = world.view_mut::<&mut Velocity>();
    for hit in hits {
        if let Some(v) = velocities.get_mut(hit.target) {
            v.vx += hit.impulse;
        }
    }
}

impl Contender for Hecs {
    const RUNTIME_TYPES: bool = false;

    fn new(cfg: &Config) -> Self {
        Hecs {
            world: World::new(),
            first: 0,
            groups: cfg.groups,
            created: Vec::with_capacity(cfg.batch as usize),
            changes: ChangeList::default(),
            queue: Vec::new(),
            handlers: vec![on_hits],
        }
    }

    fn name(&self) -> String {
        "hecs".into()
    }

    fn adds_change_list(&self) -> bool {
        true
    }

    fn build(&mut self, b: &Board) {
        for _ in 0..b.groups {
            self.world.spawn((Kids(Vec::new()),));
        }
        self.first = b.groups;
        self.changes = ChangeList::new(b.n);
        self.world.reserve::<(Transform, Bounds, StrokeRef, Parent)>(b.n);
        let mut lists: Vec<Vec<Entity>> = vec![Vec::new(); b.groups as usize];
        let mut motion = Motion::new();
        for i in 0..b.n {
            let t = b.transforms[i as usize];
            let (bounds, stroke) = (bounds_of(&t), StrokeRef { stroke: i, style: 0 });
            let list = &mut lists[b.parent[i as usize] as usize];
            let parent = Parent { group: at(b.parent[i as usize]), place: list.len() as u32 };
            let e = match b.flags[i as usize] {
                0 => self.world.spawn((t, bounds, stroke, parent)),
                HAS_VELOCITY => self.world.spawn((t, bounds, stroke, parent, motion.velocity())),
                HAS_MASS => self.world.spawn((t, bounds, stroke, parent, motion.mass())),
                _ => {
                    let v = motion.velocity();
                    self.world.spawn((t, bounds, stroke, parent, v, motion.mass()))
                }
            };
            assert_eq!(e, at(self.first + i));
            list.push(e);
        }
        for (g, list) in lists.into_iter().enumerate() {
            self.world.query_one_mut::<&mut Kids>(at(g as u32)).unwrap().0 = list;
        }
    }

    fn velocity_pass(&mut self) {
        for archetype in self.world.archetypes() {
            if let (Some(mut t), Some(v)) = (archetype.get::<&mut Transform>(), archetype.get::<&Velocity>()) {
                for (t, v) in t.iter_mut().zip(v.iter()) {
                    velocity_step(t, v);
                }
            }
        }
    }

    fn bounds_pass(&mut self) {
        for archetype in self.world.archetypes() {
            if let (Some(t), Some(mut b)) = (archetype.get::<&Transform>(), archetype.get::<&mut Bounds>()) {
                for (t, b) in t.iter().zip(b.iter_mut()) {
                    update_bounds(t, b);
                }
            }
        }
    }

    fn mass_pass(&mut self) {
        for (t, v, m) in self.world.query_mut::<(&mut Transform, &Velocity, &Mass)>() {
            mass_step(t, v, m);
        }
    }

    fn velocity_query(&mut self) {
        self.world.query_mut::<(&mut Transform, &Velocity)>().into_iter().for_each(|(t, v)| velocity_step(t, v));
    }

    fn bounds_query(&mut self) {
        self.world.query_mut::<(&Transform, &mut Bounds)>().into_iter().for_each(|(t, b)| update_bounds(t, b));
    }

    fn forget_changes(&mut self) {}

    fn attach_detach(&mut self, ids: &[u32]) {
        for &i in ids {
            self.world.insert_one(at(self.first + i), YELLOW).unwrap();
        }
        for &i in ids {
            self.world.remove_one::<Highlight>(at(self.first + i)).unwrap();
        }
    }

    fn attach_one(&mut self, id: u32) {
        self.world.insert_one(at(self.first + id), YELLOW).unwrap();
    }

    fn detach_one(&mut self, id: u32) {
        self.world.remove_one::<Highlight>(at(self.first + id)).unwrap();
    }

    fn create_destroy(&mut self, k: u32, r: &mut Rng) {
        let groups = self.groups;
        let elements = (0..k).map(|i| {
            let t = make_transform(r);
            (t, bounds_of(&t), StrokeRef::default(), Parent { group: at(i % groups), place: 0 })
        });
        self.created.extend(self.world.spawn_batch(elements));
        let (mut kids, mut parents) = (self.world.view::<&mut Kids>(), self.world.view::<&mut Parent>());
        for (i, &e) in self.created.iter().enumerate() {
            link(&mut kids, &mut parents, e, at(i as u32 % groups));
        }
        for &e in &self.created {
            unlink(&mut kids, &mut parents, e);
        }
        drop((kids, parents));
        for e in self.created.drain(..) {
            self.world.despawn(e).unwrap();
        }
    }

    fn children_sum(&mut self, group: u32) -> f32 {
        let (kids, transforms) = (self.world.view::<&Kids>(), self.world.view::<&Transform>());
        let mut sum = 0.0;
        for &c in &kids.get(at(group)).unwrap().0 {
            sum += transforms.get(c).unwrap().x;
        }
        sum
    }

    fn reparent(&mut self, ids: &[u32], groups: &[u32]) {
        let (mut kids, mut parents) = (self.world.view::<&mut Kids>(), self.world.view::<&mut Parent>());
        for (&i, &g) in ids.iter().zip(groups) {
            let e = at(self.first + i);
            unlink(&mut kids, &mut parents, e);
            link(&mut kids, &mut parents, e, at(g));
        }
    }

    fn random_read(&mut self, ids: &[u32]) -> f32 {
        let transforms = self.world.view::<&Transform>();
        let mut sum = 0.0;
        for &i in ids {
            sum += transforms.get(at(self.first + i)).unwrap().x;
        }
        sum
    }

    fn move_feed(&mut self, ids: &[u32], grid: &mut Grid) {
        let mut transforms = self.world.view_mut::<&mut Transform>();
        for &i in ids {
            move_step(transforms.get_mut(at(self.first + i)).unwrap());
            self.changes.mark(i);
        }
        self.changes.drain(|i| {
            let t = transforms.get_mut(at(self.first + i)).unwrap();
            grid.move_to(i, t.x, t.y);
        });
    }

    fn tracked_write(&mut self, ids: &[u32]) {
        let mut transforms = self.world.view_mut::<&mut Transform>();
        for &i in ids {
            transforms.get_mut(at(self.first + i)).unwrap().x += 1.0;
            self.changes.mark(i);
        }
    }

    fn collect_delta(&mut self, out: &mut Bytes) {
        let transforms = self.world.view::<&Transform>();
        let first = self.first;
        self.changes.drain(|i| out.put_delta(i, transforms.get(at(first + i)).unwrap()));
    }

    fn snapshot(&mut self, out: &mut Bytes) {
        for archetype in self.world.archetypes() {
            let columns = (archetype.get::<&Transform>(), archetype.get::<&Bounds>(), archetype.get::<&StrokeRef>());
            if let (Some(t), Some(b), Some(s)) = columns {
                for (((&id, t), b), s) in archetype.ids().iter().zip(t.iter()).zip(b.iter()).zip(s.iter()) {
                    out.put_snap(id - self.first, t, b, s);
                }
            }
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
        for &i in ids {
            self.world.insert_one(at(self.first + i), Spin { omega: 1.0, phase: 0.0 }).unwrap();
        }
    }

    fn compiled_iterate(&mut self) {
        self.world.query_mut::<&mut Spin>().into_iter().for_each(spin_step);
    }

    fn emit_events(&mut self, targets: &[u32], impulses: &[f32]) {
        let first = self.first;
        self.queue.extend(targets.iter().zip(impulses).map(|(&i, &impulse)| Hit { target: at(first + i), impulse }));
        for handler in &self.handlers {
            handler(&mut self.world, &self.queue);
        }
        self.queue.clear();
    }

    fn build_tree(&mut self, tree: &Tree) {
        self.world.reserve::<(LocalT, WorldT, NodeParent)>(tree.parent.len() as u32);
        for (i, (&parent, &local)) in tree.parent.iter().zip(&tree.local).enumerate() {
            let parent = NodeParent((parent >= 0).then(|| at(parent as u32)));
            let e = self.world.spawn((LocalT(local), WorldT::default(), parent));
            assert_eq!(e, at(i as u32));
        }
    }

    /// Rows stand in creation order, parents first, so one pass over them is enough.
    fn propagate(&mut self) {
        let worlds = self.world.view::<&mut WorldT>();
        for (e, local, parent) in self.world.query::<(Entity, &LocalT, &NodeParent)>().iter() {
            let world = &mut unsafe { worlds.get_unchecked(e) }.unwrap().0;
            match parent.0 {
                None => *world = local.0,
                Some(p) => compose(&unsafe { worlds.get_unchecked(p) }.unwrap().0, &local.0, world),
            }
        }
    }

    fn transform(&mut self, id: u32) -> Transform {
        *self.world.get::<&Transform>(at(self.first + id)).unwrap()
    }

    fn bounds(&mut self, id: u32) -> Bounds {
        *self.world.get::<&Bounds>(at(self.first + id)).unwrap()
    }

    fn velocity(&mut self, id: u32) -> Option<Velocity> {
        self.world.get::<&Velocity>(at(self.first + id)).ok().map(|v| *v)
    }

    fn highlighted(&mut self, id: u32) -> bool {
        self.world.get::<&Highlight>(at(self.first + id)).is_ok()
    }

    fn spin(&mut self, id: u32, _: bool) -> Option<Spin> {
        self.world.get::<&Spin>(at(self.first + id)).ok().map(|s| *s)
    }

    fn children(&mut self, group: u32) -> Vec<u32> {
        self.world.get::<&Kids>(at(group)).unwrap().0.iter().map(|c| c.id() - self.first).collect()
    }

    fn world_x(&mut self, node: u32) -> f32 {
        self.world.get::<&WorldT>(at(node)).unwrap().0.x
    }
}

fn main() {
    run::<Hecs>();
}
