#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"
#include "DartThreadInfo.h"
#include <vm/stub_code.h>

#ifndef NO_CODE_ANALYSIS

// Reads a call made by Assembler::BranchLink(), moves insn past it, and returns the called function.
// reg gets the callee's Code object from the object pool, then lr gets the entry point that Code object holds:
//   ldr reg, [PP, #offset]
//   ldur lr, [reg, #7]
//   blr lr
// Dart before 3.3 uses CODE_REG as reg and Dart 3.3 and later uses lr, so either is accepted.
DartFnBase* FunctionAnalyzer::getBranchLinkTarget(AsmIterator& insn)
{
	const auto objPoolInstr = getObjectPoolInstruction(insn);
	INSN_ASSERT(objPoolInstr.IsSet());
	const auto codeReg = objPoolInstr.dstReg;
	INSN_ASSERT(codeReg == A64::Register{ dart::CODE_REG } || codeReg == A64::Register{ CSREG_DART_LR });
	INSN_ASSERT(objPoolInstr.item.ValueTypeId() == dart::kFunctionCid);

	INSN_ASSERT(insn.id() == ARM64_INS_LDUR);
	INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
	INSN_ASSERT(A64::Register{ insn.ops(1).mem.base } == codeReg && insn.ops(1).mem.disp == AOT_Code_entry_point_offset[(int)dart::CodeEntryKind::kNormal] - dart::kHeapObjectTag);
	++insn;

	INSN_ASSERT(insn.id() == ARM64_INS_BLR);
	INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
	++insn;
	return &objPoolInstr.item.Get<VarFunctionCode>()->fn;
}

