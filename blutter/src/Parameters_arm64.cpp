#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

static inline void handleDecompressPointer(AsmIterator& insn, arm64_reg reg) {
	INSN_ASSERT(insn.id() == ARM64_INS_ADD);
	INSN_ASSERT(insn.ops(0).reg == insn.ops(1).reg && insn.ops(0).reg == reg);
	INSN_ASSERT(insn.ops(2).reg == CSREG_DART_HEAP && insn.ops(2).shift.value == 32);
	++insn;
}

static inline void handleExtraDecompressPointer(AsmIterator& insn, arm64_reg reg) {
	if (insn.id() != ARM64_INS_ADD) return;
	if (!(insn.ops(0).reg == insn.ops(1).reg && insn.ops(0).reg == reg)) return;
	if (!(insn.ops(2).reg == CSREG_DART_HEAP && insn.ops(2).shift.value == 32)) return;
	++insn;
}

StoreLocalResult FunctionAnalyzer::handleStoreLocal(AsmIterator& insn, arm64_reg expected_src_reg)
{
	arm64_reg srcReg = ARM64_REG_INVALID;
	int offset = 0;
	auto saved_ins = insn.Current();

	const auto strWithRegOffset = [&] {
		const auto tmpReg = insn.ops(0).reg;
		++insn;
		if (insn.id() == ARM64_INS_STR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.index == tmpReg &&
			(expected_src_reg == ARM64_REG_INVALID || expected_src_reg == insn.ops(0).reg))
		{
			srcReg = insn.ops(0).reg;
			++insn;
		}
		else {
			offset = 0;
		}
	};

	if (fnInfo->stackSize > 0x100 && insn.id() == ARM64_INS_MOVN) {
		offset = insn.ops(1).imm << insn.ops(1).shift.value;
		offset = ~offset;
		// Dart use movn for setting offset only if the offset is less than -0x100
		if (offset < -0x100)
			strWithRegOffset();
	}
	else if (fnInfo->stackSize > 0x200 && insn.id() == ARM64_INS_ORR && insn.ops(1).reg == ARM64_REG_XZR && insn.ops(2).type == ARM64_OP_IMM) {
		offset = insn.ops(2).imm;
		if (offset <= 0x200)
			strWithRegOffset();
	}
	else if (insn.id() == ARM64_INS_STUR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp < 0 &&
		(expected_src_reg == ARM64_REG_INVALID || expected_src_reg == insn.ops(0).reg))
	{
		srcReg = insn.ops(0).reg;
		offset = insn.ops(1).mem.disp;
		++insn;
	}

	if (offset == 0) {
		insn.SetCurrent(saved_ins);
	}
	return StoreLocalResult{ srcReg, offset };
}

void FunctionAnalyzer::handlePrologue(AsmIterator& insn, uint64_t endPrologueAddr)
{
	{
		auto ilEnter = processEnterFrameInstr(insn);
		if (!ilEnter) {
			// no EnterFrame at a beginning of function. likely to be leaf function.
			// TODO:
			addParametersReadAtEntry(insn);
			return;
		}
		fnInfo->AddIL(std::move(ilEnter));
	}

	{
		auto ilAlloc = processAllocateStackInstr(insn);
		if (!ilAlloc) {
			// no local variable (very rare)
			addParametersReadAtEntry(insn);
			return;
		}
		fnInfo->AddIL(std::move(ilAlloc));
	}

	bool hasPrologue = false;
	if (fnInfo->stackSize) {
		// prologue for processing function arguments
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
				hasPrologue = true;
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
	}

	// below check is very useful for checking analyzing prologue because it is correct in most case
	if (hasPrologue && endPrologueAddr != 0 && endPrologueAddr != insn.address()) {
		//std::cerr << std::format("endPrologueAddr != insn.address(), {:#x} != {:#x}\n", endPrologueAddr, insn.address());
	}

	// Dart always check stack overflow if allocating stack instruction is emitted
	auto ilStack = processCheckStackOverflowInstr(insn);
	if (ilStack) {
		fnInfo->AddIL(std::move(ilStack));
	}
}

enum FunctionVarTypeId : int32_t {
	// for copying named parameters
	VtNameBegin = -100,
	VtNameParamName,
	//VtNameCurrParamPos,
	VtNameCurrParamPosSmi,
	VtNameCurrParamOffset,
	vtNameArgIdx,
	VtNameEnd,
};

std::tuple<A64::Register, A64::Register> FunctionAnalyzer::unboxParam(AsmIterator& insn, A64::Register expectedSrcReg)
{
	A64::Register srcReg;
	A64::Register dstReg;

	//dart::Double::value_offset();
	if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == AOT_Double_value_offset - dart::kHeapObjectTag) {
		// extract value from Double object
		dstReg = A64::Register{ insn.ops(0).reg };
		if (!dstReg.IsDecimal())
			return { A64::Register{}, A64::Register{} };
		srcReg = A64::Register{ insn.ops(1).mem.base };
		if (expectedSrcReg.IsSet() && expectedSrcReg != srcReg)
			return { A64::Register{}, A64::Register{} };
		++insn;
	}
	else {
		auto il = processLoadInt32FromBoxOrSmiInstrFromSrcReg(insn, expectedSrcReg);
		if (!il)
			return { A64::Register{}, A64::Register{} };
		// unbox from srcReg to dstReg
		srcReg = il->srcObjReg;
		dstReg = il->dstReg;
	}

	return { dstReg, srcReg };
}

void FunctionAnalyzer::handleFixedParameters(AsmIterator& insn, arm64_reg paramCntReg, int paramCnt)
{
	if (paramCnt == 0)
		paramCnt = INT_MAX;
	// to get the positional parameter, the pointer is calculated from FP by skipping all optional parameter (with previous calculation)
	// then, load the parameter with LDR instruction with offset same as normal function parameter.
	for (auto i = 0; i < paramCnt; i++) {
		// A function doesn't load the fixed parameters it doesn't use.
		if (insn.id() != ARM64_INS_ADD)
			break;
		INSN_ASSERT(insn.ops(1).reg == CSREG_DART_FP);
		// shift only 2 because the number of parameter is Smi (tagged)
		INSN_ASSERT(ToCapstoneReg(insn.ops(2).reg) == paramCntReg && insn.ops(2).ext == ARM64_EXT_SXTW && insn.ops(2).shift.value == 2);
		const auto tmpReg = insn.ops(0).reg;
		++insn;

		INSN_ASSERT(insn.id() == ARM64_INS_LDR);
		//INSN_ASSERT(insn.ops(0).reg == tmpReg); // ops[0] might be decimal
		INSN_ASSERT(insn.ops(1).mem.base == tmpReg);
		const auto valReg = insn.ops(0).reg;
		const int slot = (int)(insn.ops(1).mem.disp / sizeof(void*));
		++insn;

		fnInfo->State()->ClearRegister(tmpReg);
		auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
		fnInfo->State()->SetRegister(valReg, val);

		// the parameter value might be saved to stack as if it is a local variable but with fixed negative offset from FP
		const auto storeRes = handleStoreLocal(insn, valReg);
		if (storeRes.fpOffset != 0) {
			fnInfo->State()->SetLocal(storeRes.fpOffset, val);
		}

		fnInfo->params.add(FnParamInfo{ valReg, storeRes.fpOffset });
		// Counted past the optional arguments, the last fixed parameter is in slot 2, above the saved fp and lr.
		if (paramCnt != INT_MAX)
			fnInfo->params.back().position = paramCnt + 1 - slot - (fnInfo->params.implicitParamName ? 1 : 0);
		else
			fnInfo->params.back().stackSlot = slot;
	}

	fnInfo->params.numFixedParam = fnInfo->params.NumParam();
	// TODO:
	// there is a case a function cannot matching pattern. so num fixed param is 0 even it is not
	if (!dartFn->IsStatic() && !dartFn->IsClosure() && fnInfo->params.numFixedParam > 0 && (!fnInfo->params[0].position || *fnInfo->params[0].position < 0)) {
		// class method. first parameter is "this"
		fnInfo->params[0].name = "this";
		fnInfo->params[0].type = dartFn->Class().DeclarationType(); // TODO: class with type arguments (generic class)
	}
	else if (dartFn->IsExtensionInstanceGetter() && fnInfo->params.numFixedParam > 0) {
		fnInfo->params[0].name = "this";
	}
}

