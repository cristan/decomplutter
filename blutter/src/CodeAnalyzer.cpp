#include "pch.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "FunctionInstructions.h"
#include <ranges>
#include <set>

#ifndef NO_CODE_ANALYSIS

AnalyzedFnData::AnalyzedFnData(const DartApp& app, DartFunction& dartFn, AsmTexts asmTexts, std::vector<MachineInstr> machineInstrs)
	: app(app), dartFn(dartFn), asmTexts(std::move(asmTexts)), machineInstrs(std::move(machineInstrs))
{
	if (dartFn.Ptr() == dart::Function::null())
		return;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	if (!kPassesArgumentsInRegisters && dartFn.IsExtensionInstanceGetter())
		params.implicitParamName = "this";
	if (func.NumImplicitParameters() == 0)
		return;
	if (func.IsFactory())
		params.implicitParamName = "typeArguments";
	else if (dartFn.IsClosure() || dartFn.IsFfi())
		params.implicitParamName = "closure";
	else
		params.implicitParamName = "this";
}

void CodeAnalyzer::AnalyzeAll()
{
	const bool isObfuscated = app.IsObfuscated();
	for (auto lib : app.libs) {
		for (auto cls : lib->classes) {
			for (auto dartFn : cls->Functions())
				if (isWrittenInDartFolder(*dartFn, isObfuscated))
					Analyze(*dartFn);
		}
	}
	// dart/ only has a closure of the SDK or Flutter when a function that dart/ writes creates it.
	std::vector<DartFunction*> pending = app.AllFunctions();
	while (!pending.empty()) {
		auto* creator = pending.back();
		pending.pop_back();
		if (creator->GetAnalyzedData() == nullptr)
			continue;
		for (auto* closure : closuresLoadedBy(app, *creator->GetAnalyzedData()))
			if (closure->GetAnalyzedData() == nullptr && isNonImplicitClosure(*closure)) {
				Analyze(*closure);
				pending.push_back(closure);
			}
	}
}

void CodeAnalyzer::Analyze(DartFunction& dartFn)
{
	if (dartFn.Size() == 0 || dartFn.GetAnalyzedData() != nullptr)
		return;

	// start from PayloadAddress or Address?
	// the assemblies will be deleted after finish analysis because assembly with details consume too much memory
	auto asm_insns = disassemble(dartFn);
	dartFn.SetAnalyzedData(std::make_unique<AnalyzedFnData>(app, dartFn, convertAsm(asm_insns), machineCodeOf(asm_insns)));

	dartFn.GetAnalyzedData()->callsInTry = CallsInTry(dartFn, app);

	asm2il(&dartFn, asm_insns);
}

#endif // NO_CODE_ANALYSIS

AsmInstructions CodeAnalyzer::disassemble(const DartFunction& dartFn)
{
	return disasmer.Disasm((uint8_t*)dartFn.MemAddress(), dartFn.Size(), dartFn.Address());
}

std::vector<MachineInstr> CodeAnalyzer::machineCodeOf(AsmInstructions& asm_insns) const
{
	std::vector<MachineInstr> machineInstrs;
	for (size_t i = 0; i < asm_insns.Count(); ++i)
		machineInstrs.push_back(disasmer.Decode(*asm_insns.Ptr(i)));
	return machineInstrs;
}

std::vector<MachineInstr> CodeAnalyzer::MachineCodeOf(const DartFunction& dartFn)
{
	auto asm_insns = disassemble(dartFn);
	return machineCodeOf(asm_insns);
}

std::string FnParamInfo::ToString() const
{
	std::string txt = isRequired ? "required " : "";
	txt += type ? type->ToString() : "dynamic";
	txt += ' ';
	txt += name.empty() ? "_" : name;
	if (val) {
		txt += " = ";
		txt += val->ToString();
	}
	if (valReg.IsSet() || localOffset) {
		txt += " /* ";
		if (paramReg.IsSet()) {
			txt += paramReg.Name();
			txt += " => ";
		}
		if (valReg.IsSet()) {
			txt += valReg.Name();
			if (localOffset)
				txt += ", ";
		}
		if (localOffset)
			txt += std::format("fp-{:#x}", -localOffset);
		txt += " */";
	}
	return txt;
}

