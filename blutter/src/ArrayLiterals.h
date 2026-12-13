#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class ILInstr;
struct SsaReachingDefs;

// Fold an AllocateArray + its element stores back into the literal it builds, keyed by
// the call address of what consumes the array: a _StringBase::_interpolate call for a
// string interpolation 'a${v1}b', a Map._fromLiteral call for a map literal {'a': v1},
// or the AllocateArray itself for a list literal ['a', v1, 'b']. A string element keeps
// its text; an int, bool, double or null element, or a const list, map or set, keeps its Dart literal in a list or map;
// a literal folded here that is stored as an element is shown in place, inside ${} in an interpolation;
// another runtime element is vN in a list or map. An interpolation shows every other element
// that isn't a string as ${vN}. The vN of a literal shown inside another are numbered on from those before it.
//
// A constant is tracked per register and dropped when another value overwrites that
// register, so a register reused after its load is not read as the constant it no longer
// holds. Arrays being built form a stack, as a literal's element can itself be a literal,
// and a consumer takes the innermost. A store is to the array the SSA shows its register holds,
// as it does after the array was spilled around the call that computes an element;
// without that, a store is to the innermost array when its register is the one that array's
// first element store writes. Stores are collected, both the array-element stores and
// the field stores at an element offset that the element naming did not recognise as array accesses.
// A literal is emitted only when the captured count matches the allocated length,
// so a literal with an element written twice, or stored through a register neither rule
// ties to the array, is left out rather than shown truncated or doubled.
// A complete array is a list literal when it is stored as an element,
// when any direct call but a consumer follows it, or when the function ends.
// A list literal also needs at least one element that isn't a runtime value, so an array of only runtime values
// is not labelled with a row of placeholders.
std::unordered_map<uint64_t, std::string> ReconstructArrayLiterals(const std::vector<std::unique_ptr<ILInstr>>& il_insns, bool isRecovered, const SsaReachingDefs& reaching);
