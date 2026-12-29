#include "pch.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "DartFunction.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>
#include <ranges>
#include <unordered_set>

namespace {

struct ListIndex {
	std::optional<RegisterRead> read;
	SsaValue* value;
	std::optional<int64_t> constant;

	bool operator==(const ListIndex& other) const { return constant ? constant == other.constant : value == other.value && value != nullptr; }
};

// A growable list keeps its elements in an array, which dataLoad loads.
// For typed data, a string or a list that is an array itself, dataLoad is null.
struct List {
	enum class Kind { List, TypedData, String };

	SsaValue* object;
	RegisterRead read;
	LoadFieldInstr* dataLoad;
	Kind kind = Kind::List;

	intptr_t LengthOffset() const {
		switch (kind) {
		case Kind::TypedData: return dart::TypedDataBase::length_offset();
		case Kind::String: return dart::String::length_offset();
		default: return dart::Array::length_offset();
		}
	}
};

struct ListElement {
	A64::Register arrReg;
	ListIndex index;
	// Whether the instruction can load or store a field of another class instead.
	bool mayBeField;
};

struct IndexCheck : IndexComparison {
	ListIndex index;
	SsaValue* length;
};

struct ListAccess {
	ILInstr* il;
	SsaValue* array;
	List list;
	ListIndex index;
	// The check that `list[index]` does itself, or nothing when there is none that can be left out.
	std::optional<IndexCheck> check;
};

// A `text.codeUnitAt(i)` with two loads: one for strings with one byte per character and one for strings with two.
struct CharacterRead {
	List string;
	ListIndex index;
	std::optional<IndexCheck> check;
	uint64_t branchAddr;
	uint64_t oneByteLoadAddr;
	uint64_t twoByteLoadAddr;
	SsaValue* character;
};

std::optional<DartText> listElementText(const List& list, const ListIndex& index, const ValueWriter& writeValue, Consumed& consumed) {
	const auto listText = writeValue(list.read.addr, list.read.reg, consumed);
	const auto indexText = index.constant ? std::optional(literal(std::to_string(*index.constant))) : writeValue(index.read->addr, index.read->reg, consumed);
	if (!listText || !indexText)
		return std::nullopt;
	const auto text = operandText(*listText, kPrimaryPrecedence);
	return list.kind == List::Kind::String ? text + ".codeUnitAt(" + indexText->text + ")" : text + "[" + indexText->text + "]";
}

std::vector<SsaValue*> listAndIndexValues(const List& list, const ListIndex& index) {
	return index.constant ? std::vector{ list.object } : std::vector{ list.object, index.value };
}

std::vector<SsaValue*> withStoredValue(std::vector<SsaValue*> values, const FilledArray::Element& stored) {
	if (stored.value != nullptr)
		values.push_back(stored.value);
	return values;
}

class ListElementRead : public Operation {
public:
	ListElementRead(const std::set<uint64_t>& instructionAddrs, uint64_t statementAddr, SsaValue* element, const List& list, const ListIndex& index)
		: Operation(instructionAddrs, statementAddr, element, list.kind == List::Kind::String ? "codeUnit" : "element"), list(list), index(index) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		auto element = listElementText(list, index, writeValue, consumed);
		return element ? std::optional(DartCall{ std::move(*element) }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return listAndIndexValues(list, index); }
	uint64_t AssemblyCommentAddr() const override { return StatementAddr(); }

private:
	List list;
	ListIndex index;
};

class ListElementWrite : public Operation {
public:
	ListElementWrite(const std::set<uint64_t>& instructionAddrs, const List& list, const ListIndex& index, FilledArray::Element stored)
		: Operation(instructionAddrs, stored.storeAddr, nullptr, {}), list(list), index(index), stored(std::move(stored)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto element = listElementText(list, index, writeValue, consumed);
		const auto storedText = element ? ElementText(stored, writeValue, consumed) : std::nullopt;
		return storedText ? std::optional(DartCall{ *element + " = " + *storedText }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return withStoredValue(listAndIndexValues(list, index), stored); }
	uint64_t AssemblyCommentAddr() const override { return stored.storeAddr; }

private:
	List list;
	ListIndex index;
	FilledArray::Element stored;
};

class ListAdd : public Operation {
public:
	ListAdd(const std::set<uint64_t>& instructionAddrs, uint64_t statementAddr, const List& list, FilledArray::Element added)
		: Operation(instructionAddrs, statementAddr, nullptr, {}), list(list), added(std::move(added)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto listText = writeValue(list.read.addr, list.read.reg, consumed);
		const auto addedText = listText ? ElementText(added, writeValue, consumed) : std::nullopt;
		return addedText ? std::optional(DartCall{ operandText(*listText, kPrimaryPrecedence) + ".add(" + *addedText + ")" }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return withStoredValue({ list.object }, added); }
	uint64_t AssemblyCommentAddr() const override { return added.storeAddr; }

private:
	List list;
	FilledArray::Element added;
};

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

// Returns the register that the instruction stores, or nothing when it loads something.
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

// Returns the list element that the instruction loads or stores if its object is an array.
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

// Returns nothing when the block can follow several others or does something with an effect before the end address.
std::optional<int> onlyPredWithoutEffectSince(const FunctionInstructions& code, int block, uint64_t end) {
	const auto hasEffect = [&](const auto& il) { return (callsOrStoresField(il.get()) && !FillsBoxedDouble(code, il.get())) || il->Kind() == ILInstr::StoreArrayElement; };
	const auto preds = code.Cfg().ReachablePreds(block);
	return preds.size() == 1 && std::ranges::none_of(code.InstructionsBetween(code.Cfg().Blocks()[block].startAddr, end), hasEffect) ? std::optional(preds.front()) : std::nullopt;
}

// Returns the check that `list[index]` does itself,
// or nothing when there is none or something with an effect runs after it.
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

// Returns nothing when something with an effect runs between the check and the store.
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

struct TypedDataElement {
	// Holds the typed data itself or the address of its elements.
	A64::Register arrReg;
	RegisterRead typedData;
	VarStorage index;
	bool hasSmiIndex;
	// The register that the element is loaded in or stored from.
	A64::Register reg;
	uint32_t size;
};

// Returns whether code calculates with the loaded 32 bits as they are, so they aren't those of a small int, which are twice its value.
bool isCalculatedWith(const FunctionInstructions& code, const LoadFieldInstr& load) {
	return std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) {
		const auto* calculation = code.FieldLoadOf(read.second) == &load ? code.InstructionOfKindAt<BinaryOpInstr>(read.first.first, ILInstr::BinaryOp) : nullptr;
		return calculation != nullptr && calculation->op != BinaryOpInstr::Op::AShr;
	});
}

// Returns the element of typed data that the instruction loads or stores if its object is typed data, which the caller has to check.
std::optional<TypedDataElement> typedDataElement(const FunctionInstructions& code, ILInstr* il) {
	// The 16 bytes of an element of a list such as Float32x4List aren't a number.
	constexpr uint32_t maxNumberSize = sizeof(double);
	const auto atOffset = [&](A64::Register arrReg, intptr_t offset, uint32_t size, A64::Register reg) {
		const intptr_t offsetInElements = offset - dart::UntaggedTypedData::payload_offset();
		return offsetInElements >= 0 && offsetInElements % size == 0 && size <= maxNumberSize ? std::optional(TypedDataElement{ arrReg, { il->Start(), arrReg }, VarStorage::NewSmallImm(offsetInElements / size), false, reg, size }) : std::nullopt;
	};
	const auto atIndex = [&](A64::Register arrReg, const VarStorage& index, const ArrayOp& arrayOp, A64::Register reg) {
		RegisterRead typedData{ il->Start(), arrReg };
		if (arrayOp.isAtDataPointer) {
			const auto* dataPointerLoad = code.FieldLoadOf(code.ValueOf(typedData));
			typedData = { dataPointerLoad->Start(), dataPointerLoad->objReg };
		}
		const bool isElement = arrayOp.arrType == ArrayOp::Unknown ? index.kind == VarStorage::Register || arrayOp.size < dart::kCompressedWordSize
			: arrayOp.arrType != ArrayOp::List && arrayOp.arrType != ArrayOp::String;
		return isElement && !arrayOp.hasUnscaledIndex && arrayOp.size <= maxNumberSize ? std::optional(TypedDataElement{ arrReg, typedData, index, arrayOp.hasSmiIndex, reg, arrayOp.size }) : std::nullopt;
	};
	switch (il->Kind()) {
	case ILInstr::LoadArrayElement: {
		auto* load = static_cast<LoadArrayElementInstr*>(il);
		return atIndex(load->arrReg, load->idx, load->arrayOp, load->dstReg);
	}
	case ILInstr::StoreArrayElement: {
		auto* store = static_cast<StoreArrayElementInstr*>(il);
		return atIndex(store->arrReg, store->idx, store->arrayOp, store->valReg);
	}
	case ILInstr::LoadField: {
		auto* load = static_cast<LoadFieldInstr*>(il);
		// A view keeps the object with its elements and their offset where a list like `Uint32List` has its first elements.
		const bool mayBeField = load->size == dart::kCompressedWordSize && !load->dstReg.IsDecimal()
			&& (!load->isKnownSmi || (OffsetInObject(load->offset) == dart::TypedDataView::offset_in_bytes_offset() && !isCalculatedWith(code, *load)));
		return mayBeField ? std::nullopt : atOffset(load->objReg, OffsetInObject(load->offset), load->size, load->dstReg);
	}
	case ILInstr::StoreField: {
		auto* store = static_cast<StoreFieldInstr*>(il);
		const auto* object = code.ValueReadAt(il->Start(), store->objReg);
		const bool mayBeField = object != nullptr && code.ClassOfObjectCreatedBy(code.DefinitionOf(object)) != nullptr;
		return mayBeField ? std::nullopt : atOffset(store->objReg, OffsetInObject(store->offset), store->size, store->valReg);
	}
	default:
		return std::nullopt;
	}
}

class TypedDataElements {
public:
	explicit TypedDataElements(const FunctionInstructions& code) : code(code) {
		for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block)
			if (const auto check = IndexCheckAtEndOf(code, block))
				if (const auto* load = check->length != nullptr ? LengthLoadOf(code, check->length, dart::TypedDataBase::length_offset()) : nullptr) {
					auto& checkedIndexes = checkedIndexesOfTypedData[code.ValueReadAt(load->Start(), load->objReg)];
					if (check->index.constant)
						checkedIndexes.insert(*check->index.constant);
				}
		for (const auto& il : code.All())
			if (const auto element = code.IsReachable(il->Start()) ? typedDataElement(code, il) : std::nullopt) {
				const auto* typedData = code.ValueOf(element->typedData);
				if (const auto index = IndexOfElement(code, il, element->index, element->hasSmiIndex).constant) {
					auto& largestIndex = largestIndexPerSize[typedData][element->size];
					largestIndex = std::max(largestIndex, *index);
				}
				if (element->reg != A64::Register::ZR)
					holdsDoubles.emplace(typedData, element->reg.IsDecimal());
			}
	}