void FnParams::NumberNamedParams()
{
	const auto lastFixedPosition = numFixedParam > 0 ? params[numFixedParam - 1].position : -1;
	if (!isNamedParam)
		return;
	for (int i = numFixedParam; i < NumParam(); i++)
		params[i].position = lastFixedPosition ? std::optional(*lastFixedPosition + 1 + i - numFixedParam) : std::nullopt;
}

std::vector<A64::Register> FnParams::ArgumentRegisters() const
{
	std::vector<A64::Register> cpuOrder, fpuOrder;
	for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs)
		cpuOrder.push_back(A64::Register{ reg });
	for (const auto reg : dart::DartCallingConvention::kFpuRegistersForArgs)
		fpuOrder.push_back(A64::Register{ (A64::Register::Value)(A64::Register::V0 + (int)reg) });
	std::vector<A64::Register> registers;
	for (const auto& order : { cpuOrder, fpuOrder }) {
		size_t passedCount = 0;
		for (const auto& param : params)
			if (const auto position = std::ranges::find(order, param.paramReg); position != order.end())
				passedCount = std::max(passedCount, (size_t)(position - order.begin()) + 1);
		registers.insert(registers.end(), order.begin(), order.begin() + passedCount);
	}
	return registers;
}

std::optional<std::vector<A64::Register>> ArgumentsInRegisters::KnownRegisters() const
{
	if (MinInCpuRegisters() != maxInCpuRegisters || MinInFpuRegisters() != maxInFpuRegisters || (maxInFpuRegisters != 0 && maxInCpuRegisters > 1))
		return std::nullopt;
	return PossibleRegisters();
}

std::optional<bool> ArgumentsInRegisters::HoldsUnboxedInt(A64::Register reg) const
{
	IntEvidence evidence{ withUnboxedInt.contains((int)reg), withObject.contains((int)reg) };
	if (const auto fromUse = evidenceFromUse.find((int)reg); fromUse != evidenceFromUse.end())
		evidence |= fromUse->second;
	return evidence.IsUnboxed();
}

int ArgumentsInRegisters::CountBeforeStack() const
{
	const bool areCountsKnown = MinInCpuRegisters() == maxInCpuRegisters && MinInFpuRegisters() == maxInFpuRegisters;
	const bool fillRegisters = maxInCpuRegisters == (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs) || maxInFpuRegisters == (int)std::size(dart::DartCallingConvention::kFpuRegistersForArgs);
	return areCountsKnown && fillRegisters ? maxInCpuRegisters + maxInFpuRegisters : 0;
}

std::vector<A64::Register> ArgumentsInRegisters::CpuRegistersWithPossibleLeftovers() const
{
	std::vector<A64::Register> registers;
	for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs | std::views::take(maxInCpuRegisters + possibleLeftoverCount))
		registers.push_back(A64::Register{ reg });
	return registers;
}

std::vector<A64::Register> ArgumentsInRegisters::FpuRegisters() const
{
	std::vector<A64::Register> registers;
	for (const auto reg : dart::DartCallingConvention::kFpuRegistersForArgs | std::views::take(maxInFpuRegisters))
		registers.push_back(A64::Register{ (A64::Register::Value)(A64::Register::V0 + (int)reg) });
	return registers;
}

std::vector<A64::Register> ArgumentsInRegisters::PossibleRegisters() const
{
	auto registers = CpuRegistersWithPossibleLeftovers();
	registers.resize(maxInCpuRegisters);
	const auto fpuRegisters = FpuRegisters();
	registers.insert(registers.end(), fpuRegisters.begin(), fpuRegisters.end());
	return registers;
}

bool IsArgumentsDescriptor(const dart::Array& array)
{
	if (array.Length() < 5 || array.At(array.Length() - 1) != dart::Object::null())
		return false;
	for (intptr_t i = 0; i < 4; i++)
		if (array.At(i).IsHeapObject())
			return false;
	return true;
}

dart::ArrayPtr ArgumentsDescriptorIn(const VarValue* value)
{
	if (value == nullptr || value->RawTypeId() != dart::kArrayCid || !value->HasValue())
		return dart::Array::null();
	const auto ptr = static_cast<const VarArray*>(value)->ptr;
	return IsArgumentsDescriptor(dart::Array::Handle(ptr)) ? ptr : dart::Array::null();
}

