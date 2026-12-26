#include "pch.h"
#include "InterfaceMembers.h"
#include "CapturedThis.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartEmitter.h"
#include "DartField.h"
#include "DartFunction.h"
#include "FunctionCode.h"
#include "FunctionInstructions.h"
#include "LateFieldRead.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

class StaticTypes {
public:
	StaticTypes(const FunctionInstructions& code, const FnParams& params, const DartClass* thisClass, FunctionContexts& contexts, const DartApp& app)
		: code(code), params(params), thisClass(thisClass), contexts(contexts), app(app) {}

	// Returns the class of the type that the source declares for the value, or null when that isn't known.
	const DartClass* ClassOf(SsaValue* value) const {
		if (thisClass != nullptr && contexts.PathsToThis(value).contains(FieldPath{}))
			return thisClass;
		if (const auto read = FindLateFieldRead(code, value))
			return FieldReadBy(code, *read).DeclaredClass();
		if (value->kind == SsaValue::Param)
			return classOfParameter(value->paramIndex);
		if (const auto* load = code.StaticFieldLoadOf(value)) {
			const auto* field = app.StaticFieldAt(load->fieldOffset);
			return field != nullptr ? field->DeclaredClass() : nullptr;
		}
		if (auto* load = code.FieldLoadOf(value))
			return classOfField(*load);
		const auto* callee = calledFunction(code.DefinitionOf(value));
		return callee != nullptr ? classOfResult(*callee) : nullptr;
	}

private:
	const FunctionInstructions& code;
	const FnParams& params;
	const DartClass* thisClass;
	FunctionContexts& contexts;
	const DartApp& app;

	const DartClass* classOfType(const dart::AbstractType& type) const {
		return type.IsType() ? app.GetClass(type.type_class_id()) : nullptr;
	}

	const DartClass* classOfParameter(int index) const {
		const auto number = params.ArgNumber(index);
		const auto known = number ? params.classOfArg.find(*number) : params.classOfArg.end();
		return known != params.classOfArg.end() ? known->second : nullptr;
	}

	const DartClass* classOfField(const LoadFieldInstr& load) const {
		SsaValue* object = code.ValueReadAt(load.Start(), load.objReg);
		const auto* cls = object != nullptr ? ClassOf(object) : nullptr;
		if (cls == nullptr || (cls->IsImplementedByOthers() && cls != thisClass))
			return nullptr;
		const int32_t offset = (int32_t)load.offset + dart::kHeapObjectTag;
		if (const auto* field = cls->SourceField(offset))
			return field->cls;
		for (; cls != nullptr; cls = cls->Parent())
			if (const auto* field = cls->InstanceField(offset))
				return field->DeclaredClass();
		return nullptr;
	}

	const DartClass* classOfResult(const DartFunction& callee) const {
		const auto resultOf = [&](const DartFunction& fn) -> const DartClass* {
			if (const auto& type = signatureOf(fn); !type.IsNull())
				return classOfType(dart::AbstractType::Handle(type.result_type()));
			const auto* method = fn.Class().SourceMethod(fn.Name());
			return method != nullptr ? method->returnedClass : nullptr;
		};
		const auto* cls = resultOf(callee);
		return std::ranges::all_of(callee.CallableFunctionsWithItsCode(), [&](const DartFunction* fn) { return resultOf(*fn) == cls; }) ? cls : nullptr;
	}
};

bool isInstanceMember(const DartFunction& fn) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	return !func.IsNull() && !func.is_static() && !func.is_extension_member() && (func.IsRegularFunction() || func.IsGetterFunction() || func.IsSetterFunction());
}

bool isSubtype(const DartClass& cls, const DartClass& type) {
	const auto types = cls.TypesOfObjects();
	return std::ranges::find(types, &type) != types.end();
}

// Returns the name of the methods that the call can run on the type, or an empty name when there are none or their names differ.
std::string nameOfMethodOn(const DartClass& type, const DartFunction& callee) {
	std::set<std::string> names;
	for (const auto* fn : callee.CallableFunctionsWithItsCode()) {
		if (isInstanceMember(*fn) && isSubtype(fn->Class(), type))
			names.insert(fn->Name());
	}
	return names.size() == 1 ? *names.begin() : "";
}

}  // namespace

std::set<CalledMember> MembersCalledOnTypes(const FunctionInstructions& code, const FnParams& params, const DartClass* thisClass, FunctionContexts& contexts,
	const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& dispatchedMembersOf, const DartApp& app) {
	const StaticTypes types(code, params, thisClass, contexts, app);
	std::set<CalledMember> called;
	const auto add = [&](SsaValue* receiver, const std::function<std::string(const DartClass&)>& nameOfMember) {
		const auto* type = receiver != nullptr ? types.ClassOf(receiver) : nullptr;
		const auto name = type != nullptr && isDeclaredInDartFolder(*type, app.IsObfuscated()) && (type->IsAbstract() || !contexts.PathsToThis(receiver).contains(FieldPath{})) ? nameOfMember(*type) : "";
		if (!name.empty())
			called.insert({ type, name });
	};
	for (const auto& il : code.All()) {
		if (!code.IsReachable(il->Start()))
			continue;
		if (const auto* callee = calledFunction(il.get()))
			add(code.FirstArgument(il.get()), [&](const DartClass& type) { return nameOfMethodOn(type, *callee); });
		else if (il->Kind() == ILInstr::GdtCall) {
			const auto* call = static_cast<GdtCallInstr*>(il.get());
			if (const auto* load = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0))
				add(code.ValueReadAt(load->Start(), load->objReg), [&](const DartClass&) {
					const auto members = dispatchedMembersOf(call);
					return members.size() == 1 ? members.begin()->name : "";
				});
		}
	}
	return called;
}