// Only unboxed optional parameters have a type.
// An immediate int default is the number itself for those, and a Smi, twice the number, for others.
static void setDefaultValue(FnParamInfo& param, std::unique_ptr<VarValue> value)
{
	if (value->RawTypeId() == dart::kIntegerCid && static_cast<VarInteger&>(*value).intTypeId == VarValue::NativeInt)
		static_cast<VarInteger&>(*value).intTypeId = param.type != nullptr ? dart::kMintCid : dart::kSmiCid;
	param.val = std::move(value);
}

void FunctionAnalyzer::handleOptionalPositionalParameters(AsmIterator& insn, arm64_reg optionalParamCntReg)
{
	// basically, it is a loop of checking a number of parameter and loading values
	// if num_param < 1 (cmp and b.lt)
	//   jmp to all default values
	// if num_param < 2
	//   load first param and default values
	// ...
	//   all params are passed and load them
	// jmp to storing to stack
	// load all default values
	int i = 0;
	std::vector<int64_t> missingBranchTargets;
	while (insn.id() == ARM64_INS_CMP) {
		INSN_ASSERT(ToCapstoneReg(insn.ops(0).reg) == optionalParamCntReg);
		INSN_ASSERT(insn.ops(1).imm == (i + 1) << 1);
		++insn;

		if (insn.IsBranch(ARM64_CC_GE)) {
			// special case. parameters are not used.
			const auto defaultValueTarget = insn.ops(0).imm;
			INSN_ASSERT(defaultValueTarget == insn.NextAddress());
			for (const auto missingTarget : missingBranchTargets) {
				INSN_ASSERT(missingTarget == defaultValueTarget);
			}
			missingBranchTargets.clear();
			++insn;
			break;
		}

		INSN_ASSERT(insn.IsBranch(ARM64_CC_LT));
		const auto defaultValueTarget = insn.ops(0).imm;
		missingBranchTargets.push_back(defaultValueTarget);
		++insn;

		// parameter might not be used and no loading value
		if (insn.id() == ARM64_INS_ADD && insn.ops(1).reg == CSREG_DART_FP) {
			// shift only 2 because the number of parameter is Smi (tagged)
			INSN_ASSERT(ToCapstoneReg(insn.ops(2).reg) == optionalParamCntReg && insn.ops(2).ext == ARM64_EXT_SXTW && insn.ops(2).shift.value == 2);
			const auto tmpReg = insn.ops(0).reg;
			++insn;

			// LDUR is used when offset is negative
			INSN_ASSERT(insn.id() == ARM64_INS_LDR || insn.id() == ARM64_INS_LDUR);
			//INSN_ASSERT(insn.ops(0).reg == tmpReg); // ops[0] might be decimal
			INSN_ASSERT(insn.ops(1).mem.base == tmpReg && insn.ops(1).mem.disp == 8 * (1 - i));
			const auto valReg = insn.ops(0).reg;
			fnInfo->State()->ClearRegister(tmpReg);
			auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
			fnInfo->State()->SetRegister(valReg, val);
			fnInfo->params.add(FnParamInfo{ A64::Register{ valReg } });
			++insn;

			// the parameter value might be saved to stack as if it is a local variable but with fixed negative offset from FP
			const auto storeRes = handleStoreLocal(insn, valReg);
			if (storeRes.fpOffset != 0) {
				fnInfo->State()->SetLocal(storeRes.fpOffset, val);
			}
		}
		else {
			fnInfo->params.add(FnParamInfo{});
		}

		++i;
	}

	if (!missingBranchTargets.empty()) {
		// all params are passed
		while (true) {
			// might unbox parameters (int, double) to native value
			const auto& [dstReg, srcReg] = unboxParam(insn);
			if (!dstReg.IsSet())
				break;

			auto val = fnInfo->State()->MoveRegister(dstReg, srcReg);
			INSN_ASSERT(val);
			auto& param = fnInfo->params[val->AsParam()->idx];
			param.type = app.TypeDb()->Get(dstReg.IsDecimal() ? dart::kDoubleCid : app.DartIntCid());
			param.valReg = dstReg;
		}

		// might be moved to another register
		while (!insn.IsBranch()) {
			INSN_ASSERT(insn.id() == ARM64_INS_MOV);
			INSN_ASSERT(insn.ops(0).type == ARM64_OP_REG && insn.ops(1).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_NULL);
			const auto srcReg = A64::Register{ insn.ops(1).reg };
			auto valParam = fnInfo->State()->MoveRegister(insn.ops(0).reg, srcReg);
			INSN_ASSERT(valParam);
			++insn;
		}
		const auto storingBranchTarget = insn.ops(0).imm;
		++insn;

		// skip branches that only for missing some parameters to missing all parameters
		while (insn.address() != missingBranchTargets.front()) {
			++insn;
		}

		// default values (missing all parameters branch)
		// it is difficult to check dstReg without optParam2 variable because
		//   there might moving register after loading default value
		// the proper way is another state for this branch
		std::vector<FnParamInfo> optParams2;
		while (insn.address() < storingBranchTarget) {
			// might be load from PP, mov from constant, mov for moving register
			auto ilValue = processLoadValueInstr(insn);
			if (ilValue) {
				optParams2.push_back(FnParamInfo{ ilValue->dstReg, ilValue->val.TakeValue() });
			}
			else if (insn.id() == ARM64_INS_MOV) {
				// moving register
				INSN_ASSERT(insn.ops(0).type == ARM64_OP_REG && insn.ops(1).type == ARM64_OP_REG);
				const auto srcReg = A64::Register{ insn.ops(1).reg };
				auto itr = std::find_if(optParams2.begin(), optParams2.end(), [&](auto const& param) { return param.valReg == srcReg; });
				INSN_ASSERT(itr != optParams2.end());
				itr->valReg = A64::Register{ insn.ops(0).reg };
				++insn;
			}
			else {
				FATAL("unexpected instruction");
			}
		}

		INSN_ASSERT(optParams2.size() <= fnInfo->params.NumOptionalParam());
		// Note: optParams2 MUST be ordered same as previous steps but some parameter might have no default value (required or unused)
		for (int i = fnInfo->params.numFixedParam, j = 0; i < fnInfo->params.NumParam(); i++) {
			if (fnInfo->params[i].valReg.IsSet()) {
				INSN_ASSERT(fnInfo->State()->GetValue(optParams2[j].valReg)->AsParam()->idx == i);
				INSN_ASSERT(j < optParams2.size());
				setDefaultValue(fnInfo->params[i], std::move(optParams2[j].val));
				j++;
			}
		}

		while (true) {
			const auto storeRes = handleStoreLocal(insn);
			if (storeRes.fpOffset == 0)
				break;
			auto val = fnInfo->State()->GetValue(storeRes.srcReg);
			INSN_ASSERT(val);
			INSN_ASSERT(val && val->RawTypeId() == VarValue::Parameter);
			fnInfo->State()->SetLocal(storeRes.fpOffset, val);
		}
	}
}

