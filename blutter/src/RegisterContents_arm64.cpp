#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

// Every address in this function that some instruction in it branches to. An
// access is only known to follow an allocation if nothing between the two can be
// jumped to from anywhere else.
const std::unordered_set<uint64_t>& FunctionAnalyzer::branchTargets()
{
	if (!branchTargetsBuilt) {
		branchTargetsBuilt = true;
		for (const auto& instr : fnInfo->machineInstrs) {
			if (instr.branchTarget != 0 && instr.id != ARM64_INS_BL)
				branchTargetAddrs.insert(instr.branchTarget);
		}
	}
	return branchTargetAddrs;
}

// What the allocation stubs put in a register, for an access that can only have
// been reached from that allocation.
//
//     0xae430: r0 = AllocateArray()
//     0xae43c: stur x16, [x0, #0x17]   ; element 0
//     0xae444: stur x16, [x0, #0x1f]   ; element 1, and so on
//
// An offset comparison recognises only the first of those, and claims one for
// GrowableObjectArray::data, which sits exactly where an Array's payload starts.
// What allocated the register settles both.
//
// The code may first move the allocation into another register, as LocalSend's
// `minutes` of its Bulgarian translations does with `mov x1, x0` before storing through x1,
// so the walk back follows the register through such moves.
// The walk back stops at the first call, since a call is what puts a value in the
// result register and also what clobbers it: if that call is an allocation stub,
// the register holds what it returned. Anything else writing the register in between,
// any branch, and any instruction that another branch in this function targets
// all end the walk — reaching the access another way means the allocation did not
// necessarily happen.
intptr_t FunctionAnalyzer::classIdOfNewList(AsmIterator& insn, uint64_t accessAddr, A64::Register objReg)
{
	auto reg = objReg;
	const uint64_t firstAddr = asm_insns.FirstPtr()->address;
	if (accessAddr <= firstAddr)
		return dart::kIllegalCid;

	AsmIterator it(insn, accessAddr);
	for (int step = 0; step < 256 && it.address() > firstAddr; ++step) {
		--it;

		const auto& asmText = fnInfo->asmTexts.AtAddr(it.address());
		const bool isResolvedCallThroughLr = it.id() == ARM64_INS_BLR && asmText.dataType == AsmText::Call;
		if ((it.id() == ARM64_INS_BL && it.ops(0).type == ARM64_OP_IMM) || isResolvedCallThroughLr) {
			// The result of a call, and so of an allocation stub, is always in R0.
			if (reg != A64::Register::R0)
				return dart::kIllegalCid;
			const auto fn = app.GetFunction(isResolvedCallThroughLr ? asmText.callAddress : (uint64_t)it.ops(0).imm);
			if (fn == nullptr || !fn->IsStub())
				return dart::kIllegalCid;
			return fn->AsStub()->CreatedListClassId();
		}

		// A branch passed on the way back is a way *out* of this run, not into it:
		// had it been taken, the access would not have been reached. Only an
		// instruction something jumps to, checked below, admits control that never
		// ran the allocation. An indirect call not recorded as a call, or a return,
		// is a different matter — the first clobbers the result register and the
		// second cannot be fallen through at all.
		switch (it.id()) {
		case ARM64_INS_BR: case ARM64_INS_BLR: case ARM64_INS_RET:
			return dart::kIllegalCid;
		}

		if (it.op_count() >= 1 && it.ops(0).type == ARM64_OP_REG
			&& A64::Register{ it.ops(0).reg } == reg && writesFirstOperand(it))
		{
			if (it.id() != ARM64_INS_MOV || it.op_count() != 2 || it.ops(1).type != ARM64_OP_REG)
				return dart::kIllegalCid;
			reg = A64::Register{ it.ops(1).reg };
		}

		if (branchTargets().contains(it.address()))
			return dart::kIllegalCid;
	}

	return dart::kIllegalCid;
}

