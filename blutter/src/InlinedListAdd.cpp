#include "pch.h"
#include "InlinedListAdd.h"
#include "DartFunction.h"
#include <algorithm>
#include <ranges>

namespace {

// What the inlined code of `list.add(x)` does before it stores x.
struct ListGrowth {
	ILInstr* growCall;
	// Null when the compiler knows that the array is full.
	const CompareInstr* capacityCompare;
	// What runs after the call, or after its block when there is a comparison, until the store of x, the last instruction first.
	std::vector<ILInstr*> instructionsAfter;
	std::optional<IndexCheck> indexCheck;

	uint64_t StatementAddr() const { return capacityCompare != nullptr ? capacityCompare->Start() : growCall->Start(); }
};

// After `if (list.isEmpty)`, the new length is a constant but the old one is read from the list, so any constant is accepted.
bool canBeOneMoreThan(const FunctionInstructions& code, const SsaValue* newLength, const StoreFieldInstr& newLengthStore, const ListIndex& length) {
	if (const auto newConstant = code.ConstantIntStoredBy(newLengthStore))
		return !length.constant || newConstant == *length.constant + 1;
	ILInstr* definition = code.DefinitionOf(newLength);
	auto* binary = definition != nullptr && definition->Kind() == ILInstr::BinaryOp ? static_cast<BinaryOpInstr*>(definition) : nullptr;
	return binary != nullptr && binary->op == BinaryOpInstr::Op::Add && binary->lhs.kind == CompareInstr::Operand::Reg && code.ImmediateReadAt(binary->Start(), binary->rhs) == 1 && length.value != nullptr && code.ValueReadAt(binary->Start(), binary->lhs.reg) == length.value;
}

// Returns null when the instruction compares something other than the length.
SsaValue* valueComparedWith(const FunctionInstructions& code, const ListIndex& length, const CompareInstr& compare) {
	if (compare.rhs.kind != CompareInstr::Operand::Reg) {
		const int64_t constant = compare.width == sizeof(int64_t) ? compare.rhs.imm : compare.rhs.imm >> dart::kSmiTagSize;
		return constant == length.constant ? code.ValueReadAt(compare.Start(), compare.lhs.reg) : nullptr;
	}
	for (const auto& [lengthReg, otherReg] : { std::pair(compare.lhs.reg, compare.rhs.reg), std::pair(compare.rhs.reg, compare.lhs.reg) })
		if (length == IndexInRegister(code, compare.Start(), lengthReg))
			return code.ValueReadAt(compare.Start(), otherReg);
	return nullptr;
}

bool isCallWith(const FunctionInstructions& code, ILInstr* il, const SsaValue* firstArgument) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && !callee->IsStub() && code.FirstArgument(il) == firstArgument;
}

// Returns the block's only call when it gets the list as first argument and nothing else there has an effect, or null.
ILInstr* growCallIn(const FunctionInstructions& code, int block, const SsaValue* list) {
	ILInstr* onlyCall = nullptr;
	for (const auto& il : code.InstructionsIn(block)) {
		if (il->Kind() == ILInstr::StoreArrayElement || (callsOrStoresField(il.get()) && onlyCall != nullptr))
			return nullptr;
		if (callsOrStoresField(il.get()))
			onlyCall = il.get();
	}
	return onlyCall != nullptr && isCallWith(code, onlyCall, list) ? onlyCall : nullptr;
}

// Returns nothing unless one of the two blocks has the call and only runs when the other finds two equal values.
std::optional<ListGrowth> growthAtEndOf(const FunctionInstructions& code, const std::vector<int>& preds, ListGrowth growth, const SsaValue* list) {
	const auto growBlock = std::ranges::find_if(preds, [&](int pred) {
		const int otherPred = preds[pred == preds[0]];
		return growCallIn(code, pred, list) != nullptr && code.Cfg().ReachablePreds(pred) == std::vector{ otherPred };
	});
	const auto branch = growBlock != preds.end() ? code.EqualityBranchAtEndOf(preds[growBlock == preds.begin()]) : std::nullopt;
	if (!branch || code.BlockOf(branch->targetWhereEqual) != *growBlock)
		return std::nullopt;
	growth.growCall = growCallIn(code, *growBlock, list);
	growth.capacityCompare = branch->compare;
	return growth;
}

std::optional<ListGrowth> growthBefore(const FunctionInstructions& code, ILInstr* elementStore, const SsaValue* list) {
	ListGrowth growth{};
	uint64_t end = elementStore->Start();
	for (int block = code.BlockOf(end); ; end = code.Cfg().BlockEnd(block)) {
		for (const auto& il : code.InstructionsBetween(code.Cfg().Blocks()[block].startAddr, end) | std::views::reverse) {
			if (isCallWith(code, il.get(), list)) {
				growth.growCall = il.get();
				return growth;
			}
			growth.instructionsAfter.push_back(il.get());
		}
		const auto preds = code.Cfg().ReachablePreds(block);
		if (preds.size() != 1)
			return preds.size() == 2 ? growthAtEndOf(code, preds, growth, list) : std::nullopt;
		if (code.Cfg().Blocks()[preds.front()].succs.size() != 1) {
			const auto check = !growth.indexCheck ? IndexCheckAtEndOf(code, preds.front()) : std::nullopt;
			if (!check)
				return std::nullopt;
			growth.indexCheck = check;
		}
		block = preds.front();
	}
}

}  // namespace