	std::optional<ListAccess> AccessBy(ILInstr* il) const {
		const auto element = typedDataElement(code, il);
		SsaValue* typedData = element ? code.ValueOf(element->typedData) : nullptr;
		if (!checkedIndexesOfTypedData.contains(typedData) || (element->reg == A64::Register::ZR && !holdsDoubles.contains(typedData)))
			return std::nullopt;
		const auto index = IndexOfElement(code, il, element->index, element->hasSmiIndex);
		if (index.constant && isAccessedAsBytes(typedData, element->size))
			return std::nullopt;
		const List list{ typedData, element->typedData, nullptr, List::Kind::TypedData };
		return index.constant || index.value != nullptr ? std::optional(ListAccess{ il, code.ValueReadAt(il->Start(), element->arrReg), list, index, IndexCheckBefore(code, il, list, index) }) : std::nullopt;
	}

	// Typed data holds an int itself, where other lists hold twice a small int.
	FilledArray::Element ElementStoredBy(const SsaValue* typedData, ILInstr* store, A64::Register valReg) const {
		const uint64_t storeAddr = store->Start();
		SsaValue* value = code.ValueReadAt(storeAddr, valReg);
		const uint32_t size = store->Kind() == ILInstr::StoreArrayElement ? static_cast<StoreArrayElementInstr*>(store)->arrayOp.size : static_cast<StoreFieldInstr*>(store)->size;
		const auto number = code.ConstantIntStoredInTypedData(storeAddr, valReg, size, code.ClassIdOfCreatedList(typedData));
		if (!number && valReg != A64::Register::ZR)
			return StoredElement(code, storeAddr, valReg);
		return { storeAddr, valReg, value, { number ? std::to_string(*number) : holdsDoubles.at(typedData) ? "0.0" : "0", true, ReturnValueKind::Literal } };
	}

private:
	const FunctionInstructions& code;
	// The constant indexes that the code compares with the length, for all typed data with an index check.
	std::unordered_map<const SsaValue*, std::set<int64_t>> checkedIndexesOfTypedData;
	// The largest constant index that the code accesses, for each number of bytes that it accesses at once.
	std::unordered_map<const SsaValue*, std::map<uint32_t, int64_t>> largestIndexPerSize;
	// Whether the elements are doubles.
	// Has no typed data in which the code only stores zeros, as 0 and 0.0 are the same bits.
	std::unordered_map<const SsaValue*, bool> holdsDoubles;

