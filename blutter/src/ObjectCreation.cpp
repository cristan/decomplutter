#include "pch.h"
#include "FieldStore.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "SourceClasses.h"
#include "TypeArguments.h"
#include "VarValue.h"
#include "il.h"
#include <format>
#include <ranges>

namespace {

// An object the function creates, written as a call of its FieldsConstructor: its allocation and the stores that set its fields before anything uses it.
class ObjectCreation : public Operation {
public:
	ObjectCreation(SsaValue* object, const FieldsConstructor& constructor, std::optional<PassedTypeArguments> typeArguments, std::map<int32_t, FieldStore> storeOfField, std::optional<SourceConstructorCall> sourceCall,
		std::string unsetFieldNames, const std::set<uint64_t>& instructionAddrs, const DartClass* publicCollection)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(writtenClass(constructor, sourceCall).Name())), constructor(constructor), publicCollection(publicCollection),
		typeArguments(std::move(typeArguments)), storeOfField(std::move(storeOfField)), sourceCall(std::move(sourceCall)), unsetFieldNames(std::move(unsetFieldNames)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto fields = passedFields();
		if (!fields)
			return std::nullopt;
		const auto typesText = typeArguments ? typeArguments->WriteForNewObject(writeValue, writeClassName, consumed) : "";
		if (!typesText)
			return std::nullopt;
		if (projectsPrivateCollection(*fields)) {
			const auto className = writeClassName(*publicCollection, consumed);
			const auto constructorName = sourceCall && sourceCall->constructorName == "identity" ? ".identity" : "";
			return DartCall{ .text = className + *typesText + constructorName + "()", .namedClass = publicCollection,
				.createdType = className + *typesText };
		}
		DartText arguments;
		for (const auto& [name, offset, calculatedText] : *fields) {
			const auto store = storeOfField.find(offset);
			const auto value = !calculatedText.empty() ? literal(calculatedText) : store == storeOfField.end() ? literal("null") : storedValue(*constructor.cls, offset, store->second, writeValue, consumed);
			if (!value)
				return std::nullopt;
			arguments += (arguments == "" ? "" : ", ") + name + (name.empty() ? "" : ": ") + value->text;
		}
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
		const bool projectsCollection = projectsPrivateCollection(*fields);
		FieldsConstructorCall call{ projectsCollection ? publicCollection : constructor.cls };
		if (!projectsCollection)
			for (const auto& field : *fields)
				call.passedFields.insert(field.offset);
		return call;
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments ? typeArguments->ReadValues() : std::vector<SsaValue*>{};
		const auto fields = passedFields();
		const bool projectsCollection = fields && projectsPrivateCollection(*fields);
		if (sourceCall) {
			for (const auto& argument : sourceCall->arguments)
				if (!(projectsCollection && argument.offset == omittedCollectionFieldOffset()))
					if (const auto store = storeOfField.find(argument.offset); argument.calculatedText.empty() && store != storeOfField.end() && store->second.value != nullptr)
						values.push_back(store->second.value);
			return values;
		}
		for (const auto& [offset, store] : storeOfField)
			if (store.value != nullptr && !(projectsCollection && offset == omittedCollectionFieldOffset()))
				values.push_back(store.value);
		return values;
	}

	std::vector<SsaValue*> OmittedInputs() const override {
		const auto fields = passedFields();
		if (!fields || !projectsPrivateCollection(*fields))
			return {};
		if (const auto offset = omittedCollectionFieldOffset()) {
			const auto store = storeOfField.find(*offset);
			if (store != storeOfField.end() && store->second.value != nullptr)
				return { store->second.value };
		}
		return {};
	}

	std::string OmissionComment() const override {
		return unsetFieldNames.empty() ? "" : " /* " + unsetFieldNames + ": late, not set */";
	}

private:
	const FieldsConstructor& constructor;
	const DartClass* publicCollection;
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

	std::optional<int32_t> omittedCollectionFieldOffset() const {
		if (sourceCall && sourceCall->arguments.size() == 1)
			return sourceCall->arguments.front().offset;
		if (storeOfField.size() == 1)
			return storeOfField.begin()->first;
		return std::nullopt;
	}

