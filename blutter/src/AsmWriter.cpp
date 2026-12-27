#include "pch.h"
#include "AsmWriter.h"
#include "CodeAnalyzer.h"
#include "DartFunction.h"
#include "DartStub.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "LateFieldRead.h"
#include "Util.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <ranges>

namespace {

bool hasFixedMeaning(int reg) {
	static const std::set<int> registers{ A64::SP_REG, dart::DISPATCH_TABLE_REG, dart::NULL_REG, dart::THR, dart::PP, dart::HEAP_BITS, dart::FPREG,
		A64::Register::R30, A64::Register::ZR, A64::Register::CSP };
	return registers.contains(reg);
}

bool takesArgumentsInRegisters(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return il->Kind() == ILInstr::GdtCall || (callee != nullptr && !callee->IsStub());
}

// The text of a list or object leaves out some of its contents, which the assembly that loads it shows.
bool showsItsContents(const VarValue& constant) {
	switch (constant.RawTypeId()) {
	case dart::kTypeArgumentsCid:
	case dart::kTypeCid:
	case dart::kRecordTypeCid:
	case dart::kTypeParameterCid:
	case dart::kFunctionTypeCid:
	case dart::kSentinelCid:
	case dart::kSmiCid:
	case dart::kMintCid:
	case dart::kIntegerCid:
		return true;
	default:
		return false;
	}
}

bool isStackSlot(const AsmInput& input) { return input.name != input.reg.Name(); }

std::string ofCaller(A64::Register reg) {
	std::string name = reg.Name();
	name.front() = (char)std::toupper(name.front());
	return "caller" + name;
}

}  // namespace

bool ConvertsInt(const ILInstr* il) {
	return il != nullptr && (il->Kind() == ILInstr::BoxInt64 || il->Kind() == ILInstr::LoadInt32);
}

bool LoadsUnboxedInt(const ILInstr* il) {
	return il != nullptr && il->Kind() == ILInstr::LoadField && static_cast<const LoadFieldInstr*>(il)->size == dart::kWordSize && !static_cast<const LoadFieldInstr*>(il)->dstReg.IsDecimal();
}

DartText WithIntConversion(const ILInstr& definition, const DartText& number) {
	return definition.Kind() == ILInstr::BoxInt64 ? "boxed(" + number + ")" : definition.Kind() == ILInstr::LoadInt32 ? "unboxed(" + number + ")" : number;
}

std::vector<AsmInput> AsmWriter::inputsOf(ILInstr* il) const {
	const auto& reaching = code.Reaching();
	std::vector<AsmInput> inputs;
	std::set<int> known;
	const auto add = [&](A64::Register reg, uint64_t readAddr, SsaValue* value) {
		const bool isLeftoverContext = takesArgumentsInRegisters(il) && contexts.IsContext(value);
		if (!isLeftoverContext && known.insert((int)reg).second)
			inputs.push_back({ reg.Name(), reg, readAddr, value });
	};
	const auto valuesAt = [&](const auto& values) { return std::ranges::subrange(values.lower_bound({ il->Start(), 0 }), values.lower_bound({ il->Start() + 1, 0 })); };
	// Besides its result, a call can leave part of a record in r1, but no value in the other registers that it changes.
	const auto holdsNoValue = [&](int reg, const SsaValue* value) { return takesArgumentsInRegisters(il) && value->kind == SsaValue::Clobbered && reg != A64::Register::R1; };
	for (const auto& [read, value] : valuesAt(reaching.useOf))
		if (!holdsNoValue(read.second, value))
			add(A64::Register::Value(read.second), il->Start(), value);
	if (il->Kind() == ILInstr::LoadFrameSlot)
		inputs.push_back({ "slot", static_cast<LoadFrameSlotInstr*>(il)->dstReg, il->Start(), reaching.slotValueAt.at(il->Start()) });
	for (const auto& [read, value] : valuesAt(reaching.registerAtCall))
		add(A64::Register::Value(read.second), il->Start(), value);
	for (const auto& [read, value] : valuesAt(reaching.furtherRegisterAtCall)) {
		if (A64::Register{ A64::Register::Value(read.second) }.IsDecimal())
			continue;
		const auto* allocation = code.InstructionOfKindAt<CallInstr>(value->defAddr, ILInstr::Call);
		const auto object = allocation != nullptr ? code.ObjectAllocatedBy(allocation) : std::nullopt;
		if (!object || *object->instructionAddrs.rbegin() < il->Start())
			add(A64::Register::Value(read.second), il->Start(), value);
	}
	for (const auto& [callAndSlot, store] : valuesAt(reaching.stackArgumentAtCall)) {
		const A64::Register reg = A64::Register::Value(store.second);
		inputs.push_back({ std::format("sp{}", callAndSlot.second * dart::kWordSize), reg, store.first, code.ValueReadAt(store.first, reg) });
	}
	if (il->Kind() == ILInstr::Return && !code.Function().IsKnownToReturnNothing()) {
		SsaValue* returned = reaching.returnOf.at(il->Start());
		const bool isKnown = returned->kind != SsaValue::Clobbered && returned->kind != SsaValue::LiveIn;
		for (const auto reg : isKnown ? std::vector<int>{ returned->var.reg } : std::vector<int>{ A64::Register::R0, A64::Register::V0 })
			add(A64::Register::Value(reg), il->Start(), isKnown ? returned : nullptr);
	}
	for (const auto& instr : il->Kind() != ILInstr::LoadValue && il->Kind() != ILInstr::InstanceOf ? code.MachineInstructionsOf(il) : std::span<const MachineInstr>{})
		for (int reg = 0; reg < A64::Register::kNumberOfRegisters; ++reg) {
			if (instr.reads[reg] && !hasFixedMeaning(reg))
				add(A64::Register::Value(reg), il->Start(), nullptr);
			if (instr.writes[reg])
				known.insert(reg);
		}
	if (takesArgumentsInRegisters(il)) {
		const auto addWhenWritten = [&](A64::Register reg) {
			if (!code.MayHoldValueWrittenSinceCall(reg, il->Start(), reaching.registersWithPossibleArguments.contains((int)reg)))
				return;
			const auto writers = code.LastWritersBefore(il->Start(), [&](ILInstr* writer) { return code.WritesRegister(writer, reg); });
			// The code loads an arguments descriptor into r4 as a constant, so any other value in r4 isn't one.
			if (reg == A64::Register::R4 && std::ranges::any_of(writers, [](const ILInstr* writer) { return writer != nullptr && writer->Kind() != ILInstr::LoadValue; }))
				return;
			const auto held = reaching.furtherRegisterAtCall.find({ il->Start(), (int)reg });
			const bool isLeftByCall = std::ranges::all_of(writers, [&](ILInstr* writer) { return writer != nullptr && code.MayReturnValue(writer); });
			const auto written = writers.size() == 1 && *writers.begin() != nullptr ? reaching.defOf.find({ (*writers.begin())->Start(), (int)reg }) : reaching.defOf.end();
			add(reg, il->Start(), held != reaching.furtherRegisterAtCall.end() && !isLeftByCall ? held->second : written != reaching.defOf.end() ? written->second : nullptr);
		};
		addWhenWritten(A64::Register::R4);
		for (const auto fpuRegister : dart::DartCallingConvention::kFpuRegistersForArgs)
			addWhenWritten(A64::Register::Value(A64::Register::V0 + (int)fpuRegister));
	}
	return inputs;
}