	// To access several bytes of a list at once, code checks the index of the last one.
	bool isAccessedAsBytes(const SsaValue* typedData, uint32_t size) const {
		const int64_t lastByte = (largestIndexPerSize.at(typedData).at(size) + 1) * size - 1;
		return size > 1 && checkedIndexesOfTypedData.at(typedData).contains(lastByte);
	}
};

// The code of `list.add(x)`, which calls a method that makes a larger array when the old one is full.
struct InlinedListAdd {
	List list;
	uint64_t statementAddr;
	std::set<uint64_t> instructionAddrs;
	// What the instructions compute, which later code can read too.
	std::vector<SsaValue*> computedValues;
};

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

class ListAccessFinder {
public:
	ListAccessFinder(const FunctionInstructions& code, FunctionContexts& contexts) : code(code) {
		for (const auto& il : code.All())
			if (auto* load = code.InstructionOfKindAt<LoadFieldInstr>(il->Start(), ILInstr::LoadField); load != nullptr && OffsetInObject(load->offset) == dart::Array::length_offset())
				if (SsaValue* object = code.ValueReadAt(load->Start(), load->objReg); object != nullptr && code.ReadsLength(*load) && !contexts.IsThis(object))
					objectsWithLength.insert(object);
		findArrays();
	}

	std::optional<ListAccess> AccessBy(ILInstr* il) const {
		const auto element = ElementAccessedBy(code, il);
		const auto access = element ? accessAt(il, element->arrReg, element->index) : std::nullopt;
		// Another class can have a field at this offset,
		// so a check, a growable list or another access has to show that the object is an array.
		const bool isArray = access && (!element->mayBeField || access->list.dataLoad != nullptr || access->check || isArrayAt(access->array, il->Start()));
		return isArray ? access : std::nullopt;
	}

