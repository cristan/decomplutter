#include "pch.h"
#include "FilledArray.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <map>

namespace {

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
std::optional<ReturnValueRender> smiLiteral(const VarValue* value) {
	if (value == nullptr || value->RawTypeId() != dart::kIntegerCid || static_cast<const VarInteger*>(value)->intTypeId != VarValue::NativeInt)
		return std::nullopt;
	return ReturnValueRender{ std::to_string(static_cast<const VarInteger*>(value)->val >> dart::kSmiTagSize), true, ReturnValueKind::Literal };
}

}  // namespace

FilledArray::Element StoredElement(const FunctionInstructions& code, uint64_t storeAddr, A64::Register valReg) {
	if (valReg == A64::NULL_REG)
		return { storeAddr, valReg, nullptr, { "null", true, ReturnValueKind::Literal } };
	if (valReg == A64::Register::ZR)
		return { storeAddr, valReg, nullptr, { "0", true, ReturnValueKind::Literal } };
	SsaValue* value = code.ValueReadAt(storeAddr, valReg);
	if (const auto smi = smiLiteral(value != nullptr ? code.LoadedConstant(value) : code.ConstantReadAt(storeAddr, valReg)))
		return { storeAddr, valReg, value, *smi };
	return { storeAddr, valReg, value, value != nullptr ? RenderReturnValue(code, value) : RenderConstant(code.ConstantReadAt(storeAddr, valReg)) };
}

std::optional<FilledArray> FilledArrayPassedTo(const FunctionInstructions& code, const ILInstr* call) {
	const auto& reaching = code.Reaching();
	const auto argStore = reaching.stackArgumentAtCall.find({ call->Start(), 0 });
	if (argStore == reaching.stackArgumentAtCall.end())
		return std::nullopt;
	const auto argUse = reaching.useOf.find(argStore->second);
	if (argUse == reaching.useOf.end())
		return std::nullopt;
	return FilledArrayUsedAt(code, argUse->second, argStore->second.first, [](uint64_t) { return false; });
}

std::optional<FilledArray> FilledArrayUsedAt(const FunctionInstructions& code, SsaValue* array, uint64_t useAddr, const std::function<bool(uint64_t)>& isHiddenFromDart) {
	const auto& il_insns = code.All();
	const auto& reaching = code.Reaching();
	ILInstr* alloc = code.DefinitionOf(array);
	if (alloc == nullptr || !IsCallTo(alloc, "AllocateArrayStub"))
		return std::nullopt;
	const auto length = code.LengthOfListCreatedBy(alloc);
	if (!length || !length->constant || length->constant == 0)
		return std::nullopt;

	FilledArray filled{ .instructionAddrs = { alloc->Start(), useAddr } };
	std::map<int64_t, FilledArray::Element> elementAt;
	for (size_t i = 1; il_insns[i]->Start() != useAddr; ++i) {
		const auto store = elementStore(il_insns[i]);
		if (!store)
			continue;
		const uint64_t storeAddr = il_insns[i]->Start();
		const auto target = reaching.useOf.find({ storeAddr, (int)store->arrReg });
		if (target == reaching.useOf.end() || target->second != array)
			continue;
		if (!elementAt.emplace(store->index, StoredElement(code, storeAddr, store->valReg)).second)
			return std::nullopt;
		filled.instructionAddrs.insert(storeAddr);
	}
	for (const auto& [use, usedValue] : reaching.useOf)
		if (usedValue == array && !filled.instructionAddrs.contains(use.first) && !isHiddenFromDart(use.first))
			return std::nullopt;
	if (!elementAt.empty() && elementAt.rbegin()->first >= *length->constant)
		return std::nullopt;
	// The compiler can leave out a store of null.
	for (int64_t index = 0; index < *length->constant; ++index) {
		const auto element = elementAt.find(index);
		filled.elements.push_back(element != elementAt.end() ? std::move(element->second) : StoredElement(code, useAddr, A64::NULL_REG));
	}
	return filled;
}