void FunctionAnalyzer::handleOptionalNamedParameters(AsmIterator& insn, arm64_reg paramCntReg)
{
	// check for named parameters case
	// load the first named parameter name from ArgumentsDescriptor (generated code uses constant for access first named parameter)
	if (!(insn.id() == ARM64_INS_LDUR && fnInfo->State()->GetValue(insn.ops(1).mem.base) == fnInfo->Vars()->ValArgsDesc() && insn.ops(1).mem.disp >= AOT_ArgumentsDescriptor_first_named_entry_offset - dart::kHeapObjectTag))
		return;

	VarValue valNameParamName(VtNameParamName);
	//VarValue valNameCurrParamPos(VtNameCurrParamPos);
	VarValue valNameCurrParamPosSmi(VtNameCurrParamPosSmi);
	VarValue valNameCurrParamOffset(VtNameCurrParamOffset);
	VarValue valNameArgIdx(vtNameArgIdx);

	// names of the optional parameters are alphabetically sorted
	// so the order might not be same as written code
	int nameParamCnt = 0; // count only non-required named parameter
	bool isLastName = false;

	// load named parameter value (name or position) from ArgumentsDescriptor with currParamOffset variable
	// return -1 if it is not loaded ArgumentsDescriptor
	const auto loadNamedParamValue = [&](int expectedOffset, VarValue* val) {
		// first instruction must be "add dstReg, offsetReg, #offset"
		if (insn.id() == ARM64_INS_ADD && fnInfo->State()->GetValue(insn.ops(1).reg) == &valNameCurrParamOffset) {
			const auto offset = (int)insn.ops(2).imm;
			if (offset == expectedOffset) {
				const auto tmpReg = insn.ops(0).reg;
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_ADD);
				INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).reg) == fnInfo->Vars()->ValArgsDesc());
				INSN_ASSERT(insn.ops(2).reg == tmpReg && insn.ops(2).ext == ARM64_EXT_SXTW && insn.ops(2).shift.value == 1);
				const auto tmpReg2 = insn.ops(0).reg;
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_LDUR);
				INSN_ASSERT(insn.ops(1).mem.base == tmpReg2 && insn.ops(1).mem.disp == sizeof(void*) * 2 - dart::kHeapObjectTag);
				const auto dstReg = ToCapstoneReg(insn.ops(0).reg);
				++insn;

				handleDecompressPointer(insn, dstReg);

				fnInfo->State()->ClearRegister(tmpReg);
				fnInfo->State()->ClearRegister(tmpReg2);
				fnInfo->State()->SetRegister(dstReg, val);
			}
			return offset;
		}
		return -1;
	};

	// load named parameter value (name or position) from ArgumentsDescriptor with known offset
	// return -1 if it is not loaded ArgumentsDescriptor
	const auto loadNamedParamValueKnownOffset = [&](int expectedOffset, VarValue* val) {
		if (insn.id() == ARM64_INS_LDUR && fnInfo->State()->GetValue(insn.ops(1).mem.base) == fnInfo->Vars()->ValArgsDesc() &&
			insn.ops(1).mem.disp >= AOT_ArgumentsDescriptor_first_named_entry_offset - dart::kHeapObjectTag)
		{
			const auto name_offset = AOT_ArgumentsDescriptor_first_named_entry_offset +
				(AOT_ArgumentsDescriptor_named_entry_size * fnInfo->params.NumOptionalParam()) +
				AOT_ArgumentsDescriptor_name_offset - dart::kHeapObjectTag;

			int offset = insn.ops(1).mem.disp - name_offset;
			// there might be "required" named parameter but not used in a function
			// then, the Dart compiler skips the parameter loading to the next parameter
			while (offset >= AOT_ArgumentsDescriptor_named_entry_size) {
				fnInfo->params.add(FnParamInfo{});
				fnInfo->params.back().isRequired = true;
				offset -= AOT_ArgumentsDescriptor_named_entry_size;
			}
			if (offset == expectedOffset) {
				const auto dstReg = ToCapstoneReg(insn.ops(0).reg);
				++insn;

				handleDecompressPointer(insn, dstReg);

				fnInfo->State()->SetRegister(dstReg, val);
			}

			return offset;
		}
		return -1;
	};

	// ## loop of checking name and loading value
	// curr_param_pos = 0
	// if argsDesc[curr_param_pos].name == "name1"
	//    load argument position in stack from argsDesc[curr_param_pos].pos
	//    load param value from stack (call arguments)
	//    increment curr_param_pos
	// else
	//    load default value
	// might store value into local variable
	// ... if argsDesc[curr_param_pos].name == "name2"
	// ...
	// ## for "required" argument, there is no name check. psuedo code will be
	// load argument position in stack from argsDesc[curr_param_pos].pos
	// load param value from stack (call arguments)
	// increment curr_param_pos
	// ## the first name is handled specifically because curr_param_pos is known value
	// ## the last name is a bit different too because no need for incrementing curr_param_pos

	bool isRequired = false;
	while (!isLastName) {
		// load current parameter name from ArgumentsDescriptor
		// the load code uses fixed offset of ArgumentsDescriptor if offset is known (first parameter), 
		// if the parameter is "required", no parameter name comparison and also no default value branch
		if (nameParamCnt) {
			// load from currParamPosReg
			// 0x4128dc: lsl  x5, x2, #1            ; make Smi
			// 0x4128e0: lsl  w6, w5, #1            ; named pair index
			// 0x4128e4: add  w7, w6, #8            ; add 4 (number of values before starting of named parameters)
			// 0x4128e8: add  x16, x0, w7, sxtw #1  ; Smi to array offset
			// 0x4128ec: ldur  w8, [x16, #0xf]      ; offset 0x10 because of TaggedObject and 2 headers

			// if previous parameter is "required", only currParamPosSmi is used and updated. currParamPos is not used.
			if (!isRequired) {
				// make it be Smi
				INSN_ASSERT(insn.id() == ARM64_INS_LSL);
				INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).reg) == fnInfo->Vars()->ValCurrNumNameParam());
				INSN_ASSERT(insn.ops(2).imm == 1);
				fnInfo->State()->SetRegister(insn.ops(0).reg, &valNameCurrParamPosSmi);
				++insn;
			}

			// weird case. add 1 to currParamPosSmiReg. maybe this named parameter is not used and skip it (might be more than once).
			while (insn.id() == ARM64_INS_ADD) {
				INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).reg) == &valNameCurrParamPosSmi);
				INSN_ASSERT(insn.ops(2).imm == 2); // tagged value of 1
				fnInfo->State()->MoveRegister(insn.ops(0).reg, insn.ops(1).reg);
				++insn;
			}

			// calculate the array index of current named parameter (multiply by 2 because of name and index pair)
			INSN_ASSERT(insn.id() == ARM64_INS_LSL);
			INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).reg) == &valNameCurrParamPosSmi);
			INSN_ASSERT(insn.ops(2).imm == 1);
			fnInfo->State()->SetRegister(insn.ops(0).reg, &valNameCurrParamOffset);
			++insn;

			// calculate offset in ArgumentsDescriptor and load it (0x8 is for parameter name and 0xa is for parameter value index)
			// if a parameter is required, this instruction is for loading parameter value index
			const auto nameOffset = loadNamedParamValue(8, &valNameParamName);
			if (nameOffset == 8)
				isRequired = false;
			else if (nameOffset == 0xa)
				isRequired = true;
			else
				INSN_ASSERT(false);
		}
		else {
			// "required" might be at the first parameter
			const auto nameOffset = loadNamedParamValueKnownOffset(AOT_ArgumentsDescriptor_name_offset, &valNameParamName);
			if (nameOffset == AOT_ArgumentsDescriptor_name_offset) {
				// known offset. first non "required" name
				isRequired = false;
			}
			else if (nameOffset == AOT_ArgumentsDescriptor_position_offset) {
				isRequired = true;
			}
			else {
				INSN_ASSERT(nameOffset == -1);
				INSN_ASSERT(fnInfo->params.NumOptionalParam() > 0);
				break;
			}
		}

		// if named parameter is "required", no fetching name for comparison
		// compare the parameter name
		std::string paramName;
		int64_t nameMismatchAddr;
		if (!isRequired) {
			// get expected parameter name from PP
			const auto objPoolInstr = getObjectPoolInstruction(insn);
			INSN_ASSERT(objPoolInstr.dstReg == A64::TMP_REG);
			INSN_ASSERT(objPoolInstr.item.ValueTypeId() == dart::kStringCid);
			paramName = objPoolInstr.item.Get<VarString>()->str;

			INSN_ASSERT(insn.id() == ARM64_INS_CMP);
			INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(0).reg) == &valNameParamName && A64::Register{ insn.ops(1).reg } == objPoolInstr.dstReg);
			++insn;

			if (insn.IsBranch(ARM64_CC_EQ)) {
				// last named parameter and not used
				const auto branchTarget = insn.ops(0).imm;
				++insn;
				INSN_ASSERT(branchTarget == insn.address());
				fnInfo->params.add(FnParamInfo{ std::move(paramName) });
				++nameParamCnt;
				break;
			}

			INSN_ASSERT(insn.IsBranch(ARM64_CC_NE));
			nameMismatchAddr = insn.ops(0).imm;
			++insn;
		}
		else {
			nameMismatchAddr = 0;
		}

		// matched parameter name branch. load the value from stack.
		// Note: some parameter is not loaded at all (maybe not used)
		auto doLoadValue = false;
		if (nameParamCnt) {
			// 0x412904: add  w2, w6, #0xa
			// 0x412908: add  x16, x0, w2, sxtw #1
			// 0x41290c: ldur  w6, [x16, #0xf]
			const auto posOffset = loadNamedParamValue(0xa, &valNameArgIdx);
			if (posOffset == 0xa)
				doLoadValue = true;
			else
				INSN_ASSERT(posOffset == -1); // must not be load instruction
		}
		else {
			const auto posOffset = loadNamedParamValueKnownOffset(AOT_ArgumentsDescriptor_position_offset, &valNameArgIdx);
			if (posOffset == AOT_ArgumentsDescriptor_position_offset)
				doLoadValue = true;
			else
				INSN_ASSERT(posOffset == -1); // must not be load instruction
		}

		// loading a function argument from stack with argIdxReg
		if (doLoadValue) {
			// fetch name parameter value
			// 0x4128bc: sub  w4, w1, w2  ; total_param - args_idx
			// 0x4128c0: add  x2, x29, w4, sxtw #2
			// 0x4128c4: ldr  x2, [x2, #8]
			INSN_ASSERT(insn.id() == ARM64_INS_SUB);
			INSN_ASSERT(ToCapstoneReg(insn.ops(1).reg) == paramCntReg);
			INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(2).reg) == &valNameArgIdx);
			const auto tmpReg = insn.ops(0).reg;
			++insn;

			INSN_ASSERT(insn.id() == ARM64_INS_ADD);
			INSN_ASSERT(insn.ops(1).reg == CSREG_DART_FP);
			INSN_ASSERT(insn.ops(2).reg == tmpReg && insn.ops(2).ext == ARM64_EXT_SXTW && insn.ops(2).shift.value == 2);
			const auto tmpReg2 = insn.ops(0).reg;
			++insn;

			INSN_ASSERT(insn.id() == ARM64_INS_LDR);
			INSN_ASSERT(insn.ops(0).reg == tmpReg2);
			INSN_ASSERT(insn.ops(1).mem.base == tmpReg2 && insn.ops(1).mem.disp == sizeof(void*));
			const auto valReg = insn.ops(0).reg;
			++insn;

			fnInfo->State()->ClearRegister(tmpReg);
			fnInfo->State()->ClearRegister(tmpReg2);
			auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
			fnInfo->State()->SetRegister(valReg, val);
			fnInfo->params.add(FnParamInfo{ A64::Register{valReg}, std::move(paramName) });
			fnInfo->params.back().isRequired = isRequired;

			const auto storeRes = handleStoreLocal(insn, valReg);
			if (storeRes.fpOffset != 0)
				fnInfo->State()->SetLocal(storeRes.fpOffset, val);
		}
		else {
			fnInfo->params.add(FnParamInfo{ std::move(paramName) });
			fnInfo->params.back().isRequired = isRequired;
		}

		// for the first parameter name, this will be set with MOVZ (after unboxing)
		if (nameParamCnt) {
			// if this is not last named parameter, increment the param position (smi)
			if (insn.id() == ARM64_INS_ADD) {
				// 0x412920: add  w2, w5, #2
				INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).reg) == &valNameCurrParamPosSmi);
				INSN_ASSERT(insn.ops(2).imm == 2);
				fnInfo->State()->MoveRegister(insn.ops(0).reg, insn.ops(1).reg);
				++insn;
			}
			else {
				isLastName = true;
			}
		}

		// unbox param for int and double
		if (doLoadValue) {
			const auto& [dstReg, srcReg] = unboxParam(insn, fnInfo->params.back().valReg);
			if (dstReg.IsSet()) {
				const auto val = fnInfo->State()->MoveRegister(dstReg, srcReg);
				INSN_ASSERT(val && val->AsParam()->idx == fnInfo->params.NumParam() - 1);
				fnInfo->params.back().type = app.TypeDb()->Get(dstReg.IsDecimal() ? dart::kDoubleCid : app.DartIntCid());
				fnInfo->params.back().valReg = dstReg;
			}
		}

		if (!isRequired) {
			// Smi to native. only non first and last name do it
			if (nameParamCnt && !isLastName) {
				// 0x412924: sbfx  x5, x2, #1, #0x1f
				if (insn.id() == ARM64_INS_SBFX) {
					INSN_ASSERT(fnInfo->State()->GetValue(insn.ops(1).reg) == &valNameCurrParamPosSmi);
					INSN_ASSERT(insn.ops(2).imm == 1 && insn.ops(3).imm == 0x1f);
					fnInfo->State()->SetRegister(insn.ops(0).reg, fnInfo->Vars()->ValCurrNumNameParam());
					++insn;
				}
			}
		}

		// doing loop here because the moving value to another register can be in any order and multiple time
		while (insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_NULL) {
			auto val = fnInfo->State()->MoveRegister(insn.ops(0).reg, insn.ops(1).reg);
			INSN_ASSERT(val);
			++insn;
		}

		// first non "required" parameter, set the parameter position value
		if (!nameParamCnt && !isRequired) {
			if (insn.IsMovz() && insn.ops(1).imm == fnInfo->params.NumOptionalParam()) {
				fnInfo->State()->SetRegister(insn.ops(0).reg, fnInfo->Vars()->ValCurrNumNameParam());
				++insn;
			}
			else {
				isLastName = true;
			}
		}

		if (!isRequired) {
			// branch for skipping loading default value
			// no skipping if no loading parameter value
			const auto nextParamAddr = [&] {
				if (doLoadValue || nameParamCnt == 0) {
					INSN_ASSERT(insn.IsBranch());
					const auto nextParamAddr = insn.ops(0).imm;
					++insn;
					return nextParamAddr;
				}
				return (int64_t)0;
			}();

			if (nextParamAddr) {
				if (nameMismatchAddr == nextParamAddr) {
					// assume dead code
					while (insn.address() < nextParamAddr)
						++insn;
					break;
				}
			}

			// TODO: split state for match and mismatch branch, so all param can be tracked correctly
			if (insn.id() == ARM64_INS_SBFX && insn.ops(2).imm == 1 && insn.ops(3).imm == 0x1f) {
				// assume curr param pos Smi to native in default branch
				++insn;
			}

			while (insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_NULL) {
				// don't move register on another branch
				if (nextParamAddr == 0) {
					auto val = fnInfo->State()->MoveRegister(insn.ops(0).reg, insn.ops(1).reg);
					INSN_ASSERT(val);
				}
				// TODO: verify final register for valNameCurrParamPos (set when "nameParamCnt && !isLastName") in this branch 
				//         is same as another branch

				++insn;
			}

			// assign param position in case of first non "required" name in default branch (no passing this parameter)
			const auto processAssignParamPos0 = [&] {
				if (insn.IsMovz() && fnInfo->State()->GetValue(insn.ops(0).reg) == fnInfo->Vars()->ValCurrNumNameParam() && insn.ops(1).imm == fnInfo->params.NumOptionalParam() - 1) {
					++insn;
					return true;
				}
				return false;
			};

			auto foundAssignParamPos0 = false;
			if (!nameParamCnt && !isLastName) {
				foundAssignParamPos0 = processAssignParamPos0();
			}

			// load default value and setting paramPos can be any order
			if (doLoadValue) {
				// load default value
				auto il = processLoadValueInstr(insn);
				if (!il)
					break;
				INSN_ASSERT(fnInfo->State()->GetValue(il->dstReg)->AsParam()->idx == fnInfo->params.NumParam() - 1);
				setDefaultValue(fnInfo->params.back(), il->val.TakeValue());

				// very weird case in Dart 3.2.3. duplicate loading value
				if (nextParamAddr != 0 && insn.address() < nextParamAddr) {
					auto min_diff = (!nameParamCnt && !isLastName && !foundAssignParamPos0) ? 4 : 0;
					if (nextParamAddr - insn.address() > min_diff)
						processLoadValueInstr(insn);
				}
			}

			if (!nameParamCnt && !isLastName && !foundAssignParamPos0) {
				foundAssignParamPos0 = processAssignParamPos0();
			}

			INSN_ASSERT(nextParamAddr == 0 || insn.address() == nextParamAddr);
		}

		if (doLoadValue) {
			// this value might be stored into a local variable
			const auto storeRes = handleStoreLocal(insn);
			if (storeRes.fpOffset != 0) {
				auto val = fnInfo->State()->GetValue(storeRes.srcReg);
				INSN_ASSERT(val && val->RawTypeId() == VarValue::Parameter);
				fnInfo->State()->SetLocal(storeRes.fpOffset, val);
			}
		}
		// end of a named parameter
		// count only non-required named parameter
		if (!isRequired)
			++nameParamCnt;

		// extra check for end of named parameters
		if (nameParamCnt) {
			if (insn.id() != ARM64_INS_LSL) {
				break;
			}
		}
	}

	fnInfo->params.isNamedParam = true;
	nameRequiredNamedParameters();
	// remove all reference to temporary variables for loading named parameters
	for (auto& reg : fnInfo->State()->regs) {
		if (reg && reg->RawTypeId() > VtNameBegin && reg->RawTypeId() < VtNameEnd)
			reg = nullptr;
	}
}