std::optional<std::vector<A64::Register>> ArgumentRegistersOf(DartFunction& fn)
{
	if (fn.FullName() == kMapFromLiteral)
		return std::vector<A64::Register>{};
	if (kPassesArgumentsInRegisters && IsGetValueOrData(fn.FullName()))
		return std::vector{ A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] }, A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[1] } };
	if (const auto* analyzed = fn.GetAnalyzedData())
		return analyzed->params.ArgumentRegisters();
	return fn.ArgumentsFromCallers().KnownRegisters();
}

std::optional<std::vector<A64::Register>> ExplicitParameterRegisters(DartFunction& fn)
{
	if (fn.GetAnalyzedData() == nullptr) {
		auto known = ArgumentRegistersOf(fn);
		if (known && !known->empty())
			known->erase(known->begin(), known->begin() + dart::Function::Handle(fn.Ptr()).NumImplicitParameters());
		return known;
	}
	const auto& params = fn.GetAnalyzedData()->params;
	const auto fixedParams = params.ParamsBeforeOptionalOnes();
	if (!std::ranges::all_of(fixedParams, [](const FnParamInfo& param) { return param.paramReg.IsSet(); }))
		return std::nullopt;
	auto registers = params.ArgumentRegisters();
	if (params.implicitParamName && !registers.empty() && !registers.front().IsDecimal())
		registers.erase(registers.begin());
	if (registers.empty() || !registers.back().IsDecimal())
		return registers;
	if (registers.front().IsDecimal())
		return registers;
	// The last double or last other argument may be a leftover
	// when the function ignores it and no call holds a value made for it.
	const auto& fromCallers = fn.ArgumentsFromCallers();
	const auto isArgument = [&](A64::Register reg) { return fromCallers.registersMaybeRead.contains((int)reg) || fromCallers.withValueMadeForCall.contains((int)reg); };
	const auto firstDecimal = std::ranges::find_if(registers, &A64::Register::IsDecimal);
	if (!isArgument(*std::prev(firstDecimal)) || !isArgument(registers.back()))
		return std::nullopt;
	const int implicitCount = params.implicitParamName ? 1 : 0;
	std::vector<A64::Register> inOrder(registers.size());
	for (const auto& param : fixedParams) {
		if (!param.position || *param.position + implicitCount < 0 || *param.position >= (int)inOrder.size())
			return std::nullopt;
		if (*param.position >= 0)
			inOrder[*param.position] = param.paramReg;
	}
	return std::ranges::all_of(inOrder, &A64::Register::IsSet) ? std::optional(inOrder) : std::nullopt;
}

static bool takesArgumentIn(DartFunction& fn, A64::Register reg)
{
	const auto registers = *ArgumentRegistersOf(fn);
	return std::ranges::find(registers, reg) != registers.end();
}

CallerValueUse UseOfCallerValue(const DartApp& app, const std::vector<MachineInstr>& code, A64::Register reg)
{
	CallerValueUse use;
	// The places to go on from, and whether the register still holds the caller's value there:
	// most stubs may change it, which only code that doesn't need it calls.
	std::set<std::pair<size_t, bool>> visited;
	const bool mayReturnRegister = reg == A64::Register::V0 && !ReturnsInR0(code) && std::ranges::any_of(code, [](const MachineInstr& instr) { return instr.writes[A64::Register::V0]; });
	for (std::vector<std::pair<size_t, bool>> pending{ { 0, true } }; !pending.empty(); ) {
		auto [index, isKept] = pending.back();
		pending.pop_back();
		for (; index < code.size() && visited.emplace(index, isKept).second; ++index) {
			const auto& instr = code[index];
			if (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR) {
				auto* callee = app.FunctionStartingAt(instr.branchTarget);
				if (callee != nullptr && callee->IsStub()) {
					const auto registers = callee->AsStub()->ArgumentRegisters();
					const bool isArgument = isKept && registers && std::ranges::find(*registers, reg) != registers->end();
					use.mayBeRead |= isArgument;
					use.isReadUnchanged |= isArgument;
					if (callee->AsStub()->ThrowsError())
						break;
					isKept = isKept && callee->AsStub()->KeepsRegisters();
					continue;
				}
				// A call before a trap is one of the Dart runtime that throws an error.
				// It takes its arguments on the stack, so it doesn't read the register.
				const bool throwsRuntimeError = instr.id == ARM64_INS_BLR && index + 1 < code.size() && code[index + 1].id == ARM64_INS_BRK;
				if (isKept && !throwsRuntimeError)
					use.callAddrs.push_back(instr.addr);
				break;
			}
			if (instr.reads[reg]) {
				use.mayBeRead = true;
				use.isReadUnchanged |= isKept;
				break;
			}
			if (instr.id == ARM64_INS_RET)
				use.mayBeRead |= isKept && mayReturnRegister;
			if (instr.writes[reg] || instr.id == ARM64_INS_RET || instr.id == ARM64_INS_BR)
				break;
			if (const auto target = std::ranges::lower_bound(code, instr.branchTarget, {}, &MachineInstr::addr); target != code.end() && target->addr == instr.branchTarget)
				pending.emplace_back(target - code.begin(), isKept);
			if (instr.id == ARM64_INS_B && instr.cc == ARM64_CC_INVALID)
				break;
		}
	}
	return use;
}