	std::optional<CharacterRead> CharacterReadAfter(int block) const {
		const auto branch = code.EqualityBranchAtEndOf(block);
		const auto& succs = code.Cfg().Blocks()[block].succs;
		if (!branch || succs.size() != 2)
			return std::nullopt;
		const int oneByteBlock = code.BlockOf(branch->targetWhereEqual);
		const int twoByteBlock = succs[succs[0] == oneByteBlock];
		const auto* oneByteLoad = onlyCharacterLoadIn(oneByteBlock, block);
		const auto* twoByteLoad = onlyCharacterLoadIn(twoByteBlock, block);
		if (oneByteLoad == nullptr || twoByteLoad == nullptr || oneByteLoad->arrayOp.size != 1 || twoByteLoad->arrayOp.size != 2)
			return std::nullopt;
		SsaValue* object = code.ValueReadAt(oneByteLoad->Start(), oneByteLoad->arrReg);
		const auto index = IndexOfElement(code, oneByteLoad, oneByteLoad->idx, oneByteLoad->arrayOp.hasSmiIndex);
		if (object == nullptr || object != code.ValueReadAt(twoByteLoad->Start(), twoByteLoad->arrReg) || !(index == IndexOfElement(code, twoByteLoad, twoByteLoad->idx, twoByteLoad->arrayOp.hasSmiIndex)))
			return std::nullopt;
		const auto& defOf = code.Reaching().defOf;
		const std::set<SsaValue*> loaded{ defOf.at({ oneByteLoad->Start(), (int)oneByteLoad->dstReg }), defOf.at({ twoByteLoad->Start(), (int)twoByteLoad->dstReg }) };
		std::set<SsaValue*> joinedValues;
		for (const auto* value : loaded)
			std::ranges::copy_if(value->users, std::inserter(joinedValues, joinedValues.end()), [](const SsaValue* user) { return user->replacedBy == nullptr; });
		if (joinedValues.size() != 1)
			return std::nullopt;
		SsaValue* character = *joinedValues.begin();
		if (std::set(character->operands.begin(), character->operands.end()) != loaded)
			return std::nullopt;
		const List string{ object, { oneByteLoad->Start(), oneByteLoad->arrReg }, nullptr, List::Kind::String };
		return CharacterRead{ string, index, IndexCheckBefore(code, oneByteLoad, string, index), code.InstructionsIn(block).back()->Start(), oneByteLoad->Start(), twoByteLoad->Start(), character };
	}

