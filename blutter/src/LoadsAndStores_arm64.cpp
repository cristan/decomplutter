#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

bool decompressesPointer(const AsmIterator& insn)
{
	return insn.id() == ARM64_INS_ADD && insn.ops(2).reg == CSREG_DART_HEAP && insn.ops(2).shift.value == 32;
}

std::unique_ptr<DecompressPointerInstr> FunctionAnalyzer::processDecompressPointerInstr(AsmIterator& insn)
{
	if (decompressesPointer(insn)) {
		INSN_ASSERT(insn.ops(0).reg == insn.ops(1).reg);
		const auto reg = A64::Register{ insn.ops(0).reg };
		const auto ins0_addr = insn.address();
		++insn;
		return std::make_unique<DecompressPointerInstr>(insn.Wrap(ins0_addr), reg);
	}
	return nullptr;
}

std::unique_ptr<SaveRegisterInstr> FunctionAnalyzer::processSaveRegisterInstr(AsmIterator& insn)
{
	if ((insn.id() != ARM64_INS_STR && insn.id() != ARM64_INS_STP) || !insn.writeback())
		return nullptr;
	const int registerCount = insn.id() == ARM64_INS_STP ? 2 : 1;
	const auto& mem = insn.ops(registerCount).mem;
	if (mem.base != CSREG_DART_SP)
		return nullptr;
	INSN_ASSERT(mem.disp == -registerCount * (int)GetCsRegSize(insn.ops(0).reg));
	std::vector<A64::Register> srcRegs;
	for (int i = 0; i < registerCount; ++i)
		srcRegs.push_back(A64::Register{ insn.ops(i).reg });
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<SaveRegisterInstr>(insn.Wrap(ins0_addr), std::move(srcRegs));
}

std::unique_ptr<RestoreRegisterInstr> FunctionAnalyzer::processLoadSavedRegisterInstr(AsmIterator& insn)
{
	if ((insn.id() != ARM64_INS_LDR && insn.id() != ARM64_INS_LDP) || !insn.writeback())
		return nullptr;
	const int registerCount = insn.id() == ARM64_INS_LDP ? 2 : 1;
	if (insn.ops(registerCount).mem.base != CSREG_DART_SP)
		return nullptr;
	INSN_ASSERT(insn.ops(registerCount + 1).imm == registerCount * (int)GetCsRegSize(insn.ops(0).reg));
	std::vector<A64::Register> dstRegs;
	for (int i = 0; i < registerCount; ++i)
		dstRegs.push_back(A64::Register{ insn.ops(i).reg });
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<RestoreRegisterInstr>(insn.Wrap(ins0_addr), std::move(dstRegs));
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processFrameSlotInstr(AsmIterator& insn)
{
	InsnMarker marker(insn);
	// 0x2732f0: mov  x17, #-0x128
	// 0x2732f4: str  x2, [fp, x17]
	auto offsetReg = ARM64_REG_INVALID;
	int offset = 0;
	if (insn.ops(0).reg == CSREG_DART_TMP2) {
		if (const auto load = processLoadValueNoObjectPoolInstr(insn)) {
			const auto immediate = Immediate(load->val.Value());
			if (!immediate)
				return nullptr;
			offsetReg = CSREG_DART_TMP2;
			offset = (int)*immediate;
		}
	}
	const bool isLoad = insn.id() == ARM64_INS_LDR || insn.id() == ARM64_INS_LDUR;
	if (!isLoad && insn.id() != ARM64_INS_STR && insn.id() != ARM64_INS_STUR)
		return nullptr;
	const auto& mem = insn.ops(1).mem;
	if (mem.base != CSREG_DART_FP || mem.index != offsetReg)
		return nullptr;
	const auto reg = A64::Register{ insn.ops(0).reg };
	const int fpOffset = offset + mem.disp;
	++insn;
	if (isLoad)
		return std::make_unique<LoadFrameSlotInstr>(insn.Wrap(marker.Take()), reg, fpOffset);
	return std::make_unique<StoreFrameSlotInstr>(insn.Wrap(marker.Take()), reg, fpOffset);
}

std::unique_ptr<MoveArgumentInstr> FunctionAnalyzer::processMoveArgumentInstr(AsmIterator& insn)
{
	if ((insn.id() != ARM64_INS_STR && insn.id() != ARM64_INS_STP) || insn.writeback())
		return nullptr;
	const int registerCount = insn.id() == ARM64_INS_STP ? 2 : 1;
	const auto& mem = insn.ops(registerCount).mem;
	if (mem.base != CSREG_DART_SP || GetCsRegSize(insn.ops(0).reg) != dart::kWordSize)
		return nullptr;
	std::vector<A64::Register> srcRegs;
	for (int i = 0; i < registerCount; ++i)
		srcRegs.push_back(A64::Register{ insn.ops(i).reg });
	const int firstSlot = mem.disp / dart::kWordSize;
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<MoveArgumentInstr>(insn.Wrap(ins0_addr), firstSlot, std::move(srcRegs));
}

std::unique_ptr<LoadStackSlotInstr> FunctionAnalyzer::processLoadStackSlotInstr(AsmIterator& insn)
{
	if (insn.id() != ARM64_INS_LDR || insn.writeback() || insn.ops(1).mem.base != CSREG_DART_SP)
		return nullptr;
	const auto dstReg = A64::Register{ insn.ops(0).reg };
	const int slot = insn.ops(1).mem.disp / dart::kWordSize;
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<LoadStackSlotInstr>(insn.Wrap(ins0_addr), dstReg, slot);
}

// Assembler::LoadClassIdMayBeSmi and Assembler::LoadTaggedClassIdMayBeSmi start with
//   cidReg = smiClassId
//   branchIfSmi(objReg, branchAddr)
static ILInstr* loadOfSmiClassId(std::span<const std::unique_ptr<ILInstr>> il_insns, A64::Register objReg, A64::Register cidReg, int64_t smiClassId, uint64_t branchAddr)
{
	if (il_insns.size() < 2 || il_insns.back()->Kind() != ILInstr::BranchIfSmi || il_insns[il_insns.size() - 2]->Kind() != ILInstr::LoadValue)
		return nullptr;
	const auto* branch = static_cast<BranchIfSmiInstr*>(il_insns.back().get());
	auto* load = static_cast<LoadValueInstr*>(il_insns[il_insns.size() - 2].get());
	const bool isSmiClassId = load->dstReg == cidReg && load->val.Storage().IsImmediate() && load->val.ValueTypeId() == dart::kIntegerCid
		&& load->val.Get<VarInteger>()->Value() == smiClassId;
	return isSmiClassId && branch->objReg == objReg && (uint64_t)branch->branchAddr == branchAddr ? load : nullptr;
}

std::unique_ptr<LoadClassIdInstr> FunctionAnalyzer::processLoadClassIdInstr(AsmIterator& insn)
{
	const auto loadOfClassId = [&](uint64_t startAddr, A64::Register objReg, A64::Register cidReg) {
		auto& il_insns = fnInfo->il_insns;
		bool mayBeSmi = false;
		if (const auto* smiClassId = loadOfSmiClassId(il_insns, objReg, cidReg, dart::kSmiCid, insn.address())) {
			mayBeSmi = true;
			startAddr = smiClassId->Start();
			il_insns.resize(il_insns.size() - 2);
		}
		return std::make_unique<LoadClassIdInstr>(insn.Wrap(startAddr), objReg, cidReg, mayBeSmi);
	};
	if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == -1 && kUntaggedObjectClassIdTagPos == 12) {
		// 0x21cb10: ldur  x1, [x0, #-1]  ; load object tag
		const auto objReg = A64::Register{ insn.ops(1).mem.base };
		const auto cidReg = insn.ops(0).reg;
		const auto ins0_addr = insn.address();
		++insn;

		// Assembler::ExtractClassIdFromTags()
		// 0x21cb14: ubfx  x1, x1, #0xc, #0x14  ; extract object class id
		INSN_ASSERT(insn.id() == ARM64_INS_UBFX);
		INSN_ASSERT(insn.ops(0).reg == cidReg);
		INSN_ASSERT(insn.ops(1).reg == cidReg);
		INSN_ASSERT(insn.ops(2).imm == kUntaggedObjectClassIdTagPos);
		INSN_ASSERT(insn.ops(3).imm == dart::UntaggedObject::kClassIdTagSize);
		++insn;

		return loadOfClassId(ins0_addr, objReg, A64::Register{ cidReg });
	}
	else if (insn.id() == ARM64_INS_LDURH && insn.ops(1).mem.disp == 1 && kUntaggedObjectClassIdTagPos == 16) {
		// https://github.com/dart-lang/sdk/commit/9182d5e5359988703a2b8a88c238f47a5295e18c
		// 0x5f3900: ldurh  w3, [x0, #1]
		const auto objReg = A64::Register{ insn.ops(1).mem.base };
		const auto cidReg = insn.ops(0).reg;
		const auto ins0_addr = insn.address();
		++insn;

		return loadOfClassId(ins0_addr, objReg, A64::Register{ cidReg });
	}
	return nullptr;
}

