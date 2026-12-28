#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"
#include "DartThreadInfo.h"

#ifndef NO_CODE_ANALYSIS

static bool isDoubleRegister(arm64_reg reg) {
	return reg >= ARM64_REG_D0 && reg <= ARM64_REG_D31;
}

// Handle leave-frame restore patterns for newer Dart ARM64 codegen.
// Accepted patterns:
// - ldp fp, lr, [sp], #16
// - mov tmp, fp/x29 ; ldr fp, [tmp], #8
static bool tryConsumeLeaveFrameRestore(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_LDP) {
		if (insn.op_count() < 3 || insn.op_count() > 4)
			return false;
		if (insn.ops(0).reg != CSREG_DART_FP || insn.ops(1).reg != ARM64_REG_LR)
			return false;
		if (insn.ops(2).mem.base != CSREG_DART_SP)
			return false;
		if (insn.op_count() == 4 && (insn.ops(3).type != ARM64_OP_IMM || insn.ops(3).imm != 0x10))
			return false;
		++insn;
		return true;
	}

	// New compatibility path: tmp must be proven from fp immediately before ldr.
	if (insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG &&
		(insn.ops(1).reg == CSREG_DART_FP || insn.ops(1).reg == ARM64_REG_X29))
	{
		const auto tmpReg = insn.ops(0).reg;
		if (tmpReg == CSREG_DART_FP)
			return false;
		++insn;
		if (!(insn.id() == ARM64_INS_LDR && insn.writeback()))
			return false;
		if (insn.ops(0).reg != CSREG_DART_FP)
			return false;
		if (insn.op_count() < 3 || insn.ops(1).mem.base != tmpReg)
			return false;
		if (insn.ops(2).type != ARM64_OP_IMM || insn.ops(2).imm != 8)
			return false;
		++insn;
		return true;
	}

	return false;
}

typedef std::unique_ptr<ILInstr>(FunctionAnalyzer::* AsmMatcherFn)(AsmIterator& insn);

static const AsmMatcherFn matcherFns[] = {
	(AsmMatcherFn) &FunctionAnalyzer::processEnterFrameInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLeaveFrameInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processAllocateStackInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processCheckStackOverflowInstr,
	&FunctionAnalyzer::processCallLeafRuntime,
	(AsmMatcherFn) &FunctionAnalyzer::processThrowRuntimeErrorInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processCallThroughLrInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processTestTypeInstr,
	&FunctionAnalyzer::processFrameSlotInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processObjectPoolInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLoadValueNoObjectPoolInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processDecompressPointerInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processClosureCallInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processDynamicCallInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processIdenticalInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processSaveRegisterInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLoadSavedRegisterInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processInitAsyncInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processReturnInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processCallInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processGdtCallInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processBranchIfSmiInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLoadClassIdInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processBoxInt64Instr,
	(AsmMatcherFn) &FunctionAnalyzer::processSmiToDoubleInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLoadInt32FromBoxOrSmiInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLoadTaggedClassIdMayBeSmiInstr,
	&FunctionAnalyzer::processLoadFieldTableInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processTryAllocateObject,
	(AsmMatcherFn) &FunctionAnalyzer::processWriteBarrierInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processMoveArgumentInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processLoadStackSlotInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processPowInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processMoveValueInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processFfiCallInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processDoubleToIntInstr,
	&FunctionAnalyzer::processDoubleInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processStoreConstantInListInstr,
	&FunctionAnalyzer::processLoadStore,
	(AsmMatcherFn) &FunctionAnalyzer::processNullableIntComparison,
	(AsmMatcherFn) &FunctionAnalyzer::processCompareInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processConditionalBranchInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processBinaryOpInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processUnaryOpInstr,
	(AsmMatcherFn) &FunctionAnalyzer::processSelectInstr,
};

void FunctionAnalyzer::printInsnException(InsnException& e)
{
	std::cerr << "Analysis error at line " << e.location.line()
		<< " `" << e.location.function_name() << "`: " << e.cond << '\n';
	const uint64_t fn_addr = fnInfo->dartFn.Address();

	auto ins = e.insn;
	for (int i = 0; ins->address > fn_addr && i < 4; i++) {
		--ins;
	}
	while (ins != e.insn) {
		std::cerr << std::format("    {:#x}: {} {}\n", ins->address, &ins->mnemonic[0], &ins->op_str[0]);
		++ins;
	}
	std::cerr << std::format("  * {:#x}: {} {}\n", ins->address, &ins->mnemonic[0], &ins->op_str[0]);
	if (ins->address + ins->size < fnInfo->dartFn.AddressEnd()) {
		++ins;
		std::cerr << std::format("    {:#x}: {} {}\n", ins->address, &ins->mnemonic[0], &ins->op_str[0]);
	}
}

std::unique_ptr<EnterFrameInstr> FunctionAnalyzer::processEnterFrameInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_STP && insn.ops(0).reg == CSREG_DART_FP && insn.ops(1).reg == ARM64_REG_LR && insn.ops(2).mem.base == CSREG_DART_SP) {
		INSN_ASSERT(insn.writeback());
		const auto ins0_addr = insn.address();
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_FP);
		INSN_ASSERT(insn.ops(1).reg == CSREG_DART_SP);
		++insn;

		fnInfo->useFramePointer = true;
		return std::make_unique<EnterFrameInstr>(insn.Wrap(ins0_addr));
	}
	return nullptr;
}

std::unique_ptr<LeaveFrameInstr> FunctionAnalyzer::processLeaveFrameInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_MOV && insn.ops(0).reg == CSREG_DART_SP && insn.ops(1).reg == CSREG_DART_FP) {
		INSN_ASSERT(fnInfo->useFramePointer);
		const auto ins0_addr = insn.address();
		++insn;
		if (!tryConsumeLeaveFrameRestore(insn))
			return nullptr;

		return std::make_unique<LeaveFrameInstr>(insn.Wrap(ins0_addr));
	}
	return nullptr;
}

std::unique_ptr<AllocateStackInstr> FunctionAnalyzer::processAllocateStackInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_SUB && insn.ops(0).reg == CSREG_DART_SP && insn.ops(1).reg == CSREG_DART_SP && insn.ops(2).type == ARM64_OP_IMM) {
		const auto stackSize = (uint32_t)insn.ops(2).imm;
		fnInfo->stackSize = stackSize;
		const auto ins0_addr = insn.address();
		++insn;
		return std::make_unique<AllocateStackInstr>(insn.Wrap(ins0_addr), stackSize);
	}
	return nullptr;
}

std::unique_ptr<CheckStackOverflowInstr> FunctionAnalyzer::processCheckStackOverflowInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_stack_limit_offset) {
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
		const auto ins0_addr = insn.address();
		++insn;

		// cmp SP, TMP
INSN_ASSERT(insn.id() == ARM64_INS_CMP);
INSN_ASSERT(insn.ops(0).reg == CSREG_DART_SP);
INSN_ASSERT(insn.ops(1).reg == CSREG_DART_TMP);
++insn;

INSN_ASSERT(insn.id() == ARM64_INS_B);
INSN_ASSERT(insn.ops(0).type == ARM64_OP_IMM);
uint64_t target = (uint64_t)insn.ops(0).imm;
const auto cc = insn.cc();
++insn;

if (cc == ARM64_CC_HI) {
	INSN_ASSERT(insn.IsBranch());
	INSN_ASSERT(insn.NextAddress() == target);
	target = (uint64_t)insn.ops(0).imm;
	++insn;
}
else {
	// b.ls #overflow_target
	INSN_ASSERT(cc == ARM64_CC_LS);
	//FATAL("unexpect branch condition for CheckStackOverflow");
}

if (target != 0) {
	// the dart compiler always put slow path at the end of function after "ret"
	INSN_ASSERT(target < dartFn->AddressEnd() && target >= insn.address());
	if (fnInfo->firstCheckStackOverflowAddr == 0)
		fnInfo->firstCheckStackOverflowAddr = ins0_addr;
	return std::make_unique<CheckStackOverflowInstr>(insn.Wrap(ins0_addr));
}
	}

	return nullptr;
}

