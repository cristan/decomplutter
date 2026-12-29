#pragma once
#include "FunctionInstructions.h"
#include "il.h"
#include <cstdint>
#include <optional>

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

intptr_t OffsetInObject(uint32_t offsetFromTaggedPointer);
ListIndex IndexInRegister(const FunctionInstructions& code, uint64_t addr, A64::Register reg);
ListIndex IndexOfElement(const FunctionInstructions& code, const ILInstr* il, const VarStorage& index, bool isSmi);

// Returns the list element that the instruction loads or stores if its object is an array.
std::optional<ListElement> ElementAccessedBy(const FunctionInstructions& code, ILInstr* il);

// Returns the register that the instruction stores, or nothing when it loads something.
std::optional<A64::Register> StoredRegister(ILInstr* il);

bool StoresField(const FunctionInstructions& code, const ILInstr* il, const SsaValue* object, intptr_t offset);
bool MayStoreField(const FunctionInstructions& code, ILInstr* il, const SsaValue* object, intptr_t offset);
bool FillsBoxedDouble(const FunctionInstructions& code, const ILInstr* il);

LoadFieldInstr* LengthLoadOf(const FunctionInstructions& code, SsaValue* length, intptr_t lengthOffset);
LoadFieldInstr* DataLoadOf(const FunctionInstructions& code, const SsaValue* array);

bool IsListFieldUnchangedBetween(const FunctionInstructions& code, const List& list, intptr_t offset, uint64_t from, uint64_t to);
bool ListFieldHasValueAt(const FunctionInstructions& code, const List& list, intptr_t offset, SsaValue* fieldValue, uint64_t addr);
bool IsLengthOf(const FunctionInstructions& code, const List& list, const ListIndex& length, uint64_t addr);

std::optional<IndexCheck> IndexCheckAtEndOf(const FunctionInstructions& code, int block);

// Returns the check that `list[index]` does itself,
// or nothing when there is none or something with an effect runs after it.
std::optional<IndexCheck> IndexCheckBefore(const FunctionInstructions& code, const ILInstr* access, const List& list, const ListIndex& index);

// Returns nothing when something with an effect runs between the check and the store.
std::optional<WritableCheck> WritableCheckBefore(const FunctionInstructions& code, const ILInstr* store, const SsaValue* typedData);
