#include "pch.h"
#include "FunctionAnalyzer_arm64.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

static const std::vector<A64::Register>& possibleArgumentRegisters()
{
	static const auto registers = ArgumentsInRegisters{}.PossibleRegisters();
	return registers;
}

static bool isArgumentRegister(A64::Register reg)
{
	return std::ranges::find(possibleArgumentRegisters(), reg) != possibleArgumentRegisters().end();
}

class RegisterAliases {
public:
	void Set(A64::Register copy, A64::Register original) { originalOf[copy] = original; }
	A64::Register OriginalOf(A64::Register reg) const {
		for (int i = 0; i < 8; i++) {
			const auto original = originalOf.find(reg);
			if (original == originalOf.end() || original->second == reg)
				break;
			reg = original->second;
		}
		return reg;
	}

private:
	std::unordered_map<int, A64::Register> originalOf;
};

// Returns the parameter registers that a function reads before writing them,
// following its code from the entry without taking a branch, up to its first call, unconditional jump or return.
// A direct call reads the registers its callee is passed arguments in.
// Compiled code only depends on such a register's value when the caller passed an argument in it.
std::vector<A64::Register> FunctionAnalyzer::parameterRegistersReadAtEntry()
{
	std::vector<A64::Register> read;
	std::bitset<A64::Register::kNumberOfRegisters> written;
	const auto recordRead = [&](A64::Register reg) {
		if (!written[reg] && std::ranges::find(read, reg) == read.end())
			read.push_back(reg);
	};
	bool storedOnStack = false;
	for (const auto& instr : fnInfo->machineInstrs) {
		if (instr.id == ARM64_INS_BL) {
			if (auto* callee = app.FunctionStartingAt(instr.branchTarget); callee != nullptr && !callee->IsStub()) {
				auto& calleeFn = *callee->AsFunction();
				if (!calleeFn.Class().IsInternal())
					codeAnalyzer.Analyze(calleeFn);
				if (const auto argumentRegisters = ArgumentRegistersOf(calleeFn))
					for (const auto reg : *argumentRegisters)
						recordRead(reg);
				else if (!storedOnStack && dart::Function::Handle(calleeFn.Ptr()).NumImplicitParameters() > 0)
					recordRead(A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] });
			}
			return read;
		}
		if (instr.id == ARM64_INS_BLR || instr.id == ARM64_INS_BR || instr.id == ARM64_INS_RET || (instr.id == ARM64_INS_B && instr.cc == ARM64_CC_INVALID))
			return read;
		for (const auto reg : possibleArgumentRegisters())
			if (instr.reads[reg])
				recordRead(reg);
		const bool isFramePush = instr.reads[A64::Register::FP] && instr.reads[A64::Register::LR];
		storedOnStack = storedOnStack || (instr.mayStoreToMemory && instr.reads[A64::SP_REG] && !isFramePush);
		written |= instr.writes;
	}
	return read;
}

void FunctionAnalyzer::handleParameterRegisters(AsmIterator& insn)
{
	// since Dart 3.4, some function call might use register for passing parameters
	// a function moves or stores some of these parameter registers in its prologue, and reads the others in the register they arrive in

	std::vector<FnParamInfo> params;
	const auto paramIn = [&](A64::Register reg) -> FnParamInfo& {
		const auto param = std::ranges::find(params, reg, &FnParamInfo::paramReg);
		return param != params.end() ? *param : params.emplace_back(reg, A64::Register{}, 0);
	};

	RegisterAliases aliases;
	while (insn.address() != firstJumpBackTarget) {
		// Note: no need to check register is not defined before used because this function is called before any register is set
		if (isRegisterMove(insn)) {
			const A64::Register srcReg = insn.ops(1).reg;
			const A64::Register dstReg = insn.ops(0).reg;
			const auto resolvedSrcReg = aliases.OriginalOf(srcReg);
			if (!isArgumentRegister(resolvedSrcReg))
				break;

			auto& param = paramIn(resolvedSrcReg);
			if (!param.valReg.IsSet())
				param.valReg = dstReg;
			// TODO: multiple dstReg
			else if (srcReg != resolvedSrcReg)
				break;
			aliases.Set(dstReg, resolvedSrcReg);
			++insn;
		}
		else if (insn.id() == ARM64_INS_STUR && insn.ops(1).mem.base == CSREG_DART_FP) {
			const auto resolvedSrcReg = aliases.OriginalOf(insn.ops(0).reg);
			if (!isArgumentRegister(resolvedSrcReg))
				break;

			const int offset = insn.ops(1).mem.disp;
			auto& param = paramIn(resolvedSrcReg);
			INSN_ASSERT(param.localOffset == 0);
			param.localOffset = offset;
			++insn;
		}
		else
			break;
	}

	for (const auto reg : parameterRegistersReadAtEntry())
		paramIn(reg);

	addRegisterParameters(std::move(params));
}

// Adds the register parameters of a function whose prologue has no stack allocation and so no parameter handling,
// which reads each in the register it arrives in.
void FunctionAnalyzer::addParametersReadAtEntry()
{
	fnInfo->InitVars();
	fnInfo->InitState();
	std::vector<FnParamInfo> params;
	for (const auto reg : parameterRegistersReadAtEntry())
		params.emplace_back(reg, A64::Register{}, 0);
	addRegisterParameters(std::move(params));
	fnInfo->DestroyState();
	fnInfo->DestroyVars();
}

void FunctionAnalyzer::addRegisterParameters(std::vector<FnParamInfo> params)
{
	if (params.empty())
		return;
	std::ranges::sort(params, {}, &FnParamInfo::paramReg);

	// The registers give the order of the arguments, implicit ones first.
	// A floating-point argument comes in another register, which hides its place among them.
	const bool hasFpuParam = params.back().paramReg.IsDecimal();
	const int implicitCount = fnInfo->params.implicitParamName ? 1 : 0;
	for (auto& param : params) {
		auto val = fnInfo->Vars()->ValParam(fnInfo->params.NumParam());
		if (param.localOffset != 0)
			fnInfo->State()->SetLocal(param.localOffset, val);
		fnInfo->State()->SetRegister(param.valReg.IsSet() ? param.valReg : param.paramReg, val);
		if (!hasFpuParam)
			param.position = (int)(std::ranges::find(possibleArgumentRegisters(), param.paramReg) - possibleArgumentRegisters().begin()) - implicitCount;
		fnInfo->params.addFixedParam(std::move(param));
	}

	auto& first = fnInfo->params[0];
	if (first.paramReg != possibleArgumentRegisters().front())
		return;
	if (!dartFn->IsStatic()) {
		// class method. first parameter is "this"
		first.name = "this";
		first.type = dartFn->Class().DeclarationType(); // TODO: class with type arguments (generic class)
	}
	else if (dartFn->IsExtensionInstanceGetter()) {
		first.name = "this";
	}
	else if (fnInfo->params.implicitParamName == "typeArguments") {
		first.name = "typeArguments";
	}
}

#endif // NO_CODE_ANALYSIS