bool isThreadLoad(const AsmIterator& insn, std::string_view threadField)
{
	return insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_THR && GetThreadOffsetName(insn.ops(1).mem.disp) == threadField;
}

std::unique_ptr<MoveRegInstr> FunctionAnalyzer::processMoveRegInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG) {
		const auto ins0_addr = insn.address();
		const A64::Register dstReg = insn.ops(0).reg;
		const A64::Register srcReg = insn.ops(1).reg;
		++insn;
		return std::make_unique<MoveRegInstr>(insn.Wrap(ins0_addr), dstReg, srcReg);
	}
	return nullptr;
}

// A move of a whole register to another, neither of which is SP or fp.
std::unique_ptr<MoveRegInstr> FunctionAnalyzer::processMoveValueInstr(AsmIterator& insn)
{
	if ((insn.id() != ARM64_INS_MOV && insn.id() != ARM64_INS_FMOV) || insn.ops(1).type != ARM64_OP_REG)
		return nullptr;
	const auto dst = insn.ops(0).reg, src = insn.ops(1).reg;
	const auto isGeneralRegister = [](arm64_reg reg) {
		return reg >= ARM64_REG_X0 && reg <= ARM64_REG_X28 && reg != CSREG_DART_SP || reg == ARM64_REG_LR;
	};
	const bool movesVector = insn.ops(0).vas == ARM64_VAS_16B;
	if (!movesVector && !(isDoubleRegister(dst) && isDoubleRegister(src)) && !(isGeneralRegister(dst) && isGeneralRegister(src)))
		return nullptr;
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<MoveRegInstr>(insn.Wrap(ins0_addr), A64::Register{ dst }, A64::Register{ src });
}

std::unique_ptr<CallMathFunctionInstr> FunctionAnalyzer::processPowInstr(AsmIterator& insn)
{
	// From InvokeDoublePow()
	if (insn.id() != ARM64_INS_FMOV || insn.ops(0).reg != ARM64_REG_D30 || insn.ops(1).reg != ARM64_REG_D0)
		return nullptr;
	InsnMarker marker(insn);
	++insn;
	if (insn.id() != ARM64_INS_FMOV || insn.ops(0).reg != ARM64_REG_D0 || insn.ops(1).type != ARM64_OP_FP || insn.ops(1).fp != 1.0)
		return nullptr;
	++insn;
	if (insn.id() != ARM64_INS_FCMP || insn.ops(0).reg != ARM64_REG_D1 || insn.ops(1).type != ARM64_OP_FP)
		return nullptr;
	++insn;
	INSN_ASSERT(insn.IsBranch(ARM64_CC_VS));
	++insn;
	INSN_ASSERT(insn.IsBranch(ARM64_CC_EQ));
	const auto end = (uint64_t)insn.ops(0).imm;
	for (bool callsPow = false; insn.address() < end || !callsPow; ++insn) {
		INSN_ASSERT(insn.address() < end);
		callsPow |= isThreadLoad(insn, "LibcPow");
	}
	return std::make_unique<CallMathFunctionInstr>(insn.Wrap(marker.Take()), MathFunction{ .name = "pow", .needsDoubleArguments = true },
		A64::Register::V0, std::vector<A64::Register>{ A64::Register::V0, A64::Register::V1 }, true);
}

std::unique_ptr<DoubleToIntInstr> FunctionAnalyzer::processDoubleToIntInstr(AsmIterator& insn)
{
	// From DoubleToIntegerInstr::EmitNativeCode()
	// fcmp d0, d0
	// b.vs slow_path
	// fcvtzs x1, d0
	// asr x16, x1, #0x1e
	// cmp x16, x1, asr #63
	// b.ne slow_path
	// lsl x1, x1, #1
	static const std::unordered_map<unsigned int, std::string> methods{ { ARM64_INS_FCVTZS, "toInt" }, { ARM64_INS_FCVTMS, "floor" }, { ARM64_INS_FCVTPS, "ceil" } };
	if (insn.id() != ARM64_INS_FCMP || !isDoubleRegister(insn.ops(0).reg) || insn.ops(1).type != ARM64_OP_REG || insn.ops(0).reg != insn.ops(1).reg)
		return nullptr;
	InsnMarker marker(insn);
	const auto srcReg = insn.ops(0).reg;
	++insn;
	if (!insn.IsBranch(ARM64_CC_VS))
		return nullptr;
	const auto slowPath = insn.ops(0).imm;
	++insn;
	const auto method = methods.find(insn.id());
	if (method == methods.end() || insn.ops(1).reg != srcReg)
		return nullptr;
	const auto dstReg = insn.ops(0).reg;
	++insn;
	INSN_ASSERT(insn.id() == ARM64_INS_ASR && insn.ops(0).reg == CSREG_DART_TMP && insn.ops(1).reg == dstReg && insn.ops(2).imm == 30);
	++insn;
	INSN_ASSERT(insn.id() == ARM64_INS_CMP && insn.ops(0).reg == CSREG_DART_TMP && insn.ops(1).reg == dstReg && insn.ops(1).shift.type == ARM64_SFT_ASR && insn.ops(1).shift.value == 63);
	++insn;
	INSN_ASSERT(insn.IsBranch(ARM64_CC_NE) && insn.ops(0).imm == slowPath);
	++insn;
	INSN_ASSERT(insn.id() == ARM64_INS_LSL && insn.ops(0).reg == dstReg && insn.ops(1).reg == dstReg && insn.ops(2).imm == dart::kSmiTagSize);
	++insn;
	return std::make_unique<DoubleToIntInstr>(insn.Wrap(marker.Take()), method->second, A64::Register{ dstReg }, A64::Register{ srcReg });
}

