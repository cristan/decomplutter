#include "pch.h"
#include "ListAccess.h"
#include <algorithm>
#include <functional>
#include <ranges>
#include <set>

namespace {

bool isStoredAt(const FunctionInstructions& code, const List& list, intptr_t offset, SsaValue* value, uint64_t addr) {
	return std::ranges::any_of(code.All(), [&](const auto& il) {
		SsaValue* stored = StoresField(code, il, list.object, offset) ? code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->valReg) : nullptr;
		// The code can load the empty array again instead of reading it from the list.
		const auto isEmptyArray = [&](const SsaValue* array) { return LengthOfConstantList(code.LoadedConstant(array)) == 0; };
		const bool isSame = stored != nullptr && (code.WithoutIntConversion(stored) == code.WithoutIntConversion(value) || (isEmptyArray(stored) && isEmptyArray(value)));
		return isSame && code.AlwaysRunsBefore(il->Start(), addr) && IsListFieldUnchangedBetween(code, list, offset, il->Start(), addr);
	});
}

bool isCreatedWithLength(const FunctionInstructions& code, const SsaValue* list, SsaValue* length) {
	ILInstr* definition = code.DefinitionOf(list);
	const auto createdLength = definition != nullptr ? code.LengthOfListCreatedBy(definition) : std::nullopt;
	if (!createdLength)
		return false;
	return createdLength->constant ? createdLength->constant == Immediate(code.LoadedConstant(length)) : code.WithoutIntConversion(createdLength->value) == code.WithoutIntConversion(length);
}

bool hasConstantLengthAt(const FunctionInstructions& code, const List& list, int64_t length, uint64_t addr) {
	if (const auto constantLength = LengthOfConstantList(code.LoadedConstant(list.object)))
		return constantLength == length;
	const auto writers = code.LastWritersBefore(addr, [&](ILInstr* il) { return MayStoreField(code, il, list.object, list.LengthOffset()); });
	return list.dataLoad != nullptr && std::ranges::all_of(writers, [&](const ILInstr* writer) {
		if (writer == nullptr || !StoresField(code, writer, list.object, list.LengthOffset()))
			return false;
		const auto& store = *static_cast<const StoreFieldInstr*>(writer);
		return (store.valReg == A64::Register::ZR ? 0 : code.ConstantIntStoredBy(store)) == length;
	});
}

// Returns nothing when the block can follow several others or does something with an effect before the end address.
std::optional<int> onlyPredWithoutEffectSince(const FunctionInstructions& code, int block, uint64_t end) {
	const auto hasEffect = [&](const auto& il) { return (callsOrStoresField(il.get()) && !FillsBoxedDouble(code, il.get())) || il->Kind() == ILInstr::StoreArrayElement; };
	const auto preds = code.Cfg().ReachablePreds(block);
	return preds.size() == 1 && std::ranges::none_of(code.InstructionsBetween(code.Cfg().Blocks()[block].startAddr, end), hasEffect) ? std::optional(preds.front()) : std::nullopt;
}

}  // namespace

ListIndex IndexInRegister(const FunctionInstructions& code, uint64_t addr, A64::Register reg) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	return { RegisterRead{ addr, reg }, value, Immediate(value != nullptr ? code.LoadedConstant(value) : code.ConstantReadAt(addr, reg)) };
}

intptr_t OffsetInObject(uint32_t offsetFromTaggedPointer) {
	return (int32_t)offsetFromTaggedPointer + dart::kHeapObjectTag;
}

bool StoresField(const FunctionInstructions& code, const ILInstr* il, const SsaValue* object, intptr_t offset) {
	const auto* store = il->Kind() == ILInstr::StoreField ? static_cast<const StoreFieldInstr*>(il) : nullptr;
	return store != nullptr && OffsetInObject(store->offset) == offset && code.ValueReadAt(store->Start(), store->objReg) == object;
}

bool MayStoreField(const FunctionInstructions& code, ILInstr* il, const SsaValue* object, intptr_t offset) {
	return il->Kind() == ILInstr::StoreField ? StoresField(code, il, object, offset) : callsOrStoresField(il);
}

