#include "pch.h"
#include "FieldStore.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartLibrary.h"
#include "DartFunction.h"
#include "SourceClasses.h"
#include "TypeArguments.h"
#include "VarValue.h"
#include "il.h"
#include <format>
#include <ranges>

namespace {

// An object the function creates, written as a call of its FieldsConstructor: the call that allocates it, and the stores that set its fields.
// The object is complete after its last store, and nothing uses it before.
class ObjectCreation : public Operation {
public:
	ObjectCreation(SsaValue* object, const FieldsConstructor& constructor, std::optional<PassedTypeArguments> typeArguments, std::map<int32_t, FieldStore> storeOfField, std::optional<SourceConstructorCall> sourceCall,
		std::string unsetFieldNames, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(writtenClass(constructor, sourceCall).Name())), constructor(constructor), typeArguments(std::move(typeArguments)), storeOfField(std::move(storeOfField)),
		sourceCall(std::move(sourceCall)), unsetFieldNames(std::move(unsetFieldNames)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		if (const auto color = publicColorCall(writeValue, writeClassName, consumed))
			return color;
		if (const auto materialColor = publicMaterialColorCall(writeValue, writeClassName, consumed))
			return materialColor;
		const auto fields = passedFields();
		if (!fields)
			return std::nullopt;
		DartText arguments;
		for (const auto& [name, offset, calculatedText] : *fields) {
			const auto store = storeOfField.find(offset);
			const auto value = !calculatedText.empty() ? literal(calculatedText) : store == storeOfField.end() ? literal("null") : storedValue(*constructor.cls, offset, store->second, writeValue, consumed);
			if (!value)
				return std::nullopt;
			arguments += (arguments == "" ? "" : ", ") + name + (name.empty() ? "" : ": ") + value->text;
		}
		const auto typesText = typeArguments ? typeArguments->WriteForNewObject(writeValue, writeClassName, consumed) : "";
		if (!typesText)
			return std::nullopt;
		const auto& cls = writtenClass(constructor, sourceCall);
		const auto className = writeClassName(cls, consumed);
		const auto* publicFactory = publicFactoryFor(constructor, sourceCall);
		if (publicFactory != nullptr && !publicFactory->addedArgument.empty())
			arguments += (arguments == "" ? "" : ", ") + publicFactory->addedArgument;
		if (const auto comment = sourceCall ? sourceCall->UnknownArgumentsComment() : ""; !comment.empty())
			arguments += (arguments == "" ? "" : " ") + comment;
		const auto constructorName = publicFactory != nullptr ? publicFactory->name : sourceCall ? sourceCall->constructorName : "";
		const auto calledConstructor = sourceCall ? className + *typesText + (constructorName.empty() ? "" : "." + constructorName) : constructor.WithTypeArguments(className, *typesText);
		return DartCall{ .text = calledConstructor + "(" + arguments + ")", .namedClass = &cls, .createdType = className + *typesText };
	}

	std::optional<FieldsConstructorCall> CallOfFieldsConstructor() const override {
		const auto fields = passedFields();
		if (!fields)
			return std::nullopt;
		FieldsConstructorCall call{ constructor.cls };
		for (const auto& field : *fields)
			call.passedFields.insert(field.offset);
		return call;
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments ? typeArguments->ReadValues() : std::vector<SsaValue*>{};
		if (sourceCall) {
			for (const auto& argument : sourceCall->arguments)
				if (const auto store = storeOfField.find(argument.offset); argument.calculatedText.empty() && store != storeOfField.end() && store->second.value != nullptr)
					values.push_back(store->second.value);
			return values;
		}
		for (const auto& store : std::views::values(storeOfField))
			if (store.value != nullptr)
				values.push_back(store.value);
		return values;
	}