std::unique_ptr<Int64ToDoubleInstr> FunctionAnalyzer::processSmiToDoubleInstr(AsmIterator& insn)
{
	// From SmiToDoubleInstr::EmitNativeCode()
	// sbfx x16, x0, #1, #0x1f
	// scvtf d0, w16
	if (insn.id() != ARM64_INS_SBFX || insn.ops(0).reg != CSREG_DART_TMP || insn.ops(2).imm != dart::kSmiTagSize)
		return nullptr;
	InsnMarker marker(insn);
	const A64::Register srcReg{ insn.ops(1).reg };
	++insn;
	if (insn.id() != ARM64_INS_SCVTF || A64::Register{ insn.ops(1).reg } != A64::TMP_REG)
		return nullptr;
	const A64::Register dstReg{ insn.ops(0).reg };
	++insn;
	return std::make_unique<Int64ToDoubleInstr>(insn.Wrap(marker.Take()), dstReg, srcReg);
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processDoubleInstr(AsmIterator& insn)
{
	const auto ins0_addr = insn.address();
	if (insn.id() == ARM64_INS_FSQRT && isDoubleRegister(insn.ops(0).reg)) {
		const A64::Register dstReg{ insn.ops(0).reg }, srcReg{ insn.ops(1).reg };
		++insn;
		return std::make_unique<CallMathFunctionInstr>(insn.Wrap(ins0_addr), MathFunction{ "sqrt" }, dstReg, std::vector{ srcReg }, false);
	}
	if ((insn.id() == ARM64_INS_FMAX || insn.id() == ARM64_INS_FMIN) && insn.ops(0).vas == ARM64_VAS_2D) {
		const MathFunction function{ .name = insn.id() == ARM64_INS_FMAX ? "max" : "min", .needsDoubleArguments = true };
		const A64::Register dstReg{ insn.ops(0).reg };
		std::vector<A64::Register> arguments{ insn.ops(1).reg, insn.ops(2).reg };
		++insn;
		return std::make_unique<CallMathFunctionInstr>(insn.Wrap(ins0_addr), function, dstReg, std::move(arguments), false);
	}
	if (insn.id() == ARM64_INS_FCVT && isDoubleRegister(insn.ops(0).reg) != isDoubleRegister(insn.ops(1).reg)) {
		const auto dstReg = insn.ops(0).reg, srcReg = insn.ops(1).reg;
		++insn;
		return std::make_unique<ConvertFloat32Instr>(insn.Wrap(ins0_addr), A64::Register{ dstReg }, A64::Register{ srcReg }, isDoubleRegister(srcReg));
	}
	static const std::unordered_map<unsigned int, char> binaryOperators{
		{ ARM64_INS_FADD, '+' }, { ARM64_INS_FSUB, '-' }, { ARM64_INS_FMUL, '*' }, { ARM64_INS_FDIV, '/' } };
	const auto binaryOperator = binaryOperators.find(insn.id());
	if (binaryOperator == binaryOperators.end() && insn.id() != ARM64_INS_FNEG && insn.id() != ARM64_INS_SCVTF && insn.id() != ARM64_INS_FCMP)
		return nullptr;
	if (!isDoubleRegister(insn.ops(0).reg) || insn.id() == ARM64_INS_SCVTF && GetCsRegSize(insn.ops(1).reg) != dart::kWordSize)
		return nullptr;
	if (insn.id() == ARM64_INS_FCMP && insn.ops(1).type != ARM64_OP_REG)
		return nullptr;
	const auto dstReg = A64::Register{ insn.ops(0).reg };
	const auto srcReg = A64::Register{ insn.ops(1).reg };
	const auto id = insn.id();
	const auto rhs = insn.ops(2).reg;
	++insn;
	if (binaryOperator != binaryOperators.end())
		return std::make_unique<BinaryDoubleOpInstr>(insn.Wrap(ins0_addr), binaryOperator->second, dstReg, srcReg, A64::Register{ rhs });
	if (id == ARM64_INS_FCMP)
		return std::make_unique<CompareDoubleInstr>(insn.Wrap(ins0_addr), dstReg, srcReg);
	if (id == ARM64_INS_FNEG)
		return std::make_unique<NegateDoubleInstr>(insn.Wrap(ins0_addr), dstReg, srcReg);
	return std::make_unique<Int64ToDoubleInstr>(insn.Wrap(ins0_addr), dstReg, srcReg);
}

std::unique_ptr<ReturnInstr> FunctionAnalyzer::processReturnInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_RET) {
		const auto ins0_addr = insn.address();
		++insn;
		return std::make_unique<ReturnInstr>(insn.Wrap(ins0_addr), "ret");
	}
	// An async function returns by jumping to a stub, with the value in r0.
	if (isJumpOutOfFunction(insn))
		if (auto* fn = app.GetFunction(insn.ops(0).imm); fn != nullptr && fn->IsStub()
			&& (fn->AsStub()->kind == DartStub::ReturnAsyncStub || fn->AsStub()->kind == DartStub::ReturnAsyncNotFutureStub)) {
			const auto ins0_addr = insn.address();
			setCallTarget(ins0_addr, (uint64_t)insn.ops(0).imm);
			++insn;
			return std::make_unique<ReturnInstr>(insn.Wrap(ins0_addr), std::format("r0 = {}()", fn->Name()));
		}
	return nullptr;
}

static const DartAbstractType* typeIn(const VarValue& value)
{
	switch (value.RawTypeId()) {
	case dart::kTypeCid: return &static_cast<const VarType&>(value).type;
	case dart::kRecordTypeCid: return &static_cast<const VarRecordType&>(value).recordType;
	case dart::kFunctionTypeCid: return &static_cast<const VarFunctionType&>(value).fnType;
	case dart::kTypeParameterCid: return &static_cast<const VarTypeParameter&>(value).typeParam;
	default: return nullptr;
	}
}

std::unique_ptr<TestTypeInstr> FunctionAnalyzer::processTestTypeInstr(AsmIterator& insn)
{
	// FlowGraphCompiler::GenerateTTSCall()
	// 0x295a44: ldr  x8, [x27, #0x718]  (PP+0x718 - Type: int)
	// 0x295a48: add  x3, x27, #9, lsl #12  (PP+0x9db0 - Null)
	// 0x295a4c: ldr  x3, [x3, #0xdb0]
	// 0x295a50: bl  #0x3022fc  # IsType_int_Stub
	//   or, when the type's own stub is only known at run time
	// 0xbd76c8: add  x8, x27, #0x22, lsl #12  (PP+0x221b8 - TypeParameter: X0)
	// 0xbd76cc: ldr  x8, [x8, #0x1b8]
	// 0xbd76d0: ldur  x9, [x4, #7]
	// 0xbd76d4: add  x3, x27, #0x86, lsl #12  (PP+0x86270 - Null)
	// 0xbd76d8: ldr  x3, [x3, #0x270]
	// 0xbd76dc: blr  x9
	InsnMarker marker(insn);
	const auto typeLoad = getObjectPoolInstruction(insn);
	if (typeLoad.dstReg != A64::Register{ dart::TypeTestABI::kDstTypeReg } || typeLoad.isWrite)
		return nullptr;
	const auto* type = typeIn(*typeLoad.item.Value());
	if (type == nullptr)
		return nullptr;

	auto stubReg = ARM64_REG_INVALID;
	if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == AOT_AbstractType_type_test_stub_entry_point_offset - dart::kHeapObjectTag) {
		stubReg = insn.ops(0).reg;
		++insn;
	}

	const auto cacheLoad = getObjectPoolInstruction(insn);
	if (cacheLoad.dstReg != A64::Register{ dart::TypeTestABI::kSubtypeTestCacheReg } || cacheLoad.item.ValueTypeId() != dart::kNullCid)
		return nullptr;

	if (stubReg != ARM64_REG_INVALID) {
		INSN_ASSERT(insn.id() == ARM64_INS_BLR && insn.ops(0).reg == stubReg);
		++insn;
	}
	else if (!processCallThroughLrInstr(insn) && !processCallInstr(insn)) {
		return nullptr;
	}
	const auto& name = cacheLoad.item.Get<VarNull>()->typeCheckedValueName;
	return std::make_unique<TestTypeInstr>(insn.Wrap(marker.Take()), *type, name && *name != " in type cast" ? *name : "");
}

// From FlowGraphCompiler::GenerateInstanceOf()
// ...  (checks that jump to is_instance or is_not_instance when they know the answer)
// 0xcd5c04: add  x8, PP, #0x1d, lsl #12  (PP+0x1d1c0 - Type: Iterable)
// 0xcd5c08: ldr  x8, [x8, #0x1c0]
// 0xcd5c0c: add  x3, PP, #0x1d, lsl #12  (PP+0x1d1c8 - SubtypeTestCache)
// 0xcd5c10: ldr  x3, [x3, #0x1c8]
// 0xcd5c14: ldr  lr, [PP, #0x460]  (PP+0x460 - Stub: InstanceOf)
// 0xcd5c18: ldur  lr, [lr, #7]
// 0xcd5c1c: blr  lr
// 0xcd5c20: b  #0xcd5c30
// 0xcd5c24: add  x0, NULL, #0x30  (is_not_instance: false)
// 0xcd5c28: b  #0xcd5c30
// 0xcd5c2c: add  x0, NULL, #0x20  (is_instance: true)
void FunctionAnalyzer::joinInstanceOfTestsWithCache()
{
	auto& il_insns = fnInfo->il_insns;
	for (size_t callIndex = 0; callIndex < il_insns.size(); ++callIndex) {
		if (!IsCallTo(il_insns[callIndex].get(), "InstanceOfStub"))
			continue;
		const auto& type = *typeIn(*il_insns[callIndex - 2]->GetRegisterLoad().value);
		const auto* whereNotInstance = il_insns[callIndex + 2].get();
		const auto* whereInstance = il_insns[callIndex + 4].get();
		const uint64_t end = whereInstance->End();
		const auto firstLoadOrBranch = std::ranges::find_if(il_insns, [&](const auto& il) {
			const auto* loaded = il->GetRegisterLoad().value;
			const auto target = il->Kind() == ILInstr::BranchIfSmi ? (uint64_t)static_cast<BranchIfSmiInstr*>(il.get())->branchAddr
				: il->Kind() == ILInstr::ConditionalBranch ? static_cast<ConditionalBranchInstr*>(il.get())->trueTarget : 0;
			return target == whereNotInstance->Start() || target == whereInstance->Start() || (loaded != nullptr && loaded->RawTypeId() == dart::kSubtypeTestCacheCid);
		});
		const bool readsFlags = (*firstLoadOrBranch)->Kind() == ILInstr::ConditionalBranch && static_cast<ConditionalBranchInstr*>(firstLoadOrBranch->get())->form == ConditionalBranchInstr::Form::Flags;
		const auto first = readsFlags ? std::prev(firstLoadOrBranch) : firstLoadOrBranch;
		AddrRange range((*first)->Start(), end);
		callIndex = first - il_insns.begin();
		*first = std::make_unique<InstanceOfInstr>(range, type);
		il_insns.erase(std::next(first), std::ranges::find(il_insns, end, [](const auto& il) { return il->Start(); }));
	}
}

