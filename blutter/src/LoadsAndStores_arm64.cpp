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
#ifndef NO_SHARED_FIELD_TABLE
	if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_shared_field_table_values_offset) {
		// ldr  x0, [x26, #0x80]  (Thread::shared_field_table_values)
		// add  x17, x0, #0x60    ; none for the first field, two for a large offset
		// ldar x0, [x17]
		auto address_reg = insn.ops(0).reg;
		uint32_t load_offset = 0;
		InsnMarker marker(insn);
		++insn;

		while (insn.id() == ARM64_INS_ADD && insn.ops(0).reg == CSREG_DART_TMP2 && insn.ops(1).reg == address_reg && insn.ops(2).type == ARM64_OP_IMM) {
			load_offset += insn.ops(2).imm << (insn.ops(2).shift.type == ARM64_SFT_LSL ? insn.ops(2).shift.value : 0);
			address_reg = insn.ops(0).reg;
			++insn;
		}

		if (insn.id() != ARM64_INS_LDAR || insn.ops(1).mem.base != address_reg)
			return nullptr;
		const auto dstReg = A64::Register{ insn.ops(0).reg };
		++insn;
		return std::make_unique<LoadStaticFieldInstr>(insn.Wrap(marker.Take()), dstReg, (load_offset >> 1) | kSharedFieldTable);
	}
#endif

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

#endif // NO_CODE_ANALYSIS