// The class id the code has just proved an object to have, when the access at
// accessAddr sits under a test of it. Dart guards a character read with the
// class it expects:
//
//     r2 = LoadClassIdInstr(r3)
//     cmp  w2, #0xbc          ; Smi(kOneByteStringCid)
//     b.ne #0x1724e88
//     ldrb w5, [x3, #0x10]    ; r3 is a OneByteString here, whatever 0x10 alone says
//
// This is the type information a displacement cannot carry: where a String and a
// TypedData payload overlap, the displacement is the same either way and only the
// class the code tested says which is being read.
//
// Only the equal side of such a test proves anything, so only a b.ne is read, and
// only for the instruction it skips straight into — a guard says nothing about a
// register some later instruction may have reassigned. The compared register is
// followed back to the class id load it came from, through the spill to the frame
// and the moves the compiler puts between the two, and the answer counts only if
// the class id loaded was of this access's own base register.
//
// Returns dart::kIllegalCid when nothing here says.
intptr_t FunctionAnalyzer::guardedClassId(AsmIterator& insn, uint64_t accessAddr, A64::Register objReg)
{
	const uint64_t firstAddr = asm_insns.FirstPtr()->address;
	if (accessAddr < firstAddr + 2 * 4)
		return dart::kIllegalCid;

	AsmIterator it(insn, accessAddr);

	--it;
	// The access must be what the branch skips into, and the branch must be the
	// one that skips it when the class is not the tested one.
	if (!it.IsBranch(ARM64_CC_NE) || it.ops(0).imm <= (int64_t)accessAddr)
		return dart::kIllegalCid;

	--it;
	if (it.id() != ARM64_INS_CMP || it.ops(1).type != ARM64_OP_IMM)
		return dart::kIllegalCid;
	auto cidReg = ToCapstoneReg(it.ops(0).reg);
	const int64_t cmpImm = it.ops(1).imm;

	// Follow the compared value back to where the class id was loaded. A class id
	// is Smi tagged before it is compared against a Smi tagged constant, so the
	// shift decides how the constant is read back.
	bool tagged = false;
	int frameSlot = 0;
	bool wantSpill = false;
	for (int step = 0; step < 64 && it.address() > firstAddr; ++step) {
		--it;

		// The class of an object says nothing about whatever a later instruction
		// put in the register since. Anything that writes the base register
		// between the test and the access ends the trail.
		if (it.op_count() >= 1 && it.ops(0).type == ARM64_OP_REG
			&& A64::Register{ it.ops(0).reg } == objReg && writesFirstOperand(it))
		{
			return dart::kIllegalCid;
		}

		if (wantSpill) {
			// Looking for what filled the frame slot the value was reloaded from.
			if ((it.id() == ARM64_INS_STUR || it.id() == ARM64_INS_STR) && !it.writeback()
				&& it.ops(1).mem.base == CSREG_DART_FP && it.ops(1).mem.disp == frameSlot)
			{
				cidReg = ToCapstoneReg(it.ops(0).reg);
				wantSpill = false;
			}
			continue;
		}

		// Only instructions that define the register being followed matter.
		if (it.op_count() < 2 || ToCapstoneReg(it.ops(0).reg) != cidReg)
			continue;

		if (it.id() == ARM64_INS_LSL && ToCapstoneReg(it.ops(1).reg) == cidReg && it.ops(2).imm == dart::kSmiTagSize) {
			tagged = true;
			continue;
		}

		if (it.id() == ARM64_INS_MOV && it.ops(1).type == ARM64_OP_REG) {
			cidReg = ToCapstoneReg(it.ops(1).reg);
			continue;
		}

		if ((it.id() == ARM64_INS_LDUR || it.id() == ARM64_INS_LDR) && !it.writeback()
			&& it.ops(1).mem.base == CSREG_DART_FP)
		{
			frameSlot = it.ops(1).mem.disp;
			wantSpill = true;
			continue;
		}

		// The class id load itself, in either of the two shapes the analyzer knows.
		// Only a load of *this* access's object says anything about it.
		if (it.id() == ARM64_INS_UBFX && it.ops(2).imm == kUntaggedObjectClassIdTagPos
			&& it.ops(3).imm == dart::UntaggedObject::kClassIdTagSize && ToCapstoneReg(it.ops(1).reg) == cidReg)
		{
			--it;
			if (it.id() != ARM64_INS_LDUR || it.ops(1).mem.disp != -1 || ToCapstoneReg(it.ops(0).reg) != cidReg)
				return dart::kIllegalCid;
		}
		else if (it.id() != ARM64_INS_LDURH || it.ops(1).mem.disp != 1 || kUntaggedObjectClassIdTagPos != 16) {
			// Written by something else: the trail ends without an answer.
			return dart::kIllegalCid;
		}
		if (A64::Register{ it.ops(1).mem.base } != objReg)
			return dart::kIllegalCid;
		return tagged ? (intptr_t)(cmpImm >> dart::kSmiTagSize) : (intptr_t)cmpImm;
	}

	return dart::kIllegalCid;
}

// Returns whether the register holds what the code read from PointerBase::data_, which typed data and `Pointer` have.
bool FunctionAnalyzer::isDataPointer(AsmIterator& insn, uint64_t accessAddr, A64::Register reg)
{
	for (AsmIterator it(insn, accessAddr); it.address() > asm_insns.FirstPtr()->address && !branchTargets().contains(it.address());) {
		--it;
		const auto& instr = fnInfo->MachineInstrAt(it.address());
		if (instr.writes[reg])
			return it.id() == ARM64_INS_LDUR && GetCsRegSize(it.ops(0).reg) == dart::kWordSize && it.ops(1).mem.disp == dart::PointerBase::data_offset() - dart::kHeapObjectTag;
		if (instr.branchTarget != 0 || it.id() == ARM64_INS_BLR)
			return false;
	}
	return false;
}

#endif // NO_CODE_ANALYSIS