const DartAbstractType* FunctionAnalyzer::typeOfClassIds(const std::vector<ClassIdRange>& ranges, bool isNullable) const
{
	const auto types = app.ClassesWithIds(ranges).types;
	const auto type = std::ranges::find_if(types, [&](const DartClass* cls) {
		return cls->NumTypeParameters() == 0 && (!cls->Name().starts_with('_') || &cls->Library() == &dartFn->Class().Library());
	});
	if (type == types.end())
		return nullptr;
	return isNullable ? app.TypeDb()->GetNullable((*type)->Id()) : app.TypeDb()->Get((*type)->Id());
}

// From FlowGraphCompiler::GenerateInstanceOf(), for a class whose subtypes have class ids in at most four ranges
// 0x11232ac: cmp  x0, NULL
// 0x11232b0: b.eq  #0x11232f0
// 0x11232b4: tbz  w0, #0, #0x11232f0
// 0x11232b8: ldur  x3, [x0, #-1]
// 0x11232bc: ubfx  x3, x3, #0xc, #0x14
// 0x11232c0: sub  x3, x3, #0x203
// 0x11232c4: cmp  x3, #1
// 0x11232c8: b.ls  #0x11232f8
// 0x11232cc: cmp  x3, #0xbc  (relative to 0x203)
// 0x11232d0: b.eq  #0x11232f8
// ...  (other class ids)
// 0x11232f0: add  x0, NULL, #0x30  (is_not_instance: false)
// 0x11232f4: b  #0x11232fc
// 0x11232f8: add  x0, NULL, #0x20  (is_instance: true)
void FunctionAnalyzer::joinInstanceOfTestsWithClassIdRanges()
{
	auto& il_insns = fnInfo->il_insns;
	const auto loadsResult = [](const ILInstr* il, bool result) {
		const auto load = il->GetRegisterLoad();
		return load.reg == InstanceOfInstr::instanceReg && load.value != nullptr && load.value->RawTypeId() == dart::kBoolCid && static_cast<VarBoolean*>(load.value)->val == result;
	};
	for (size_t smiTestIndex = 2; smiTestIndex + 1 < il_insns.size(); ++smiTestIndex) {
		const auto* nullTest = il_insns[smiTestIndex - 2].get();
		if (il_insns[smiTestIndex]->Kind() != ILInstr::BranchIfSmi || il_insns[smiTestIndex + 1]->Kind() != ILInstr::LoadClassId
			|| nullTest->Kind() != ILInstr::Compare || static_cast<const CompareInstr*>(nullTest)->lhs.reg != InstanceOfInstr::instanceReg)
			continue;
		std::vector<ClassIdRange> ranges;
		int64_t subtracted = 0;
		int64_t loaded = 0;
		int64_t compared = 0;
		const auto valueOf = [&](const CompareInstr::Operand& operand) { return operand.kind == CompareInstr::Operand::Imm ? operand.imm : loaded; };
		size_t index = smiTestIndex + 2;
		for (; index < il_insns.size(); ++index) {
			const auto* il = il_insns[index].get();
			if (const auto value = Immediate(il->GetRegisterLoad().value))
				loaded = *value;
			else if (il->Kind() == ILInstr::BinaryOp) {
				const auto* op = static_cast<const BinaryOpInstr*>(il);
				subtracted += op->op == BinaryOpInstr::Op::Sub ? valueOf(op->rhs) : -valueOf(op->rhs);
			}
			else if (il->Kind() == ILInstr::Compare)
				compared = valueOf(static_cast<const CompareInstr*>(il)->rhs);
			else if (il->Kind() == ILInstr::ConditionalBranch)
				ranges.push_back({ static_cast<const ConditionalBranchInstr*>(il)->cc == ARM64_CC_LS ? subtracted : subtracted + compared, subtracted + compared });
			else
				break;
		}
		if (index + 2 >= il_insns.size() || !loadsResult(il_insns[index].get(), false) || !loadsResult(il_insns[index + 2].get(), true))
			continue;
		const bool isNullable = static_cast<const ConditionalBranchInstr*>(il_insns[smiTestIndex - 1].get())->trueTarget == il_insns[index + 2]->Start();
		const auto* type = typeOfClassIds(ranges, isNullable);
		if (type == nullptr)
			continue;
		const auto first = il_insns.begin() + (smiTestIndex - 2);
		const auto last = il_insns.begin() + (index + 2);
		*first = std::make_unique<InstanceOfInstr>(AddrRange((*first)->Start(), (*last)->End()), *type);
		il_insns.erase(std::next(first), std::next(last));
	}
}

std::unique_ptr<BranchIfSmiInstr> FunctionAnalyzer::processBranchIfSmiInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_TBZ && insn.ops(1).imm == dart::kSmiTag && dart::kCompressedWordSize == GetCsRegSize(insn.ops(0).reg)) {
		const auto objReg = A64::Register{ insn.ops(0).reg };
		const auto branchAddr = insn.ops(2).imm;
		const auto ins0_addr = insn.address();
		++insn;
		return std::make_unique<BranchIfSmiInstr>(insn.Wrap(ins0_addr), objReg, branchAddr);
	}
	return nullptr;
}

