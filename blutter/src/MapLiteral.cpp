#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>

namespace {

class EmptyMapOrSet : public Operation {
public:
	EmptyMapOrSet(SsaValue* object, bool isMap, const VarValue& typeArguments, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(isMap ? "Map" : "Set")), isMap(isMap), typeArguments(typeArguments) {}

	std::optional<DartCall> Write(const ValueWriter&, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto typesText = TypeArgumentsText(typeArguments, isMap ? 2 : 1, writeClassName, consumed);
		return typesText ? std::optional(DartCall{ *typesText + "{}" }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return {}; }

private:
	bool isMap;
	const VarValue& typeArguments;
};

bool isEmptyArray(const VarValue* value) {
	return value != nullptr && value->RawTypeId() == dart::kArrayCid && dart::Array::Handle(static_cast<const VarArray*>(value)->ptr).Length() == 0;
}

}  // namespace

std::unique_ptr<Operation> FindEmptyMapOrSet(const FunctionInstructions& code, CallInstr* call) {
	const auto classId = call->GetFunction() != nullptr ? call->GetFunction()->ReturnType() : dart::kIllegalCid;
	if (classId != dart::kMapCid && classId != dart::kSetCid)
		return nullptr;
	const auto* typeArguments = code.ConstantReadAt(call->Start(), A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg });
	const auto object = code.ObjectAllocatedBy(call);
	if (typeArguments == nullptr || !object)
		return nullptr;
	const auto& stores = object->storeOfField;
	const auto storesZeroAt = [&](intptr_t offset) { const auto store = stores.find((int32_t)offset); return store != stores.end() && store->second->valReg == A64::Register::ZR; };
	const auto dataStore = stores.find(dart::LinkedHashBase::data_offset());
	const bool isEmpty = dataStore != stores.end() && isEmptyArray(code.ConstantReadAt(dataStore->second->Start(), dataStore->second->valReg))
		&& storesZeroAt(dart::LinkedHashBase::used_data_offset()) && storesZeroAt(dart::LinkedHashBase::deleted_keys_offset());
	return isEmpty ? std::make_unique<EmptyMapOrSet>(object->object, classId == dart::kMapCid, *typeArguments, object->instructionAddrs) : nullptr;
}

// Returns the Dart of the entries of the map that the call creates, each on its own line, such as `"vue": Ghl,`.
// Dart evaluates them where the map is written, which is after the code did. So this returns nothing when the code
// may change a field between reading it for an entry and creating the map. Instructions that the entries stand for don't count.
static std::optional<DartText> mapEntries(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call, const ValueWriter& writeValue, Consumed& consumed) {
	if (isEmptyArray(code.StackArgumentConstant(call, 0)))
		return "";
	const auto array = FilledArrayPassedTo(code, params, isRecovered, call);
	if (!array || !std::ranges::is_sorted(array->elements, {}, &FilledArray::Element::storeAddr))
		return std::nullopt;
	DartText text = "\n";
	Consumed entriesConsumed;
	std::optional<uint64_t> firstStoreOfReadValue;
	for (size_t i = 0; i < array->elements.size(); ++i) {
		const auto& element = array->elements[i];
		Consumed elementConsumed;
		const auto elementText = ElementText(element, writeValue, elementConsumed);
		if (!elementText)
			return std::nullopt;
		if (!firstStoreOfReadValue && !elementConsumed.instructions.empty())
			firstStoreOfReadValue = element.storeAddr;
		entriesConsumed.merge(elementConsumed);
		text += i % 2 == 0 ? "  " + *elementText + ": " : *elementText + ",\n";
	}
	entriesConsumed.instructions.insert(array->instructionAddrs.begin(), array->instructionAddrs.end());
	const auto mayChangeEntry = [&](ILInstr* il) { return callsOrStoresField(il) && !entriesConsumed.instructions.contains(il->Start()); };
	if (firstStoreOfReadValue && code.AnyInstructionBetween(*firstStoreOfReadValue, call->Start(), mayChangeEntry))
		return std::nullopt;
	consumed.merge(entriesConsumed);
	return text;
}

std::optional<DartText> MapLiteral(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call, const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) {
	if (!IsCallTo(call, kMapFromLiteral))
		return std::nullopt;
	const auto* typeArguments = code.StackArgumentConstant(call, 1);
	if (typeArguments == nullptr)
		return std::nullopt;
	const auto entries = mapEntries(code, params, isRecovered, call, writeValue, consumed);
	if (!entries)
		return std::nullopt;
	const auto typesText = TypeArgumentsText(*typeArguments, 2, writeClassName, consumed);
	if (!typesText)
		return std::nullopt;
	return *typesText + "{" + *entries + "}";
}
