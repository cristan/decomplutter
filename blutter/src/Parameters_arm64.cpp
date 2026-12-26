#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

void handleDecompressPointer(AsmIterator& insn, arm64_reg reg)
{
	INSN_ASSERT(decompressesPointer(insn) && insn.ops(0).reg == reg && insn.ops(1).reg == reg);
	++insn;
}

static void handleExtraDecompressPointer(AsmIterator& insn, arm64_reg reg)
{
	if (decompressesPointer(insn) && insn.ops(0).reg == reg)
		++insn;
}

bool isRegisterMove(const AsmIterator& insn)
{
	return insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_NULL;
}

std::unique_ptr<StoreFrameSlotInstr> FunctionAnalyzer::handleStoreLocal(AsmIterator& insn, A64::Register expectedSrcReg)
{
	if (insn.address() == firstJumpBackTarget)
		return nullptr;
	InsnMarker marker(insn);
	auto il = processFrameSlotInstr(insn);
	if (il == nullptr || il->Kind() != ILInstr::StoreFrameSlot)
		return nullptr;
	std::unique_ptr<StoreFrameSlotInstr> store{ static_cast<StoreFrameSlotInstr*>(il.release()) };
	if (store->fpOffset > 0 || (expectedSrcReg.IsSet() && store->srcReg != expectedSrcReg))
		return nullptr;
	marker.Take();
	return store;
}

static uint64_t findFirstJumpBackTarget(const std::vector<MachineInstr>& instrs)
{
	uint64_t firstJumpBackTarget = 0;
	for (const auto& instr : instrs)
		if (instr.id != ARM64_INS_BL && instr.branchTarget >= instrs.front().addr && instr.branchTarget <= instr.addr && (firstJumpBackTarget == 0 || instr.branchTarget < firstJumpBackTarget))
			firstJumpBackTarget = instr.branchTarget;
	return firstJumpBackTarget;
}

void FunctionAnalyzer::handlePrologue(AsmIterator& insn, uint64_t endPrologueAddr)
{
	firstJumpBackTarget = findFirstJumpBackTarget(fnInfo->machineInstrs);
	{
		auto ilEnter = processEnterFrameInstr(insn);
		if (!ilEnter) {
			// no EnterFrame at a beginning of function. likely to be leaf function.
			// TODO:
			addParametersReadAtEntry();
			return;
		}
		fnInfo->AddIL(std::move(ilEnter));
	}

	{
		auto ilAlloc = processAllocateStackInstr(insn);
		if (!ilAlloc) {
			// no local variable (very rare)
			addParametersReadAtEntry();
			return;
		}
		fnInfo->AddIL(std::move(ilAlloc));
	}

	fnInfo->InitVars();
	fnInfo->InitState();
	try {
		auto il = processPrologueParametersInstr(insn, endPrologueAddr);
		if (il) {
			auto& loadedValues = fnInfo->Vars()->pending_ils;
			while (!loadedValues.empty() && loadedValues.front()->Start() == il->Start() && loadedValues.front()->End() < il->End()) {
				il->SetStart(loadedValues.front()->End());
				fnInfo->AddIL(std::move(loadedValues.front()));
				loadedValues.erase(loadedValues.begin());
			}
			fnInfo->AddIL(std::move(il));
			for (auto& loadedValue : loadedValues) {
				fnInfo->AddIL(std::move(loadedValue));
			}
			loadedValues.clear();
		}
	}
	catch (InsnException& e) {
		printInsnException(e);
	}
	fnInfo->DestroyState();
	fnInfo->DestroyVars();

	// Dart always check stack overflow if allocating stack instruction is emitted
	auto ilStack = processCheckStackOverflowInstr(insn);
	if (ilStack) {
		fnInfo->AddIL(std::move(ilStack));
	}
}