std::optional<InlinedListAdd> InlinedListAddEndingAt(const FunctionInstructions& code, ILInstr* il) {
	const auto element = StoredRegister(il) ? ElementAccessedBy(code, il) : std::nullopt;
	SsaValue* array = element ? code.ValueReadAt(il->Start(), element->arrReg) : nullptr;
	auto* dataLoad = DataLoadOf(code, array);
	if (dataLoad == nullptr)
		return std::nullopt;
	const List list{ code.ValueReadAt(dataLoad->Start(), dataLoad->objReg), { dataLoad->Start(), dataLoad->objReg }, dataLoad };
	const ListIndex& length = element->index;
	const auto growth = growthBefore(code, il, list.object);
	if (!growth || std::ranges::find(growth->instructionsAfter, dataLoad) == growth->instructionsAfter.end() || !IsLengthOf(code, list, length, growth->StatementAddr()))
		return std::nullopt;
	const auto* growMethod = static_cast<DartFunction*>(static_cast<CallInstr*>(growth->growCall)->GetFunction());
	// Another class can have a field at this offset.
	if (il->Kind() == ILInstr::StoreField && code.ClassIdOfCreatedList(list.object) != dart::kGrowableObjectArrayCid && growMethod->Class().Id() != dart::kGrowableObjectArrayCid)
		return std::nullopt;
	InlinedListAdd add{ list, growth->StatementAddr(), { growth->growCall->Start(), il->Start() }, { array } };
	if (growth->capacityCompare != nullptr) {
		SsaValue* capacity = valueComparedWith(code, length, *growth->capacityCompare);
		auto* capacityLoad = capacity != nullptr ? LengthLoadOf(code, capacity, dart::Array::length_offset()) : nullptr;
		SsaValue* oldArray = capacityLoad != nullptr ? code.ValueReadAt(capacityLoad->Start(), capacityLoad->objReg) : nullptr;
		if (oldArray == nullptr || !ListFieldHasValueAt(code, list, dart::GrowableObjectArray::data_offset(), oldArray, growth->capacityCompare->Start()))
			return std::nullopt;
		add.instructionAddrs.insert({ growth->capacityCompare->Start(), code.InstructionsIn(code.BlockOf(growth->capacityCompare->Start())).back()->Start() });
		add.computedValues.insert(add.computedValues.end(), { capacity, oldArray });
	}
	else if (!length.constant)
		return std::nullopt;
	if (length.value != nullptr)
		add.computedValues.push_back(length.value);

	const auto lengthStore = std::ranges::find_if(growth->instructionsAfter, [&](const ILInstr* other) { return StoresField(code, other, list.object, dart::GrowableObjectArray::length_offset()); });
	if (lengthStore == growth->instructionsAfter.end())
		return std::nullopt;
	SsaValue* newSmiLength = code.ValueReadAt((*lengthStore)->Start(), static_cast<StoreFieldInstr*>(*lengthStore)->valReg);
	SsaValue* newLength = newSmiLength != nullptr ? code.WithoutIntConversion(newSmiLength) : nullptr;
	if (newLength == nullptr || !canBeOneMoreThan(code, newLength, *static_cast<StoreFieldInstr*>(*lengthStore), length))
		return std::nullopt;
	add.instructionAddrs.insert((*lengthStore)->Start());
	add.computedValues.insert(add.computedValues.end(), { newSmiLength, newLength });
	if (growth->indexCheck) {
		if (!(growth->indexCheck->index == length) || growth->indexCheck->length != newLength)
			return std::nullopt;
		add.instructionAddrs.insert({ growth->indexCheck->compare->Start(), growth->indexCheck->branch->Start(), growth->indexCheck->throwingCall->Start() });
	}
	// `list.add(x)` is written before the array grows,
	// so nothing from there to the store may depend on whether x is added yet.
	const auto isIndependent = [&](ILInstr* other) {
		if (other == *lengthStore || other == dataLoad)
			return true;
		if (other->Kind() == ILInstr::StoreField)
			return FillsBoxedDouble(code, other);
		auto* load = code.InstructionOfKindAt<LoadFieldInstr>(other->Start(), ILInstr::LoadField);
		const bool mayReadList = load != nullptr && (code.ValueReadAt(load->Start(), load->objReg) == array || other->Start() < (*lengthStore)->Start());
		return !mayReadList && other->Kind() != ILInstr::LoadArrayElement && other->Kind() != ILInstr::StoreArrayElement && !callsOrStoresField(other);
	};
	return std::ranges::all_of(growth->instructionsAfter, isIndependent) ? std::optional(add) : std::nullopt;
}