// Names the required named parameters, whose names the function never compares with those in the arguments descriptor,
// from the function's signature, which the compiled app keeps for every function with a required named parameter.
// The arguments descriptor lists named arguments in the order of their names, and only named parameters have a name in the signature.
// The function skips a required parameter it doesn't use, so a run of nameless parameters gets names
// only when the sorted signature has exactly as many parameters between the names on either side of the run.
void FunctionAnalyzer::nameRequiredNamedParameters()
{
	std::vector<const FnParam*> signatureParams;
	for (const auto& param : dartFn->Signature().Params())
		if (!param.name.empty())
			signatureParams.push_back(&param);
	std::ranges::sort(signatureParams, {}, &FnParam::name);

	size_t next = 0;
	std::vector<FnParamInfo*> namelessParams;
	const auto nameNamelessParams = [&](size_t end) {
		if (namelessParams.size() == end - next)
			for (size_t i = 0; i < namelessParams.size(); i++)
				namelessParams[i]->name = signatureParams[next + i]->name;
		namelessParams.clear();
	};
	for (int i = fnInfo->params.numFixedParam; i < fnInfo->params.NumParam(); i++) {
		auto& param = fnInfo->params[i];
		if (param.isRequired) {
			namelessParams.push_back(&param);
			continue;
		}
		const auto found = std::find_if(signatureParams.begin() + next, signatureParams.end(), [&](const FnParam* p) { return p->name == param.name; });
		if (found == signatureParams.end())
			return;
		nameNamelessParams(found - signatureParams.begin());
		next = found - signatureParams.begin() + 1;
	}
	nameNamelessParams(signatureParams.size());
}

