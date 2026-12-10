// Access: the rights, nearest and enforced Access, the board default, and the tag of what an iPad may change.
#include "davinci/access.hpp"
#include "session_rig.hpp"

namespace {

constexpr uint16_t kPad = 2, kOtherPad = 3;

struct AccessWorld {
    std::unique_ptr<World> w = test_world(kNodeDevice);
    AccessWorld() { register_framework(*w); }
    Id owned_by(uint16_t device, Id parent = {}) {
        Id e = w->create(parent);
        w->set(e, Authority{device, 0, 1});
        return e;
    }
};

Access grant(Right right, uint8_t to, bool enforced = false) {
    Access a = default_access();
    a.grants[size_t(right)] = to;
    a.enforced = enforced;
    return a;
}

} // namespace

TEST_CASE("access: by default an element's owner may do everything to it, every iPad may add children, and the node may do all") {
    AccessWorld aw;
    Id e = aw.owned_by(kPad);
    for (Right r : {Right::Change, Right::AddChild, Right::Remove, Right::Move, Right::ChangeAccess}) {
        CHECK(may(*aw.w, e, r, kPad));
        CHECK(may(*aw.w, e, r, kNodeDevice));
    }
    CHECK(may(*aw.w, e, Right::AddChild, kOtherPad));
    for (Right r : {Right::Change, Right::Remove, Right::Move, Right::ChangeAccess}) CHECK(!may(*aw.w, e, r, kOtherPad));
    CHECK(access_source(*aw.w, e) == Id{});
}

TEST_CASE("access: the nearest Access up the tree rules, and an element's own Access overrides its ancestors'") {
    AccessWorld aw;
    Id top = aw.owned_by(kNodeDevice);
    aw.w->set(top, grant(Right::Change, kToEveryone));
    Id mid = aw.owned_by(kNodeDevice, top);
    Id leaf = aw.owned_by(kNodeDevice, mid);
    CHECK(may(*aw.w, leaf, Right::Change, kPad));
    CHECK(access_source(*aw.w, leaf) == top);
    aw.w->set(mid, grant(Right::Change, kToOwner));
    CHECK(!may(*aw.w, leaf, Right::Change, kPad));
    CHECK(access_source(*aw.w, leaf) == mid);
}

TEST_CASE("access: an enforced Access rules everything below it, and of several enforced the highest wins") {
    AccessWorld aw;
    Id top = aw.owned_by(kNodeDevice);
    Id mid = aw.owned_by(kNodeDevice, top);
    Id leaf = aw.owned_by(kNodeDevice, mid);
    aw.w->set(leaf, grant(Right::Change, kToEveryone));
    aw.w->set(mid, grant(Right::Change, kToOwner, true));
    CHECK(!may(*aw.w, leaf, Right::Change, kPad));
    CHECK(access_source(*aw.w, leaf) == mid);
    aw.w->set(top, grant(Right::Change, kToEveryone, true));
    CHECK(may(*aw.w, leaf, Right::Change, kPad));
    CHECK(access_source(*aw.w, leaf) == top);
}

TEST_CASE("access: a right granted to listed iPads holds for those device numbers only") {
    AccessWorld aw;
    Id e = aw.owned_by(kNodeDevice);
    Access a = grant(Right::Remove, kToListed);
    std::vector<uint16_t> pads{kPad};
    a.listed = device_list(*aw.w, pads);
    aw.w->set(e, a);
    CHECK(may(*aw.w, e, Right::Remove, kPad));
    CHECK(!may(*aw.w, e, Right::Remove, kOtherPad));
}

TEST_CASE("access: parentless elements sit under the board's root, whose Access is the board default") {
    AccessWorld aw;
    Id root = aw.owned_by(kNodeDevice);
    aw.w->add<Root>(root);
    Id loose = aw.owned_by(kNodeDevice);
    CHECK(!may(*aw.w, loose, Right::Change, kPad));
    aw.w->set(root, open_access({Right::Change}));
    CHECK(may(*aw.w, loose, Right::Change, kPad));
    CHECK(access_source(*aw.w, loose) == root);
}

TEST_CASE("access: an iPad tags the elements it may change, and retags them when an Access, a parent or an owner changes") {
    Rig rig(2);
    Id open = rig.node->create();
    rig.node->set(open, ss::Note{1, 1});
    Id shut = rig.node->create();
    rig.node->set(shut, ss::Note{2, 2});
    Id kid = rig.node->create(shut);
    rig.node->set(kid, ss::Note{3, 3});
    Id mine = rig.ip(0).create();
    rig.ip(0).set(mine, ss::Note{4, 4});
    rig.run(10);
    REQUIRE(rig.ip(0).alive(kid));
    CHECK(rig.ip(0).has<Changeable>(mine));
    CHECK(!rig.ip(0).has<Changeable>(open));
    CHECK(!rig.ip(0).has<Changeable>(kid));
    rig.node->set(open, open_access({Right::Change}));
    rig.run(10);
    CHECK(rig.ip(0).has<Changeable>(open));
    CHECK(rig.ip(1).has<Changeable>(open));
    rig.node->set_parent(kid, open);
    rig.run(10);
    CHECK(rig.ip(0).has<Changeable>(kid));
    rig.node->set(open, grant(Right::Change, kToEveryone, true));
    rig.node->set(kid, Access{});
    rig.run(10);
    CHECK(rig.ip(1).has<Changeable>(kid));
    rig.ip(1).take(shut);
    rig.run(20);
    REQUIRE(rig.ip(1).owns(shut));
    CHECK(rig.ip(1).has<Changeable>(shut));
    CHECK(!rig.ip(0).has<Changeable>(shut));
}