std::unique_ptr<LoadTaggedClassIdMayBeSmiInstr> FunctionAnalyzer::processLoadTaggedClassIdMayBeSmiInstr(AsmIterator& insn)
{
	//   cidReg = SmiTaggedClassId
	//   branchIfSmi(objReg, branchAddr)
	//   cidReg = LoadClassIdInstr(objReg)
	//   lsl  cidReg, cidReg, #1
	// branchAddr:
	auto& il_insns = fnInfo->il_insns;
	if (insn.id() != ARM64_INS_LSL || insn.ops(0).reg != insn.ops(1).reg || insn.ops(2).imm != dart::kSmiTagSize || il_insns.back()->Kind() != ILInstr::LoadClassId)
		return nullptr;
	const auto* loadClassId = static_cast<LoadClassIdInstr*>(il_insns.back().get());
	const auto objReg = loadClassId->objReg;
	const auto cidReg = loadClassId->cidReg;
	const auto* smiClassId = cidReg == A64::Register{ insn.ops(0).reg }
		? loadOfSmiClassId(std::span(il_insns).first(il_insns.size() - 1), objReg, cidReg, dart::Smi::RawValue(dart::kSmiCid), insn.address() + 4) : nullptr;
	if (smiClassId == nullptr)
		return nullptr;
	const auto startAddr = smiClassId->Start();
	++insn;
	il_insns.resize(il_insns.size() - 3);
	return std::make_unique<LoadTaggedClassIdMayBeSmiInstr>(insn.Wrap(startAddr), cidReg, objReg);
}

std::unique_ptr<LoadInt32Instr> FunctionAnalyzer::processLoadInt32FromBoxOrSmiInstrFromSrcReg(AsmIterator& insn, A64::Register expectedSrcReg)
{
	// From UnboxInstr::EmitLoadInt32FromBoxOrSmi(), includes branch if Smi
	//   output is raw integer, input is Dart object
	if (insn.id() == ARM64_INS_SBFX && insn.ops(2).imm == dart::kSmiTagSize && insn.ops(3).imm == 31) {
		const auto in_reg = insn.ops(1).reg;
		const auto srcReg = A64::Register{ in_reg };
		if (!expectedSrcReg.IsSet() || expectedSrcReg == srcReg) {
			const auto out_reg = insn.ops(0).reg;
			const auto dstReg = A64::Register{ out_reg };
			const auto ins0_addr = insn.address();
			++insn;
			// TODO: make srcReg type in current function register to be Smi

			if (insn.id() == ARM64_INS_TBZ && A64::Register{ insn.ops(0).reg } == srcReg && insn.ops(1).imm == dart::kSmiTag) {
				// if not smi, get raw integer from Mint object
				// these instructions might not be here because compiler know the value is always be Smi
				const auto cont_addr = insn.ops(2).imm;
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_LDUR);
				INSN_ASSERT(insn.ops(0).reg == out_reg);
				INSN_ASSERT(insn.ops(1).mem.base == in_reg && insn.ops(1).mem.disp == dart::Mint::value_offset() - dart::kHeapObjectTag);
				++insn;

				// srcReg item type MUST be Mint
				INSN_ASSERT(insn.address() == cont_addr);
			}
			else {
				// srcReg object is always Smi
			}

			return std::make_unique<LoadInt32Instr>(insn.Wrap(ins0_addr), dstReg, srcReg);
		}
	}
	return nullptr;
}