	std::optional<std::pair<IndexCheck, List>> IndexCheckAndListAtEndOf(int block) const {
		const auto check = IndexCheckAtEndOf(code, block);
		const auto* load = check && check->length != nullptr ? LengthLoadOf(code, check->length, dart::Array::length_offset()) : nullptr;
		SsaValue* object = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
		if (object == nullptr || code.AnyInstructionBetween(load->Start(), check->compare->Start(), [&](ILInstr* il) { return MayStoreField(code, il, object, dart::Array::length_offset()); }))
			return std::nullopt;
		return std::pair(*check, List{ object, { load->Start(), load->objReg } });
	}

private:
	const FunctionInstructions& code;
	std::unordered_set<const SsaValue*> objectsWithLength;
	// The addresses of the accesses that only an array can have, so not another class with a field at the same offset.
	std::unordered_map<const SsaValue*, std::vector<uint64_t>> arrayAccessAddrs;

	void findArrays() {
		std::unordered_map<const SsaValue*, std::vector<uint64_t>> checkAddrs;
		for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block)
			if (const auto found = IndexCheckAndListAtEndOf(block))
				checkAddrs[found->second.object].push_back(found->first.compare->Start());
		// A growable list's last field is where an array has its first element.
		const auto isAfterCheck = [&](const ILInstr* il, const ListElement& element) {
			const auto checks = checkAddrs.find(code.ValueReadAt(il->Start(), element.arrReg));
			return checks != checkAddrs.end() && element.index.constant > 0
				&& std::ranges::any_of(checks->second, [&](uint64_t checkAddr) { return code.AlwaysRunsBefore(checkAddr, il->Start()); });
		};
		for (const auto& il : code.All())
			if (const auto element = ElementAccessedBy(code, il); element && (!element->mayBeField || isAfterCheck(il, *element)))
				arrayAccessAddrs[code.ValueReadAt(il->Start(), element->arrReg)].push_back(il->Start());
	}

	// On other paths, the object can be a growable list instead.
	bool isArrayAt(const SsaValue* object, uint64_t addr) const {
		const auto accesses = arrayAccessAddrs.find(object);
		return accesses != arrayAccessAddrs.end() && std::ranges::any_of(accesses->second, [&](uint64_t accessAddr) {
			return accessAddr == addr || code.AlwaysRunsBefore(accessAddr, addr) || code.AlwaysRunsBefore(addr, accessAddr);
		});
	}

	// Returns the block's load of a character, or null when the block does more than load and copy it or can follow another block.
	const LoadArrayElementInstr* onlyCharacterLoadIn(int block, int blockBefore) const {
		const LoadArrayElementInstr* load = nullptr;
		const auto copiesCharacter = [&](const ILInstr* il) {
			return load != nullptr && il->Kind() == ILInstr::MoveReg && static_cast<const MoveRegInstr*>(il)->srcReg == load->dstReg;
		};
		for (const auto& il : code.InstructionsIn(block)) {
			const auto* characterLoad = code.InstructionOfKindAt<LoadArrayElementInstr>(il->Start(), ILInstr::LoadArrayElement);
			if (characterLoad != nullptr && characterLoad->arrayOp.arrType == ArrayOp::String && load == nullptr)
				load = characterLoad;
			else if (!copiesCharacter(il.get()) && !(il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il.get())->machineInstr.id == ARM64_INS_B))
				return nullptr;
		}
		return code.Cfg().Blocks()[block].preds == std::vector{ blockBefore } ? load : nullptr;
	}

	std::optional<ListAccess> accessAt(ILInstr* il, A64::Register arrReg, const ListIndex& index) const {
		SsaValue* array = code.ValueReadAt(il->Start(), arrReg);
		if (array == nullptr || (index.constant ? code.ClassIdOfCreatedList(array) != dart::kIllegalCid : index.value == nullptr))
			return std::nullopt;
		const List arrayItself{ array, { il->Start(), arrReg }, nullptr };
		const auto checkOfArray = IndexCheckBefore(code, il, arrayItself, index);
		auto* dataLoad = DataLoadOf(code, array);
		SsaValue* owner = dataLoad != nullptr ? code.ValueReadAt(dataLoad->Start(), dataLoad->objReg) : nullptr;
		if (checkOfArray || owner == nullptr)
			return ListAccess{ il, array, arrayItself, index, checkOfArray };
		const List list{ owner, { dataLoad->Start(), dataLoad->objReg }, dataLoad };
		const auto checkOfList = IndexCheckBefore(code, il, list, index);
		const bool isGrowable = code.ClassIdOfCreatedList(owner) == dart::kGrowableObjectArrayCid || (objectsWithLength.contains(owner) && !objectsWithLength.contains(array));
		if (!checkOfList && !isGrowable)
			return ListAccess{ il, array, arrayItself, index, {} };
		const auto isUnchanged = [&](intptr_t fieldOffset) { return IsListFieldUnchangedBetween(code, list, fieldOffset, dataLoad->Start(), il->Start()); };
		return isUnchanged(dart::GrowableObjectArray::length_offset()) && isUnchanged(dart::GrowableObjectArray::data_offset()) ? std::optional(ListAccess{ il, array, list, index, checkOfList }) : std::nullopt;
	}
};