std::optional<A64::Register> StoredRegister(ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::StoreArrayElement:
		return static_cast<StoreArrayElementInstr*>(il)->valReg;
	case ILInstr::StoreField:
		return static_cast<StoreFieldInstr*>(il)->valReg;
	default:
		return std::nullopt;
	}
}

bool FillsBoxedDouble(const FunctionInstructions& code, const ILInstr* il) {
	return il->Kind() == ILInstr::StoreField && code.StoreInBoxedDouble(code.ValueReadAt(il->Start(), static_cast<const StoreFieldInstr*>(il)->objReg)) == il;
}

ListIndex IndexOfElement(const FunctionInstructions& code, const ILInstr* il, const VarStorage& index, bool isSmi) {
	if (index.kind != VarStorage::Register)
		return { {}, nullptr, index.offset };
	auto found = IndexInRegister(code, il->Start(), index.reg);
	if (found.constant && isSmi)
		*found.constant >>= dart::kSmiTagSize;
	return found;
}

std::optional<ListElement> ElementAccessedBy(const FunctionInstructions& code, ILInstr* il) {
	const auto atIndex = [&](A64::Register arrReg, const VarStorage& index, const ArrayOp& arrayOp) {
		const bool isElement = arrayOp.arrType == ArrayOp::List && arrayOp.size == dart::kCompressedWordSize;
		return isElement ? std::optional(ListElement{ arrReg, IndexOfElement(code, il, index, arrayOp.hasSmiIndex), false }) : std::nullopt;
	};
	const auto atOffset = [&](A64::Register arrReg, intptr_t offset, uint32_t size, A64::Register reg) {
		const intptr_t offsetInElements = offset - dart::Array::data_offset();
		return offsetInElements >= 0 && size == dart::kCompressedWordSize && !reg.IsDecimal() ? std::optional(ListElement{ arrReg, { {}, nullptr, offsetInElements / dart::kCompressedWordSize }, true }) : std::nullopt;
	};
	switch (il->Kind()) {
	case ILInstr::LoadArrayElement: {
		auto* load = static_cast<LoadArrayElementInstr*>(il);
		return atIndex(load->arrReg, load->idx, load->arrayOp);
	}
	case ILInstr::StoreArrayElement: {
		auto* store = static_cast<StoreArrayElementInstr*>(il);
		return atIndex(store->arrReg, store->idx, store->arrayOp);
	}
	case ILInstr::LoadField: {
		auto* load = static_cast<LoadFieldInstr*>(il);
		return atOffset(load->objReg, OffsetInObject(load->offset), load->size, load->dstReg);
	}
	case ILInstr::StoreField: {
		auto* store = static_cast<StoreFieldInstr*>(il);
		return atOffset(store->objReg, OffsetInObject(store->offset), store->size, store->valReg);
	}
	default:
		return std::nullopt;
	}
}

LoadFieldInstr* LengthLoadOf(const FunctionInstructions& code, SsaValue* length, intptr_t lengthOffset) {
	auto* load = code.FieldLoadOf(code.WithoutIntConversion(length));
	return load != nullptr && OffsetInObject(load->offset) == lengthOffset && code.ReadsLength(*load) ? load : nullptr;
}

LoadFieldInstr* DataLoadOf(const FunctionInstructions& code, const SsaValue* array) {
	auto* load = array != nullptr ? code.FieldLoadOf(array) : nullptr;
	return load != nullptr && OffsetInObject(load->offset) == dart::GrowableObjectArray::data_offset() ? load : nullptr;
}

bool IsListFieldUnchangedBetween(const FunctionInstructions& code, const List& list, intptr_t offset, uint64_t from, uint64_t to) {
	return list.dataLoad == nullptr || !code.AnyInstructionBetween(from, to, [&](ILInstr* il) { return MayStoreField(code, il, list.object, offset); });
}