static std::unique_ptr<ILInstr> leafRuntimeCall(AddrRange range, int64_t thrOffset)
{
	using Kind = MathFunction::Kind;
	static const std::unordered_map<std::string, MathFunction> mathFunctions{
		{ "LibcSin", { "sin" } }, { "LibcCos", { "cos" } }, { "LibcTan", { "tan" } }, { "LibcAsin", { "asin" } }, { "LibcAcos", { "acos" } },
		{ "LibcAtan", { "atan" } }, { "LibcAtan2", { "atan2" } }, { "LibcExp", { "exp" } }, { "LibcLog", { "log" } },
		{ "LibcRound", { "roundToDouble", Kind::Method } }, { "LibcFloor", { "floorToDouble", Kind::Method } }, { "LibcCeil", { "ceilToDouble", Kind::Method } },
		{ "LibcTrunc", { "truncateToDouble", Kind::Method } }, { "LibcFmod", { "remainder", Kind::Method } }, { "DartModulo", { "%", Kind::Operator } } };
	const auto function = mathFunctions.find(GetThreadOffsetName(thrOffset));
	if (function == mathFunctions.end())
		return std::make_unique<CallLeafRuntimeInstr>(range, thrOffset);
	std::vector<A64::Register> arguments{ A64::Register::V0 };
	if (GetThreadLeafFunction(thrOffset)->params == "double, double")
		arguments.push_back(A64::Register::V1);
	return std::make_unique<CallMathFunctionInstr>(range, function->second, A64::Register::V0, std::move(arguments), true);
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processCallLeafRuntime(AsmIterator& insn)
{
	// CCallInstr::EmitNativeCode()
	// Note: since Dart 3.5, CCallInstr::EmitNativeCode() is removed
	if (insn.id() == ARM64_INS_AND && insn.ops(0).reg == CSREG_DART_SP && insn.ops(1).reg == CSREG_DART_SP && insn.ops(2).imm == 0xfffffffffffffff0) {
		// previous IL must be EnterFrame
		//INSN_ASSERT(fnInfo->LastIL()->Kind() == ILInstr::EnterFrame);
		// TODO: THR::call_native_through_safepoint_entry_point case and merge AllocStack IL to EnterFrame IL
		if (fnInfo->LastIL()->Kind() == ILInstr::EnterFrame) {
			InsnMarker marker(insn);
			++insn;
			// LeafRuntimeScope::Call()
			if (insn.id() == ARM64_INS_MOV && insn.ops(0).reg == ARM64_REG_SP && insn.ops(1).reg == CSREG_DART_SP) {
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_LDR);
				INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
				INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR);
				const auto thr_offset = insn.ops(1).mem.disp;
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_STR);
				INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
				INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_vm_tag_offset);
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_BLR);
				INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
				++insn;

				INSN_ASSERT(insn.IsMovz());
				INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
				INSN_ASSERT(insn.ops(1).imm == dart::VMTag::kDartTagId);
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_STR);
				INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
				INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_vm_tag_offset);
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_LDR);
				INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
				INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_saved_stack_limit_offset);
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_SUB);
				INSN_ASSERT(insn.ops(0).reg == ARM64_REG_SP);
				INSN_ASSERT(insn.ops(1).reg == CSREG_DART_TMP);
				INSN_ASSERT(insn.ops(2).imm == 1 && insn.ops(2).shift.type == ARM64_SFT_LSL && insn.ops(2).shift.value == 12);
				++insn;

				// leave frame
				auto il = processLeaveFrameInstr(insn);
				INSN_ASSERT(il);

				INSN_ASSERT(GetThreadLeafFunction(thr_offset));

				// remove previous EnterFrame
				fnInfo->RemoveLastIL();

				return leafRuntimeCall(insn.Wrap(marker.Take()), thr_offset);
			}
		}
	}
	// weird case
	// it should be easier to detect THR register if varaible tracking is fully implemented
	else if ((insn.id() == ARM64_INS_MOV && insn.ops(1).reg == CSREG_DART_THR) || 
		(insn.id() == ARM64_INS_LDR && GetThreadLeafFunction(insn.ops(1).mem.disp) && insn.ops(1).mem.base != CSREG_DART_PP && insn.ops(1).mem.disp > dart::Thread::AllocateHandle_entry_point_offset()))
	{
		InsnMarker marker(insn);

		if (insn.id() == ARM64_INS_MOV) {
			const auto tmp_reg = insn.ops(0).reg;
			++insn;

			if (!(insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == tmp_reg)) {
				return nullptr;
			}
		}

		// LDR instruction
		const auto thr_offset = insn.ops(1).mem.disp;
		const A64::Register tmp_target_reg = insn.ops(0).reg;
		++insn;

		if (!GetThreadLeafFunction(thr_offset))
			return nullptr;

		std::vector<std::unique_ptr<MoveRegInstr>> movesBeforeCall;
		while (true) {
			auto il = processMoveRegInstr(insn);
			if (!il) {
				if (processLoadValueNoObjectPoolInstr(insn))
					continue;
				// Dart 3.11+ may emit an unscaled load from the caller frame
				// (e.g., ldur x2, [x29, #-8]) to reload a parameter before the
				// leaf runtime call. It is not a register move, so skip it.
				if ((insn.id() == ARM64_INS_LDR || insn.id() == ARM64_INS_LDUR) && insn.ops(1).mem.base == CSREG_DART_FP) {
					++insn;
					continue;
				}
				else {
					INSN_ASSERT(il);
				}
			}
			if (il->srcReg == A64::Register::FP) {
				INSN_ASSERT(il->dstReg == A64::Register::TMP2);
				break;
			}
			else if (il->srcReg == tmp_target_reg) {
				INSN_ASSERT(il->dstReg == A64::Register::R9);
				//const auto call_target_reg = insn.ops(0).reg;
			}
			movesBeforeCall.push_back(std::move(il));
		}
		const auto call_target_reg = ARM64_REG_X9;

		// save fp to stack
		INSN_ASSERT(insn.id() == ARM64_INS_STR && insn.writeback());
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_FP);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_SP && insn.ops(1).mem.disp == -8);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_FP);
		INSN_ASSERT(insn.ops(1).reg == CSREG_DART_SP);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_AND);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_SP);
		INSN_ASSERT(insn.ops(1).reg == CSREG_DART_SP);
		INSN_ASSERT(insn.ops(2).imm == 0xfffffffffffffff0);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(1).reg == ARM64_REG_SP);
		const auto saved_csp_reg = insn.ops(0).reg;
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(0).reg == ARM64_REG_SP);
		INSN_ASSERT(insn.ops(1).reg == CSREG_DART_SP);
		++insn;

		// since Dart 3.5, compiler save call target to THR::vm_tag (similar to LeafRuntimeScope::Call())
		bool save_to_vm_tag = false;
		if (insn.id() == ARM64_INS_STR) {
			INSN_ASSERT(insn.ops(0).reg == call_target_reg);
			INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_vm_tag_offset);
			++insn;
			save_to_vm_tag = true;
		}
		
		INSN_ASSERT(insn.id() == ARM64_INS_BLR);
		INSN_ASSERT(insn.ops(0).reg == call_target_reg);
		++insn;

		if (save_to_vm_tag) {
			INSN_ASSERT(insn.IsMovz());
			INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
			INSN_ASSERT(insn.ops(1).imm == dart::VMTag::kDartTagId);
			++insn;

			INSN_ASSERT(insn.id() == ARM64_INS_STR);
			INSN_ASSERT(insn.ops(0).reg == CSREG_DART_TMP);
			INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == AOT_Thread_vm_tag_offset);
			++insn;
		}

		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(0).reg == ARM64_REG_SP);
		INSN_ASSERT(insn.ops(1).reg == saved_csp_reg);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_SP);
		INSN_ASSERT(insn.ops(1).reg == CSREG_DART_FP);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_LDR && insn.writeback());
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_FP);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_SP && insn.ops(2).imm == 8);
		++insn;

		return std::make_unique<CallLeafRuntimeInstr>(insn.Wrap(marker.Take()), thr_offset, std::move(movesBeforeCall));
	}

	return nullptr;
}