// An operation whose loads and calculations aren't added yet.
// Each is part of it when only the code of operations reads the result, and not their Dart.
struct FoundOperation {
	std::set<uint64_t> instructionAddrs;
	std::vector<SsaValue*> computedValues;
	std::function<std::unique_ptr<Operation>(const std::set<uint64_t>& instructionAddrs)> create;
};

bool checksStoredValue(const FunctionInstructions& code, const TypeCheck& check, const FilledArray::Element& stored) {
	const auto* constant = code.LoadedConstant(check.Value());
	return check.Value() == stored.value || (stored.reg == A64::NULL_REG && constant != nullptr && constant->RawTypeId() == dart::kNullCid);
}

// Returns whether the code always gets from one address to the other without an effect, unless it throws an error on the way.
bool leadsToWithoutEffect(const FunctionInstructions& code, uint64_t from, uint64_t to) {
	std::set<int> visited;
	for (int block = code.BlockOf(from); visited.insert(block).second; from = code.Cfg().Blocks()[block].startAddr) {
		const bool isLast = block == code.BlockOf(to) && from <= to;
		const auto instructions = code.InstructionsBetween(from, isLast ? to : code.Cfg().BlockEnd(block));
		if (std::ranges::any_of(instructions, [](const auto& il) { return callsOrStoresField(il.get()) || il->Kind() == ILInstr::StoreArrayElement; }))
			return false;
		if (isLast)
			return true;
		auto next = code.Cfg().Blocks()[block].succs;
		std::erase_if(next, [&](int succ) { return code.Cfg().EndsInThrowingStubCall(succ); });
		if (next.size() != 1)
			return false;
		block = next.front();
	}
	return false;
}

bool isDataPointerLoad(const LoadFieldInstr& load) {
	return load.size == dart::kWordSize && OffsetInObject(load.offset) == dart::PointerBase::data_offset();
}

// Returns whether the instruction loads the length of a list or the array of a growable one.
bool loadsPartOfList(const FunctionInstructions& code, ILInstr* il) {
	auto* load = il->Kind() == ILInstr::LoadField ? static_cast<LoadFieldInstr*>(il) : nullptr;
	if (load == nullptr)
		return false;
	const auto offset = OffsetInObject(load->offset);
	return offset == dart::GrowableObjectArray::data_offset() || isDataPointerLoad(*load) || ((offset == dart::Array::length_offset() || offset == dart::TypedDataBase::length_offset()) && code.ReadsLength(*load));
}