void FunctionAnalyzer::handleArgumentsDescriptorTypeArguments(AsmIterator& insn)
{
	if (!(insn.id() == ARM64_INS_LDUR && fnInfo->State()->GetValue(insn.ops(1).mem.base) == fnInfo->Vars()->ValArgsDesc() && insn.ops(1).mem.disp == AOT_ArgumentsDescriptor_type_args_len_offset - dart::kHeapObjectTag))
		return;

	const auto typeArgLenReg = ToCapstoneReg(insn.ops(0).reg);
	++insn;

	handleExtraDecompressPointer(insn, typeArgLenReg);

	const auto storeTypeArgLenRes = handleStoreLocal(insn, typeArgLenReg);
	if (storeTypeArgLenRes.fpOffset != 0) {
		// TODO: save type argument length to local variable
		//storeTypeArgLenRes.fpOffset;
	}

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

	INSN_ASSERT(insn.id() == ARM64_INS_ADD);
	INSN_ASSERT(insn.ops(1).reg == CSREG_DART_FP);
	INSN_ASSERT(ToCapstoneReg(insn.ops(2).reg) == sizeReg && insn.ops(2).ext == ARM64_EXT_SXTW && insn.ops(2).shift.value == 2);
	const auto tmpReg = insn.ops(0).reg;
	fnInfo->State()->ClearRegister(tmpReg);
	++insn;

	INSN_ASSERT(insn.id() == ARM64_INS_LDR);
	INSN_ASSERT(insn.ops(1).mem.base == tmpReg && insn.ops(1).mem.disp == 0x10);
	INSN_ASSERT(insn.ops(0).reg == tmpReg);
	++insn;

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

// parameter registers are same as arm64 call convention exception R0 and R4 are reserved
static const A64::Register allowedParameterRegisters[] = {
	A64::Register::R1, A64::Register::R2, A64::Register::R3,
	A64::Register::R5, A64::Register::R6, A64::Register::R7,
	A64::Register::V0, A64::Register::V1, A64::Register::V2, A64::Register::V3,
	A64::Register::V4, A64::Register::V5, A64::Register::V6, A64::Register::V7,
};

static bool isAllowedParameterRegister(A64::Register reg)
{
	const auto eptr = std::end(allowedParameterRegisters);
	return std::find(std::begin(allowedParameterRegisters), eptr, reg) != eptr;
}

static bool isTmpForwardingRegister(A64::Register reg)
{
	return reg == A64::Register::TMP || reg == A64::Register::TMP2 || reg == A64::Register::VTMP;
}

// Returns the parameter registers that a function reads before writing them,
// following its code from the entry without taking a branch, up to its first call, unconditional jump or return.
// A direct call reads the registers its callee is passed arguments in.
// Compiled code only depends on such a register's value when the caller passed an argument in it.
std::vector<A64::Register> FunctionAnalyzer::parameterRegistersReadAtEntry(AsmIterator& it)
{
	std::vector<A64::Register> read, written;
	const auto recordRead = [&](A64::Register reg) {
		if (isAllowedParameterRegister(reg) && std::ranges::find(written, reg) == written.end() && std::ranges::find(read, reg) == read.end())
			read.push_back(reg);
	};
	bool storedOnStack = false;
	for (; !it.IsEnd(); ++it) {
		switch (it.id()) {
		case ARM64_INS_BL:
			if (auto* callee = app.FunctionStartingAt(it.ops(0).imm); callee != nullptr && !callee->IsStub()) {
				auto& calleeFn = *callee->AsFunction();
				codeAnalyzer.Analyze(calleeFn);
				if (const auto argumentRegisters = ArgumentRegistersOf(calleeFn))
					for (const auto reg : *argumentRegisters)
						recordRead(reg);
				else if (!storedOnStack && dart::Function::Handle(calleeFn.Ptr()).NumImplicitParameters() > 0)
					recordRead(A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] });
			}
			return read;
		case ARM64_INS_BLR: case ARM64_INS_BR: case ARM64_INS_RET:
			return read;
		}
		if (it.IsBranch())
			return read;
		const bool isLoadPair = it.id() == ARM64_INS_LDP || it.id() == ARM64_INS_LDNP || it.id() == ARM64_INS_LDPSW;
		// Xoring a register with itself, which Dart does to zero it, doesn't depend on what the register held.
		const bool zeroes = it.id() == ARM64_INS_EOR && it.op_count() == 3 && it.ops(1).type == ARM64_OP_REG && it.ops(2).type == ARM64_OP_REG
			&& it.ops(1).reg == it.ops(0).reg && it.ops(2).reg == it.ops(0).reg;
		const int writtenOperandCount = !writesFirstOperand(it) ? 0 : isLoadPair ? 2 : 1;
		const bool isFramePush = it.id() == ARM64_INS_STP && it.ops(0).reg == CSREG_DART_FP && it.ops(1).reg == ARM64_REG_LR;
		for (int i = 0; i < it.op_count() && !zeroes; ++i) {
			const auto& op = it.ops(i);
			if (op.type == ARM64_OP_MEM) {
				storedOnStack = storedOnStack || (writtenOperandCount == 0 && op.mem.base == CSREG_DART_SP && !isFramePush);
				recordRead(op.mem.base);
				recordRead(op.mem.index);
			}
			else if (op.type == ARM64_OP_REG && i >= writtenOperandCount)
				recordRead(op.reg);
		}
		for (int i = 0; i < writtenOperandCount && i < it.op_count(); ++i)
			if (it.ops(i).type == ARM64_OP_REG)
				written.push_back(A64::Register{ it.ops(i).reg });
	}
	return read;
}