std::unique_ptr<ClosureCallInstr> FunctionAnalyzer::processClosureCallInstr(AsmIterator& insn)
{
	// ClosureCallInstr::EmitNativeCode
	if (insn.id() == ARM64_INS_LDUR && insn.ops(0).reg == ARM64_REG_X2 && insn.ops(1).mem.base == ARM64_REG_X0 && insn.ops(1).mem.disp == AOT_Closure_entry_point_offset - dart::kHeapObjectTag) {
		// previous IL must be Load from PP and it is list for ArgumentDescriptor and dstReg is R4
		auto il = fnInfo->LastIL();
		if (il->Kind() == ILInstr::LoadValue) {
			auto loadIL = reinterpret_cast<LoadValueInstr*>(il);
			if (loadIL->dstReg == A64::Register{ dart::ARGS_DESC_REG } && loadIL->val.ValueTypeId() == dart::kArrayCid) {
				const auto& arr = dart::Array::Handle(loadIL->val.Get<VarArray>()->ptr);
				const auto arrLen = arr.Length();
				const auto namedParamCmt = (arrLen - 5) / 2;
				auto arrPtr = dart::Array::DataOf(arr.ptr());

				INSN_ASSERT(!arrPtr->IsHeapObject());
				arrPtr++;
				INSN_ASSERT(!arrPtr->IsHeapObject());
				const auto argCnt = dart::RawSmiValue(dart::Smi::RawCast(arrPtr->DecompressSmi()));
				INSN_ASSERT(argCnt > 0);
				arrPtr++;
				INSN_ASSERT(!arrPtr->IsHeapObject());
				const auto argSize = dart::RawSmiValue(dart::Smi::RawCast(arrPtr->DecompressSmi()));
				INSN_ASSERT(argCnt == argSize);
				arrPtr++;
				INSN_ASSERT(!arrPtr->IsHeapObject());
				const auto positionalArgCnt = dart::RawSmiValue(dart::Smi::RawCast(arrPtr->DecompressSmi()));
				INSN_ASSERT(argCnt == positionalArgCnt + namedParamCmt);

				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_BLR);
				INSN_ASSERT(insn.ops(0).reg == ARM64_REG_X2);
				++insn;

				const auto ins0_addr = il->Start();
				fnInfo->RemoveLastIL();

				return std::make_unique<ClosureCallInstr>(insn.Wrap(ins0_addr), arr.ptr());
			}
		}
	}

	return nullptr;
}