void addLoadsAndCalculations(const FunctionInstructions& code, std::vector<FoundOperation>& foundOperations) {
	if (foundOperations.empty())
		return;

	std::set<uint64_t> addrsOfOperations;
	for (const auto& operation : foundOperations)
		addrsOfOperations.insert(operation.instructionAddrs.begin(), operation.instructionAddrs.end());
	std::unordered_map<const SsaValue*, std::vector<uint64_t>> readAddrsOf;
	for (const auto* reads : { &code.Reaching().useOf, &code.Reaching().registerAtCall })
		for (const auto& [read, value] : *reads)
			readAddrsOf[value].push_back(read.first);
	for (const auto& [addr, value] : code.Reaching().returnOf)
		readAddrsOf[value].push_back(addr);
	const auto sourcesAndPhis = [&](SsaValue* value) {
		std::vector<SsaValue*> found;
		if (SsaValue* source = code.WithoutIntConversion(value); source != value)
			found.push_back(source);
		std::ranges::transform(value->operands, std::back_inserter(found), finalReplacement);
		std::ranges::copy_if(value->users, std::back_inserter(found), [](const SsaValue* user) { return user->replacedBy == nullptr; });
		return found;
	};
	std::unordered_set<const SsaValue*> hideableValues;
	for (const auto& operation : foundOperations)
		hideableValues.insert(operation.computedValues.begin(), operation.computedValues.end());
	for (auto& operation : foundOperations)
		// The loop also visits the values that it adds.
		for (size_t i = 0; i < operation.computedValues.size(); ++i)
			for (SsaValue* value : sourcesAndPhis(operation.computedValues[i]))
				if (hideableValues.insert(value).second)
					operation.computedValues.push_back(value);
	const auto canBePartOfOperation = [&](const SsaValue* value) {
		ILInstr* definition = code.DefinitionOf(value);
		return value->kind == SsaValue::Phi || (definition != nullptr
			&& (definition->Kind() == ILInstr::LoadInt32 || definition->Kind() == ILInstr::BoxInt64 || definition->Kind() == ILInstr::BinaryOp || loadsPartOfList(code, definition)));
	};
	std::erase_if(hideableValues, [&](const SsaValue* value) { return !canBePartOfOperation(value); });
	for (const auto& operation : foundOperations)
		for (const SsaValue* value : operation.create({})->ReadValues())
			hideableValues.erase(value);
	std::vector<const SsaValue*> readElsewhere;
	do {
		std::set<uint64_t> addrs = addrsOfOperations;
		for (const auto* value : hideableValues)
			if (value->kind != SsaValue::Phi)
				addrs.insert(value->defAddr);
		readElsewhere.clear();
		std::ranges::copy_if(hideableValues, std::back_inserter(readElsewhere), [&](const SsaValue* value) {
			return !std::ranges::all_of(readAddrsOf[value], [&](uint64_t addr) { return addrs.contains(addr); })
				|| std::ranges::any_of(value->users, [&](const SsaValue* user) { return user->replacedBy == nullptr && !hideableValues.contains(user); });
		});
		for (const auto* value : readElsewhere)
			hideableValues.erase(value);
	} while (!readElsewhere.empty());
	for (auto& operation : foundOperations)
		for (const SsaValue* value : operation.computedValues)
			if (hideableValues.contains(value) && value->kind != SsaValue::Phi)
				operation.instructionAddrs.insert(value->defAddr);
}

}  // namespace