void FunctionAnalyzer::handleArgumentsDescriptorTypeArguments(AsmIterator& insn)
{
	if (!(insn.id() == ARM64_INS_LDUR && fnInfo->State()->GetValue(insn.ops(1).mem.base) == fnInfo->Vars()->ValArgsDesc() && insn.ops(1).mem.disp == AOT_ArgumentsDescriptor_type_args_len_offset - dart::kHeapObjectTag))
		return;

	const auto typeArgLenReg = ToCapstoneReg(insn.ops(0).reg);
	fnInfo->params.typeArgumentCountLoadAddr = insn.address();
	++insn;

	handleExtraDecompressPointer(insn, typeArgLenReg);

	// TODO: remember which slot holds the type argument length
	handleStoreLocal(insn, typeArgLenReg);

	if (insn.id() == ARM64_INS_CBZ) {
		// same as nop (why compiler does not remove it)
		INSN_ASSERT(ToCapstoneReg(insn.ops(0).reg) == typeArgLenReg);
		const auto contAddr = insn.ops(1).imm;
		++insn;

		INSN_ASSERT(insn.address() == contAddr);
		return;
	}

	// if (typeArgLen == 0)
	INSN_ASSERT(insn.id() == ARM64_INS_CBNZ);
	INSN_ASSERT(ToCapstoneReg(insn.ops(0).reg) == typeArgLenReg);
	const auto loadTypeArgAddr = insn.ops(1).imm;
	++insn;

	//   typeArg = null
	INSN_ASSERT(insn.id() == ARM64_INS_MOV);
	INSN_ASSERT(insn.ops(1).reg == CSREG_DART_NULL);
	const auto typeArgReg = insn.ops(0).reg;
	++insn;

	INSN_ASSERT(insn.id() == ARM64_INS_B);
	const auto contAddr = insn.ops(0).imm;
	++insn;

	// else
	//   typeArgPos = ArgsDesc->typeArg
	INSN_ASSERT(insn.address() == loadTypeArgAddr);
	INSN_ASSERT(insn.id() == ARM64_INS_LDUR);
	INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).mem.base) == fnInfo->Vars()->ValArgsDesc() && insn.ops(1).mem.disp == AOT_ArgumentsDescriptor_size_offset - dart::kHeapObjectTag);
	const auto sizeReg = ToCapstoneReg(insn.ops(0).reg);
	fnInfo->State()->ClearRegister(sizeReg);
	++insn;

	handleExtraDecompressPointer(insn, sizeReg);

	const auto [tmpReg, offset] = handleStackArgumentLoad(insn, sizeReg);
	INSN_ASSERT(offset == 0x10);

	if (tmpReg != typeArgReg) {
		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(0).reg == typeArgReg);
		INSN_ASSERT(insn.ops(1).reg == tmpReg);
		++insn;
	}
	fnInfo->typeArgumentReg = typeArgReg;
	// as of now, track only function parameters, so clear the type argument register as if it is freed
	fnInfo->State()->ClearRegister(fnInfo->typeArgumentReg);

	INSN_ASSERT(insn.address() == contAddr);
	if (insn.id() == ARM64_INS_CBNZ && ToCapstoneReg(insn.ops(0).reg) == typeArgLenReg) {
		// function also contains type parameters with "extends"
		//   if (typeArgLen == 0) typeArg_final = from_PP
		//   else typeArg_final = typeArg
		const auto elseAddr = insn.ops(1).imm;
		++insn;

		const auto objPoolInstr = getObjectPoolInstruction(insn);
		INSN_ASSERT(objPoolInstr.item.ValueTypeId() == dart::kTypeArgumentsCid);
		// TODO: make this function type parameter to extends from this value
		//objPoolInstr.item.Get<VarTypeArgument>();
		fnInfo->State()->ClearRegister(objPoolInstr.dstReg);

		// A normal control-flow branch can follow this load when the function
		// has no type-parameter extends path. Preserve the unresolved type fact
		// and let the outer analyzer consume the ordinary instruction stream.
		if (!insn.IsBranch()) {
			fnInfo->State()->ClearRegister(fnInfo->typeArgumentReg);
			return;
		}

		INSN_ASSERT(insn.IsBranch());
		const auto contAddr = insn.ops(0).imm;
		++insn;

		INSN_ASSERT(elseAddr == insn.address());
		INSN_ASSERT(insn.id() == ARM64_INS_MOV);
		INSN_ASSERT(insn.ops(1).reg == typeArgReg);
		const auto finalTypeArgReg = A64::Register{ insn.ops(0).reg };
		INSN_ASSERT(finalTypeArgReg == objPoolInstr.dstReg);
		++insn;

		INSN_ASSERT(contAddr == insn.address());
		fnInfo->typeArgumentReg = finalTypeArgReg;
	}

	// as of now, track only function parameters, so clear the type argument register as if it is freed
	fnInfo->State()->ClearRegister(fnInfo->typeArgumentReg);
}