namespace {

const DartFunction* ownMethod(const DartClass& cls, const std::string& name) {
	const auto method = std::ranges::find_if(cls.Functions(), [&](const DartFunction* fn) { return fn->Name() == name && fn->Size() > 0 && isInstanceMember(*fn); });
	return method != cls.Functions().end() ? *method : nullptr;
}

bool hasField(const DartClass& cls, const std::string& name) {
	const bool isSetter = name.ends_with('=');
	const auto fieldName = isSetter ? name.substr(0, name.size() - 1) : name;
	return (cls.Source() != nullptr && std::ranges::find(cls.Source()->fields, fieldName, &SourceClass::Field::name) != cls.Source()->fields.end())
		|| std::ranges::any_of(cls.Fields(), [&](const DartField* field) { return !field->IsStatic() && field->Name() == fieldName && !(isSetter && field->IsFinal()); });
}

bool hasMember(const DartClass& cls, const std::string& name) {
	return ownMethod(cls, name) != nullptr || cls.SourceMethod(name) != nullptr || hasField(cls, name);
}

bool hasOrInheritsMember(const DartClass& cls, const std::string& name) {
	for (const auto* declaring = &cls; declaring != nullptr; declaring = declaring->Parent())
		if (hasMember(declaring->IsMadeForMixin() ? *declaring->Mixin() : *declaring, name))
			return true;
	return false;
}

bool takesTypedParameters(const DartFunction& method) {
	const auto& type = signatureOf(method);
	return !type.IsNull() && type.NumParameters() > type.num_implicit_parameters();
}

// Returns nothing when the implementations have no declaration in common, when a class below the type would not compile with it,
// or when the calls may be meant for the implementing class.
std::optional<DartCode> abstractMember(const DartClass& type, const std::string& name, const std::map<CalledMember, int>& callerCounts, const std::vector<DartClass*>& classes, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction) {
	std::vector<const FunctionCode*> implementations;
	const DartClass* implementingClass = nullptr;
	bool mayCopyTypes = type.NumTypeParameters() == 0;
	for (const auto* cls : classes) {
		if (cls == nullptr || cls == &type || !isSubtype(*cls, type) || (name.starts_with('_') && &cls->Library() != &type.Library()))
			continue;
		if (!cls->IsAbstract() && !hasOrInheritsMember(*cls, name))
			return std::nullopt;
		const auto* method = ownMethod(*cls, name);
		if (method == nullptr) {
			mayCopyTypes &= !hasField(*cls, name);
			continue;
		}
		const auto implementation = codeOfFunction.find(method);
		if (implementation == codeOfFunction.end() || !implementation->second.declaration || (takesTypedParameters(*method) && (cls->NumTypeParameters() != 0 || type.NumTypeParameters() != 0)))
			return std::nullopt;
		mayCopyTypes &= cls->NumTypeParameters() == 0;
		implementations.push_back(&implementation->second);
		implementingClass = cls;
	}
	// After a cast to the implementing class that the compiler dropped, a call looks like one on the type.
	const auto callersOnClass = callerCounts.find({ implementingClass, name });
	if (implementations.size() == 1 && callersOnClass != callerCounts.end() && callersOnClass->second >= callerCounts.at({ &type, name }))
		return std::nullopt;
	const auto declarationOfAll = [&](std::optional<DartCode> FunctionCode::* declaration) -> std::optional<DartCode> {
		const auto isSame = [&](const FunctionCode* other) { return (other->*declaration)->text == (implementations.front()->*declaration)->text; };
		return !implementations.empty() && std::ranges::all_of(implementations, isSame) ? implementations.front()->*declaration : std::nullopt;
	};
	const auto withTypes = mayCopyTypes ? declarationOfAll(&FunctionCode::declaration) : std::nullopt;
	return withTypes ? withTypes : declarationOfAll(&FunctionCode::declarationWithoutReturnType);
}

}  // namespace

std::map<const DartClass*, std::vector<DartCode>> AbstractMembers(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const std::vector<DartClass*>& classes) {
	std::map<CalledMember, int> callerCounts;
	const std::function<void(const FunctionCode&)> addCaller = [&](const FunctionCode& code) {
		for (const auto& member : code.calledMembers)
			++callerCounts[member];
		std::ranges::for_each(code.closures, addCaller);
	};
	std::ranges::for_each(codeOfFunction | std::views::values, addCaller);
	std::map<const DartClass*, std::vector<DartCode>> membersOfClass;
	std::set<CalledMember> declared;
	std::vector<std::pair<std::vector<const DartClass*>, std::string>> typesAndNames;
	for (const auto& [type, name] : callerCounts | std::views::keys | std::views::filter([](const auto& member) { return member.type->IsAbstract(); }))
		typesAndNames.emplace_back(type->TypesOfObjects(), name);
	// A type has more supertypes than each of them has, so it comes after the types that it inherits members from.
	std::ranges::stable_sort(typesAndNames, {}, [](const auto& typesAndName) { return typesAndName.first.size(); });
	for (const auto& [types, name] : typesAndNames) {
		if (std::ranges::any_of(types, [&](const DartClass* supertype) { return hasMember(*supertype, name) || (!supertype->IsMadeForMixin() && declared.contains({ supertype, name })); }))
			continue;
		if (auto member = abstractMember(*types.front(), name, callerCounts, classes, codeOfFunction)) {
			member->text += ";";
			membersOfClass[types.front()].push_back(std::move(*member));
			declared.insert({ types.front(), name });
		}
	}
	return membersOfClass;
}
