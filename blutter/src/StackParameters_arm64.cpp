#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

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
	//dart::Double::value_offset();
	if (insn.id() == ARM64_INS_LDUR && insn.ops(1).mem.disp == AOT_Double_value_offset - dart::kHeapObjectTag) {
		// extract value from Double object
		const A64::Register dstReg = insn.ops(0).reg;
		const A64::Register srcReg = insn.ops(1).mem.base;
		++insn;
		return { dstReg, srcReg };
	}
	if (const auto il = processLoadInt32FromBoxOrSmiInstrFromSrcReg(insn, expectedSrcReg))
		return { il->dstReg, il->srcObjReg };
	return {};
}

// An argument above fp, at a distance that depends on the number in indexReg:
//   add x2, fp, w4, sxtw #2
//   ldr x2, [x2, #8]
FunctionAnalyzer::StackArgumentLoad FunctionAnalyzer::handleStackArgumentLoad(AsmIterator& insn, arm64_reg indexReg)
{
	INSN_ASSERT(insn.id() == ARM64_INS_ADD && insn.ops(1).reg == CSREG_DART_FP);
	// shift only 2 because the number of parameter is Smi (tagged)
	INSN_ASSERT(ToCapstoneReg(insn.ops(2).reg) == ToCapstoneReg(indexReg) && insn.ops(2).ext == ARM64_EXT_SXTW && insn.ops(2).shift.value == 2);
	const auto tmpReg = insn.ops(0).reg;
	++insn;

	// LDUR is used when offset is negative
	INSN_ASSERT(insn.id() == ARM64_INS_LDR || insn.id() == ARM64_INS_LDUR);
	INSN_ASSERT(insn.ops(1).mem.base == tmpReg);
	const StackArgumentLoad load{ insn.ops(0).reg, insn.ops(1).mem.disp };
	++insn;

	fnInfo->State()->ClearRegister(tmpReg);
	return load;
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
		const auto [valReg, offset] = handleStackArgumentLoad(insn, paramCntReg);
		const int slot = offset / (int)sizeof(void*);
		auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
		fnInfo->State()->SetRegister(valReg, val);

		// the parameter value might be saved to stack as if it is a local variable but with fixed negative offset from FP
		const auto store = handleStoreLocal(insn, valReg);
		if (store)
			fnInfo->State()->SetLocal(store->fpOffset, val);

		fnInfo->params.add(FnParamInfo{ valReg, store ? store->fpOffset : 0 });
		// Counted past the optional arguments, the last fixed parameter is in slot 2, above the saved fp and lr.
		if (paramCnt != INT_MAX)
			fnInfo->params.back().position = paramCnt + 1 - slot - (fnInfo->params.implicitParamName ? 1 : 0);
		else
			fnInfo->params.back().stackSlot = slot;
	}

	fnInfo->params.numFixedParam = fnInfo->params.NumParam();
	// TODO:
	// there is a case a function cannot matching pattern. so num fixed param is 0 even it is not
	if (!dartFn->IsStatic() && !dartFn->IsClosure() && fnInfo->params.numFixedParam > 0 && !fnInfo->params[0].paramReg.IsSet() && (!fnInfo->params[0].position || *fnInfo->params[0].position < 0)) {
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
			const auto [valReg, offset] = handleStackArgumentLoad(insn, optionalParamCntReg);
			INSN_ASSERT(offset == 8 * (1 - i));
			auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
			fnInfo->State()->SetRegister(valReg, val);
			fnInfo->params.add(FnParamInfo{ A64::Register{ valReg } });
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
			INSN_ASSERT(isRegisterMove(insn));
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
			else {
				// moving register
				INSN_ASSERT(isRegisterMove(insn));
				const auto srcReg = A64::Register{ insn.ops(1).reg };
				auto itr = std::find_if(optParams2.begin(), optParams2.end(), [&](auto const& param) { return param.valReg == srcReg; });
				INSN_ASSERT(itr != optParams2.end());
				itr->valReg = A64::Register{ insn.ops(0).reg };
				++insn;
			}
		}

		INSN_ASSERT(optParams2.size() <= fnInfo->params.NumOptionalParam());
		// Note: optParams2 MUST be ordered same as previous steps but some parameter might have no default value (required or unused)
		for (int i = fnInfo->params.numFixedParam, j = 0; i < fnInfo->params.NumParam(); i++) {
			if (fnInfo->params[i].valReg.IsSet()) {
				INSN_ASSERT(j < optParams2.size());
				INSN_ASSERT(fnInfo->State()->GetValue(optParams2[j].valReg)->AsParam()->idx == i);
				setDefaultValue(fnInfo->params[i], std::move(optParams2[j].val));
				j++;
			}
		}

		while (const auto store = handleStoreLocal(insn)) {
			auto val = fnInfo->State()->GetValue(store->srcReg);
			INSN_ASSERT(val && val->RawTypeId() == VarValue::Parameter);
			fnInfo->State()->SetLocal(store->fpOffset, val);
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

			// A required named parameter: the function goes on to the next position without comparing the name.
			// There can be several in a row.
			while (insn.id() == ARM64_INS_ADD) {
				fnInfo->params.add(FnParamInfo{});
				fnInfo->params.back().isRequired = true;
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
		if (!isRequired) {
			// get expected parameter name from PP
			const auto objPoolInstr = getObjectPoolInstruction(insn);
			INSN_ASSERT(objPoolInstr.dstReg == A64::TMP_REG);
			INSN_ASSERT(objPoolInstr.item.ValueTypeId() == dart::kStringCid);
			paramName = app.RestoredName(objPoolInstr.item.Get<VarString>()->str);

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
			++insn;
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

			const auto [valReg, offset] = handleStackArgumentLoad(insn, tmpReg);
			INSN_ASSERT(offset == sizeof(void*));
			fnInfo->State()->ClearRegister(tmpReg);
			auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
			fnInfo->State()->SetRegister(valReg, val);
			fnInfo->params.add(FnParamInfo{ A64::Register{valReg}, std::move(paramName) });
			fnInfo->params.back().isRequired = isRequired;

			if (const auto store = handleStoreLocal(insn, valReg))
				fnInfo->State()->SetLocal(store->fpOffset, val);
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
		while (isRegisterMove(insn)) {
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

			// TODO: split state for match and mismatch branch, so all param can be tracked correctly
			if (insn.id() == ARM64_INS_SBFX && insn.ops(2).imm == 1 && insn.ops(3).imm == 0x1f) {
				// assume curr param pos Smi to native in default branch
				++insn;
			}

			while (isRegisterMove(insn)) {
				// don't move register on another branch
				INSN_ASSERT(nextParamAddr != 0);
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
				if (insn.address() < nextParamAddr) {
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
			if (const auto store = handleStoreLocal(insn)) {
				auto val = fnInfo->State()->GetValue(store->srcReg);
				INSN_ASSERT(val && val->RawTypeId() == VarValue::Parameter);
				fnInfo->State()->SetLocal(store->fpOffset, val);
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
	std::ranges::sort(signatureParams, {}, [&](const FnParam* param) { return app.ObfuscatedName(param->name); });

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

#endif // NO_CODE_ANALYSIS
