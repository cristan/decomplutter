#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "TypeArguments.h"
#include "il.h"

namespace {

// A list literal, such as `<String>["-Command", script]`.
// The code fills an array with the elements, and then creates a growable list and stores the array and the length in it.
// For an empty list it calls the factory of the growable list with length 0 instead,
// or stores a constant empty array.
class ListLiteral : public Operation {
public:
	ListLiteral(SsaValue* list, const std::set<uint64_t>& instructionAddrs, const PassedTypeArguments& typeArguments, std::vector<FilledArray::Element> elements)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), list, newObjectName("List")), typeArguments(typeArguments), elements(std::move(elements)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		DartText text;
		for (const auto& element : elements) {
			const auto elementText = ElementText(element, writeValue, consumed);
			if (!elementText)
				return std::nullopt;
			text += (text == "" ? "" : ", ") + *elementText;
		}
		const auto typesText = typeArguments.WriteForNewObject(writeValue, writeClassName, consumed);
		return typesText ? std::optional(DartCall{ *typesText + "[" + text + "]" }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments.ReadValues();
		for (const auto& element : elements)
			if (element.value != nullptr)
				values.push_back(element.value);
		return values;
	}

private:
	PassedTypeArguments typeArguments;
	std::vector<FilledArray::Element> elements;
};

bool equalsInt(const VarValue* value, int64_t expected) {
	return value != nullptr && value->RawTypeId() == dart::kIntegerCid && static_cast<const VarInteger*>(value)->val == expected;
}

}  // namespace

std::unique_ptr<Operation> FindListLiteral(const FunctionInstructions& code, CallInstr* call, const Operations& operations, FunctionContexts& contexts) {
	const bool takesLengthInRegister = kPassesArgumentsInRegisters && !code.SlotOfTypeArguments(call);
	const bool isEmpty = IsCallTo(call, "[dart:core] _GrowableList::_GrowableList") && equalsInt(takesLengthInRegister ? code.ConstantReadAt(call->Start(), A64::Register::R2) : code.StackArgumentConstant(call, 0), 0);
	if (!isEmpty && !IsCallTo(call, "AllocateGrowableArrayStub"))
		return nullptr;
	const auto read = isEmpty ? code.ReadOfFactoryTypeArguments(call) : RegisterRead{ (uint64_t)call->Start(), A64::Register::R1 };
	if (!read)
		return nullptr;
	const PassedTypeArguments typeArguments(code, contexts, *read, 0, 1);
	if (isEmpty)
		return std::make_unique<ListLiteral>(code.ResultOfCallAt(call->Start()), std::set{ call->Start() }, typeArguments, std::vector<FilledArray::Element>{});

	const auto isInOperation = [&](uint64_t addr) { return operations.Containing(addr) != nullptr; };
	const auto list = code.ObjectAllocatedBy(call, isInOperation);
	if (list.HasFieldOnlySetLater() || list.storeOfField.size() != 2)
		return nullptr;
	const auto dataStore = list.storeOfField.find(dart::GrowableObjectArray::data_offset());
	const auto lengthStore = list.storeOfField.find(dart::GrowableObjectArray::length_offset());
	if (dataStore == list.storeOfField.end() || lengthStore == list.storeOfField.end())
		return nullptr;
	SsaValue* data = code.ValueReadAt(dataStore->second->Start(), dataStore->second->valReg);
	const auto* constantData = data != nullptr ? code.LoadedConstant(data) : nullptr;
	if (lengthStore->second->valReg == A64::Register::ZR && LengthOfConstantList(constantData) == 0)
		return std::make_unique<ListLiteral>(list.object, list.instructionAddrs, typeArguments, std::vector<FilledArray::Element>{});
	const auto isHiddenFromDart = [&](uint64_t addr) {
		return isInOperation(addr) && std::ranges::none_of(operations.AllContaining(addr), [&](const Operation* operation) { return std::ranges::count(operation->ReadValues(), data) != 0; });
	};
	auto array = data != nullptr ? FilledArrayUsedAt(code, data, dataStore->second->Start(), isHiddenFromDart) : std::nullopt;
	if (!array || !equalsInt(code.ConstantReadAt(lengthStore->second->Start(), lengthStore->second->valReg), (int64_t)array->elements.size() << dart::kSmiTagSize))
		return nullptr;
	array->instructionAddrs.insert(list.instructionAddrs.begin(), list.instructionAddrs.end());
	return std::make_unique<ListLiteral>(list.object, array->instructionAddrs, typeArguments, std::move(array->elements));
}