std::unique_ptr<BoxInt64Instr> FunctionAnalyzer::processBoxInt64Instr(AsmIterator& insn)
{
	// From BoxInt64Instr::EmitNativeCode()
	// Note: without compressed pointer, start instruction is "adds"
	// 0x21c5e8: sbfiz  x0, x2, #1, #0x1f
	// 0x21c5ec: cmp  x2, x0, asr #1
	// 0x21c5f0: b.eq  #0x21c5fc
	// 0x21c5f4: bl  #0x2e5500  # AllocateMintSharedWithoutFPURegsStub
	// 0x21c5f8: stur  x2, [x0, #7]
	//   x0 is result object (can be Smi or Mint). x2 is source integer.
	if (insn.id() == ARM64_INS_SBFIZ && insn.ops(2).imm == dart::kSmiTagSize && insn.ops(3).imm == 31) {
		const auto out_reg = insn.ops(0).reg;
		const auto in_reg = insn.ops(1).reg;
		InsnMarker marker(insn);
		++insn;

		if (insn.id() == ARM64_INS_CMP && insn.ops(0).reg == in_reg && insn.ops(1).reg == out_reg && insn.ops(1).shift.type == ARM64_SFT_ASR && insn.ops(1).shift.value == dart::kSmiTagSize) {
			// branch if integer value is fit in 31 bits
			++insn;

			INSN_ASSERT(insn.id() == ARM64_INS_B && insn.cc() == ARM64_CC_EQ);
			const auto contAddr = insn.ops(0).imm;
			++insn;

			const auto assertAllocateMintStub = [&](DartFnBase* stub) {
				INSN_ASSERT(stub->IsStub());
				const auto stubKind = reinterpret_cast<DartStub*>(stub)->kind;
				INSN_ASSERT(stubKind == DartStub::AllocateMintSharedWithoutFPURegsStub || stubKind == DartStub::AllocateMintSharedWithFPURegsStub);
			};

			// since Dart 3.5, some function might omit EnterFrame at early of function but do it before calling (BL) here
			bool doEnterFrame = false;
			if (!fnInfo->useFramePointer) {
				if (insn.id() == ARM64_INS_STP && insn.ops(0).reg == CSREG_DART_FP && insn.ops(1).reg == ARM64_REG_LR && insn.ops(2).mem.base == CSREG_DART_SP) {
					INSN_ASSERT(insn.writeback());
					++insn;

					INSN_ASSERT(insn.id() == ARM64_INS_MOV);
					INSN_ASSERT(insn.ops(0).reg == CSREG_DART_FP);
					INSN_ASSERT(insn.ops(1).reg == CSREG_DART_SP);
					++insn;
					doEnterFrame = true;
				}
			}

			if (insn.id() == ARM64_INS_BL) {
				assertAllocateMintStub(app.GetFunction(insn.ops(0).imm));
				setCallTarget(insn.address(), (uint64_t)insn.ops(0).imm);
				++insn;
			}
			else {
				assertAllocateMintStub(getBranchLinkTarget(insn));
			}

			if (doEnterFrame) {
				// MUST have LeaveFrame here
				if (!(insn.id() == ARM64_INS_MOV && insn.ops(0).reg == CSREG_DART_SP && insn.ops(1).reg == CSREG_DART_FP))
					return nullptr;
				++insn;
				if (!tryConsumeLeaveFrameRestore(insn))
					return nullptr;
			}

			INSN_ASSERT(insn.id() == ARM64_INS_STUR);
			INSN_ASSERT(insn.ops(0).reg == in_reg);
			INSN_ASSERT(insn.ops(1).mem.base == out_reg && insn.ops(1).mem.disp == dart::Mint::value_offset() - dart::kHeapObjectTag);
			++insn;

			INSN_ASSERT(insn.address() == contAddr);

			const auto objReg = A64::Register{ out_reg };
			const auto srcReg = A64::Register{ in_reg };
			return std::make_unique<BoxInt64Instr>(insn.Wrap(marker.Take()), objReg, srcReg);
		}
	}
	return nullptr;
}

std::unique_ptr<AllocateObjectInstr> FunctionAnalyzer::processTryAllocateObject(AsmIterator& insn)
{
	// Assembler::TryAllocateObject() with inline_alloc
	//   example of allocate double (0x10 is size)
	// ; make sure Thread stack has enough space
	// 0x21c66c: ldp  x0, x1, [x26, #0x50]  (Thread::top)
	// 0x21c670: add  x0, x0, #0x10
	// 0x21c674: cmp  x1, x0
	// 0x21c678: b.ls  #0x21c894  ; jump to slow path. AllocateDouble() will be called
	// 0x21c67c: str  x0, [x26, #0x50]  (Thread::top)
	// 0x21c680: sub  x0, x0, #0xf
	// 0x21c684: movz  x1, #0xe148
	// 0x21c688: movk  x1, #0x3, lsl #16
	// 0x21c68c: stur  x1, [x0, #-1]
	// ...
	// 0x21c894: str  q0, [x15, #-0x10]!  ; save q0
	// 0x21c898: stp  x2, x3, [x15, #-0x10]!  ; save x2, x3
	// 0x21c89c: bl  #0x2e511c  # AllocateDoubleStub
	// 0x21c8a0: ldp  x2, x3, [x15], #0x10  ; restore x2, x3
	// 0x21c8a4: ldr  q0, [x15], #0x10  ; restore q0
	// 0x21c8a8: b  #0x21c690
	if (insn.id() == ARM64_INS_LDP && insn.ops(2).mem.base == CSREG_DART_THR && insn.ops(2).mem.disp == dart::Thread::top_offset()) {
		const auto inst_reg = insn.ops(0).reg;
		const auto temp_reg = insn.ops(1).reg;
		InsnMarker marker(insn);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_ADD);
		INSN_ASSERT(insn.ops(0).reg == inst_reg);
		INSN_ASSERT(insn.ops(1).reg == inst_reg);
		const auto inst_size = insn.ops(2).imm;
		// 0x20 for typed_data object
		INSN_ASSERT(inst_size == 0x10 || inst_size == 0x20);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_CMP);
		INSN_ASSERT(insn.ops(0).reg == temp_reg);
		INSN_ASSERT(insn.ops(1).reg == inst_reg);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_B && insn.cc() == ARM64_CC_LS);
		const uint64_t slow_path = (uint64_t)insn.ops(0).imm;
		// slow path is always at the end of function
		INSN_ASSERT(insn.address() < slow_path && slow_path < dartFn->AddressEnd());
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_STR);
		INSN_ASSERT(insn.ops(0).reg == inst_reg);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == dart::Thread::top_offset());
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_SUB);
		INSN_ASSERT(insn.ops(0).reg == inst_reg);
		INSN_ASSERT(insn.ops(1).reg == inst_reg);
		INSN_ASSERT(insn.ops(2).imm == inst_size - 1); // -1 because of kHeapObjectTag
		++insn;

		// also can reuse loadImm
		INSN_ASSERT(insn.IsMovz());
		INSN_ASSERT(insn.ops(0).reg == temp_reg);
		auto tag = insn.ops(1).imm;
		++insn;

		// movk instruction is needed with bits 16-32 is not zero (class id > 16)
		if (insn.id() == ARM64_INS_MOVK) {
			INSN_ASSERT(insn.ops(0).reg == temp_reg);
			INSN_ASSERT(insn.ops(1).shift.value == 16);
			tag |= (insn.ops(1).imm << 16);
			++insn;
		}

		INSN_ASSERT(insn.id() == ARM64_INS_STUR);
		INSN_ASSERT(insn.ops(0).reg == temp_reg);
		INSN_ASSERT(insn.ops(1).mem.base == inst_reg && insn.ops(1).mem.disp == -1); // because of kHeapObjectTag
		++insn;

		const uint32_t cid = (tag >> kUntaggedObjectClassIdTagPos) & ((1 << dart::UntaggedObject::kClassIdTagSize) - 1);
		auto dartCls = app.GetClass(cid);
		//INSN_ASSERT(dartCls->Size() < 0 || dartCls->Size() == inst_size);

		const auto dstReg = A64::Register{ inst_reg };

		// TODO: extra check by walk through slow path

		return std::make_unique<AllocateObjectInstr>(insn.Wrap(marker.Take()), dstReg, A64::Register{ temp_reg }, *dartCls);
	}

	return nullptr;
}

// An instruction whose first operand is a register it does not write. Reading one
// of these over a register being followed says nothing about that register.
bool writesFirstOperand(const AsmIterator& i)
{
	switch (i.id()) {
	case ARM64_INS_CMP: case ARM64_INS_CMN: case ARM64_INS_TST: case ARM64_INS_FCMP:
	case ARM64_INS_STR: case ARM64_INS_STUR: case ARM64_INS_STRB: case ARM64_INS_STURB:
	case ARM64_INS_STRH: case ARM64_INS_STURH: case ARM64_INS_STP:
	case ARM64_INS_B: case ARM64_INS_BL: case ARM64_INS_BR: case ARM64_INS_BLR:
	case ARM64_INS_CBZ: case ARM64_INS_CBNZ: case ARM64_INS_TBZ: case ARM64_INS_TBNZ:
		return false;
	}
	return true;
}