// FlowGraphCompiler::EmitInstanceCallAOT(): r0 gets the receiver from the stack, lr the stub and r5 the UnlinkedCall next to it in the object pool.
// In the pool, the UnlinkedCall comes first in Dart 3.1 and 3.5, the stub in 3.10.
std::unique_ptr<DynamicCallInstr> FunctionAnalyzer::processDynamicCallInstr(AsmIterator& insn)
{
	if (insn.id() != ARM64_INS_LDR || insn.writeback() || insn.ops(0).reg != ARM64_REG_X0 || insn.ops(1).mem.base != CSREG_DART_SP)
		return nullptr;
	InsnMarker marker(insn);
	++insn;
	const auto poolAddr = insn.address();
	int64_t poolOffset = 0;
	arm64_reg base = CSREG_DART_PP;
	for (; insn.id() == ARM64_INS_ADD && insn.ops(0).reg == CSREG_DART_TMP && insn.ops(1).reg == base && insn.ops(2).type == ARM64_OP_IMM; ++insn) {
		poolOffset += insn.ops(2).imm << insn.ops(2).shift.value;
		base = CSREG_DART_TMP;
	}
	if (insn.id() != ARM64_INS_LDP || insn.ops(2).mem.base != base)
		return nullptr;
	const bool isStubFirst = insn.ops(0).reg == CSREG_DART_LR && insn.ops(1).reg == ARM64_REG_X5;
	if (!isStubFirst && (insn.ops(0).reg != ARM64_REG_X5 || insn.ops(1).reg != CSREG_DART_LR))
		return nullptr;
	poolOffset += insn.ops(2).mem.disp;
	++insn;
	if (insn.id() != ARM64_INS_BLR || insn.ops(0).reg != CSREG_DART_LR)
		return nullptr;
	++insn;
	const auto& unlinkedCall = dart::Object::Handle(app.GetObjectPool().ObjectAt(dart::ObjectPool::IndexFromOffset(poolOffset) + (isStubFirst ? 1 : 0)));
	INSN_ASSERT(unlinkedCall.IsUnlinkedCall());
	const std::string name = dart::String::Handle(dart::UnlinkedCall::Cast(unlinkedCall).target_name()).ToCString();
	const auto* clearedDescriptor = fnInfo->LastIL();
	INSN_ASSERT(clearedDescriptor->GetRegisterLoad().reg == A64::Register::R4);
	const auto start = clearedDescriptor->Start();
	fnInfo->RemoveLastIL();
	setAsmTextDataPool(poolAddr, poolOffset);
	marker.Take();
	return std::make_unique<DynamicCallInstr>(insn.Wrap(start), name.substr(0, name.find('@')).substr(name.starts_with("dyn:") ? 4 : 0), dart::UnlinkedCall::Cast(unlinkedCall).arguments_descriptor());
}

// A blr that Dart makes after mov sp, SP, which switches to the native stack,
// with at most stores to the thread (such as its vm_tag) in between.
std::unique_ptr<FfiCallInstr> FunctionAnalyzer::processFfiCallInstr(AsmIterator& insn)
{
	if (insn.id() != ARM64_INS_BLR)
		return nullptr;
	const uint64_t firstAddr = asm_insns.FirstPtr()->address;
	AsmIterator before(insn, insn.address());
	do {
		if (before.address() == firstAddr)
			return nullptr;
		--before;
	} while (before.id() == ARM64_INS_STR && before.ops(1).mem.base == CSREG_DART_THR);
	if (before.id() != ARM64_INS_MOV || before.ops(0).reg != ARM64_REG_SP || before.ops(1).reg != CSREG_DART_SP)
		return nullptr;
	const auto targetReg = A64::Register{ insn.ops(0).reg };
	const auto ins0_addr = insn.address();
	++insn;
	return std::make_unique<FfiCallInstr>(insn.Wrap(ins0_addr), targetReg);
}

std::unique_ptr<InitAsyncInstr> FunctionAnalyzer::processInitAsyncInstr(AsmIterator& insn)
{
	// InitAsync cannot be tail jump
	if (insn.id() == ARM64_INS_BL && insn.ops(0).type == ARM64_OP_IMM) {
		const auto fn = app.GetFunction(insn.ops(0).imm);
		if (fn && fn->IsStub()) {
			const auto stub = fn->AsStub();
			auto il = fnInfo->LastIL();
			if (!stub->MarkerOfCallers().empty() && il->Kind() == ILInstr::LoadValue) {
				auto ilLoad = reinterpret_cast<LoadValueInstr*>(il);
				INSN_ASSERT(ilLoad->dstReg == A64::Register::R0);
				auto& item = ilLoad->GetValue();
				const auto returnedCid = app.ClassReturnedByCallersOf(*stub).Id();
				DartType* returnType;
				if (item.ValueTypeId() == dart::kNullCid) {
					// Such as Future<Null>
					returnType = app.TypeDb()->FindOrAdd(returnedCid, &DartTypeArguments::Null);
				}
				else {
					INSN_ASSERT(item.ValueTypeId() == dart::kTypeArgumentsCid);
					auto typeArg = &(item.Get<VarTypeArgument>()->typeArgs);
					returnType = app.TypeDb()->FindOrAdd(returnedCid, typeArg);
				}
				const auto start = il->Start();
				fnInfo->RemoveLastIL();
				setCallTarget(insn.address(), (uint64_t)insn.ops(0).imm);
				++insn;
				return std::make_unique<InitAsyncInstr>(insn.Wrap(start), *stub, returnType);
			}
		}
	}

	return nullptr;
}

