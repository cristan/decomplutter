#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "TypeArguments.h"
#include "il.h"
#include <algorithm>

namespace {

class EmptyMapOrSet : public Operation {
public:
	EmptyMapOrSet(SsaValue* object, bool isMap, const PassedTypeArguments& typeArguments, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(isMap ? "Map" : "Set")), isMap(isMap), typeArguments(typeArguments) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto typesText = typeArguments.WriteForNewObject(writeValue, writeClassName, consumed);
		return typesText ? std::optional(DartCall{ *typesText + "{}" }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return typeArguments.ReadValues(); }

private:
	bool isMap;
	PassedTypeArguments typeArguments;
};

class FilledMap : public Operation {
public:
	FilledMap(SsaValue* map, const std::set<uint64_t>& instructionAddrs, uint64_t callAddr, const PassedTypeArguments& typeArguments, std::vector<FilledArray::Element> entries)
		: Operation(instructionAddrs, callAddr, map, newObjectName("Map")), typeArguments(typeArguments), entries(std::move(entries)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		DartText text = entries.empty() ? "" : "\n";
		for (size_t i = 0; i < entries.size(); ++i) {
			const auto elementText = ElementText(entries[i], writeValue, consumed);
			if (!elementText)
				return std::nullopt;
			text += i % 2 == 0 ? "  " + *elementText + ": " : *elementText + ",\n";
		}
		const auto typesText = typeArguments.WriteForNewObject(writeValue, writeClassName, consumed);
		return typesText ? std::optional(DartCall{ *typesText + "{" + text + "}" }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments.ReadValues();
		for (const auto& entry : entries)
			if (entry.value != nullptr)
				values.push_back(entry.value);
		return values;
	}

private:
	PassedTypeArguments typeArguments;
	std::vector<FilledArray::Element> entries;
};

bool isEmptyArray(const VarValue* value) {
	return value != nullptr && value->RawTypeId() == dart::kArrayCid && dart::Array::Handle(static_cast<const VarArray*>(value)->ptr).Length() == 0;
}

}  // namespace

std::unique_ptr<Operation> FindEmptyMapOrSet(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts) {
	const auto classId = call->GetFunction() != nullptr ? call->GetFunction()->ReturnType() : dart::kIllegalCid;
	if (classId != dart::kMapCid && classId != dart::kSetCid)
		return nullptr;
	const auto object = code.ObjectAllocatedBy(call);
	if (object.HasFieldOnlySetLater())
		return nullptr;
	const auto& stores = object.storeOfField;
	const auto storesZeroAt = [&](intptr_t offset) { const auto store = stores.find((int32_t)offset); return store != stores.end() && store->second->valReg == A64::Register::ZR; };
	const auto dataStore = stores.find(dart::LinkedHashBase::data_offset());
	const bool isEmpty = dataStore != stores.end() && isEmptyArray(code.ConstantReadAt(dataStore->second->Start(), dataStore->second->valReg))
		&& storesZeroAt(dart::LinkedHashBase::used_data_offset()) && storesZeroAt(dart::LinkedHashBase::deleted_keys_offset());
	const bool isMap = classId == dart::kMapCid;
	const RegisterRead read{ (uint64_t)call->Start(), A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg } };
	return isEmpty ? std::make_unique<EmptyMapOrSet>(object.object, isMap, PassedTypeArguments(code, contexts, read, 0, isMap ? 2 : 1), object.instructionAddrs) : nullptr;
}

std::unique_ptr<Operation> FindMapLiteral(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts) {
	if (!IsCallTo(call, kMapFromLiteral))
		return nullptr;
	const auto read = code.ReadOfStackArgument(call, 1);
	if (!read)
		return nullptr;
	std::set<uint64_t> instructionAddrs{ call->Start() };
	std::vector<FilledArray::Element> entries;
	if (!isEmptyArray(code.StackArgumentConstant(call, 0))) {
		auto array = FilledArrayPassedTo(code, call);
		// Dart evaluates the entries in the order in which the literal has them, so the code must store them in that order.
		if (!array || !std::ranges::is_sorted(array->elements, {}, &FilledArray::Element::storeAddr))
			return nullptr;
		instructionAddrs.insert(array->instructionAddrs.begin(), array->instructionAddrs.end());
		entries = std::move(array->elements);
	}
	return std::make_unique<FilledMap>(code.ResultOfCallAt(call->Start()), instructionAddrs, call->Start(), PassedTypeArguments(code, contexts, *read, 0, 2), std::move(entries));
}