	std::string OmissionComment() const override {
		return unsetFieldNames.empty() ? "" : " /* " + unsetFieldNames + ": late, not set */";
	}

private:
 std::optional<Expression> fieldValue(int32_t offset, const ValueWriter& writeValue, Consumed& consumed) const {
  const auto store = storeOfField.find(offset);
  return store == storeOfField.end() ? std::nullopt : storedValue(*constructor.cls, offset, store->second, writeValue, consumed);
 }
	// Color's public dynamic constructor is Color.from(...). The object stores
	// the four channel fields directly, so the generic field constructor would
	// otherwise emit private named parameters such as `alpha:` on Color.new.
	std::optional<DartCall> publicColorCall(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
		if (constructor.cls->Name() != "Color")
			return std::nullopt;
		std::map<std::string, int32_t> offsetOfField;
		for (const auto& [offset, store] : storeOfField) {
			const auto* sourceField = constructor.cls->SourceField(offset);
			if (sourceField != nullptr)
				offsetOfField.emplace(sourceField->name, offset);
		}
		const auto findOffset = [&](std::string_view name) -> std::optional<int32_t> {
			const auto found = offsetOfField.find(std::string(name));
			return found == offsetOfField.end() ? std::nullopt : std::optional(found->second);
		};
		auto alphaOffset = findOffset("a");
		auto redOffset = findOffset("r");
		auto greenOffset = findOffset("g");
		auto blueOffset = findOffset("b");
		auto colorSpaceOffset = findOffset("colorSpace");
		if ((!alphaOffset || !redOffset || !greenOffset || !blueOffset || !colorSpaceOffset) && constructor.cls->IsInternal()) {
			const auto base = (int32_t)dart::Instance::NextFieldOffset();
			alphaOffset = base;
			redOffset = base + (int32_t)sizeof(uint64_t);
			greenOffset = base + 2 * (int32_t)sizeof(uint64_t);
			blueOffset = base + 3 * (int32_t)sizeof(uint64_t);
			colorSpaceOffset = base + 4 * (int32_t)sizeof(uint64_t);
		}
		if (!alphaOffset || !redOffset || !greenOffset || !blueOffset || !colorSpaceOffset)
			return std::nullopt;
		Consumed trial = consumed;
		const auto alpha = fieldValue(*alphaOffset, writeValue, trial);
		const auto red = fieldValue(*redOffset, writeValue, trial);
		const auto green = fieldValue(*greenOffset, writeValue, trial);
		const auto blue = fieldValue(*blueOffset, writeValue, trial);
		const auto colorSpace = fieldValue(*colorSpaceOffset, writeValue, trial);
		if (!alpha || !red || !green || !blue || !colorSpace)
			return std::nullopt;
		// Enum constants rendered from a field value carry their source spelling,
		// but the value writer cannot infer the import from that spelling alone.
		// Bind the dart:ui ColorSpace declaration when it is used by Color.from.
		if (colorSpace->text.Contains("ColorSpace"))
			for (const auto* cls : constructor.cls->Library().classes)
				if (cls->Name() == "ColorSpace") {
					trial.namedClasses.insert(cls);
					break;
				}
		const auto writtenClass = writeClassName(*constructor.cls, trial);
		DartText text = writtenClass + ".from(alpha: " + alpha->text + ", red: " + red->text + ", green: " + green->text + ", blue: " + blue->text + ", colorSpace: " + colorSpace->text + ")";
		consumed = std::move(trial);
		return DartCall{ .text = text, .namedClass = constructor.cls, .createdType = writtenClass };
	}

	// MaterialColor and MaterialAccentColor store inherited Color channels, while
	// their public constructors take a packed primary value and a swatch. Project
	// only when all source fields are present so missing evidence still fails closed.
	std::optional<DartCall> publicMaterialColorCall(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
		const auto className = constructor.cls->Name();
		if (className != "MaterialColor" && className != "MaterialAccentColor")
			return std::nullopt;
		std::map<std::string, int32_t> offsetOfField;
		for (const auto& [offset, store] : storeOfField) {
			const auto* sourceField = constructor.cls->SourceField(offset);
			if (sourceField != nullptr)
				offsetOfField.emplace(sourceField->name, offset);
		}
		const auto findOffset = [&](std::string_view name) -> std::optional<int32_t> {
			const auto found = offsetOfField.find(std::string(name));
			return found == offsetOfField.end() ? std::nullopt : std::optional(found->second);
		};
		const auto alphaOffset = findOffset("a");
		const auto redOffset = findOffset("r");
		const auto greenOffset = findOffset("g");
		const auto blueOffset = findOffset("b");
		const auto swatchOffset = offsetOfField.contains("_swatch") ? std::optional(offsetOfField.at("_swatch")) : findOffset("swatch");
		if (!alphaOffset || !redOffset || !greenOffset || !blueOffset || !swatchOffset)
			return std::nullopt;

		Consumed trial = consumed;
		const auto alpha = fieldValue(*alphaOffset, writeValue, trial);
		const auto red = fieldValue(*redOffset, writeValue, trial);
		const auto green = fieldValue(*greenOffset, writeValue, trial);
		const auto blue = fieldValue(*blueOffset, writeValue, trial);
		const auto swatch = fieldValue(*swatchOffset, writeValue, trial);
		if (!alpha || !red || !green || !blue || !swatch)
			return std::nullopt;
		DartText packed = "(((" + alpha->text + " * 255.0).round() << 24) | ((" + red->text
			+ " * 255.0).round() << 16) | ((" + green->text + " * 255.0).round() << 8) | ((" + blue->text + " * 255.0).round()))";
		const auto writtenClass = writeClassName(*constructor.cls, trial);
		consumed = std::move(trial);
		return DartCall{
			.text = writtenClass + "(" + packed + ", " + swatch->text + ")",
			.namedClass = constructor.cls,
			.createdType = writtenClass,
		};
	}

	const FieldsConstructor& constructor;
	// Has no value when the class isn't generic.
	std::optional<PassedTypeArguments> typeArguments;
	// The stores that set the fields, by the fields' offsets.
	std::map<int32_t, FieldStore> storeOfField;
	std::optional<SourceConstructorCall> sourceCall;
	std::string unsetFieldNames;