void AddListOperations(Operations& operations, const FunctionInstructions& code, FunctionContexts& contexts, const std::vector<std::unique_ptr<TypeCheck>>& typeChecks) {
	const ListAccessFinder accesses(code, contexts);
	const TypedDataElements typedDataElements(code);
	std::vector<FoundOperation> foundOperations;
	const auto addrsWithCheckOfStoredValue = [&](std::set<uint64_t> instructionAddrs, const SsaValue* list, const FilledArray::Element& stored, uint64_t statementAddr) {
		const auto check = std::ranges::find_if(typeChecks, [&](const auto& typeCheck) { return (typeCheck->ChecksElementTypeOf(list) || typeCheck->ChecksTypeArgumentOfCallThatReturned(code, list)) && checksStoredValue(code, *typeCheck, stored) && leadsToWithoutEffect(code, typeCheck->Test()->End(), statementAddr); });
		if (check != typeChecks.end())
			instructionAddrs.insert((*check)->InstructionAddrs().begin(), (*check)->InstructionAddrs().end());
		return instructionAddrs;
	};
	// The load of a growable list's array looks like a read of an array's first element,
	// so these are skipped below.
	std::set<const ILInstr*> dataLoads;
	std::set<uint64_t> elementStoresOfAdds;
	auto instructionsWithoutOperation = code.All() | std::views::filter([&](const auto& il) { return code.IsReachable(il->Start()) && operations.Containing(il->Start()) == nullptr; });
	for (const auto& il : instructionsWithoutOperation)
		if (const auto add = InlinedListAddEndingAt(code, il)) {
			elementStoresOfAdds.insert(il->Start());
			dataLoads.insert(add->list.dataLoad);
			const auto added = StoredElement(code, il->Start(), *StoredRegister(il));
			foundOperations.push_back({ addrsWithCheckOfStoredValue(add->instructionAddrs, add->list.object, added, add->statementAddr), add->computedValues, [=](const auto& addrs) { return std::make_unique<ListAdd>(addrs, add->statementAddr, add->list, added); } });
		}
	std::vector<ListAccess> elementAccesses;
	for (const auto& il : instructionsWithoutOperation) {
		if (elementStoresOfAdds.contains(il->Start()))
			continue;
		const auto listAccess = accesses.AccessBy(il);
		if (const auto access = listAccess ? listAccess : typedDataElements.AccessBy(il)) {
			elementAccesses.push_back(*access);
			dataLoads.insert(access->list.dataLoad);
		}
	}
	std::set<const CompareInstr*> usedChecks;
	const auto startWithCheck = [&](FoundOperation& operation, const std::optional<IndexCheck>& check, uint64_t accessAddr) {
		if (!check || !usedChecks.insert(check->compare).second)
			return accessAddr;
		operation.instructionAddrs.insert({ check->compare->Start(), check->branch->Start(), check->throwingCall->Start() });
		operation.computedValues.push_back(check->length);
		return check->compare->Start();
	};
	for (const auto& access : elementAccesses) {
		if (dataLoads.contains(access.il))
			continue;
		const uint64_t accessAddr = access.il->Start();
		FoundOperation operation{ { accessAddr }, { access.array }, {} };
		const uint64_t statementAddr = startWithCheck(operation, access.check, accessAddr);
		if (const auto valReg = StoredRegister(access.il)) {
			const auto stored = access.list.kind == List::Kind::TypedData ? typedDataElements.ElementStoredBy(access.list.object, access.il, *valReg) : StoredElement(code, accessAddr, *valReg);
			operation.instructionAddrs = addrsWithCheckOfStoredValue(operation.instructionAddrs, access.list.object, stored, accessAddr);
			if (const auto writableCheck = WritableCheckBefore(code, access.il, access.list.object))
				operation.instructionAddrs.insert(writableCheck->instructionAddrs.begin(), writableCheck->instructionAddrs.end());
			operation.create = [=](const auto& addrs) { return std::make_unique<ListElementWrite>(addrs, access.list, access.index, stored); };
		}
		else {
			const auto loaded = code.Reaching().defOf.lower_bound({ accessAddr, 0 });
			if (loaded == code.Reaching().defOf.end() || loaded->first.first != accessAddr)
				continue;
			SsaValue* element = loaded->second;
			// An element always has the type of its list's elements.
			for (const auto& typeCheck : typeChecks)
				if (typeCheck->Value() == element && typeCheck->ChecksElementTypeOf(access.list.object))
					operation.instructionAddrs.insert(typeCheck->InstructionAddrs().begin(), typeCheck->InstructionAddrs().end());
			operation.create = [=](const auto& addrs) { return std::make_unique<ListElementRead>(addrs, statementAddr, element, access.list, access.index); };
		}
		foundOperations.push_back(std::move(operation));
	}
	for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block)
		if (const auto read = code.Cfg().Idom()[block] != -1 ? accesses.CharacterReadAfter(block) : std::nullopt) {
			FoundOperation operation{ { read->branchAddr, read->oneByteLoadAddr, read->twoByteLoadAddr }, {}, {} };
			const uint64_t statementAddr = startWithCheck(operation, read->check, read->branchAddr);
			operation.create = [=](const auto& addrs) { return std::make_unique<ListElementRead>(addrs, statementAddr, read->character, read->string, read->index); };
			foundOperations.push_back(std::move(operation));
		}
	// The compiler leaves out the load of an element that nothing uses, but not its check.
	for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block) {
		const auto found = code.Cfg().Idom()[block] != -1 ? accesses.IndexCheckAndListAtEndOf(block) : std::nullopt;
		if (!found || usedChecks.contains(found->first.compare))
			continue;
		const auto& [check, list] = *found;
		FoundOperation operation{ {}, {}, {} };
		const uint64_t checkAddr = startWithCheck(operation, check, check.compare->Start());
		operation.create = [checkAddr, list, index = check.index](const auto& addrs) { return std::make_unique<ListElementRead>(addrs, checkAddr, nullptr, list, index); };
		foundOperations.push_back(std::move(operation));
	}
	addLoadsAndCalculations(code, foundOperations);
	for (const auto& operation : foundOperations)
		operations.Add(operation.create(operation.instructionAddrs));
}