std::unique_ptr<CompareInstr> FunctionAnalyzer::processNullableIntComparison(AsmIterator& insn)
{
	// From EmitNullAwareInt64ComparisonOp()
	// 0x47f41c: cmp  w0, w4
	// 0x47f420: b.eq  #0x47f4a0
	// 0x47f424: and  w16, w0, w4
	// 0x47f428: tbz  w16, #0, #0x47f45c
	// 0x47f42c: ldur  x16, [x0, #-1]
	// 0x47f430: ubfx  x16, x16, #0xc, #0x14
	// 0x47f434: cmp  x16, #0x3d
	// 0x47f438: b.ne  #0x47f45c
	// 0x47f43c: ldur  x16, [x4, #-1]
	// 0x47f440: ubfx  x16, x16, #0xc, #0x14
	// 0x47f444: cmp  x16, #0x3d
	// 0x47f448: b.ne  #0x47f45c
	// 0x47f44c: ldur  x16, [x0, #7]
	// 0x47f450: ldur  x17, [x4, #7]
	// 0x47f454: cmp  x16, x17
	// 0x47f458: b.eq  #0x47f4a0
	if (insn.id() != ARM64_INS_CMP || insn.ops(1).type != ARM64_OP_REG || GetCsRegSize(insn.ops(0).reg) != dart::kCompressedWordSize)
		return nullptr;
	const auto leftReg = insn.ops(0).reg;
	const auto rightReg = insn.ops(1).reg;
	const auto left = A64::Register{ leftReg };
	const auto right = A64::Register{ rightReg };
	InsnMarker marker(insn);
	++insn;

	if (!insn.IsBranch(ARM64_CC_EQ))
		return nullptr;
	const auto equalAddr = insn.ops(0).imm;
	++insn;

	if (insn.id() != ARM64_INS_AND || insn.ops(1).reg != leftReg || insn.ops(2).reg != rightReg)
		return nullptr;
	const auto bothReg = insn.ops(0).reg;
	++insn;
	if (insn.id() != ARM64_INS_TBZ || insn.ops(0).reg != bothReg || insn.ops(1).imm != dart::kSmiTag)
		return nullptr;
	const auto notEqualAddr = insn.ops(2).imm;
	++insn;

	for (const auto objReg : { left, right }) {
		const auto classId = processLoadClassIdInstr(insn);
		if (classId == nullptr || classId->objReg != objReg)
			return nullptr;
		if (insn.id() != ARM64_INS_CMP || A64::Register{ insn.ops(0).reg } != classId->cidReg || insn.ops(1).imm != dart::kMintCid)
			return nullptr;
		++insn;
		if (!insn.IsBranch(ARM64_CC_NE) || insn.ops(0).imm != notEqualAddr)
			return nullptr;
		++insn;
	}

	for (const auto objReg : { left, right }) {
		if (insn.id() != ARM64_INS_LDUR || A64::Register{ insn.ops(1).mem.base } != objReg || insn.ops(1).mem.disp != dart::Mint::value_offset() - dart::kHeapObjectTag)
			return nullptr;
		++insn;
	}
	if (insn.id() != ARM64_INS_CMP)
		return nullptr;
	++insn;

	const bool branchesWhenEqual = insn.IsBranch(ARM64_CC_EQ);
	if (!branchesWhenEqual && !insn.IsBranch(ARM64_CC_NE))
		return nullptr;
	const AsmIterator next(insn, insn.NextAddress());
	const auto addrWhenNotBranching = branchesWhenEqual ? notEqualAddr : equalAddr;
	if (insn.ops(0).imm != (branchesWhenEqual ? equalAddr : notEqualAddr) || ((int64_t)next.address() != addrWhenNotBranching && (!next.IsBranch() || next.ops(0).imm != addrWhenNotBranching)))
		return nullptr;
	return std::make_unique<CompareInstr>(insn.Wrap(marker.Take()), CompareInstr::Op::CompareNullableInts, (uint8_t)dart::kCompressedWordSize, CompareInstr::Operand::FromReg(left), CompareInstr::Operand::FromReg(right));
}

std::unique_ptr<CompareInstr> FunctionAnalyzer::processIdenticalInstr(AsmIterator& insn)
{
	// From StrictCompareInstr, for objects that may be numbers
	// 0x2e25a4: stp  x1, x0, [x15, #-0x10]!
	// 0x2e25a8: ldr  x30, [x27, #0x3d0]
	// 0x2e25ac: ldur  x30, [x30, #7]
	// 0x2e25b0: blr  x30  ; OptimizedIdenticalWithNumberCheckStub
	// 0x2e25b4: ldp  x1, x0, [x15], #0x10
	InsnMarker marker(insn);
	const auto saved = insn.id() == ARM64_INS_STP ? processSaveRegisterInstr(insn) : nullptr;
	if (saved == nullptr)
		return nullptr;
	auto call = processCallThroughLrInstr(insn);
	if (call == nullptr)
		call = processCallInstr(insn);
	if (call == nullptr || !IsCallTo(call.get(), "OptimizedIdenticalWithNumberCheckStub"))
		return nullptr;
	const auto restored = processLoadSavedRegisterInstr(insn);
	if (restored == nullptr || restored->dstRegs != saved->srcRegs)
		return nullptr;
	fnInfo->MachineInstrAt(call->End() - dart::Instr::kInstrSize).writesFlags = true;
	return std::make_unique<CompareInstr>(insn.Wrap(marker.Take()), CompareInstr::Op::Identical, (uint8_t)dart::kCompressedWordSize, CompareInstr::Operand::FromReg(saved->srcRegs[1]), CompareInstr::Operand::FromReg(saved->srcRegs[0]));
}

// A flag-setting compare (cmp/cmn/tst) left over after the guard matchers above. A
// shifted or extended operand is left unmatched because dropping the shift would read a
// different value than the machine compares.
std::unique_ptr<CompareInstr> FunctionAnalyzer::processCompareInstr(AsmIterator& insn)
{
	CompareInstr::Op op;
	switch (insn.id()) {
	case ARM64_INS_CMP: op = CompareInstr::Op::Cmp; break;
	case ARM64_INS_CMN: op = CompareInstr::Op::Cmn; break;
	case ARM64_INS_TST: op = CompareInstr::Op::Tst; break;
	default: return nullptr;
	}
	if (insn.op_count() != 2 || insn.ops(0).type != ARM64_OP_REG)
		return nullptr;
	const auto lhsReg = A64::Register{ insn.ops(0).reg };
	if (!lhsReg.IsSet())
		return nullptr;

	const auto& rop = insn.ops(1);
	if (rop.shift.type != ARM64_SFT_INVALID || rop.ext != ARM64_EXT_INVALID)
		return nullptr;
	CompareInstr::Operand rhs;
	if (rop.type == ARM64_OP_REG) {
		const auto rhsReg = A64::Register{ rop.reg };
		if (!rhsReg.IsSet())
			return nullptr;
		rhs = CompareInstr::Operand::FromReg(rhsReg);
	}
	else if (rop.type == ARM64_OP_IMM) {
		rhs = CompareInstr::Operand::FromImm(rop.imm);
	}
	else {
		return nullptr;
	}

	const auto width = (uint8_t)GetCsRegSize(insn.ops(0).reg);
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<CompareInstr>(insn.Wrap(ins0_addr), op, width, CompareInstr::Operand::FromReg(lhsReg), rhs);
}