	// Fields that are null are left out, as the compiler doesn't store most of them: the allocation fills the object with null.
	std::optional<std::vector<SourceConstructorCall::Argument>> passedFields() const {
		if (sourceCall)
			return sourceCall->arguments;
		std::vector<SourceConstructorCall::Argument> fields;
		for (const auto& [offset, store] : storeOfField) {
			if (store.reg == A64::NULL_REG)
				continue;
			const auto name = constructor.cls->FieldParameterName(offset);
			if (!name)
				return std::nullopt;
			fields.push_back({ *name, offset });
		}
		return fields;
	}

	static const SourceClass::PublicFactory* publicFactoryFor(const FieldsConstructor& constructor, const std::optional<SourceConstructorCall>& sourceCall) {
		return sourceCall && sourceCall->isExact ? constructor.cls->PublicFactoryFor(sourceCall->constructorName) : nullptr;
	}

	static const DartClass& writtenClass(const FieldsConstructor& constructor, const std::optional<SourceConstructorCall>& sourceCall) {
		const auto* publicFactory = publicFactoryFor(constructor, sourceCall);
		return publicFactory != nullptr ? *publicFactory->cls : *constructor.cls;
	}
};

}  // namespace

std::unique_ptr<Operation> FindObjectCreation(const FunctionInstructions& code, ILInstr* il, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	const auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	const auto constructor = callee != nullptr ? fieldsConstructorOfClassId.find(callee->ReturnType()) : fieldsConstructorOfClassId.end();
	if (constructor == fieldsConstructorOfClassId.end())
		return nullptr;
	const auto initialized = code.ObjectAllocatedBy(static_cast<CallInstr*>(il));
	if (!initialized)
		return nullptr;
	std::map<int32_t, FieldStore> storeOfField;
	std::string unsetFieldNames;
	for (const auto& [offset, store] : initialized->storeOfField) {
		// The sentinel marks a late field that the constructor leaves unset, which the source doesn't pass.
		if (const auto* constant = code.ConstantReadAt(store->Start(), store->valReg); constant != nullptr && constant->RawTypeId() == dart::kSentinelCid) {
			unsetFieldNames += (unsetFieldNames.empty() ? "" : ", ") + constructor->second.cls->FieldParameterName(offset).value_or(std::format("field_{:x}", offset));
			continue;
		}
		storeOfField[offset] = { store->Start(), store->valReg, code.ValueReadAt(store->Start(), store->valReg), code.ConstantIntStoredBy(*store) };
	}
	auto sourceCall = sourceConstructorCall(*constructor->second.cls, fieldValuesOf(code, *constructor->second.cls, storeOfField, fieldsConstructorOfClassId), false);
	return std::make_unique<ObjectCreation>(initialized->object, constructor->second, TypeArgumentsOfObjectAllocatedAt(code, contexts, il->Start(), *constructor->second.cls), std::move(storeOfField), std::move(sourceCall), std::move(unsetFieldNames), initialized->instructionAddrs);
}

namespace {

const DartClass* classOfCalledConstructor(CallInstr* call) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return nullptr;
	const auto* fn = call->GetFunction()->AsFunction();
	return fn->IsGenerativeConstructor() ? &fn->Class() : nullptr;
}

}  // namespace

SsaValue* ConstructedObject(const FunctionInstructions& code, CallInstr* call) {
	const auto* constructedClass = classOfCalledConstructor(call);
	SsaValue* object = constructedClass != nullptr ? code.FirstArgument(call) : nullptr;
	ILInstr* allocation = object != nullptr ? code.DefinitionOf(object) : nullptr;
	if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != constructedClass->Id())
		return nullptr;
	return object;
}

std::set<const DartClass*> ClassesWithInlinedConstructor(const FunctionInstructions& code, FunctionContexts& contexts) {
	const DartClass* classConstructingThis = nullptr;
	std::unordered_map<const SsaValue*, const DartClass*> classConstructing;
	for (const auto& il : code.All()) {
		const auto* calledClass = code.IsReachable(il->Start()) && il->Kind() == ILInstr::Call ? classOfCalledConstructor(static_cast<CallInstr*>(il.get())) : nullptr;
		SsaValue* object = calledClass != nullptr ? code.FirstArgument(il.get()) : nullptr;
		if (object == nullptr)
			continue;
		if (contexts.IsThis(object))
			classConstructingThis = calledClass;
		else
			classConstructing.emplace(object, calledClass);
	}
	std::set<const DartClass*> classes;
	const auto addUpTo = [&](const DartClass* cls, const DartClass* calledClass) {
		for (; cls != nullptr && (calledClass == nullptr || (cls != calledClass && !calledClass->IsSubclassOf(*cls))); cls = cls->Parent())
			classes.insert(cls);
	};
	if (code.Function().IsGenerativeConstructor())
		addUpTo(contexts.ThisClass()->Parent(), classConstructingThis);
	for (const auto& il : code.All())
		if (const auto* created = code.IsReachable(il->Start()) ? code.ClassOfObjectCreatedBy(il.get()) : nullptr) {
			const auto called = classConstructing.find(code.ResultOfCallAt(il->Start()));
			addUpTo(created, called != classConstructing.end() ? called->second : nullptr);
		}
	return classes;
}
