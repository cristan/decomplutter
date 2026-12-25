#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>

// Returns the Dart of the entries of the map that the call creates, each on its own line, such as `"vue": Ghl,`.
// Dart evaluates them where the map is written, which is after the code did. So this returns nothing when the code
// may change a field between reading it for an entry and creating the map. Instructions that the entries stand for don't count.
static std::optional<DartText> mapEntries(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call, const ValueWriter& writeValue, Consumed& consumed) {
	if (const auto* array = code.StackArgumentConstant(call, 0); array != nullptr && array->RawTypeId() == dart::kArrayCid
		&& static_cast<const VarArray*>(array)->ptr == dart::Object::empty_array().ptr())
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