bool FunctionAnalyzer::isJumpOutOfFunction(const AsmIterator& insn) const
{
	return insn.id() == ARM64_INS_B && insn.ops(0).type == ARM64_OP_IMM
		&& ((uint64_t)insn.ops(0).imm < dartFn->Address() || (uint64_t)insn.ops(0).imm >= dartFn->AddressEnd());
}

std::unique_ptr<CallInstr> FunctionAnalyzer::processCallInstr(AsmIterator& insn)
{
	if (insn.id() == ARM64_INS_BL) {
		if (insn.ops(0).type == ARM64_OP_IMM) {
			const auto target = (uint64_t)insn.ops(0).imm;
			const auto ins0_addr = insn.address();
			setCallTarget(ins0_addr, target);
			++insn;
			return std::make_unique<CallInstr>(insn.Wrap(ins0_addr), app.GetFunction(target), target);
		}
		// should indirect call handle here
	}
	else if (isJumpOutOfFunction(insn)) {
		// this might tail branch (function call at the end of function)
		const auto target = (uint64_t)insn.ops(0).imm;
		const auto ins0_addr = insn.address();
		setCallTarget(ins0_addr, target);
		++insn;
		return std::make_unique<CallInstr>(insn.Wrap(ins0_addr), app.GetFunction(target), target);
	}

	return nullptr;
}

// A call through lr instead of a direct bl, as code in a deferred library makes.
// Either lr gets a Code object from the object pool and then the entry point it holds:
//   ldr lr, [PP, #offset]
//   ldur lr, [lr, #7]
//   blr lr
// or lr gets the entry point of the stack-overflow stub, which the thread holds:
//   ldr lr, [THR, #stack_overflow_shared_without_fpu_regs_entry_point]
//   blr lr
std::unique_ptr<CallInstr> FunctionAnalyzer::processCallThroughLrInstr(AsmIterator& insn)
{
	InsnMarker marker(insn);
	DartFnBase* target;
	if (insn.id() == ARM64_INS_LDR && insn.ops(0).reg == CSREG_DART_LR && insn.ops(1).mem.base == CSREG_DART_THR) {
		if (insn.ops(1).mem.disp != AOT_Thread_stack_overflow_shared_without_fpu_regs_entry_point_offset)
			return nullptr;
		target = app.GetFunction(dart::StubCode::StackOverflowSharedWithoutFPURegs().EntryPoint() - app.base());
		++insn;
	}
	else {
		const auto objPoolInstr = getObjectPoolInstruction(insn);
		if (!objPoolInstr.IsSet() || objPoolInstr.dstReg != A64::Register::LR || objPoolInstr.item.ValueTypeId() != dart::kFunctionCid)
			return nullptr;
		target = &objPoolInstr.item.Get<VarFunctionCode>()->fn;
		if (insn.id() != ARM64_INS_LDUR || insn.ops(0).reg != CSREG_DART_LR || insn.ops(1).mem.base != CSREG_DART_LR
			|| insn.ops(1).mem.disp != AOT_Code_entry_point_offset[(int)dart::CodeEntryKind::kNormal] - dart::kHeapObjectTag)
			return nullptr;
		++insn;
	}
	if (insn.id() != ARM64_INS_BLR || insn.ops(0).reg != CSREG_DART_LR)
		return nullptr;
	setCallTarget(insn.address(), target->Address());
	++insn;
	return std::make_unique<CallInstr>(insn.Wrap(marker.Take()), target, target->Address());
}