std::unique_ptr<LoadInt32Instr> FunctionAnalyzer::processLoadInt32FromBoxOrSmiInstr(AsmIterator& insn)
{
	return processLoadInt32FromBoxOrSmiInstrFromSrcReg(insn);
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processLoadFieldTableInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_field_table_values_offset) {
		// LoadStaticFieldInstr::EmitNativeCode()
		// 0x21cb80: ldr  x0, [x26, #0x68]  (Thread::field_table_values)
		//    ; might have an extra add if field_offset is larger than 0x8000 => add x17, x0, #8, lsl #12
		// 0x21cb84: ldr  x0, [x0, #0x1730]  ; Smi(field_offset) = 0x1730
		//   --
		// 0x4503c0: ldr  x1, [x26, #0x68](Thread::field_table_values)
		// 0x4503c4: str  x0, [x1, #0x1250]  ; Set static field
		const auto result_reg = insn.ops(0).reg;
		const auto dstReg = A64::Register{ result_reg };
		auto tmp_reg = insn.ops(0).reg;
		auto load_offset = 0;
		InsnMarker marker(insn);
		++insn;

		if (insn.id() == ARM64_INS_ADD && insn.ops(1).reg == tmp_reg && insn.ops(2).type == ARM64_OP_IMM && insn.ops(2).shift.type == ARM64_SFT_LSL) {
			// large static field offset
			tmp_reg = insn.ops(0).reg;
			load_offset = insn.ops(2).imm << insn.ops(2).shift.value;
			++insn;
		}

		if (insn.id() != ARM64_INS_STR && insn.id() != ARM64_INS_LDR) {
			FATAL("static field without STR or LDR");
		}

		INSN_ASSERT(insn.ops(1).mem.base == tmp_reg);
		load_offset |= insn.ops(1).mem.disp;
		const auto field_offset = load_offset >> 1;

		if (insn.id() == ARM64_INS_STR) {
			const auto reg = A64::Register{ insn.ops(0).reg };
			++insn;
			return std::make_unique<StoreStaticFieldInstr>(insn.Wrap(marker.Take()), reg, dstReg, field_offset);
		}
		else {
			INSN_ASSERT(insn.ops(0).reg == result_reg);
			++insn;
			return std::make_unique<LoadStaticFieldInstr>(insn.Wrap(marker.Take()), dstReg, field_offset);
		}
	}

	return nullptr;
}

std::unique_ptr<WriteBarrierInstr> FunctionAnalyzer::processWriteBarrierInstr(AsmIterator& insn)
{
	// In Assembler::StoreBarrier() and Assembler::StoreIntoArrayBarrier()
	// if (can_be_smi == kValueCanBeSmi) {
	//     BranchIfSmi(value, &done);
	// }
	// 
	// 0x2a766c: tbz  w0, #0, #0x2a7688  ; BranchIfSmi()
	// 0x2a7670: ldurb  w16, [x1, #-1]
	// 0x2a7674: ldurb  w17, [x0, #-1]
	// 0x2a7678: and  x16, x17, x16, lsr #2
	// 0x2a767c: tst  x16, x28, lsr #32
	// 0x2a7680: b.eq  #0x2a7688
	// 0x2a7684: bl  #0x44bdf0  # ArrayWriteBarrierStub
	//const auto objReg = A64::FromDartReg(dart::kWriteBarrierObjectReg);
	//const auto valReg = A64::FromDartReg(dart::kWriteBarrierValueReg);
	A64::Register objReg;
	A64::Register valReg;

	InsnMarker marker(insn);

	uint64_t contSmiAddr = 0;
	if (insn.id() == ARM64_INS_TBZ) {
		if (insn.ops(1).imm != dart::kSmiTag)
			return nullptr;
		valReg = A64::Register{ insn.ops(0).reg };
		contSmiAddr = (uint64_t)insn.ops(2).imm;
		++insn;
	}

	if (insn.id() != ARM64_INS_LDURB || A64::Register{ insn.ops(0).reg } != A64::TMP_REG || insn.ops(1).mem.disp != -1)
		return nullptr; // it is not WriteBarrier
	objReg = A64::Register{ insn.ops(1).mem.base };
	++insn;

	if (insn.id() != ARM64_INS_LDURB || A64::Register{ insn.ops(0).reg } != A64::TMP2_REG || insn.ops(1).mem.disp != -1)
		return nullptr;
	if (valReg != A64::Register::kNoRegister) {
		INSN_ASSERT(A64::Register{ insn.ops(1).mem.base } == valReg);
	}
	else {
		valReg = A64::Register{ insn.ops(1).mem.base };
	}
	++insn;

	INSN_ASSERT(insn.id() == ARM64_INS_AND);
	INSN_ASSERT(A64::Register{ insn.ops(0).reg } == A64::TMP_REG);
	INSN_ASSERT(A64::Register{ insn.ops(1).reg } == A64::TMP2_REG);
	INSN_ASSERT(A64::Register{ insn.ops(2).reg } == A64::TMP_REG);
	INSN_ASSERT(insn.ops(2).shift.type == ARM64_SFT_LSR && insn.ops(2).shift.value == 2);
	++insn;

	INSN_ASSERT(insn.id() == ARM64_INS_TST);
	INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
	INSN_ASSERT(insn.ops(1).reg == CSREG_DART_HEAP);
	INSN_ASSERT(insn.ops(1).shift.type == ARM64_SFT_LSR && insn.ops(1).shift.value == 32);
	++insn;

	INSN_ASSERT(insn.id() == ARM64_INS_B && insn.cc() == ARM64_CC_EQ);
	const auto contAddr = (uint64_t)insn.ops(0).imm;
	INSN_ASSERT(contSmiAddr == 0 || contSmiAddr == contAddr);
	++insn;

	bool spill_lr = false;
	if (insn.id() == ARM64_INS_STR) {
		// spill_lr => Push(LR)
		// 0x1d5f58: str  x30, [x15, #-8]!
		INSN_ASSERT(insn.writeback());
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_SP && insn.ops(1).mem.disp == -8);
		spill_lr = true;
		++insn;
	}

	// TODO: call instruction is not processed. AsmText cannot show the stub name.
	bool isArray;
	if (insn.id() == ARM64_INS_BL) {
		auto stub = app.GetFunction(insn.ops(0).imm);
		INSN_ASSERT(stub->IsStub());
		const auto stubKind = reinterpret_cast<DartStub*>(stub)->kind;
		INSN_ASSERT(stubKind == DartStub::WriteBarrierWrappersStub || stubKind == DartStub::ArrayWriteBarrierStub);
		isArray = stubKind == DartStub::ArrayWriteBarrierStub;
		setCallTarget(insn.address(), (uint64_t)insn.ops(0).imm);
		++insn;
	}
	else {
		// from generate_invoke_write_barrier_wrapper_ lambda function
		// - write_barrier_wrappers_thread_offset(reg) in thread.h calculates thread offset from a register
		// Call(Address target) always use LR register
		INSN_ASSERT(insn.id() == ARM64_INS_LDR);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR);
		if (insn.ops(1).mem.disp == AOT_Thread_array_write_barrier_entry_point_offset) {
			isArray = true;
		}
		else {
			const auto existed = std::find(std::begin(AOT_Thread_write_barrier_wrappers_thread_offset),
				std::end(AOT_Thread_write_barrier_wrappers_thread_offset), insn.ops(1).mem.disp) != std::end(AOT_Thread_write_barrier_wrappers_thread_offset);
			INSN_ASSERT(existed);
			isArray = false;
		}
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_BLR);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
		++insn;
	}

	if (spill_lr) {
		// 0x1d5f60: ldr  x30, [x15], #8
		INSN_ASSERT(insn.id() == ARM64_INS_LDR && insn.writeback());
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_SP);
		INSN_ASSERT(insn.ops(2).imm == 8);
		++insn;
	}

	INSN_ASSERT(insn.address() == contAddr);

	return std::make_unique<WriteBarrierInstr>(insn.Wrap(marker.Take()), objReg, valReg, isArray);
}

