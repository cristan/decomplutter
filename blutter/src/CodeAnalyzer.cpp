#include "pch.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"

#ifndef NO_CODE_ANALYSIS

AnalyzedFnData::AnalyzedFnData(DartApp& app, DartFunction& dartFn, AsmTexts asmTexts, std::vector<MachineInstr> machineInstrs)
	: app(app), dartFn(dartFn), asmTexts(std::move(asmTexts)), machineInstrs(std::move(machineInstrs))
{
	if (dartFn.Ptr() == dart::Function::null())
		return;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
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
	for (auto lib : app.libs) {
		for (auto cls : lib->classes) {
			for (auto dartFn : cls->Functions())
				Analyze(*dartFn);
		}
	}
}

void CodeAnalyzer::Analyze(DartFunction& dartFn)
{
	if (dartFn.Class().Library().isInternal || dartFn.Size() == 0 || dartFn.GetAnalyzedData() != nullptr)
		return;

	// start from PayloadAddress or Address?
	// the assemblies will be deleted after finish analysis because assembly with details consume too much memory
	auto asm_insns = disasmer.Disasm((uint8_t*)dartFn.MemAddress(), dartFn.Size(), dartFn.Address());

	std::vector<MachineInstr> machineInstrs;
	for (size_t i = 0; i < asm_insns.Count(); ++i)
		machineInstrs.push_back(disasmer.Decode(*asm_insns.Ptr(i)));
	dartFn.SetAnalyzedData(std::make_unique<AnalyzedFnData>(app, dartFn, convertAsm(asm_insns), std::move(machineInstrs)));

	asm2il(&dartFn, asm_insns);
}

#endif // NO_CODE_ANALYSIS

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

std::optional<std::vector<A64::Register>> ArgumentRegistersOf(DartFunction& fn)
{
	if (fn.FullName() == kMapFromLiteral)
		return std::vector<A64::Register>{};
	if (IsGetValueOrData(fn.FullName()))
		return std::vector{ A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] }, A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[1] } };
	const auto* analyzed = fn.GetAnalyzedData();
	return analyzed != nullptr ? std::optional(analyzed->params.ArgumentRegisters()) : std::nullopt;
}

FnParamInfo* FnParams::findValReg(A64::Register reg)
{
	for (auto& param : params) {
		if (param.valReg == reg) {
			return &param;
		}
	}
	return nullptr;
}

bool FnParams::movValReg(A64::Register dstReg, A64::Register srcReg)
{
	for (auto& param : params) {
		if (param.valReg == srcReg) {
			param.valReg = dstReg;
			return true;
		}
	}
	return false;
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