void FunctionAnalyzer::handleVariableInitialization(AsmIterator& insn)
{
	while (insn.address() != firstJumpBackTarget) {
		if (InsnMarker marker(insn); processFrameSlotInstr(insn))
			break;
		auto il = processLoadValueInstr(insn);
		if (!il)
			break;
		fnInfo->State()->SetRegister(il->dstReg, il->val.Value());
		fnInfo->Vars()->pending_ils.push_back(std::move(il));
	}
}

#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
void FunctionAnalyzer::handleClosureContext(AsmIterator& insn, arm64_reg firstParamReg)
{
	if (!(dartFn->IsClosure() && insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == AOT_Closure_context_offset - dart::kHeapObjectTag))
		return;

	const auto arg1Reg = [&] {
		if (fnInfo->params.numFixedParam > 0) {
			return fnInfo->params[0].valReg;
		}
		else {
			// closure without saving function arguments
			INSN_ASSERT(fnInfo->params.empty());
			return A64::Register{ firstParamReg };
		}
	}();

	INSN_ASSERT(A64::Register{ insn.ops(1).mem.base } == arg1Reg);
	const auto contextReg = ToCapstoneReg(insn.ops(0).reg);
	++insn;

	handleDecompressPointer(insn, contextReg);
	fnInfo->closureContextReg = contextReg;
	// as of now, track only function parameters, so clear the context register as if it is freed
	fnInfo->State()->ClearRegister(fnInfo->closureContextReg);

	if (const auto store = handleStoreLocal(insn, contextReg))
		fnInfo->closureContextLocalOffset = store->fpOffset;
}