void FunctionAnalyzer::handleParameterRegisters(AsmIterator& insn)
{
	// since Dart 3.4, some function call might use register for passing parameters
	// a function moves or stores some of these parameter registers in its prologue, and reads the others in the register they arrive in

	// assume there is only 2 cases
	// - mov to dstReg
	// - mov to TMP then mov to dstReg
	std::vector<TmpParamReg> paramRegs;
	const auto getParamReg = [&](A64::Register reg) -> TmpParamReg& {
		// check from dstReg first because it is the current owner
		for (auto& param : paramRegs) {
			if (param.dstReg == reg)
				return param;
		}
		// next from srcReg in case of previous used
		for (auto& param : paramRegs) {
			if (param.reg == reg)
				return param;
		}
		paramRegs.push_back(TmpParamReg{ .reg = reg });
		return paramRegs.back();
	};

	// Short-lived alias map for newer Dart ARM64 tmp register forwarding.
	// The map is valid only in this local parameter shuffling window.
	std::unordered_map<int32_t, A64::Register> aliases;
	const auto clearAliases = [&] {
		aliases.clear();
	};
	const auto killAlias = [&](A64::Register reg) {
		aliases.erase((int32_t)reg.value());
	};
	const auto setAlias = [&](A64::Register dst, A64::Register src) {
		aliases[(int32_t)dst.value()] = src;
	};
	const auto resolveAlias = [&](A64::Register reg) {
		A64::Register curr = reg;
		for (int i = 0; i < 8; i++) {
			const auto it = aliases.find((int32_t)curr.value());
			if (it == aliases.end() || it->second == curr)
				break;
			curr = it->second;
		}
		return curr;
	};

	while (true) {
		// Note: no need to check register is not defined before used because this function is called before any register is set
		if (insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_NULL) {
			// src must be undefined
			const A64::Register srcReg = insn.ops(1).reg;
			const A64::Register dstReg = insn.ops(0).reg;
			const auto resolvedSrcReg = resolveAlias(srcReg);
			const bool isResolvedParamReg = isAllowedParameterRegister(resolvedSrcReg);
			const bool isResolvedTmpReg = isTmpForwardingRegister(resolvedSrcReg);
			if (!isResolvedParamReg && !isResolvedTmpReg)
				break;

			// kill-on-overwrite for alias tracking
			killAlias(dstReg);

			if (isResolvedParamReg) {
				auto& param = getParamReg(resolvedSrcReg);
				if (param.dstReg.IsSet()) {
					// dstReg is already set. if using same source, ignore them
					// TODO: multiple dstReg
					if (param.reg == resolvedSrcReg && (srcReg == resolvedSrcReg || param.dstReg == srcReg)) {
						setAlias(dstReg, resolvedSrcReg);
						++insn;
						continue;
					}
					if (param.dstReg != srcReg && param.dstReg != resolvedSrcReg) {
						// avoid propagating unconstrained aliases through unrelated shuffles
						clearAliases();
						break;
					}
				}
				param.dstReg = dstReg;
				setAlias(dstReg, resolvedSrcReg);
			}
			else {
				// keep forwarding alias only; no parameter binding until source is resolved.
				setAlias(dstReg, resolvedSrcReg);
			}

			++insn;
		}
		else if (insn.id() == ARM64_INS_STUR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp < 0) {
			// src must be undefined, but might be used with mov instruction
			const A64::Register srcReg = insn.ops(0).reg;
			const auto resolvedSrcReg = resolveAlias(srcReg);
			if (fnInfo->State()->GetValue(srcReg) != nullptr || !isAllowedParameterRegister(resolvedSrcReg))
				break;

			const int offset = insn.ops(1).mem.disp;
			auto& param = getParamReg(resolvedSrcReg);
			INSN_ASSERT(param.localOffset == 0);
			param.localOffset = offset;
			++insn;
		}
		else {
			// Do not let alias map leak across calls/control-flow or unrelated instruction windows.
			if (insn.id() == ARM64_INS_BL || insn.id() == ARM64_INS_BLR || insn.id() == ARM64_INS_RET || insn.IsBranch())
				clearAliases();
			else if (insn.op_count() > 0 && insn.ops(0).type == ARM64_OP_REG)
				killAlias(A64::Register{ insn.ops(0).reg });
			break;
		}
	}
	clearAliases();

	AsmIterator entry(insn, asm_insns.FirstPtr()->address);
	for (const auto reg : parameterRegistersReadAtEntry(entry))
		if (std::ranges::none_of(paramRegs, [&](const TmpParamReg& param) { return param.reg == reg; }))
			paramRegs.push_back(TmpParamReg{ .reg = reg });

	addRegisterParameters(paramRegs);
}