std::unique_ptr<ThrowRuntimeErrorInstr> FunctionAnalyzer::processThrowRuntimeErrorInstr(AsmIterator& insn)
{
	// From Assembler::CallRuntime()
	// 0x45956c: ldr  x5, [x26, #0x4b8]  ; THR::IntegerDivisionByZeroException
	// 0x459570: mov  x4, #0
	// 0x459574: ldr  x30, [x26, #0x210]  ; THR::call_to_runtime_entry_point
	// 0x459578: blr  x30
	// 0x45957c: brk  #0
	if (insn.id() != ARM64_INS_LDR || insn.ops(0).reg != ARM64_REG_X5 || insn.ops(1).mem.base != CSREG_DART_THR)
		return nullptr;
	const auto& runtimeEntry = GetThreadOffsetName(insn.ops(1).mem.disp);
	if (runtimeEntry.find("Error") == std::string::npos && runtimeEntry.find("Exception") == std::string::npos)
		return nullptr;
	InsnMarker marker(insn);
	++insn;
	if (!insn.IsMovz() || insn.ops(0).reg != ARM64_REG_X4)
		return nullptr;
	const int argumentCount = (int)insn.ops(1).imm;
	++insn;
	if (!isThreadLoad(insn, "call_to_runtime_entry_point") || insn.ops(0).reg != CSREG_DART_LR)
		return nullptr;
	++insn;
	if (insn.id() != ARM64_INS_BLR || insn.ops(0).reg != CSREG_DART_LR)
		return nullptr;
	++insn;
	if (insn.id() != ARM64_INS_BRK)
		return nullptr;
	++insn;
	return std::make_unique<ThrowRuntimeErrorInstr>(insn.Wrap(marker.Take()), runtimeEntry, argumentCount);
}

std::unique_ptr<GdtCallInstr> FunctionAnalyzer::processGdtCallInstr(AsmIterator& insn)
{
	// https://mrale.ph/dartvm/#global-dispatch-table-gdt
	// FlowGraphCompiler::EmitDispatchTableCall()
	//     const intptr_t offset = selector_offset - DispatchTable::kOriginElement;
	//     __ AddImmediate(LR, cid_reg, offset);
	//   so it might be addition depended on selector offset (but most of them is subtraction)
	// 0x26de04: sub  x30, x0, #0xfda
	// 0x26de08: ldr  x30, [x21, x30, lsl #3]
	// 0x26de0c: blr  x30
	//   or
	// 0x220284: movz  x17, #0x1545  ; an extra instruction when offset is larger than 0x1000
	// 0x220288: add  x30, x0, x17
	// 0x22028c: ldr  x30, [x21, x30, lsl #3]
	// 0x220290: blr  x30
	//   or, when the offset is 0
	// 0xa91f5c: mov  x30, x0
	// 0xa91f60: ldr  x30, [x21, x30, lsl #3]
	// 0xa91f64: blr  x30
	if (insn.ops(0).reg == CSREG_DART_LR && (insn.id() == ARM64_INS_ADD || insn.id() == ARM64_INS_SUB || insn.id() == ARM64_INS_MOV) &&
		insn.ops(1).reg == ToCapstoneReg(dart::DispatchTableNullErrorABI::kClassIdReg))
	{
		// this is GDT call
		auto insn0_addr = insn.address();
		int64_t offset = 0;

		if (insn.id() == ARM64_INS_MOV) {
			++insn;
		}
		else if (insn.ops(2).type == ARM64_OP_IMM) {
			//cidReg = insn.ops(1).reg;
			offset = insn.ops(2).imm;
			if (insn.ops(2).shift.type != ARM64_SFT_INVALID) {
				ASSERT(insn.ops(2).shift.type == ARM64_SFT_LSL);
				offset <<= insn.ops(2).shift.value;
			}
			if (insn.id() == ARM64_INS_SUB)
				offset = -offset;
			++insn;
		}
		else {
			// from reg
			INSN_ASSERT(insn.id() == ARM64_INS_ADD);
			INSN_ASSERT(insn.ops(2).type == ARM64_OP_REG && insn.ops(2).reg == CSREG_DART_TMP2);

			auto il_loadImm = reinterpret_cast<LoadValueInstr*>(fnInfo->LastIL());
			INSN_ASSERT(il_loadImm->val.Storage().IsImmediate());
			INSN_ASSERT(il_loadImm->dstReg == A64::TMP2_REG);
			offset = il_loadImm->val.Get<VarInteger>()->Value();
			insn0_addr = il_loadImm->Start();
			fnInfo->RemoveLastIL();
			++insn;
		}
		//const auto selector_offset = dart::DispatchTable::kOriginElement + offset;

		INSN_ASSERT(insn.id() == ARM64_INS_LDR);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
		ASSERT(insn.ops(1).mem.base == CSREG_DART_DISPATCH_TABLE && insn.ops(1).mem.index == CSREG_DART_LR && insn.ops(1).shift.value == 3);
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_BLR);
		INSN_ASSERT(insn.ops(0).reg == CSREG_DART_LR);
		++insn;

		return std::make_unique<GdtCallInstr>(insn.Wrap(insn0_addr), offset);
	}

	return nullptr;
}

#endif // NO_CODE_ANALYSIS