// Returns whether the function reads what its caller left in the register, or passes it to a function that takes an argument in it.
static bool usesRegisterOfCaller(DartFunction& fn, A64::Register reg, std::set<DartFunction*> callers = {})
{
	callers.insert(&fn);
	auto& data = *fn.GetAnalyzedData();
	const auto use = UseOfCallerValue(data.app, data.machineInstrs, reg);
	return use.mayBeRead || std::ranges::any_of(use.callAddrs, [&](uint64_t callAddr) {
		auto* callee = data.app.FunctionStartingAt(data.MachineInstrAt(callAddr).branchTarget);
		if (callee == nullptr || !ArgumentRegistersOf(*callee->AsFunction()))
			return false;
		auto& calleeFn = *callee->AsFunction();
		return takesArgumentIn(calleeFn, reg) || (calleeFn.GetAnalyzedData() != nullptr && !callers.contains(&calleeFn) && usesRegisterOfCaller(calleeFn, reg, callers));
	});
}

std::vector<A64::Register> PossibleFurtherArgumentRegisters(DartFunction& fn)
{
	if (fn.GetAnalyzedData() == nullptr)
		return {};
	std::vector<A64::Register> known = *ArgumentRegistersOf(fn);
	if (fn.Ptr() == dart::Function::null()) {
		known.clear();
		for (const auto& param : fn.GetAnalyzedData()->params.params)
			known.push_back(param.paramReg);
	}
	std::vector<A64::Register> possible;
	std::ranges::copy_if(fn.ArgumentsFromCallers().PossibleRegisters(), std::back_inserter(possible), [&](A64::Register reg) {
		return std::ranges::find(known, reg) == known.end() && fn.ArgumentsFromCallers().registersMaybeRead.contains((int)reg);
	});
	return possible;
}

std::vector<A64::Register> ArgumentRegistersReadBy(DartFunction& fn)
{
	auto registers = *ArgumentRegistersOf(fn);
	std::erase_if(registers, [&](A64::Register reg) { return !usesRegisterOfCaller(fn, reg); });
	return registers;
}

int32_t OuterTypeArgumentsOffset(const dart::Function& closure)
{
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	return (int32_t)dart::Closure::element_offset(dart::UntaggedClosure::FunctionTypeArgumentsIndex(dart::Closure::HasDelayedTypeArgumentsField(closure), dart::Closure::HasInstantiatorTypeArgumentsField(closure)));
#else
	return (int32_t)dart::Closure::function_type_arguments_offset();
#endif
}

bool ReadsArgumentsDescriptor(DartFunction& fn)
{
	return usesRegisterOfCaller(fn, A64::Register::R4);
}

