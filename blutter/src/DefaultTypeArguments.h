#pragma once
#include <capstone/capstone.h>
#include <cstdint>

// The cursor is just past the pool load. Its caller owns the checkpoint
// and commits defaults only after the complete prologue matches.
enum class TypeArgumentTail { Invalid, DirectJoin, Selection };

template<class Cursor, class Register>
TypeArgumentTail readTypeArgumentTail(Cursor& cursor, const cs_insn& guard, arm64_reg passed, Register destination)
{
	if (guard.id != ARM64_INS_CBNZ || !guard.detail || cursor.IsEnd())
		return TypeArgumentTail::Invalid;
	const auto& branch = guard.detail->arm64;
	if (branch.op_count != 2 || branch.operands[1].type != ARM64_OP_IMM)
		return TypeArgumentTail::Invalid;
	const auto otherArm = static_cast<uint64_t>(branch.operands[1].imm);
	const auto& next = *cursor.Current();
	// Both paths must provide type arguments in the same register.
	// The first instruction at the join belongs to the function body.
	if (next.address == otherArm && Register{ passed } == destination)
		return TypeArgumentTail::DirectJoin; // Leave the following instruction for the regular decoder.
	if (next.id != ARM64_INS_B || !next.detail)
		return TypeArgumentTail::Invalid;
	const auto& jump = next.detail->arm64;
	if (jump.cc != ARM64_CC_INVALID || jump.op_count != 1 || jump.operands[0].type != ARM64_OP_IMM)
		return TypeArgumentTail::Invalid;
	++cursor;
	if (cursor.IsEnd() || cursor.Current()->address != otherArm || cursor.Current()->id != ARM64_INS_MOV || !cursor.Current()->detail)
		return TypeArgumentTail::Invalid;
	const auto& move = cursor.Current()->detail->arm64;
	if (move.op_count != 2 || move.operands[0].type != ARM64_OP_REG || move.operands[1].type != ARM64_OP_REG
		|| move.operands[1].reg != passed || Register{ move.operands[0].reg } != destination)
		return TypeArgumentTail::Invalid;
	++cursor;
	return !cursor.IsEnd() && cursor.Current()->address == static_cast<uint64_t>(jump.operands[0].imm)
		? TypeArgumentTail::Selection : TypeArgumentTail::Invalid;
}