void FunctionAnalyzer::handleDelayedTypeArguments(AsmIterator& insn, arm64_reg firstParamReg)
{
	if (!dartFn->IsClosure())
		return;

	const auto save_ins = insn.Current();

	const auto arg1Reg = [&] {
		//int32_t stack_offset = 0;
		arm64_reg a1reg = ARM64_REG_INVALID;
		if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp == dartFn->FirstParamOffset()) {
			//stack_offset = insn.ops(1).mem.disp;
			a1reg = insn.ops(0).reg;
			++insn;
		}
		if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == AOT_Closure_delayed_type_arguments_offset - dart::kHeapObjectTag) {
			if (a1reg != ARM64_REG_INVALID) {
				// TODO: calculate a number of function parameter
				return A64::Register{ a1reg };
			}
			else if (fnInfo->params.numFixedParam > 0) {
				return fnInfo->params[0].valReg;
			}
			else {
				// closure without saving function arguments
				INSN_ASSERT(fnInfo->params.empty());
				return A64::Register{ firstParamReg };
			}
		}
		return A64::Register{};
	}();

	if (arg1Reg.IsSet() && A64::Register{ insn.ops(1).mem.base } == arg1Reg) {
		fnInfo->State()->SetRegister(arg1Reg, fnInfo->Vars()->ValParam(0));
		const auto delayedTypeArgReg = ToCapstoneReg(insn.ops(0).reg);
		++insn;

		handleDecompressPointer(insn, delayedTypeArgReg);

#ifdef NO_METHOD_EXTRACTOR_STUB
		// in this commit, THR::empty_type_arguments is introduced and used here
		INSN_ASSERT(insn.id() == ARM64_INS_LDR);
		INSN_ASSERT(insn.ops(1).mem.base == CSREG_DART_THR && insn.ops(1).mem.disp == dart::Thread::empty_type_arguments_offset());
		A64::Register emptyTypeArgReg = insn.ops(0).reg;
		++insn;
#else
		auto ppEmptyTypeArg = getObjectPoolInstruction(insn);
		INSN_ASSERT(ppEmptyTypeArg.IsSet());
		INSN_ASSERT(ppEmptyTypeArg.item.ValueTypeId() == dart::kTypeArgumentsCid);
		A64::Register emptyTypeArgReg = ppEmptyTypeArg.dstReg;
#endif

		INSN_ASSERT(insn.id() == ARM64_INS_CMP);
		INSN_ASSERT(ToCapstoneReg(insn.ops(0).reg) == delayedTypeArgReg);
		INSN_ASSERT(A64::Register{ insn.ops(1).reg } == emptyTypeArgReg);
		fnInfo->State()->ClearRegister(emptyTypeArgReg);
		++insn;

		INSN_ASSERT(fnInfo->typeArgumentReg.IsSet());
		if (insn.IsBranch(ARM64_CC_NE)) {
			// handle type argument from ArgumentsDescriptor and Closure
			const auto neAddr = insn.ops(0).imm;
			++insn;

			// if (delayedTypeArg == nullTypeArg)
			//   tmp = typeArg_from_ArgsDesc
			INSN_ASSERT(insn.id() == ARM64_INS_MOV);
			INSN_ASSERT(A64::Register{ insn.ops(1).reg } == fnInfo->typeArgumentReg);
			const auto tmpReg = insn.ops(0).reg;
			fnInfo->State()->ClearRegister(tmpReg);
			++insn;

			if (insn.address() != neAddr) {
				INSN_ASSERT(insn.IsBranch());
				const auto contAddr = insn.ops(0).imm;
				++insn;

				INSN_ASSERT(insn.address() == neAddr);

				INSN_ASSERT(insn.id() == ARM64_INS_MOV);
				INSN_ASSERT(insn.ops(1).reg == delayedTypeArgReg);
				INSN_ASSERT(insn.ops(0).reg == tmpReg);
				++insn;

				INSN_ASSERT(insn.address() == contAddr);
			}
			// tmpReg holds the type arguments of either the arguments descriptor or the closure
			fnInfo->typeArgumentReg = tmpReg;
		}
		else {
			INSN_ASSERT(insn.IsBranch(ARM64_CC_EQ));
			const auto contAddr = insn.ops(0).imm;
			++insn;

			INSN_ASSERT(insn.id() == ARM64_INS_MOV);
			INSN_ASSERT(insn.ops(1).reg == delayedTypeArgReg);
			INSN_ASSERT(A64::Register{ insn.ops(0).reg } == fnInfo->typeArgumentReg);
			++insn;

			INSN_ASSERT(insn.address() == contAddr);
		}

		// as of now, track only function parameters, so clear the type argument register as if it is freed
		fnInfo->State()->ClearRegister(fnInfo->typeArgumentReg);
	}
	else {
		insn.SetCurrent(save_ins);
	}
}
#endif

void FunctionAnalyzer::handleParameterMovesAndStores(AsmIterator& insn)
{
	const auto valueIn = [&](A64::Register reg) -> VarValue* {
		if (auto* val = fnInfo->State()->GetValue(reg))
			return val;
		const auto& params = fnInfo->params.params;
		const auto param = std::ranges::find(params, reg, &FnParamInfo::paramReg);
		return param != params.end() ? fnInfo->Vars()->ValParam((int)(param - params.begin())) : nullptr;
	};

	// before CheckStackOverflow, there might be loading paramters into registers and storing some register to local stack
	// the parameter might be loaded to a register
	while (insn.address() != firstJumpBackTarget && insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp > 0) {
		const auto dst_reg = insn.ops(0).reg;
		const auto offset = insn.ops(1).mem.disp;
		// A caller that passes every parameter on the stack pushes them in declaration order,
		// so the slot right above the saved fp and lr holds the last one.
		const int paramIdx = dartFn->NumParam() - 1 - (offset - (int)sizeof(void*) * 2) / (int)sizeof(void*);
		if (paramIdx < 0)
			break;
		++insn;
		if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.base == dst_reg && insn.ops(1).mem.disp > 0) {
			// load parameter to load a object field
			// TODO: it might be load this object field to a register
			--insn;
			break;
		}
		fnInfo->State()->SetRegister(dst_reg, fnInfo->Vars()->ValParam(paramIdx));
	}
	handleVariableInitialization(insn);

	while (true) {
		bool progressed = false;

		// moving registers (support short-lived tmp shuffle chains in prologue)
		while (insn.address() != firstJumpBackTarget && isRegisterMove(insn)) {
			const A64::Register srcReg = insn.ops(1).reg;
			const A64::Register dstReg = insn.ops(0).reg;
			auto* val = valueIn(srcReg);
			if (val == nullptr)
				break;
			fnInfo->State()->ClearRegister(srcReg);
			fnInfo->State()->SetRegister(dstReg, val);
			++insn;
			progressed = true;
		}

		// the value might be saved to stack as if it is a local variable but with fixed negative offset from FP
		while (const auto store = handleStoreLocal(insn)) {
			progressed = true;

			const auto srcReg = store->srcReg;
			if (fnInfo->typeArgumentReg == srcReg)
				fnInfo->typeArgumentLocalOffset = store->fpOffset;
			else if (auto* val = valueIn(srcReg))
				fnInfo->State()->SetLocal(store->fpOffset, val);
			// unknown spill source: gracefully degrade and continue.
		}

		if (!progressed)
			break;
	}
}

