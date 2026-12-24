#include "pch.h"
#include "FilledArray.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <map>
#include <ranges>

namespace {

// The element count AllocateArray is called with: a Smi constant in r2.
std::optional<int64_t> allocatedLength(const FunctionInstructions& code, ILInstr* alloc) {
	SsaValue* length = code.ValueReadAt(alloc->Start(), A64::Register::R2);
	ILInstr* load = length != nullptr ? code.DefinitionOf(length) : nullptr;
	if (load == nullptr || load->Kind() != ILInstr::LoadValue)
		return std::nullopt;
	VarValue* smi = static_cast<LoadValueInstr*>(load)->GetValue().Value();
	if (smi == nullptr || !smi->HasValue() || smi->RawTypeId() != dart::kIntegerCid)
		return std::nullopt;
	const int64_t raw = static_cast<VarInteger*>(smi)->val;
	if (raw <= 0 || (raw & ((int64_t{ 1 } << dart::kSmiTagSize) - 1)) != 0)
		return std::nullopt;
	return raw >> dart::kSmiTagSize;
}

struct ElementStore {
	A64::Register arrReg;
	int64_t index;
	A64::Register valReg;
};

// Returns the array element that the instruction stores in if its object is an array, which the caller has to check.
// A store at a constant index is often analyzed as one to a field.
std::optional<ElementStore> elementStore(ILInstr* il) {
	if (il->Kind() == ILInstr::StoreArrayElement) {
		auto* store = static_cast<StoreArrayElementInstr*>(il);
		if (store->idx.kind == VarStorage::SmallImm)
			return ElementStore{ store->arrReg, store->idx.offset, store->valReg };
	}
	if (il->Kind() == ILInstr::StoreField) {
		auto* store = static_cast<StoreFieldInstr*>(il);
		const int64_t dataOffset = (int64_t)store->offset + dart::kHeapObjectTag - dart::Array::data_offset();
		if (dataOffset >= 0)
			return ElementStore{ store->objReg, dataOffset / dart::kCompressedWordSize, store->valReg };
	}
	return std::nullopt;
}

// Returns the Dart of an int that the code loads as an immediate in its tagged form, which is twice its value.
std::optional<ReturnValueRender> smiLiteral(VarValue* value) {
	if (value == nullptr || value->RawTypeId() != dart::kIntegerCid || static_cast<VarInteger*>(value)->intTypeId != VarValue::NativeInt)
		return std::nullopt;
	return ReturnValueRender{ std::to_string(static_cast<VarInteger*>(value)->val >> dart::kSmiTagSize), true, ReturnValueKind::Literal };
}

// A value in a scratch register the SSA does not track is known only when precedingInstr, the
// instruction right before the store, loaded it.
FilledArray::Element storedElement(const FunctionInstructions& code, FnParams& params, bool isRecovered, uint64_t storeAddr, A64::Register valReg, ILInstr* precedingInstr) {
	if (valReg == A64::NULL_REG)
		return { storeAddr, valReg, nullptr, { "null", true, ReturnValueKind::Literal } };
	if (valReg == A64::Register::ZR)
		return { storeAddr, valReg, nullptr, { "0", true, ReturnValueKind::Literal } };
	if (SsaValue* value = code.ValueReadAt(storeAddr, valReg)) {
		const auto* def = code.DefinitionOf(value);
		const auto smi = def != nullptr ? smiLiteral(def->GetRegisterLoad().value) : std::nullopt;
		return { storeAddr, valReg, value, smi ? *smi : RenderReturnValue(code, params, isRecovered, value) };
	}
	const auto load = precedingInstr->GetRegisterLoad();
	VarValue* constant = load.reg.IsSet() && load.reg == valReg ? load.value : nullptr;
	const auto smi = smiLiteral(constant);
	return { storeAddr, valReg, nullptr, smi ? *smi : RenderConstant(constant) };
}

}  // namespace

std::optional<FilledArray> FilledArrayPassedTo(const FunctionInstructions& code, FnParams& params, bool isRecovered, const ILInstr* call) {
	const auto& reaching = code.Reaching();
	const auto argStore = reaching.stackArgumentAtCall.find({ call->Start(), 0 });
	if (argStore == reaching.stackArgumentAtCall.end())
		return std::nullopt;
	const auto argUse = reaching.useOf.find(argStore->second);
	if (argUse == reaching.useOf.end())
		return std::nullopt;
	return FilledArrayUsedAt(code, params, isRecovered, argUse->second, argStore->second.first);
}

std::optional<FilledArray> FilledArrayUsedAt(const FunctionInstructions& code, FnParams& params, bool isRecovered, SsaValue* array, uint64_t useAddr) {
	const auto& il_insns = code.All();
	const auto& reaching = code.Reaching();
	ILInstr* alloc = code.DefinitionOf(array);
	if (alloc == nullptr || !IsCallTo(alloc, "AllocateArrayStub"))
		return std::nullopt;
	const auto length = allocatedLength(code, alloc);
	if (!length)
		return std::nullopt;

	FilledArray filled{ .instructionAddrs = { alloc->Start(), useAddr } };
	std::map<int, FilledArray::Element> elementAt;
	for (size_t i = 1; il_insns[i]->Start() != useAddr; ++i) {
		const auto store = elementStore(il_insns[i].get());
		if (!store)
			continue;
		const uint64_t storeAddr = il_insns[i]->Start();
		const auto target = reaching.useOf.find({ storeAddr, (int)store->arrReg });
		if (target == reaching.useOf.end() || target->second != array)
			continue;
		if (!elementAt.emplace(store->index, storedElement(code, params, isRecovered, storeAddr, store->valReg, il_insns[i - 1].get())).second)
			return std::nullopt;
		filled.instructionAddrs.insert(storeAddr);
	}
	for (const auto& [use, usedValue] : reaching.useOf)
		if (usedValue == array && !filled.instructionAddrs.contains(use.first))
			return std::nullopt;
	if ((int64_t)elementAt.size() != *length || elementAt.begin()->first != 0 || elementAt.rbegin()->first != *length - 1)
		return std::nullopt;
	for (auto& element : elementAt | std::views::values)
		filled.elements.push_back(std::move(element));
	return filled;
}