// Adds the register parameters of a function whose prologue has no stack allocation and so no parameter handling,
// which reads each in the register it arrives in.
void FunctionAnalyzer::addParametersReadAtEntry(AsmIterator& insn)
{
	fnInfo->InitVars();
	fnInfo->InitState();
	AsmIterator entry(insn, asm_insns.FirstPtr()->address);
	std::vector<TmpParamReg> paramRegs;
	for (const auto reg : parameterRegistersReadAtEntry(entry))
		paramRegs.push_back(TmpParamReg{ .reg = reg });
	addRegisterParameters(paramRegs);
	fnInfo->DestroyState();
	fnInfo->DestroyVars();
}

void FunctionAnalyzer::addRegisterParameters(std::vector<TmpParamReg>& paramRegs)
{
	if (!paramRegs.empty()) {
		// sort paramRegs first
		std::ranges::sort(paramRegs, {}, &TmpParamReg::reg);

		// Dart passes parameters in the order of kCpuRegistersForArgs,
		// starting with the implicit ones, such as an instance method's receiver or a factory's type arguments.
		// Floating-point parameters come in other registers, so with one of those the order is lost.
		const bool hasFpuParam = std::ranges::any_of(paramRegs, [](const TmpParamReg& param) { return param.reg.IsDecimal(); });
		const bool hasFunctionObject = dartFn->Ptr() != dart::Function::null();
		const auto& func = dart::Function::Handle(dartFn->Ptr());
		const auto& argumentRegisters = dart::DartCallingConvention::kCpuRegistersForArgs;
		const auto numImplicit = hasFunctionObject ? (int)func.NumImplicitParameters() : 0;

		for (auto& tmpParam : paramRegs) {
			// TODO: parameter argument MUST be used in order
			const auto argIdx = fnInfo->params.numFixedParam;
			auto val = fnInfo->Vars()->ValParam(argIdx);
			// if src register is moved, just set value to dst register
			if (tmpParam.localOffset != 0)
				fnInfo->State()->SetLocal(tmpParam.localOffset, val);
			fnInfo->State()->SetRegister(tmpParam.dstReg.IsSet() ? tmpParam.dstReg : tmpParam.reg, val);
			// TODO: useless to set localOffset here
			FnParamInfo param{ tmpParam.reg, tmpParam.dstReg, tmpParam.localOffset };
			if (!hasFpuParam) {
				const auto it = std::ranges::find_if(argumentRegisters, [&](dart::Register reg) { return A64::Register{ reg } == tmpParam.reg; });
				param.position = (int)(it - std::begin(argumentRegisters)) - numImplicit;
			}
			fnInfo->params.addFixedParam(std::move(param));
		}

		if (!dartFn->IsStatic() && paramRegs[0].reg == A64::Register::R1) {
			// class method. first parameter is "this"
			fnInfo->params[0].name = "this";
			fnInfo->params[0].type = dartFn->Class().DeclarationType(); // TODO: class with type arguments (generic class)
		}
		else if (dartFn->IsExtensionInstanceGetter() && paramRegs[0].reg == A64::Register::R1) {
			fnInfo->params[0].name = "this";
		}
		else if (hasFunctionObject && func.IsFactory() && numImplicit != 0 && paramRegs[0].reg == A64::Register::R1) {
			fnInfo->params[0].name = "typeArguments";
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

	const auto handleInitialization = [&] {
		while (true) {
			// Taking in the sentinel's load would move it after SetupParameters, where the SSA sees it as a value the function gets.
			if (isThreadLoad(insn, "object_sentinel"))
				break;
			auto il = processLoadValueInstr(insn);
			if (!il)
				break;
			fnInfo->State()->SetRegister(il->dstReg, il->val.Value());
			fnInfo->Vars()->pending_ils.push_back(std::move(il));
		}
	};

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

	const auto mightBeFirstParamOffset = [&](int offset) {
		if (offset <= sizeof(void*))
			return false;
		if (dartFn->NumParam() != 0) {
			if (offset != dartFn->FirstParamOffset())
				return false;
		}
		else if (offset != fnInfo->asmTexts.MaxParamStackOffset())
			return false;
		return true;
	};

	if (needSuspendState || dartFn->IsAsync()) {
		if (dartFn->IsAsync())
			INSN_ASSERT(needSuspendState);
		else
			; // TODO: it is sync* function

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
			handleInitialization();

			// if no saving function arguments (no optional parameter), a first argument MUST be loaded first.
			if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp > 0) {
				const auto firstParamOffset = insn.ops(1).mem.disp;
				// function might have multiple parameter but the function uses only last parameter
				// so, below detection might be wrong
				if (!mightBeFirstParamOffset(firstParamOffset))
					return nullptr;
				firstParamReg = insn.ops(0).reg;
				// Note: this might not be first function argument
				fnInfo->State()->SetRegister(A64::Register{ insn.ops(0).reg }, fnInfo->Vars()->ValParam(0));
				//const int numParam = ((firstParamOffset - 0x10) / sizeof(void*)) + 1;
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
			const auto storeArgsDescRes = handleStoreLocal(insn, CSREG_ARGS_DESC);
			if (storeArgsDescRes.fpOffset != 0) {
				// save ArgumentsDescriptor to stack
				fnInfo->State()->SetLocal(storeArgsDescRes.fpOffset, fnInfo->Vars()->ValArgsDesc());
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

			ASSERT(fnInfo->useFramePointer);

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
	while (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp < 0) {
		fnInfo->State()->SetRegister(insn.ops(0).reg, fnInfo->State()->GetLocal(insn.ops(1).mem.disp));
		++insn;
	}

#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
	// PrologueBuilder::BuildClosureContextHandling()
	// closure context handling
	// TODO: Dart 3.13 replaced Closure's fixed context_offset with a variable-length
	// elements[] region, so this fixed-offset analysis no longer applies. Disabled for now.
	if (dartFn->IsClosure() && insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == AOT_Closure_context_offset - dart::kHeapObjectTag) {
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

			if (arg1Reg.IsSet()) {
				INSN_ASSERT(A64::Register{ insn.ops(1).mem.base } == arg1Reg);
				const auto contextReg = ToCapstoneReg(insn.ops(0).reg);
				++insn;

				handleDecompressPointer(insn, contextReg);
				fnInfo->closureContextReg = contextReg;
				// as of now, track only function parameters, so clear the context register as if it is freed
				fnInfo->State()->ClearRegister(fnInfo->closureContextReg);

				const auto storeContextRes = handleStoreLocal(insn, contextReg);
				if (storeContextRes.fpOffset != 0) {
					// save ArgumentsDescriptor to stack
					fnInfo->closureContextLocalOffset = storeContextRes.fpOffset;
				}
			}
	}

#endif

	// TypeArgument from Arguments Descriptor might be used
	if (argsDescReg != ARM64_REG_INVALID)
		handleArgumentsDescriptorTypeArguments(insn);

	if (endPrologueAddr != 0 && insn.address() < endPrologueAddr)
		handleInitialization();

#ifndef BLUTTER_DART_SINGLE_SNAPSHOT
	// closure delayed type arguments
	// TODO: Dart 3.13 moved the delayed type arguments into Closure's elements[]; the old
	// fixed AOT_Closure_delayed_type_arguments_offset is gone. Disabled for now.
	if (dartFn->IsClosure()) {
		const auto save_ins = insn.Current();

		const auto arg1Reg = [&] {
			//int32_t stack_offset = 0;
			arm64_reg a1reg = ARM64_REG_INVALID;
			if (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_FP && mightBeFirstParamOffset(insn.ops(1).mem.disp)) {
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
			auto delayedTypeArgReg = ToCapstoneReg(insn.ops(0).reg);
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

			if (fnInfo->typeArgumentReg.IsSet() && insn.IsBranch(ARM64_CC_NE)) {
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

				if (insn.address() == neAddr) {
					delayedTypeArgReg = tmpReg;
					fnInfo->typeArgumentReg = tmpReg;
				}
				else {
					INSN_ASSERT(insn.IsBranch());
					const auto contAddr = insn.ops(0).imm;
					++insn;

					INSN_ASSERT(insn.address() == neAddr);

					INSN_ASSERT(insn.id() == ARM64_INS_MOV);
					INSN_ASSERT(insn.ops(1).reg == delayedTypeArgReg);
					INSN_ASSERT(insn.ops(0).reg == tmpReg);
					delayedTypeArgReg = insn.ops(0).reg;
					++insn;

					// no check because delayedTypeArgReg is a result of selection between type argument from ArgumentsDescript and Closure
					fnInfo->typeArgumentReg = delayedTypeArgReg;

					INSN_ASSERT(insn.address() == contAddr);
				}
			}
			else {
				INSN_ASSERT(insn.IsBranch(ARM64_CC_EQ));
				const auto contAddr = insn.ops(0).imm;
				++insn;

				INSN_ASSERT(insn.id() == ARM64_INS_MOV);
				INSN_ASSERT(insn.ops(1).reg == delayedTypeArgReg);
				delayedTypeArgReg = insn.ops(0).reg;
				++insn;

				INSN_ASSERT(!fnInfo->typeArgumentReg.IsSet() || fnInfo->typeArgumentReg == A64::Register{ delayedTypeArgReg });
				fnInfo->typeArgumentReg = delayedTypeArgReg;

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

	if (insn.address() < endPrologueAddr) {
		// short-lived aliases for prologue parameter register shuffle
		std::unordered_map<int32_t, A64::Register> aliases;
		std::unordered_map<int32_t, int> incomingParamIdxByReg;
		std::unordered_set<int> usedParamIdx;
		const auto clearAliases = [&] {
			aliases.clear();
		};
		const auto killAlias = [&](A64::Register reg) {
			aliases.erase((int32_t)reg.value());
		};
		const auto setAlias = [&](A64::Register dst, A64::Register src) {
			aliases[(int32_t)dst.value()] = src;
		};
		const auto resolveAlias = [&](A64::Register reg) {
			A64::Register curr = reg;
			for (int i = 0; i < 8; i++) {
				const auto it = aliases.find((int32_t)curr.value());
				if (it == aliases.end() || it->second == curr)
					break;
				curr = it->second;
			}
			return curr;
		};
		const auto findExistingParamIdx = [&](A64::Register reg) {
			for (int i = 0; i < fnInfo->params.NumParam(); i++) {
				if (fnInfo->params[i].valReg == reg || fnInfo->params[i].paramReg == reg)
					return i;
			}
			return -1;
		};
		const auto ensureIncomingParamValue = [&](A64::Register reg) -> VarValue* {
			const auto rootReg = resolveAlias(reg);
			if (!isAllowedParameterRegister(rootReg))
				return nullptr;

			int paramIdx = -1;
			const auto key = (int32_t)rootReg.value();
			const auto it = incomingParamIdxByReg.find(key);
			if (it != incomingParamIdxByReg.end()) {
				paramIdx = it->second;
			}
			else {
				paramIdx = findExistingParamIdx(rootReg);
				if (paramIdx < 0) {
					for (int i = 0; i < fnInfo->params.NumParam(); i++) {
						if (usedParamIdx.find(i) == usedParamIdx.end()) {
							paramIdx = i;
							break;
						}
					}
				}
				if (paramIdx < 0) {
					paramIdx = fnInfo->params.NumParam();
					fnInfo->params.add(FnParamInfo{ rootReg });
				}
				else if (!fnInfo->params[paramIdx].valReg.IsSet()) {
					fnInfo->params[paramIdx].valReg = rootReg;
				}
				incomingParamIdxByReg[key] = paramIdx;
				usedParamIdx.insert(paramIdx);
			}
			return fnInfo->Vars()->ValParam(paramIdx);
		};
		const auto resolveParamValueFromReg = [&](A64::Register reg) -> VarValue* {
			if (auto val = fnInfo->State()->GetValue(reg); val != nullptr)
				return val;
			const auto rootReg = resolveAlias(reg);
			if (rootReg != reg) {
				if (auto val = fnInfo->State()->GetValue(rootReg); val != nullptr)
					return val;
			}
			return ensureIncomingParamValue(rootReg);
		};

		// before CheckStackOverflow, there might be loading paramters into registers and storing some register to local stack
		// the parameter might be loaded to a register
		while (insn.id() == ARM64_INS_LDR && insn.ops(1).mem.base == CSREG_DART_FP && insn.ops(1).mem.disp > 0) {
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
		handleInitialization();

		while (true) {
			bool progressed = false;

			// moving registers (support short-lived tmp shuffle chains in prologue)
			while (insn.id() == ARM64_INS_MOV && insn.ops(1).type == ARM64_OP_REG && insn.ops(1).reg != CSREG_DART_NULL) {
				const A64::Register srcReg = insn.ops(1).reg;
				const A64::Register dstReg = insn.ops(0).reg;
				killAlias(dstReg);
				auto val = resolveParamValueFromReg(srcReg);
				if (val == nullptr) {
					const auto rootReg = resolveAlias(srcReg);
					if (!isTmpForwardingRegister(rootReg)) {
						clearAliases();
						break;
					}
					// unresolved tmp forwarding yet, keep alias and continue.
					setAlias(dstReg, rootReg);
					fnInfo->State()->ClearRegister(dstReg);
				}
				else {
					const auto rootReg = resolveAlias(srcReg);
					fnInfo->State()->SetRegister(dstReg, val);
					if (dstReg != srcReg)
						fnInfo->State()->ClearRegister(srcReg);
					setAlias(dstReg, rootReg);
				}
				++insn;
				progressed = true;
			}

			// the value might be saved to stack as if it is a local variable but with fixed negative offset from FP
			while (true) {
				const auto storeRes = handleStoreLocal(insn);
				if (storeRes.fpOffset == 0)
					break;
				progressed = true;

				const auto srcReg = A64::Register{ storeRes.srcReg };
				if (fnInfo->typeArgumentReg == srcReg)
					continue;
				if (fnInfo->closureContextReg == srcReg) {
					fnInfo->closureContextLocalOffset = storeRes.fpOffset;
				}
				else {
					auto val = resolveParamValueFromReg(srcReg);
					if (val != nullptr) {
						fnInfo->State()->SetLocal(storeRes.fpOffset, val);
					}
					// unknown spill source: gracefully degrade and continue.
				}
			}

			if (!progressed)
				break;
			if (insn.id() == ARM64_INS_BL || insn.id() == ARM64_INS_BLR || insn.id() == ARM64_INS_RET || insn.IsBranch()) {
				clearAliases();
				break;
			}
		}
		clearAliases();
	}

	// set all parameter register value and local variable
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

	if (insn.Current() == marker.Insn())
		return nullptr;

	return std::make_unique<SetupParametersInstr>(insn.Wrap(marker.Take()), &fnInfo->params);
}

#endif // NO_CODE_ANALYSIS