void FunctionAnalyzer::setFinalParameterLocations()
{
	const auto ensureParamInfoSize = [&](int idx) {
		while (fnInfo->params.NumParam() <= idx) {
			fnInfo->params.add(FnParamInfo{});
		}
	};
	// clear all valRegs in param first
	for (auto& param : fnInfo->params.params) {
		param.valReg = A64::Register{};
		param.localOffset = 0;
	}
	const auto& local_vars = fnInfo->State()->local_vars;
	for (auto i = 0; i < local_vars.size(); i++) {
		const auto local = local_vars[i];
		if (local && local->RawTypeId() == VarValue::Parameter) {
			const auto idx = local->AsParam()->idx;
			ensureParamInfoSize(idx);
			fnInfo->params[idx].localOffset = AnalyzingState::indexToLocalOffset(i);
		}
	}
	auto& regs = fnInfo->State()->regs;
	for (auto i = 0; i < A64::Register::kNumberOfRegisters; i++) {
		if (regs[i] && regs[i]->RawTypeId() == VarValue::Parameter) {
			const auto idx = regs[i]->AsParam()->idx;
			ensureParamInfoSize(idx);
			fnInfo->params[idx].valReg = A64::Register::Value{ i };
		}
	}
}

std::unique_ptr<SetupParametersInstr> FunctionAnalyzer::processPrologueParametersInstr(AsmIterator& insn, uint64_t endPrologueAddr)
{
	// reversing of PrologueBuilder::BuildPrologue() which compose of 3 functions
	// - PrologueBuilder::BuildParameterHandling()
	//   - fixed parameters
	//   - optional parameters (positional or named)
	// - PrologueBuilder::BuildClosureContextHandling()
	// - PrologueBuilder::BuildTypeArgumentsHandling()
	// this function is only called at prologue state
	// some variable initialization might be inserted into between prologue instructions.
	//   these ILs will be appended after Prologue IL even the assembly is before the prologue ends, except for those at its start
	// Note: with method extractors optmization (since Dart 3.4), arguments might pass via registers (R1, R2, R3).
	//   now, only see in closure and async method.
	// since Dart 3.5, compiler does not generate decompress pointer instruction for small int (such as parameter count)
	auto optionalParamCntReg = ARM64_REG_INVALID;
	auto firstParamReg = ARM64_REG_INVALID;
	InsnMarker marker(insn);

	// initialize synthetic :suspend_state
	// it might be async or sync* function e.g. https://github.com/flutter/flutter/blob/3.16.5/packages/flutter/lib/src/widgets/overlay.dart#L305
	// ref: compiler/backend/flow_graph_compiler_arm64.cc - FlowGraphCompiler::EmitPrologue()
	const bool needSuspendState = [&] {
		if (insn.id() == ARM64_INS_STUR && insn.ops(0).reg == CSREG_DART_NULL && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp == -8) {
			++insn;
			return true;
		}
		return false;
	}();

	if (needSuspendState) {
		// very rare case, initialization here
		if (insn.id() == ARM64_INS_MOV && insn.ops(1).reg == CSREG_DART_NULL) {
			auto item = VarItem{ VarStorage::Immediate, new VarNull() };
			fnInfo->Vars()->pending_ils.push_back(std::make_unique<LoadValueInstr>(AddrRange(insn.address(), insn.NextAddress()), A64::Register{insn.ops(0).reg}, std::move(item)));
			++insn;
		}

		// saving function parameters is needed only for async function or optional parameters
		// When there is an optional parameter, ArgumentDescriptor (r4) is always used for determining the number of optional parameters by
		//   number_of_optional_params = ArgumentsDescriptor.count - number_of_fixed_params
		// In case of async without optional parameters, the number of optional parameters is set by mov instruction
		//   number_of_optional_params (r0) = 0
		// but async function prologue might use ArgumentsDescriptor when a TypeArgument is needed
		if (insn.IsMovz() && insn.ops(1).imm == 0) {
			// async function without optional parameters
			optionalParamCntReg = insn.ops(0).reg;
			++insn;
		}
		// async function returns Future<R> template
		//   there is also a case when setting fixed param count to 0 and using ArgumentsDescriptor (mov x1, x4)
		//   e.g. package:flutter/src/foundation/_isolates_io.dart (compute function)
		//   e.g. package:flutter/src/services/platform_channel.dart (compute MethodChannel::_invokeMethod)

		handleParameterRegisters(insn);
	}
	else {
		handleParameterRegisters(insn);

		if (dartFn->IsClosure()) {
			handleVariableInitialization(insn);

			// if no saving function arguments (no optional parameter), a first argument MUST be loaded first.
			if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp > 0) {
				if (insn.ops(1).mem.disp != dartFn->FirstParamOffset())
					return nullptr;
				firstParamReg = insn.ops(0).reg;
				fnInfo->State()->SetRegister(A64::Register{ insn.ops(0).reg }, fnInfo->Vars()->ValParam(0));
				++insn;
			}
		}
	}

	// ArgumentsDescriptor is Dart array. Memory Layout
	// - TaggedObject (8 bytes)
	// - Array Type Arguments (Compress pointer 4 bytes), Array Length (Smi 4 bytes)
	// - ArgumentsDescriptor
	//   - type arguments length (Smi 4 bytes)
	//   - count (Smi 4 bytes)
	//   - size (Smi 4 bytes)
	//   - positional count (Smi 4 bytes)
	//   - first named param (String and argument index)
	// load a number of parameters from ArgumentDescriptor (X0) to first free register (X1)
	const auto argsDescReg = [&] {
		auto argsDescReg = ARM64_REG_INVALID;
		if (fnInfo->State()->GetValue(CSREG_ARGS_DESC) == nullptr) {
			if (const auto store = handleStoreLocal(insn, CSREG_ARGS_DESC)) {
				// save ArgumentsDescriptor to stack
				fnInfo->State()->SetLocal(store->fpOffset, fnInfo->Vars()->ValArgsDesc());
				argsDescReg = CSREG_ARGS_DESC;
			}

			if (insn.id() == ARM64_INS_MOV && insn.ops(1).reg == CSREG_ARGS_DESC) {
				// some function might use ARM64_REG_X1 even ARM64_REG_X0 is free
				argsDescReg = insn.ops(0).reg;
				//INSN_ASSERT(argsDescReg == ARM64_REG_X0 || argsDescReg == ARM64_REG_X1);
				++insn;
			}
			else if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.base == CSREG_ARGS_DESC) {
				//std::cout << std::format("  !!! use ArgsDesc directory without moving !!! at {:#x}\n", insn.address());
				argsDescReg = CSREG_ARGS_DESC;
			}
			if (argsDescReg != ARM64_REG_INVALID)
				fnInfo->State()->SetRegister(argsDescReg, fnInfo->Vars()->ValArgsDesc());
		}
		return argsDescReg;
	}();

	if (argsDescReg == ARM64_REG_INVALID && !needSuspendState && !dartFn->IsClosure() && fnInfo->params.empty())
		return nullptr;

	int fixedParamCnt = 0;
	auto paramCntReg = ARM64_REG_INVALID;
	// PrologueBuilder::BuildParameterHandling()
	// it is used only when there is/are optional parameter(s) in a function arguments
	if (optionalParamCntReg == ARM64_REG_INVALID && argsDescReg != ARM64_REG_INVALID) {
		if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.base == argsDescReg && insn.ops(1).mem.disp == AOT_ArgumentsDescriptor_count_offset - dart::kHeapObjectTag)
		{
			paramCntReg = ToCapstoneReg(insn.ops(0).reg);
			++insn;

			// the value is Smi object. so decompress pointer instruction is generated automatically even it is not needed.
			handleExtraDecompressPointer(insn, paramCntReg);

			// == positional (fixed) parameters
			// if there is a positional parameter, the number of optional parameters is calculated first.
			// else paramCnt is also the number of optional parameters
			if (insn.id() == ARM64_INS_SUB && insn.ops(1).reg == paramCntReg) {
				fixedParamCnt = (int)insn.ops(2).imm >> dart::kSmiTagShift;
				fnInfo->params.numSubtractedFixedParam = fixedParamCnt;
				optionalParamCntReg = insn.ops(0).reg;
				++insn;
			}
		}
	}

	if (optionalParamCntReg != ARM64_REG_INVALID) {
		handleFixedParameters(insn, optionalParamCntReg, fixedParamCnt);
	}

	if (argsDescReg != ARM64_REG_INVALID) {
		// both optional positional parameter and named parameter cannot be used in a function declaration
		// optional positional parameter always start with CMP instruction
		if (insn.id() == ARM64_INS_CMP) {
			// if no fixed parameter, paramCnt is optionalParamCnt
			handleOptionalPositionalParameters(insn, fixedParamCnt > 0 ? optionalParamCntReg : paramCntReg);
			for (int i = fnInfo->params.numFixedParam, position = fixedParamCnt - (fnInfo->params.implicitParamName ? 1 : 0); i < fnInfo->params.NumParam(); i++)
				fnInfo->params[i].position = position++;
		}
		else {
			handleOptionalNamedParameters(insn, paramCntReg);
			const int numFixedParam = fnInfo->params.numFixedParam;
			if (const auto lastFixedPosition = numFixedParam > 0 ? fnInfo->params[numFixedParam - 1].position : -1)
				for (int i = numFixedParam; i < fnInfo->params.NumParam(); i++)
					fnInfo->params[i].position = *lastFixedPosition + 1 + i - numFixedParam;
		}
	}

	// saved parameter in stack might be loaded back to the register
	while (insn.address() != firstJumpBackTarget && insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.base == CSREG_DART_FP) {
		fnInfo->State()->SetRegister(insn.ops(0).reg, fnInfo->State()->GetLocal(insn.ops(1).mem.disp));
		++insn;
	}

	if (argsDescReg != ARM64_REG_INVALID) {
#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
		// PrologueBuilder::BuildClosureContextHandling()
		// TODO: Dart 3.13 replaced Closure's fixed context_offset with a variable-length
		// elements[] region, so this fixed-offset analysis no longer applies. Disabled for now.
		handleClosureContext(insn, firstParamReg);
#endif
		// TypeArgument from Arguments Descriptor might be used
		handleArgumentsDescriptorTypeArguments(insn);
	}

	if (endPrologueAddr != 0 && insn.address() < endPrologueAddr)
		handleVariableInitialization(insn);

#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
	// TODO: Dart 3.13 moved the delayed type arguments into Closure's elements[]; the old
	// fixed AOT_Closure_delayed_type_arguments_offset is gone. Disabled for now.
	handleDelayedTypeArguments(insn, firstParamReg);
#endif

	if (insn.address() < endPrologueAddr)
		handleParameterMovesAndStores(insn);
	setFinalParameterLocations();

	if (insn.Current() == marker.Insn())
		return nullptr;

	return std::make_unique<SetupParametersInstr>(insn.Wrap(marker.Take()), &fnInfo->params);
}

#endif // NO_CODE_ANALYSIS