	bool projectsPrivateCollection(const std::vector<SourceConstructorCall::Argument>& fields) const {
		return publicCollection != nullptr && fields.size() == 1 && omittedCollectionFieldOffset() == fields.front().offset;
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
	std::map<int32_t, FieldStore> storeOfField;
	std::string unsetFieldNames;
	for (const auto& [offset, store] : initialized.storeOfField) {
		// The sentinel marks a late field that the constructor leaves unset, which the source doesn't pass.
		if (code.MarksLateFieldAsNotSet(*store)) {
			if (!code.IsFieldAlwaysSetAfter(*store))
				unsetFieldNames += (unsetFieldNames.empty() ? "" : ", ") + constructor->second.cls->FieldParameterName(offset).value_or(std::format("field_{:x}", offset));
			continue;
		}
		storeOfField[offset] = { store->Start(), store->valReg, code.ValueReadAt(store->Start(), store->valReg), code.ConstantIntStoredBy(*store) };
	}
	auto valueOfField = fieldValuesOf(code, *constructor->second.cls, storeOfField, fieldsConstructorOfClassId);
	for (const auto offset : initialized.offsetsSetLater)
		if (!initialized.storeOfField.contains(offset))
			valueOfField.emplace(offset, FieldValue{ .constantText = "", .identity = nullptr, .isSetLater = true });
	auto sourceCall = sourceConstructorCall(*constructor->second.cls, valueOfField, false);
	const auto* publicCollection = [&]() -> const DartClass* {
		if (constructor->second.cls->Library().url != "dart:collection" || !constructor->second.cls->Name().starts_with("_"))
			return nullptr;
		for (const auto* type : constructor->second.cls->Interfaces())
			if (type->Library().url == "dart:collection" && !type->Name().starts_with("_") && type->IsAbstract())
				return type;
		for (const auto* type : constructor->second.cls->TypesOfObjects())
			if (type != constructor->second.cls && type->Library().url == "dart:collection" && !type->Name().starts_with("_") && type->IsAbstract())
				return type;
		return nullptr;
	}();
	return std::make_unique<ObjectCreation>(initialized.object, constructor->second, TypeArgumentsOfObjectAllocatedAt(code, contexts, il->Start(), *constructor->second.cls), std::move(storeOfField), std::move(sourceCall), std::move(unsetFieldNames), initialized.instructionAddrs, publicCollection);
}

namespace {

const DartClass* classOfCalledConstructor(CallInstr* call) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return nullptr;
	const auto* fn = call->GetFunction()->AsFunction();
	return fn->IsGenerativeConstructor() ? &fn->Class() : nullptr;
}

// Whether the class can have a constructor that only passes its arguments on to the superclass's constructor, such as `LogicalKeySet(super.key1, …)`.
bool canPassArgumentsTo(const DartFunction& superConstructor, const DartClass& cls) {
	const auto constructorName = superConstructor.ConstructorName();
	const auto name = cls.Name() + (constructorName.empty() ? "" : "." + constructorName);
	if (!cls.IsInternal())
		return constructorName.empty() || (std::ranges::find(cls.Functions(), name, &DartFunction::Name) == cls.Functions().end()
			&& (!constructorName.starts_with('_') || &cls.Library() == &superConstructor.Class().Library()));
	const auto* source = cls.SourceMethod(name);
	const auto* superSource = superConstructor.Class().SourceMethod(superConstructor.Name());
	return source != nullptr && superSource != nullptr && std::ranges::equal(source->parameters, superSource->parameters, [](const auto& parameter, const auto& superParameter) {
		return parameter.name == superParameter.name && parameter.type == superParameter.type && parameter.reachedFields == superParameter.reachedFields;
	});
}

}  // namespace

DartFunction* SuperclassConstructor(CallInstr* call, const DartClass& cls) {
	const auto& callable = call->GetFunction()->AsFunction()->CallableFunctionsWithItsCode();
	if (std::ranges::any_of(callable, [&](const DartFunction* fn) { return &fn->Class() == &cls || (!fn->IsGenerativeConstructor() && cls.MayRun(*fn)); }))
		return nullptr;
	for (const auto* superclass = cls.Parent(); superclass != nullptr; superclass = superclass->Parent()) {
		const auto constructor = std::ranges::find_if(callable, [&](const DartFunction* fn) { return &fn->Class() == superclass && fn->IsGenerativeConstructor(); });
		if (constructor != callable.end())
			return *constructor;
	}
	return nullptr;
}

SsaValue* ConstructedObject(const FunctionInstructions& code, CallInstr* call) {
	const auto* cls = call->GetFunction() != nullptr && !call->GetFunction()->IsStub() ? code.ClassOfObjectConstructedBy(call) : nullptr;
	if (cls == nullptr)
		return nullptr;
	SsaValue* object = code.FirstArgument(call);
	if (classOfCalledConstructor(call) == cls)
		return object;
	const auto* superConstructor = SuperclassConstructor(call, *cls);
	if (superConstructor == nullptr || !canPassArgumentsTo(*superConstructor, *cls))
		return nullptr;
	const auto stores = code.ObjectAllocatedBy(static_cast<CallInstr*>(code.DefinitionOf(object))).storeOfField | std::views::values;
	return std::ranges::all_of(stores, [&](const StoreFieldInstr* store) { return cls->IsInternal() && code.MarksLateFieldAsNotSet(*store); }) ? object : nullptr;
}

std::set<const DartClass*> ClassesWithInlinedConstructor(const FunctionInstructions& code, FunctionContexts& contexts) {
	const DartClass* classConstructingThis = nullptr;
	std::unordered_map<const SsaValue*, const DartClass*> classConstructing;
	for (const auto& il : code.All()) {
		const auto* calledClass = code.IsReachable(il->Start()) && il->Kind() == ILInstr::Call ? classOfCalledConstructor(static_cast<CallInstr*>(il)) : nullptr;
		SsaValue* object = calledClass != nullptr ? code.FirstArgument(il) : nullptr;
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
		if (const auto* created = code.IsReachable(il->Start()) ? code.ClassOfObjectCreatedBy(il) : nullptr) {
			const auto called = classConstructing.find(code.ResultOfCallAt(il->Start()));
			addUpTo(created, called != classConstructing.end() ? called->second : nullptr);
		}
	return classes;
}