static ArrayOp getArrayOp(AsmIterator& insn, int32_t arr_data_offset)
{
	if (insn.writeback())
		return ArrayOp();
	// Array::data_offset() is 0x18 uncompressed but 0x10 compressed, because the
	// two header fields either side of it halve. This used to be the literal
	// 0x17, i.e. the uncompressed answer, so on a compressed build no access
	// ever matched and every List element fell through to Unknown.
	const bool isListData = arr_data_offset == dart::Array::data_offset() - dart::kHeapObjectTag;
	// A compressed build puts an Array's data and a String's at the same offset,
	// so that offset alone cannot say which is being read. The width can: a List
	// element is a tagged pointer, so a one or two byte read from there is a
	// character, never an element. Where the two offsets differ this is simply
	// the String answer.
	const bool isStringData = arr_data_offset == dart::OneByteString::data_offset() - dart::kHeapObjectTag
		|| arr_data_offset == dart::TwoByteString::data_offset() - dart::kHeapObjectTag;
	switch (insn.id()) {
	case ARM64_INS_LDUR: {
		// for 64 bit integer, LDUR is used too
		const auto regSize = GetCsRegSize(insn.ops(0).reg);
		//if (regSize == dart::kCompressedWordSize)
		return ArrayOp(regSize, true, isListData ? ArrayOp::List : ArrayOp::Unknown);
		//return ArrayOp(regSize, true, ArrayOp::TypedUnknown);
	}
	case ARM64_INS_LDURSW:
		return ArrayOp(4, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDRB:
		return ArrayOp(1, true, isStringData ? ArrayOp::String : ArrayOp::TypedUnsigned);
	case ARM64_INS_LDRSB:
		return ArrayOp(1, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDRH:
	case ARM64_INS_LDURH:
		return ArrayOp(2, true, isStringData ? ArrayOp::String : ArrayOp::TypedUnsigned);
	case ARM64_INS_LDURSH:
		return ArrayOp(2, true, ArrayOp::TypedSigned);
	case ARM64_INS_STUR: {
		const auto regSize = GetCsRegSize(insn.ops(0).reg);
		//if (regSize == dart::kCompressedWordSize)
		return ArrayOp(regSize, false, isListData ? ArrayOp::List : ArrayOp::Unknown);
		//return ArrayOp(regSize, false, ArrayOp::TypedUnknown);
	}
	case ARM64_INS_STRB:
		return ArrayOp(1, false, isStringData ? ArrayOp::String : ArrayOp::TypedUnknown);
	case ARM64_INS_STURH:
		// no signed/unsigned info
		return ArrayOp(2, false, isStringData ? ArrayOp::String : ArrayOp::TypedUnknown);
	}
	return ArrayOp();
}

// Every address in this function that some instruction in it branches to. An
// access is only known to follow an allocation if nothing between the two can be
// jumped to from anywhere else.
const std::unordered_set<uint64_t>& FunctionAnalyzer::branchTargets()
{
	if (!branchTargetsBuilt) {
		branchTargetsBuilt = true;
		for (cs_insn* p = asm_insns.FirstPtr(); p <= asm_insns.LastPtr(); ++p) {
			switch (p->id) {
			case ARM64_INS_B: case ARM64_INS_CBZ: case ARM64_INS_CBNZ:
			case ARM64_INS_TBZ: case ARM64_INS_TBNZ: {
				const auto& detail = p->detail->arm64;
				if (detail.op_count > 0) {
					const auto& last = detail.operands[detail.op_count - 1];
					if (last.type == ARM64_OP_IMM)
						branchTargetAddrs.insert((uint64_t)last.imm);
				}
				break;
			}
			}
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
			if (A64::Register{ it.ops(1).mem.base } != objReg)
				return dart::kIllegalCid;
			return tagged ? (intptr_t)(cmpImm >> dart::kSmiTagSize) : (intptr_t)cmpImm;
		}
		if (it.id() == ARM64_INS_LDURH && it.ops(1).mem.disp == 1 && kUntaggedObjectClassIdTagPos == 16) {
			if (A64::Register{ it.ops(1).mem.base } != objReg)
				return dart::kIllegalCid;
			return tagged ? (intptr_t)(cmpImm >> dart::kSmiTagSize) : (intptr_t)cmpImm;
		}

		// Written by something else: the trail ends without an answer.
		return dart::kIllegalCid;
	}

	return dart::kIllegalCid;
}

std::unique_ptr<StoreArrayElementInstr> FunctionAnalyzer::processStoreConstantInListInstr(AsmIterator& insn)
{
	// From StoreIndexedInstr::EmitNativeCode(), for a constant
	// 0x8b9d94: add  x2, x0, w1, sxtw #1
	// 0x8b9d98: add  x16, PP, #0x64, lsl #12
	// 0x8b9d9c: ldr  x16, [x16, #0x358]
	// 0x8b9da0: stur  w16, [x2, #0xf]
	if (insn.id() != ARM64_INS_ADD || insn.ops(2).type != ARM64_OP_REG)
		return nullptr;
	InsnMarker marker(insn);
	const auto addressReg = insn.ops(0).reg;
	const auto arrReg = A64::Register{ insn.ops(1).reg };
	const auto idx = VarStorage(A64::Register{ insn.ops(2).reg });
	ArrayOp arrayOp(dart::kCompressedWordSize, false, ArrayOp::List);
	arrayOp.hasSmiIndex = insn.ops(2).shift.value + 1 == arrayOp.SizeLog2();
	++insn;
	if (A64::Register{ insn.ops(0).reg } != A64::TMP_REG)
		return nullptr;
	auto constantLoad = processLoadValueInstr(insn);
	if (constantLoad == nullptr || insn.id() != ARM64_INS_STUR || A64::Register{ insn.ops(0).reg } != constantLoad->dstReg || GetCsRegSize(insn.ops(0).reg) != dart::kCompressedWordSize
		|| insn.ops(1).mem.base != addressReg || insn.ops(1).mem.disp != dart::Array::data_offset() - dart::kHeapObjectTag)
		return nullptr;
	if (Immediate(constantLoad->val.Value()))
		constantLoad->val.Get<VarInteger>()->intTypeId = dart::kSmiCid;
	++insn;
	return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), A64::TMP_REG, arrReg, idx, arrayOp, std::move(constantLoad), A64::Register{ addressReg });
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

static ArrayOp getDataPointerOp(AsmIterator& insn)
{
	const auto reg = insn.ops(0).reg;
	switch (insn.id()) {
	case ARM64_INS_LDRSH: return ArrayOp(2, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDRSW: return ArrayOp(4, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDR: {
		const auto size = GetCsRegSize(reg);
		return ArrayOp(size, true, A64::Register{ reg }.IsDecimal() ? ArrayOp::TypedUnknown : size == 4 ? ArrayOp::TypedUnsigned : ArrayOp::TypedSigned);
	}
	case ARM64_INS_STRH: return ArrayOp(2, false, ArrayOp::TypedUnknown);
	case ARM64_INS_STR: return ArrayOp(GetCsRegSize(reg), false, ArrayOp::TypedUnknown);
	}
	return getArrayOp(insn, 0);
}

// When the compiler doesn't know which class of typed data an object has, the code first loads the address of its elements.
// 0x106d174: ldur  x0, [x3, #7]
// 0x106d178: add  x16, x0, x2, lsl #1
// 0x106d17c: ldrsh  x5, [x16]
//  ===
// 0x1083e48: ldur  x0, [x2, #7]
// 0x1083e4c: strb  w5, [x0, x7]
std::unique_ptr<ILInstr> FunctionAnalyzer::processElementAtDataPointer(AsmIterator& insn)
{
	InsnMarker marker(insn);
	const auto elementAt = [&](A64::Register dataReg, VarStorage idx, ArrayOp arrayOp, A64::Register addressReg) -> std::unique_ptr<ILInstr> {
		if (!isDataPointer(insn, marker.Insn()->address, dataReg))
			return nullptr;
		arrayOp.isAtDataPointer = true;
		const auto valReg = A64::Register{ insn.ops(0).reg };
		++insn;
		if (arrayOp.isLoad)
			return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), valReg, dataReg, idx, arrayOp);
		return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, dataReg, idx, arrayOp, nullptr, addressReg);
	};
	if (insn.id() == ARM64_INS_ADD) {
		const auto addressReg = insn.ops(0).reg;
		const auto dataReg = A64::Register{ insn.ops(1).reg };
		const auto index = insn.ops(2);
		if (index.type != ARM64_OP_REG || (index.shift.type != ARM64_SFT_INVALID && index.shift.type != ARM64_SFT_LSL))
			return nullptr;
		++insn;
		auto arrayOp = getDataPointerOp(insn);
		const auto mem = insn.ops(1).mem;
		if (!arrayOp.IsArrayOp() || (arrayOp.isLoad && addressReg != CSREG_DART_TMP) || mem.base != addressReg || mem.index != ARM64_REG_INVALID || mem.disp != 0)
			return nullptr;
		arrayOp.hasSmiIndex = index.ext == ARM64_EXT_SXTW && index.shift.value + 1 == arrayOp.SizeLog2();
		return arrayOp.hasSmiIndex || index.shift.value == arrayOp.SizeLog2() ? elementAt(dataReg, VarStorage(A64::Register{ index.reg }), arrayOp, A64::Register{ addressReg }) : nullptr;
	}
	const auto arrayOp = getDataPointerOp(insn);
	const auto address = insn.ops(1);
	if (!arrayOp.IsArrayOp() || address.type != ARM64_OP_MEM || insn.writeback())
		return nullptr;
	const auto dataReg = A64::Register{ address.mem.base };
	if (address.mem.index != ARM64_REG_INVALID)
		return arrayOp.size == 1 && address.ext == ARM64_EXT_INVALID ? elementAt(dataReg, VarStorage(A64::Register{ address.mem.index }), arrayOp, {}) : nullptr;
	return address.mem.disp >= 0 && address.mem.disp % arrayOp.size == 0 ? elementAt(dataReg, VarStorage::NewSmallImm(address.mem.disp / arrayOp.size), arrayOp, {}) : nullptr;
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processLoadStore(AsmIterator& insn)
{
	if (auto element = processElementAtDataPointer(insn))
		return element;
	InsnMarker marker(insn);

	// handles load/store array element by calculating offset first (index as register)
	// Dart use only ADD instruction for calculating memory offset
	if (insn.id() == ARM64_INS_ADD) {
		// tmp register for storing memory offset is TMP or R25 as kWriteBarrierSlotReg (in case of StoreBerrier is needed)
		if (insn.ops(0).reg == CSREG_DART_WB_SLOT) {
			// StoreIndexedInstr::EmitNativeCode()
			//   class_id() == kArrayCid && ShouldEmitStoreBarrier()
			// - immediate as index
			// 0x2a7664: add  x25, x1, #0x13
			// 0x2a7668: str  w0, [x25]
			// 0x2a766c: tbz  w0, #0, #0x2a7688
			// 0x2a7670: ldurb  w16, [x1, #-1]
			// 0x2a7674: ldurb  w17, [x0, #-1]
			// 0x2a7678: and  x16, x17, x16, lsr #2
			// 0x2a767c: tst  x16, x28, lsr #32
			// 0x2a7680: b.eq  #0x2a7688
			// 0x2a7684: bl  #0x44bdf0  # ArrayWriteBarrierStub
			// - register as index
			// 0x16ce18: add  x25, x1, x3, lsl #2
			// 0x16ce1c: add  x25, x25, #0xf
			// 0x16ce20: str  w0, [x25]
			if (insn.ops(1).reg != CSREG_DART_WB_OBJECT)
				return nullptr; // not array load/store

			const auto objReg = A64::Register{ dart::kWriteBarrierObjectReg };
			const auto valReg = A64::Register{ dart::kWriteBarrierValueReg };
			const int64_t arrayDataOffset = dart::Array::data_offset() - dart::kHeapObjectTag;
			// TODO: objReg type MUST be Dart array
			auto idx = VarStorage::NewSmallImm(0);
			ArrayOp arrayOp(dart::kCompressedWordSize, false, ArrayOp::List);
			bool hasExplicitArrayDataOffset = false;
			if (insn.ops(2).type == ARM64_OP_IMM) {
				// const int64_t offset = index * index_scale + HeapDataOffset(is_external, cid);
				const auto arr_idx = (insn.ops(2).imm + dart::kHeapObjectTag - dart::Array::data_offset()) / dart::kCompressedWordSize;
				if (arr_idx < 0)
					return nullptr;
				idx = VarStorage::NewSmallImm(arr_idx);
				hasExplicitArrayDataOffset = true; // offset is folded into immediate in first ADD
				++insn;
			}
			else {
				// register as index
				const auto shift = insn.ops(2).shift;
				const auto ext = insn.ops(2).ext;
				const bool shiftCompatible =
					(shift.type == ARM64_SFT_LSL &&
						(shift.value == dart::kCompressedWordSizeLog2 || shift.value == dart::kCompressedWordSizeLog2 - 1)) ||
					(shift.type == ARM64_SFT_INVALID &&
						(ext == ARM64_EXT_INVALID || ext == ARM64_EXT_SXTW || ext == ARM64_EXT_UXTW));
				if (!shiftCompatible)
					return nullptr;
				idx = VarStorage(A64::Register{ insn.ops(2).reg });
				arrayOp.hasSmiIndex = shift.value + 1 == arrayOp.SizeLog2();
				++insn;

				// newer Dart ARM64 may fold data offset into STR mem.disp
				if (insn.id() == ARM64_INS_ADD && insn.ops(0).reg == CSREG_DART_WB_SLOT &&
					insn.ops(1).reg == CSREG_DART_WB_SLOT && insn.ops(2).type == ARM64_OP_IMM)
				{
					if (insn.ops(2).imm != arrayDataOffset)
						return nullptr;
					hasExplicitArrayDataOffset = true;
					++insn;
				}
			}

			if (insn.id() != ARM64_INS_STR)
				return nullptr;
			if (A64::Register{ insn.ops(0).reg } != valReg || GetCsRegSize(insn.ops(0).reg) != dart::kCompressedWordSize)
				return nullptr;
			if (insn.ops(1).mem.base != CSREG_DART_WB_SLOT)
				return nullptr;
			const auto storeDisp = insn.ops(1).mem.disp;
			// Positive invariant: emit array-element store only when data offset is explicitly consumed
			// or provably folded into STR displacement.
			if (hasExplicitArrayDataOffset) {
				if (storeDisp != 0)
					return nullptr;
			}
			else if (storeDisp == arrayDataOffset) {
				// data offset folded in STR addressing
			}
			else {
				return nullptr;
			}
			++insn;

			const auto il_wb = processWriteBarrierInstr(insn);
			INSN_ASSERT(il_wb);
			INSN_ASSERT(il_wb->isArray);
			INSN_ASSERT(il_wb->objReg == objReg && il_wb->valReg == valReg);

			return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, arrayOp);
		}

		// calculating memory offset (array index) should be from register only
		// tmp register size is always 8 (for 64 bits)
		if (insn.ops(2).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_FP && GetCsRegSize(insn.ops(0).reg) == 8) {
			const auto tmpReg = insn.ops(0).reg;
			// LoadIndexedInstr::EmitNativeCode() or StoreIndexedInstr::EmitNativeCode() non barrier path
			// 0x220460: add  x16, x3, x5, lsl #2
			// 0x220464: ldur  w1, [x16, #0xf]
			//  ===
			// 0x2c3958: add  x16, x2, x5
			// 0x2c395c: ldrb  w7, [x16, #0x17]  ; Uint8List
			//  ===
			// 0x40b868: add     x16, x1, w0, sxtw #1 ; w0 is Smi, so shift only 1 instead of 2
			// 0x40b86c: ldursw  x1, [x16, #0x17]  ; Int32List
			const auto arrReg = A64::Register{ insn.ops(1).reg };
			const auto idx = VarStorage(A64::Register{ insn.ops(2).reg });
			const auto shift = insn.ops(2).shift;
			const bool isSmiExtended = dart::kCompressedWordSize == dart::kWordSize || insn.ops(2).ext == ARM64_EXT_SXTW;
			if (shift.type != ARM64_SFT_INVALID && shift.type != ARM64_SFT_LSL)
				return nullptr;
			++insn;

			// array offset for index as register always be start of payload
			const auto arr_data_offset = insn.ops(1).mem.disp;
			if (insn.ops(1).mem.base != tmpReg || arr_data_offset < 8)
				return nullptr;
			auto arrayOp = getArrayOp(insn, arr_data_offset);
			if (!arrayOp.IsArrayOp())
				return nullptr;
			const auto idxShiftVal = arrayOp.SizeLog2();
			arrayOp.hasSmiIndex = isSmiExtended && shift.value + 1 == idxShiftVal;
			arrayOp.hasUnscaledIndex = !arrayOp.hasSmiIndex && shift.value != idxShiftVal;
			if (arrayOp.arrType == ArrayOp::List || arrayOp.arrType == ArrayOp::Unknown) {
				// A register index is the shape of an array access; a shift that matches no
				// known element size (a SIMD lane) still leaves it one, so take it without
				// the shift check.
			}
			else if (shift.value == idxShiftVal) {
				// nothing to do
				if (idxShiftVal == 0) {
					// TODO: Uint8List
				}
			}
			else if (shift.value + 1 == idxShiftVal) {
				//if (idxShiftVal)
				//	INSN_ASSERT(ext == ARM64_EXT_SXTW);
			}
			else {
				//FATAL("invalid shift for array operation");
				INSN_ASSERT(shift.value == idxShiftVal);
			}
			bool isTypedData = dart::UntaggedTypedData::payload_offset() - dart::kHeapObjectTag == arr_data_offset;
			// Reading a character out of a String is the same shape of access,
			// but its payload starts right after the header and length rather
			// than at the TypedData payload.
			const bool isStringData = arr_data_offset == dart::OneByteString::data_offset() - dart::kHeapObjectTag
				|| arr_data_offset == dart::TwoByteString::data_offset() - dart::kHeapObjectTag;
			INSN_ASSERT(isTypedData || isStringData || arr_data_offset == dart::Array::data_offset() - dart::kHeapObjectTag);
			const auto op0Reg = A64::Register{ insn.ops(0).reg };
			++insn;
			if (arrayOp.isLoad) {
				// load always uses TMP register
				INSN_ASSERT(tmpReg == CSREG_DART_TMP);
				return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), op0Reg, arrReg, idx, arrayOp);
			}
			else {
				// store operation
				return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), op0Reg, arrReg, idx, arrayOp);
			}
		}
	}

	int32_t offset = insn.ops(1).mem.disp;
	// The immediate of `stur` and `ldur` is at most 255, so the code loads a larger offset in a register:
	// mov  x17, #0x103
	// str  w16, [x0, x17]
	const bool isFar = (insn.id() == ARM64_INS_LDR || insn.id() == ARM64_INS_STR) && insn.ops(1).mem.index == CSREG_DART_TMP2 && GetCsRegSize(insn.ops(0).reg) == dart::kCompressedWordSize && !A64::Register{ insn.ops(0).reg }.IsDecimal();
	if (isFar) {
		const auto offsetLoad = fnInfo->LastIL()->GetRegisterLoad();
		const auto farOffset = offsetLoad.reg == A64::TMP2_REG ? Immediate(offsetLoad.value) : std::nullopt;
		if (!farOffset)
			return nullptr;
		offset = (int32_t)*farOffset;
	}

	if (insn.ops(1).mem.base != CSREG_DART_FP && offset != 0) {
		// load/store with fixed offset
		const auto arrayOp = isFar ? ArrayOp(dart::kCompressedWordSize, insn.id() == ARM64_INS_LDR, ArrayOp::Unknown) : getArrayOp(insn, offset);
		if (arrayOp.IsArrayOp()) {
			const auto valReg = A64::Register{ insn.ops(0).reg };
			const auto objReg = A64::Register{ insn.ops(1).mem.base };
			const auto accessAddr = insn.address();
			++insn;
			const bool isKnownSmi = arrayOp.size == dart::kCompressedWordSize && !valReg.IsDecimal() && !decompressesPointer(insn);

			// An allocation stub says what the register holds, where an offset
			// cannot: only element zero of an Array sits at a distinguishable
			// offset, and GrowableObjectArray::data sits at that very offset
			// without being an element at all.
			const auto freshCid = classIdOfNewList(insn, accessAddr, objReg);
			if (freshCid == dart::kArrayCid && arrayOp.arrType == ArrayOp::Unknown) {
				const int32_t arrayPayload = (int32_t)(dart::Array::data_offset() - dart::kHeapObjectTag);
				if (offset >= arrayPayload && (offset - arrayPayload) % arrayOp.size == 0) {
					// The stub wrote this Array's type arguments and length itself,
					// so everything the caller stores at a fixed offset is an
					// element — element zero included, which the offset comparison
					// already reached on its own.
					auto op = arrayOp;
					op.arrType = ArrayOp::List;
					const auto idx = VarStorage::NewSmallImm((offset - arrayPayload) / op.size);
					if (op.isLoad)
						return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
					processWriteBarrierInstr(insn);
					return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
				}
			}

			const int32_t typedPayload = (int32_t)(dart::UntaggedTypedData::payload_offset() - dart::kHeapObjectTag);
			if (dart::IsTypedDataClassId(freshCid) && offset >= typedPayload) {
				if (dart::TypedDataBase::ElementSizeInBytes(freshCid) != arrayOp.size)
					return nullptr;
				auto op = arrayOp;
				if (op.arrType == ArrayOp::Unknown || op.arrType == ArrayOp::List)
					op.arrType = ArrayOp::TypedUnknown;
				const auto idx = VarStorage::NewSmallImm((offset - typedPayload) / op.size);
				if (op.isLoad)
					return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
				return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
			}

			if (freshCid == dart::kGrowableObjectArrayCid) {
				// A GrowableObjectArray has no elements of its own: its payload is
				// the separate array its data field points at, so its own fixed
				// offsets are fields however much one of them looks like a payload.
				if (arrayOp.isLoad)
					return std::make_unique<LoadFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size, isKnownSmi);
				processWriteBarrierInstr(insn);
				return std::make_unique<StoreFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size);
			}

			if (arrayOp.arrType == ArrayOp::Unknown) {
				// might be array or object. set it as object first.
				if (arrayOp.isLoad) {
					return std::make_unique<LoadFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size, isKnownSmi);
				}
				else {
					const auto il_wb = processWriteBarrierInstr(insn);
					if (il_wb) {
						// with WriteBearrier, we can determine if the object is array or not
						// but it is still difficult if it is list or typed data
						INSN_ASSERT(il_wb->objReg == objReg && il_wb->valReg == valReg);
						if (il_wb->isArray)
							return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, VarStorage::NewSmallImm(offset), arrayOp);
						else
							return std::make_unique<StoreFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size);
					}
					else {
						return std::make_unique<StoreFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size);
					}
				}
			}
			else {
				// array
				// The index is relative to where the payload starts, and that
				// differs by array kind: an Array (List) has a type_arguments
				// field ahead of its data, TypedData does not, and a String's
				// characters start before either. Computing an index off the
				// wrong base yields a negative one, which no element access has.
				const int32_t arrayPayload = (int32_t)(dart::Array::data_offset() - dart::kHeapObjectTag);
				// OneByteString and TwoByteString share it; the element size
				// says which of the two this is.
				const int32_t stringPayload = (int32_t)(dart::OneByteString::data_offset() - dart::kHeapObjectTag);

				auto op = arrayOp;
				int32_t payload_offset;
				// What the code itself proved about this object outranks anything
				// the displacement suggests, and is the only thing that can tell a
				// String read from a TypedData one where their payloads overlap.
				const auto guardedCid = guardedClassId(insn, accessAddr, objReg);
				if (guardedCid == dart::kOneByteStringCid || guardedCid == dart::kTwoByteStringCid) {
					payload_offset = stringPayload;
					op.arrType = ArrayOp::String;
				}
				else if (guardedCid == dart::kArrayCid || guardedCid == dart::kImmutableArrayCid) {
					payload_offset = arrayPayload;
					op.arrType = ArrayOp::List;
				}
				else if (guardedCid != dart::kIllegalCid && dart::IsTypedDataClassId(guardedCid)) {
					payload_offset = typedPayload;
				}
				else if (op.arrType == ArrayOp::List) {
					// The displacement coincides with an Array's payload, but a compressed build
					// puts a plain field at that same offset, and nothing here -- no allocation,
					// no class-id guard -- proves this object is an Array. A fresh Array allocation
					// is the one thing that does; without it, report the field that is actually
					// there, except that the array write barrier on a store still names an element.
					if (freshCid != dart::kArrayCid) {
						if (op.isLoad)
							return std::make_unique<LoadFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size, isKnownSmi);
						const auto il_wb = processWriteBarrierInstr(insn);
						if (il_wb && il_wb->isArray)
							return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, VarStorage::NewSmallImm((offset - arrayPayload) / op.size), op);
						return std::make_unique<StoreFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size);
					}
					payload_offset = arrayPayload;
				}
				else if (offset >= typedPayload) {
					payload_offset = typedPayload;
					// This can also be a later character of a string.
					if (op.size <= 2)
						op.arrType = ArrayOp::Unknown;
				}
				else if (offset >= stringPayload && op.size <= 2) {
					// Below the TypedData payload, so this cannot be indexing one:
					// its element zero lives at typedPayload and an index never
					// runs backwards. A character read is the access of this shape
					// that reads from there.
					payload_offset = stringPayload;
					op.arrType = ArrayOp::String;
				}
				else if (offset < 0) {
					// Not a Dart object access at all — no field or element of one
					// lives before its header. FFI trampolines read their arguments
					// this way. Leave the instruction as it is rather than describe
					// it wrongly.
					return nullptr;
				}
				else {
					// Below every payload base, so nothing here says which array
					// this indexes, if any. Report the read that is actually there
					// rather than invent an element for it.
					if (op.isLoad)
						return std::make_unique<LoadFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size, isKnownSmi);
					return std::make_unique<StoreFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size);
				}

				const auto idx = VarStorage::NewSmallImm((offset - payload_offset) / op.size);
				if (op.isLoad) {
					return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
				}
				else {
					const auto il_wb = processWriteBarrierInstr(insn);
					if (il_wb) {
						return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
					}
					else {
						return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, op);
					}
				}
			}
		}
	}

	return nullptr;
}

#endif // NO_CODE_ANALYSIS