std::set<ILInstr*> AsmWriter::writersOf(const AsmInput& input) const {
	return code.LastWritersBefore(input.readAddr, [&](ILInstr* writer) { return code.WritesRegister(writer, input.reg); });
}

std::string AsmWriter::inputOfFunction(A64::Register reg, Consumed& consumed) const {
	const auto& params = code.Params().params;
	const auto param = std::ranges::find(params, reg, &FnParamInfo::paramReg);
	if (param == params.end())
		return ofCaller(reg);
	const auto render = RenderParam(code.AnalyzedData(), (int)(param - params.begin()));
	if (!render.grounded)
		return ofCaller(reg);
	consumed.add(render);
	return render.text;
}

bool AsmWriter::joinsConvertedInt(const SsaValue* value, std::set<const SsaValue*>& visited) const {
	if (value->kind != SsaValue::Phi || !visited.insert(value).second)
		return false;
	return std::ranges::any_of(value->operands, [&](SsaValue* operand) {
		const SsaValue* joined = finalReplacement(operand);
		const ILInstr* definition = code.DefinitionOf(joined);
		return ((ConvertsInt(definition) || LoadsUnboxedInt(definition)) && !Shows(definition->Start())) || isUnboxedParameter(joined) || joinsConvertedInt(joined, visited);
	});
}

bool AsmWriter::isUnboxedParameter(const SsaValue* value) const {
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition == nullptr || definition->Kind() != ILInstr::SetupParameters)
		return false;
	std::bitset<A64::Register::kNumberOfRegisters> unboxed;
	for (const auto& instr : code.MachineInstructionsOf(definition))
		if (instr.id == ARM64_INS_SBFX || (instr.id == ARM64_INS_MOV && (instr.reads & unboxed).any()))
			unboxed |= instr.writes;
	return value->var.slot ? unboxed.any() : unboxed[value->var.reg];
}

