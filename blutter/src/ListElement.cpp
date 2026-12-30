#include "pch.h"
#include "FunctionContexts.h"
#include "InlinedListAdd.h"
#include "ListAccess.h"
#include "Operation.h"
#include "TypedDataElements.h"
#include "il.h"
#include <algorithm>
#include <ranges>
#include <unordered_set>

namespace {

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

void AddListOperations(Operations& operations, const FunctionInstructions& code, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts, const std::vector<std::unique_ptr<TypeCheck>>& typeChecks) {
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
			operation.create = [=, &code, &fieldsConstructorOfClassId, &contexts](const auto& addrs) -> std::unique_ptr<Operation> {
				if (auto member = FindInlinedMemberReading(code, access, statementAddr, element, addrs, fieldsConstructorOfClassId, contexts))
					return member;
				return std::make_unique<ListElementRead>(addrs, statementAddr, element, access.list, access.index);
			};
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
