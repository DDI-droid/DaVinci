#pragma once
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/world.hpp"

// Machines and the connections between them, as elements: the main node's pairing system, connect, disconnect and the route to a machine.
namespace dv::machines {

// Marks an iPad's board element, a child of its machine element: ink drawn on that iPad and what agent code makes for it go under it. The main node's own board is Root.
struct Board {};

// Installs the main node's pairing system and the system that removes both ends of a connection when either is deleted, which a main node may replace by name; takes Held off what an iPad held, and its Pencil's position, when its link goes down or another connection takes its place; and keeps the board's StepRate on every iPad's board.
void install(World& w);

// The pairing system: the machine with this key gets its old element back, or a new one with the next free device number, with both ends of its star connection and, for an iPad, its board element.
Id pair(World& w, const MachineArrived& arrival);

// Creates one end of a connection in each machine's tree, X dialing Y; returns X's end, or the end there already is.
Id connect(World& w, Id x, Id y);

// Deletes both ends of the connection between X and Y.
void disconnect(World& w, Id x, Id y);

// Deletes both ends of every direct connection X has.
void disconnect(World& w, Id x);

// The end in this machine's tree that leads to the peer; null if there is none.
Id end_to(World& w, Id machine, Id peer);

// The end of the other machine of a connection: the end under end's peer that names end's machine.
Id partner(World& w, Id end);

// Which end traffic from this machine to the other one takes: the direct one while it is up, else the one to the main node.
Id route(World& w, Id machine, Id to);

// The machine element with this key; null if none.
Id find(World& w, std::span<const uint8_t, 32> key);

// The machine an element belongs to: the root of its tree.
Id machine_of(const World& w, Id element);

// The board element under a machine element; null if there is none.
Id board_of(World& w, Id machine);

// This world's own board: its root on the main node, its machine's board element on a machine, whose world has no root.
Id own_board(World& w);

// The component that marks it: Root or Board.
TypeId own_board_type(World& w);

// Whether the element is in this world's own tree, where its per-element systems run: on the main node, anything outside the other machines' trees.
bool in_own_tree(World& w, Id element);

// An address as text, "1.2.3.4:5" or "[::1]:5"; empty if it holds none.
std::string format(const NetAddress& address);

// An address from text in the same forms; nothing if the text is not one.
std::optional<NetAddress> parse(const std::string& text);

// The addresses on an end as endpoints for the lower stack.
std::vector<std::string> endpoints(const Connection& end);

} // namespace dv::machines

DV_TAG(dv::machines::Board)
DV_SPARSE(dv::machines::Board)