bool ListFieldHasValueAt(const FunctionInstructions& code, const List& list, intptr_t offset, SsaValue* fieldValue, uint64_t addr) {
	std::set<const SsaValue*> visited;
	const std::function<bool(SsaValue*, uint64_t)> isHeldAt = [&](SsaValue* value, uint64_t readAddr) {
		value = finalReplacement(value);
		if (isStoredAt(code, list, offset, value, readAddr) || (offset == list.LengthOffset() && isCreatedWithLength(code, list.object, value)))
			return true;
		if (value->kind == SsaValue::Phi) {
			ILInstr* firstInstruction = code.InstructionsIn(value->block).front().get();
			if ((list.dataLoad != nullptr && MayStoreField(code, firstInstruction, list.object, offset)) || !IsListFieldUnchangedBetween(code, list, offset, firstInstruction->Start(), readAddr))
				return false;
			const auto ends = code.Cfg().EndsOfPathsInto(value->block);
			return !visited.insert(value).second || std::ranges::all_of(std::views::iota(size_t{ 0 }, ends.size()), [&](size_t i) { return isHeldAt(value->operands[i], ends[i]); });
		}
		if (const auto* load = offset == dart::GrowableObjectArray::data_offset() ? DataLoadOf(code, value) : LengthLoadOf(code, value, offset))
			return code.ValueReadAt(load->Start(), load->objReg) == list.object && IsListFieldUnchangedBetween(code, list, offset, load->Start(), readAddr);
		const auto constant = Immediate(code.LoadedConstant(value));
		return constant && offset == list.LengthOffset() && hasConstantLengthAt(code, list, *constant, readAddr);
	};
	return isHeldAt(fieldValue, addr);
}

bool IsLengthOf(const FunctionInstructions& code, const List& list, const ListIndex& length, uint64_t addr) {
	return length.constant ? hasConstantLengthAt(code, list, *length.constant, addr) : length.value != nullptr && ListFieldHasValueAt(code, list, list.LengthOffset(), length.value, addr);
}

std::optional<IndexCheck> IndexCheckAtEndOf(const FunctionInstructions& code, int block) {
	const auto comparison = code.IndexComparisonAtEndOf(block);
	if (!comparison)
		return std::nullopt;
	const auto* compare = comparison->compare;
	return IndexCheck{ *comparison, IndexInRegister(code, compare->Start(), compare->lhs.reg), code.ValueReadAt(compare->Start(), compare->rhs.reg) };
}

std::optional<IndexCheck> IndexCheckBefore(const FunctionInstructions& code, const ILInstr* access, const List& list, const ListIndex& index) {
	const bool isWrite = access->Kind() == ILInstr::StoreArrayElement || access->Kind() == ILInstr::StoreField;
	uint64_t end = access->Start();
	std::set<int> visited;
	for (int block = code.BlockOf(end); visited.insert(block).second; ) {
		const auto pred = onlyPredWithoutEffectSince(code, block, end);
		if (!pred)
			return std::nullopt;
		block = *pred;
		end = code.Cfg().BlockEnd(block);
		if (const auto check = IndexCheckAtEndOf(code, block); check && check->index == index && check->length != nullptr && ListFieldHasValueAt(code, list, list.LengthOffset(), check->length, check->compare->Start()))
			return check;
		if (isWrite && code.Cfg().Blocks()[block].succs.size() != 1)
			return std::nullopt;
	}
	return std::nullopt;
}

std::optional<WritableCheck> WritableCheckBefore(const FunctionInstructions& code, const ILInstr* store, const SsaValue* typedData) {
	uint64_t end = store->Start();
	std::set<int> visited;
	for (int block = code.BlockOf(end); visited.insert(block).second; end = code.Cfg().BlockEnd(block)) {
		const auto pred = onlyPredWithoutEffectSince(code, block, end);
		if (!pred)
			return std::nullopt;
		block = *pred;
		if (const auto check = code.WritableCheckAtEndOf(block))
			return check->object == typedData ? check : std::nullopt;
		if (code.Cfg().Blocks()[block].succs.size() != 1 && !IndexCheckAtEndOf(code, block))
			return std::nullopt;
	}
	return std::nullopt;
}