std::optional<DartText> AsmWriter::textOf(const AsmInput& input, Consumed& consumed) {
	if (input.reg == A64::NULL_REG)
		return "null";
	if (input.reg == A64::Register::ZR)
		return "0";
	if (input.value == nullptr && writersOf(input) == std::set<ILInstr*>{ nullptr })
		return inputOfFunction(input.reg, consumed);
	if (const auto context = contexts.TextOfOwnContext(input.value))
		return *context;
	if (input.value != nullptr && input.value->kind == SsaValue::LiveIn) {
		if (const auto typeArguments = values.OwnTypeArguments(input.value, consumed))
			return *typeArguments;
		const auto& [isSlot, reg, offset] = input.value->var;
		if (!isSlot) {
			const auto setup = std::ranges::find_if(code.All(), [&](const auto& il) { return il->Kind() == ILInstr::SetupParameters && code.WritesRegister(il.get(), A64::Register::Value(reg)); });
			if (setup == code.All().end())
				return ofCaller(A64::Register::Value(reg));
			const auto writers = code.MachineInstructionsOf(setup->get()) | std::views::reverse;
			const auto lastWriter = std::ranges::find_if(writers, [&](const MachineInstr& instr) { return instr.writes[reg]; });
			return lastWriter->addr == code.Params().typeArgumentCountLoadAddr ? std::optional<DartText>("callerR4.field_10") : std::nullopt;
		}
		return offset >= 2 * dart::kWordSize ? std::optional<DartText>("callerSp" + std::to_string(offset - 2 * dart::kWordSize)) : std::nullopt;
	}
	if (std::set<const SsaValue*> visited; input.value != nullptr && (joinsConvertedInt(input.value, visited) || isUnboxedParameter(input.value)))
		return std::nullopt;
	ILInstr* definition = input.value != nullptr ? code.DefinitionOf(input.value) : nullptr;
	if (definition != nullptr && definition->Kind() == ILInstr::LoadClassId) {
		const auto object = values.ObjectAt(definition->Start(), static_cast<LoadClassIdInstr*>(definition)->objReg, consumed);
		return object ? std::optional("classId(" + object->text + ")") : std::nullopt;
	}
	const auto* constant = input.value != nullptr ? values.LoadedConstant(input.value) : code.ConstantReadAt(input.readAddr, input.reg);
	if (constant != nullptr && constant->RawTypeId() == dart::kIntegerCid && static_cast<const VarInteger*>(constant)->intTypeId == VarValue::NativeInt)
		return constant->ToString();
	const auto object = input.value != nullptr ? values.ObjectValue(input.value, consumed) : values.ObjectAt(input.readAddr, input.reg, consumed);
	if (!object)
		return constant != nullptr && showsItsContents(*constant) ? std::optional<DartText>(constant->ToString()) : std::nullopt;
	if (LoadsUnboxedInt(definition) && !Shows(definition->Start()))
		return "unboxed(" + object->text + ")";
	return definition != nullptr && !values.WritesIntConversion(input.value) ? WithIntConversion(*definition, object->text) : object->text;
}

std::string AsmWriter::callWhenEqual(ILInstr* compare) const {
	const auto branch = code.EqualityBranchAtEndOf(code.BlockOf(compare->Start()));
	if (!branch || branch->compare != compare)
		return "";
	for (const auto& il : code.InstructionsIn(code.BlockOf(branch->targetWhereEqual)))
		if (auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il.get())->GetFunction() : nullptr; callee != nullptr && callee->IsStub())
			return callee->AsStub()->ThrowsError() || RunsLateFieldInitializer(il.get()) ? "  // calls " + callee->FullName() + " when equal" : "";
	return "";
}

std::optional<DartText> AsmWriter::Write(ILInstr* il, Consumed& consumed) {
	DartText text = "asm(" + Util::UnescapeWithQuote(shown.textOf(il) + callWhenEqual(il));
	const bool readsUnwrittenRegisters = takesArgumentsInRegisters(il) || il->Kind() == ILInstr::Return;
	for (const auto& input : inputsOf(il)) {
		const auto held = textOf(input, consumed);
		if (!held && input.value != nullptr)
			return std::nullopt;
		const auto* constant = !held && isStackSlot(input) ? code.ConstantReadAt(input.readAddr, input.reg) : nullptr;
		const bool isLeftByCall = !held && input.reg == A64::Register::V0 && std::ranges::all_of(writersOf(input), [&](ILInstr* writer) { return writer != nullptr && code.MayReturnValue(writer); });
		if (held || readsUnwrittenRegisters || isLeftByCall)
			text += ", " + input.name + ": " + held.value_or(isLeftByCall ? "returnedD0" : constant != nullptr ? constant->ToString() : input.name);
	}
	return text + ")";
}

std::vector<SsaValue*> AsmWriter::UnwritableValuesReadBy(ILInstr* il) {
	std::vector<SsaValue*> unwritable;
	Consumed ignored;
	for (const auto& input : inputsOf(il))
		if (input.value != nullptr && !textOf(input, ignored))
			unwritable.push_back(input.value);
	return unwritable;
}

std::set<ILInstr*> AsmWriter::WritersOfUnlistedRegisters(ILInstr* il) {
	std::set<ILInstr*> writers;
	Consumed ignored;
	for (const auto& input : inputsOf(il))
		if (input.value == nullptr && !textOf(input, ignored)) {
			writers.merge(writersOf(input));
			if (isStackSlot(input) && code.ConstantReadAt(input.readAddr, input.reg) == nullptr)
				writers.insert(code.InstructionAt(input.readAddr));
		}
	if (code.ReadsFlags(il))
		writers.merge(code.LastWritersBefore(il->Start(), [&](ILInstr* writer) { return std::ranges::any_of(code.MachineInstructionsOf(writer), &MachineInstr::writesFlags); }));
	writers.erase(nullptr);
	return writers;
}