std::set<int> RegistersWithPossibleArguments(DartFunction& fn)
{
	const auto known = *ArgumentRegistersOf(fn);
	std::set<int> registers;
	for (const auto reg : known)
		registers.insert((int)reg);
	const auto further = PossibleFurtherArgumentRegisters(fn);
	const auto addUpTo = [&](const auto& order, int firstRegister, int maxCount) {
		for (const auto argumentReg : order | std::views::take(maxCount))
			registers.insert(firstRegister + (int)argumentReg);
	};
	if (!std::ranges::all_of(further, &A64::Register::IsDecimal))
		addUpTo(dart::DartCallingConvention::kCpuRegistersForArgs, A64::Register::R0, fn.ArgumentsFromCallers().maxInCpuRegisters);
	if (std::ranges::any_of(further, &A64::Register::IsDecimal))
		addUpTo(dart::DartCallingConvention::kFpuRegistersForArgs, A64::Register::V0, fn.ArgumentsFromCallers().maxInFpuRegisters);
	// A direct call to an SDK/Flutter method can forward an optional positional
	// argument that the caller never writes locally.  Keep the corresponding
	// live-in register in SSA long enough for call-site argument discovery to
	// prove the forwarding.  This is bounded by source metadata and applies only
	// to CPU positional parameters.  It does not make an unknown register an
	// argument on its own.
	if (const auto* analyzed = fn.GetAnalyzedData()) {
		std::set<int> sourceCpuRegisters;
		for (const auto& il : analyzed->il_insns) {
			if (il->Kind() != ILInstr::Call)
				continue;
			auto* target = const_cast<CallInstr*>(static_cast<const CallInstr*>(il.get()))->GetFunction();
			if (target == nullptr || target->IsStub())
				continue;
			const auto& targetFn = *target->AsFunction();
			const auto* source = targetFn.Class().SourceMethod(targetFn.Name());
			if (source == nullptr || source->isGeneric || targetFn.IsStatic() || targetFn.Ptr() == dart::Function::null())
				continue;
			const bool cpuOnly = std::ranges::all_of(source->parameters, [](const auto& parameter) {
				return !parameter.isNamed && parameter.type.find("double") == std::string::npos && parameter.type.find("num") == std::string::npos
					&& parameter.type.find("Float32x4") == std::string::npos && parameter.type.find("Float64x2") == std::string::npos
					&& parameter.type.find("Int32x4") == std::string::npos;
			});
			if (cpuOnly) {
				const int registerCount = (int)source->parameters.size() + (targetFn.IsStatic() ? 0 : 1);
				for (int index = 0; index < registerCount; ++index) {
					const int registerIndex = 1 + index;
					if (registerIndex < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs))
						sourceCpuRegisters.insert((int)A64::Register::R0 + registerIndex);
				}
			}
		}
		registers.insert(sourceCpuRegisters.begin(), sourceCpuRegisters.end());
	}
	return registers;
}

std::optional<int> DeclaredFixedParameterCount(DartFunction& fn)
{
	const auto* analyzed = fn.GetAnalyzedData();
	if (analyzed == nullptr || analyzed->params.NumOptionalParam() == 0)
		return std::nullopt;
	const auto& params = analyzed->params;
	if (params.isNamedParam && std::ranges::any_of(params.params | std::views::drop(params.numFixedParam), [](const FnParamInfo& param) { return param.name.empty(); }))
		return std::nullopt;
	const auto registers = params.ArgumentRegisters();
	// Without direct calls, nothing shows whether it has parameters it doesn't read.
	const bool mayHaveUnreadParams = !PossibleFurtherArgumentRegisters(fn).empty() || (registers.empty() && fn.DirectCallCount() == 0);
	if (std::ranges::any_of(registers, &A64::Register::IsDecimal) || (params.numSubtractedFixedParam == 0 && mayHaveUnreadParams))
		return std::nullopt;
	const int explicitFixedCount = std::max(params.numSubtractedFixedParam, (int)registers.size()) - (params.implicitParamName ? 1 : 0);
	std::vector<std::string> fixedNames;
	for (int i = 0; i < explicitFixedCount; ++i)
		fixedNames.push_back(params.NameOfArg(i));
	for (int i = 0; i < params.NumParam(); ++i) {
		const auto name = params.ArgName(i);
		const bool isFixedName = std::ranges::find(fixedNames, name) != fixedNames.end();
		if (i < params.numFixedParam ? name != params.implicitParamName && !isFixedName : !params.isNamedParam && isFixedName)
			return std::nullopt;
	}
	return explicitFixedCount;
}

std::optional<std::string> AnalyzedFnData::OwnNameOfParam(int index) const
{
	const bool mayHaveName = index < params.NumParam() && (dartFn.HasFunctionObject() || index >= params.numFixedParam);
	return mayHaveName && !params.params[index].name.empty() && params.params[index].name != "_" ? std::optional(params.params[index].name) : std::nullopt;
}

std::string FnParams::ToString() const
{
	std::string txt;
	for (int i = 0; i < params.size(); i++) {
		if (i != 0)
			txt += ", ";
		if (i == numFixedParam)
			txt += isNamedParam ? '{' : '[';

		txt += params[i].ToString();
	}

	if (numFixedParam < params.size())
		txt += isNamedParam ? '}' : ']';

	return txt;
}