// A conditional branch left over after the guard matchers above (stack-overflow, Smi
// test, type test, allocation, box, write barrier all consume theirs first).
std::unique_ptr<ConditionalBranchInstr> FunctionAnalyzer::processConditionalBranchInstr(AsmIterator& insn)
{
	using Form = ConditionalBranchInstr::Form;
	const auto id = insn.id();
	const auto ins0_addr = insn.address();

	if (id == ARM64_INS_B) {
		const auto cc = insn.cc();
		if (cc == ARM64_CC_INVALID || cc == ARM64_CC_AL || cc == ARM64_CC_NV)
			return nullptr;
		if (insn.ops(0).type != ARM64_OP_IMM)
			return nullptr;
		const auto target = (uint64_t)insn.ops(0).imm;
		const auto falseTarget = insn.NextAddress();
		++insn;
		return std::make_unique<ConditionalBranchInstr>(insn.Wrap(ins0_addr), Form::Flags, cc, A64::Register{}, 0, 0, target, falseTarget);
	}

	if (id == ARM64_INS_CBZ || id == ARM64_INS_CBNZ) {
		const auto reg = A64::Register{ insn.ops(0).reg };
		const auto width = (uint8_t)GetCsRegSize(insn.ops(0).reg);
		const auto target = (uint64_t)insn.ops(1).imm;
		const auto falseTarget = insn.NextAddress();
		const auto form = id == ARM64_INS_CBZ ? Form::Cbz : Form::Cbnz;
		++insn;
		return std::make_unique<ConditionalBranchInstr>(insn.Wrap(ins0_addr), form, ARM64_CC_INVALID, reg, 0, width, target, falseTarget);
	}

	if (id == ARM64_INS_TBZ || id == ARM64_INS_TBNZ) {
		const auto reg = A64::Register{ insn.ops(0).reg };
		const auto width = (uint8_t)GetCsRegSize(insn.ops(0).reg);
		const auto bit = (uint8_t)insn.ops(1).imm;
		const auto target = (uint64_t)insn.ops(2).imm;
		const auto falseTarget = insn.NextAddress();
		const auto form = id == ARM64_INS_TBZ ? Form::Tbz : Form::Tbnz;
		++insn;
		return std::make_unique<ConditionalBranchInstr>(insn.Wrap(ins0_addr), form, ARM64_CC_INVALID, reg, bit, width, target, falseTarget);
	}

	return nullptr;
}

// An integer ALU op (add/sub/mul/sdiv/udiv/and/orr/eor, lsl/lsr/asr) left over after the guard
// matchers above. These mnemonics are shared with the vector forms (e.g. add v0.4s), so a
// destination or source in an FP/SIMD register is rejected. A source operand that carries its
// own shift or extend modifier is left unmatched, because dropping that modifier would read a
// different value than the machine computes. An lsl/lsr/asr by an immediate is itself one of
// these ops, not such a modifier: the matcher accepts it and takes the shift count from ops(2).
std::unique_ptr<BinaryOpInstr> FunctionAnalyzer::processBinaryOpInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_UBFX && insn.ops(2).imm == 0) {
		const auto ins0_addr = insn.address();
		const A64::Register dstReg{ insn.ops(0).reg };
		const auto lhs = CompareInstr::Operand::FromReg(A64::Register{ insn.ops(1).reg });
		const auto mask = (int64_t{ 1 } << insn.ops(3).imm) - 1;
		++insn;
		return std::make_unique<BinaryOpInstr>(insn.Wrap(ins0_addr), BinaryOpInstr::Op::And, (uint8_t)sizeof(int64_t), dstReg, lhs, CompareInstr::Operand::FromImm(mask));
	}
	BinaryOpInstr::Op op;
	switch (insn.id()) {
	case ARM64_INS_UBFX: op = BinaryOpInstr::Op::BitExtract; break;
	case ARM64_INS_ADD: op = BinaryOpInstr::Op::Add; break;
	case ARM64_INS_SUB: op = BinaryOpInstr::Op::Sub; break;
	case ARM64_INS_MUL: op = BinaryOpInstr::Op::Mul; break;
	case ARM64_INS_SDIV: op = BinaryOpInstr::Op::SDiv; break;
	case ARM64_INS_UDIV: op = BinaryOpInstr::Op::UDiv; break;
	case ARM64_INS_AND: op = BinaryOpInstr::Op::And; break;
	case ARM64_INS_ORR: op = BinaryOpInstr::Op::Or; break;
	case ARM64_INS_EOR: op = BinaryOpInstr::Op::Xor; break;
	case ARM64_INS_LSL: op = BinaryOpInstr::Op::Shl; break;
	case ARM64_INS_LSR: op = BinaryOpInstr::Op::LShr; break;
	case ARM64_INS_ASR: op = BinaryOpInstr::Op::AShr; break;
	default: return nullptr;
	}
	if (insn.ops(0).type != ARM64_OP_REG)
		return nullptr;
	const auto dstReg = A64::Register{ insn.ops(0).reg };
	if (!dstReg.IsSet() || dstReg.IsDecimal())
		return nullptr;
	if (op == BinaryOpInstr::Op::BitExtract) {
		// UBFX has the exact form `ubfx dst, src, #lsb, #width`.  It is
		// unsigned and zero-filling, so retain both immediates instead of
		// lowering it to a guessed shift/AND pair.
		if (insn.op_count() != 4 || insn.ops(1).type != ARM64_OP_REG
			|| insn.ops(2).type != ARM64_OP_IMM || insn.ops(3).type != ARM64_OP_IMM)
			return nullptr;
		const auto srcReg = A64::Register{ insn.ops(1).reg };
		if (!srcReg.IsSet() || srcReg.IsDecimal() || insn.ops(2).imm < 0 || insn.ops(2).imm > 63
			|| insn.ops(3).imm <= 0 || insn.ops(3).imm > 64 - insn.ops(2).imm)
			return nullptr;
		const auto ins0_addr = insn.address();
		const auto bitOffset = static_cast<uint8_t>(insn.ops(2).imm);
		const auto bitWidth = static_cast<uint8_t>(insn.ops(3).imm);
		const auto resultWidth = (uint8_t)GetCsRegSize(insn.ops(0).reg);
		++insn;
		auto result = std::make_unique<BinaryOpInstr>(insn.Wrap(ins0_addr), op, resultWidth, dstReg,
			CompareInstr::Operand::FromReg(srcReg), CompareInstr::Operand::FromImm(0));
		result->bitOffset = bitOffset;
		result->bitWidth = bitWidth;
		return result;
	}
	if (insn.op_count() != 3)
		return nullptr;

	const auto& lop = insn.ops(1);
	if (lop.type != ARM64_OP_REG || lop.shift.type != ARM64_SFT_INVALID || lop.ext != ARM64_EXT_INVALID)
		return nullptr;
	const auto lhsReg = A64::Register{ lop.reg };
	if (!lhsReg.IsSet() || lhsReg.IsDecimal())
		return nullptr;

	const auto& rop = insn.ops(2);
	if (rop.shift.type != ARM64_SFT_INVALID || rop.ext != ARM64_EXT_INVALID)
		return nullptr;
	CompareInstr::Operand rhs;
	if (rop.type == ARM64_OP_REG) {
		const auto rhsReg = A64::Register{ rop.reg };
		if (!rhsReg.IsSet() || rhsReg.IsDecimal())
			return nullptr;
		rhs = CompareInstr::Operand::FromReg(rhsReg);
	}
	else if (rop.type == ARM64_OP_IMM) {
		rhs = CompareInstr::Operand::FromImm(rop.imm);
	}
	else {
		return nullptr;
	}

	const auto width = (uint8_t)GetCsRegSize(insn.ops(0).reg);
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<BinaryOpInstr>(insn.Wrap(ins0_addr), op, width, dstReg, CompareInstr::Operand::FromReg(lhsReg), rhs);
}

// A unary integer ALU op (neg/mvn/sxtw) left over after the guard matchers above. A shifted or
// extended source is left unmatched, as for the binary ops.
std::unique_ptr<UnaryOpInstr> FunctionAnalyzer::processUnaryOpInstr(AsmIterator& insn)
{
	UnaryOpInstr::Op op;
	switch (insn.id()) {
	case ARM64_INS_NEG: op = UnaryOpInstr::Op::Neg; break;
	case ARM64_INS_MVN: op = UnaryOpInstr::Op::Not; break;
	case ARM64_INS_SXTW: op = UnaryOpInstr::Op::SignExtendInt32; break;
	default: return nullptr;
	}
	if (insn.op_count() != 2 || insn.ops(0).type != ARM64_OP_REG || insn.ops(1).type != ARM64_OP_REG)
		return nullptr;
	const auto& sop = insn.ops(1);
	if (sop.shift.type != ARM64_SFT_INVALID || sop.ext != ARM64_EXT_INVALID)
		return nullptr;
	const auto dstReg = A64::Register{ insn.ops(0).reg };
	const auto srcReg = A64::Register{ sop.reg };
	if (!dstReg.IsSet() || !srcReg.IsSet() || dstReg.IsDecimal() || srcReg.IsDecimal())
		return nullptr;
	if (op == UnaryOpInstr::Op::SignExtendInt32 && GetCsRegSize(insn.ops(0).reg) != sizeof(int64_t))
		return nullptr;

	const auto width = (uint8_t)GetCsRegSize(insn.ops(0).reg);
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<UnaryOpInstr>(insn.Wrap(ins0_addr), op, width, dstReg, srcReg);
}

// A predicated select (csel/cset/csetm) left over after the guard matchers above. csel carries
// its two source registers; cset/csetm have the implicit 1/-1 and 0 arms. A shifted or extended
// csel source is left unmatched. Unlike the arithmetic mnemonics these have no vector form (the
// FP select is fcsel, a separate opcode), so no FP/SIMD-register guard is needed.
std::unique_ptr<SelectInstr> FunctionAnalyzer::processSelectInstr(AsmIterator& insn)
{
	SelectInstr::Form form;
	switch (insn.id()) {
	case ARM64_INS_CSEL: form = SelectInstr::Form::Csel; break;
	case ARM64_INS_CSET: form = SelectInstr::Form::Cset; break;
	case ARM64_INS_CSETM: form = SelectInstr::Form::Csetm; break;
	default: return nullptr;
	}
	if (insn.ops(0).type != ARM64_OP_REG)
		return nullptr;
	const auto dstReg = A64::Register{ insn.ops(0).reg };
	if (!dstReg.IsSet())
		return nullptr;
	const auto cc = insn.cc();

	CompareInstr::Operand trueVal{};
	CompareInstr::Operand falseVal{};
	if (form == SelectInstr::Form::Csel) {
		if (insn.op_count() != 3)
			return nullptr;
		const auto& trueOp = insn.ops(1);
		const auto& falseOp = insn.ops(2);
		if (trueOp.type != ARM64_OP_REG || falseOp.type != ARM64_OP_REG)
			return nullptr;
		if (trueOp.shift.type != ARM64_SFT_INVALID || trueOp.ext != ARM64_EXT_INVALID ||
			falseOp.shift.type != ARM64_SFT_INVALID || falseOp.ext != ARM64_EXT_INVALID)
			return nullptr;
		const auto trueReg = A64::Register{ trueOp.reg };
		const auto falseReg = A64::Register{ falseOp.reg };
		if (!trueReg.IsSet() || !falseReg.IsSet())
			return nullptr;
		trueVal = CompareInstr::Operand::FromReg(trueReg);
		falseVal = CompareInstr::Operand::FromReg(falseReg);
	}
	else if (insn.op_count() != 1) {
		return nullptr;
	}

	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<SelectInstr>(insn.Wrap(ins0_addr), form, cc, dstReg, trueVal, falseVal);
}

void FunctionAnalyzer::asm2il()
{
	AsmIterator insn(asm_insns.FirstPtr(), asm_insns.LastPtr());

	handlePrologue(insn, fnInfo->asmTexts.FirstStackLimitAddress());

	do {
		bool ok = false;
		try {
			for (auto matcher : matcherFns) {
				auto il = std::invoke(matcher, this, insn);
				if (il) {
					fnInfo->AddIL(std::move(il));
					ok = true;
					break;
				}
			}
		}
		catch (InsnException& e) {
			printInsnException(e);
		}

		if (!ok) {
			// unhandle case
			auto ins = insn.Current();
			fnInfo->AddIL(std::make_unique<UnknownInstr>(ins, fnInfo->MachineInstrAt(ins->address)));
			++insn;
		}
	} while (!insn.IsEnd());
	joinInstanceOfTestsWithCache();
	joinInstanceOfTestsWithClassIdRanges();
}

void CodeAnalyzer::asm2il(DartFunction* dartFn, AsmInstructions& asm_insns)
{
	FunctionAnalyzer analyzer{ dartFn->GetAnalyzedData(), dartFn, asm_insns, app, *this };
	analyzer.asm2il();
}

AsmTexts CodeAnalyzer::convertAsm(AsmInstructions& asm_insns)
{
	// convert register name in op_str
	std::vector<AsmText> asm_texts(asm_insns.Count());
	uint64_t first_stack_limit_addr = 0;

	for (size_t i = 0; i < asm_insns.Count(); i++) {
		auto insn = asm_insns.Ptr(i);
		auto& text_asm = asm_texts.at(i);

		text_asm.addr = insn->address;
		text_asm.dataType = AsmText::None;
		
		memset(text_asm.text, ' ', 16);
		memcpy(text_asm.text, insn->mnemonic, strlen(insn->mnemonic));
		auto ptr = text_asm.text + 16;
		auto op_ptr = insn->op_str;
		bool token_start = true;
		while (*op_ptr != '\0') {
			if (token_start) { 
				if (op_ptr[0] == 'x' || op_ptr[0] == 'w') {
					bool do_replacement = true;
					if (op_ptr[1] == '1' && op_ptr[2] == '5') {
						*ptr++ = 'S';
						*ptr++ = 'P';
					}
					else if (op_ptr[1] == '2' && op_ptr[2] == '2') {
						*ptr++ = 'N';
						*ptr++ = 'U';
						*ptr++ = 'L';
						*ptr++ = 'L';
					}
					else if (op_ptr[1] == '2' && op_ptr[2] == '6') {
						*ptr++ = 'T';
						*ptr++ = 'H';
						*ptr++ = 'R';
						// Normally thread access is part of instructions. we don't need this case for translating to IL.
						// but the thread offset information is nice to have in assembly
						// thread access always be the last operand
						auto& op = insn->detail->arm64.operands[insn->detail->arm64.op_count - 1];
						if (op.type == ARM64_OP_MEM && op.mem.base == CSREG_DART_THR) {
							text_asm.threadOffset = op.mem.disp;
							text_asm.dataType = AsmText::ThreadOffset;
							if (first_stack_limit_addr == 0 && op.mem.disp == AOT_Thread_stack_limit_offset) {
								// mark it as end of prologue
								first_stack_limit_addr = insn->address;
							}
						}
					}
					else if (op_ptr[1] == '2' && op_ptr[2] == '7') {
						*ptr++ = 'P';
						*ptr++ = 'P';
					}
					else if (op_ptr[1] == '2' && op_ptr[2] == '8') {
						*ptr++ = 'H';
						*ptr++ = 'E';
						*ptr++ = 'A';
						*ptr++ = 'P';
					}
					else if (op_ptr[1] == '2' && op_ptr[2] == '9') {
						*ptr++ = 'f';
						*ptr++ = 'p';
					}
					else if (op_ptr[1] == '3' && op_ptr[2] == '0') {
						*ptr++ = 'l';
						*ptr++ = 'r';
					}
					else {
						do_replacement = false;
					}

					if (do_replacement) {
						op_ptr += 3;
						continue;
					}
				}
			}
			switch (*op_ptr) {
			case ' ':
			case '[':
				token_start = true;
				break;
			default:
				token_start = false;
				break;
			}
			*ptr++ = *op_ptr++;
		}
		*ptr = '\0';
	}

	return AsmTexts{ asm_texts, first_stack_limit_addr };
}

#endif // NO_CODE_ANALYSIS
