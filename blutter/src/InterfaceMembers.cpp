#include "pch.h"
#include "InterfaceMembers.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DecompilationContext.h"
#include "FunctionCode.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "MixinMembers.h"
#include "ValueTypes.h"
#include "il.h"
#include <algorithm>
#include <functional>
#include <ranges>

namespace {

bool isInstanceMember(const DartFunction& fn) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	return !func.IsNull() && !func.is_static() && !func.is_extension_member() && (func.IsRegularFunction() || func.IsGetterFunction() || func.IsSetterFunction());
}

const DartFunction* inheritedImplementation(const DartClass& type, const std::string& name);

// Returns the name of the methods that the call can run on the type, or an empty name when there are none or their names differ.
std::string nameOfMethodOn(const DartClass& type, const DartFunction& callee, bool allowInherited) {
	std::set<std::string> names;
	for (const auto* fn : callee.CallableFunctionsWithItsCode()) {
		if (isInstanceMember(*fn) && (fn->Class().IsSubtypeOf(type) || (allowInherited && inheritedImplementation(type, fn->Name()) == fn)))
			names.insert(fn->Name());
	}
	return names.size() == 1 ? *names.begin() : "";
}

const DartClass* onlySubtypeWithFieldAt(const DartClass& type, int32_t offset) {
	const auto* subtype = type.ConcreteSubtypes().size() == 1 ? type.ConcreteSubtypes().front() : nullptr;
	if (subtype == nullptr || offset < type.Size())
		return nullptr;
	while (subtype->Parent() != nullptr && offset < subtype->Parent()->Size())
		subtype = subtype->Parent();
	return subtype;
}

}  // namespace

std::set<FieldReadOnType> FieldsReadOnTypes(const FunctionInstructions& code, ValueTypes& types, const DecompilationContext& decompilationContext) {
	std::set<FieldReadOnType> fields;
	for (const auto& il : code.All()) {
		if (il->Kind() != ILInstr::LoadField || !code.IsReachable(il->Start()))
			continue;
		const auto* load = static_cast<LoadFieldInstr*>(il);
		SsaValue* object = code.ValueReadAt(load->Start(), load->objReg);
		const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
		const auto* type = object != nullptr ? types.ClassWithFieldAt(object, offset, load->Start()) : nullptr;
		const auto* subtype = type != nullptr && isDeclaredInDartFolder(*type, decompilationContext.isObfuscated) ? onlySubtypeWithFieldAt(*type, offset) : nullptr;
		if (subtype != nullptr && isDeclaredInDartFolder(*subtype, decompilationContext.isObfuscated))
			fields.insert({ type, offset });
	}
	return fields;
}

std::set<CalledMember> MembersCalledOnTypes(const FunctionInstructions& code, FunctionContexts& contexts, ValueTypes& types, const DecompilationContext& decompilationContext) {
	std::set<CalledMember> called;
	const auto add = [&](SsaValue* receiver, const std::function<std::string(const DartClass&)>& nameOfMember) {
		if (receiver == nullptr)
			return;
		const bool isThis = contexts.IsThis(receiver);
		const auto* type = isThis ? contexts.ThisClass() : types.DeclaredClassOf(receiver);
		const auto name = type != nullptr && isDeclaredInDartFolder(*type, decompilationContext.isObfuscated) && (type->IsAbstract() || !isThis) ? nameOfMember(*type) : "";
		if (!name.empty())
			called.insert({ type, name });
	};
	for (const auto& il : code.All()) {
		if (!code.IsReachable(il->Start()))
			continue;
		if (const auto* callee = calledFunction(il)) {
			const auto receiver = code.FirstArgument(il);
			add(receiver, [&](const DartClass& type) { return nameOfMethodOn(type, *callee, !code.ReadsClassOf(receiver)); });
		}
		else if (il->Kind() == ILInstr::GdtCall) {
			const auto* call = static_cast<GdtCallInstr*>(il);
			if (const auto* load = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0))
				add(code.ValueReadAt(load->Start(), load->objReg), [&](const DartClass& type) {
					const auto members = types.MembersCalledBy(call);
					// A selector alone cannot prove a direct call on the shared base.
					return members.size() == 1 && !inheritedImplementation(type, members.begin()->name) ? members.begin()->name : "";
				});
		}
	}
	return called;
}

namespace {

DartFunction* ownMethod(const DartClass& cls, const std::string& name) {
	const auto method = std::ranges::find_if(cls.Functions(), [&](const DartFunction* fn) { return fn->Name() == name && fn->Size() > 0 && isInstanceMember(*fn); });
	return method != cls.Functions().end() ? *method : nullptr;
}

bool hasField(const DartClass& cls, const std::string& name) {
	const bool isSetter = name.ends_with('=');
	const auto fieldName = isSetter ? name.substr(0, name.size() - 1) : name;
	return (cls.Source() != nullptr && std::ranges::find(cls.Source()->fields, fieldName, &SourceClass::Variable::name) != cls.Source()->fields.end())
		|| std::ranges::any_of(cls.Fields(), [&](const DartField* field) { return !field->IsStatic() && field->Name() == fieldName && !(isSetter && field->IsFinal()); });
}

bool hasMember(const DartClass& cls, const std::string& name) {
	return ownMethod(cls, name) != nullptr || cls.SourceMethod(name) != nullptr || hasField(cls, name);
}

// An interface and a superclass can separately implement the same base
// interface. A direct call on the former then points at the latter, even
// though the declaring class itself is not a subtype of the receiver.
const DartFunction* inheritedImplementation(const DartClass& type, const std::string& name) {
	if (!type.IsAbstract() || type.ConcreteSubtypes().size() != 1 || name.starts_with('_'))
		return nullptr;
	const auto* receiver = type.ConcreteSubtypes().front();
	for (const auto* cls = receiver; cls; cls = cls->Parent()) {
		if (cls->IsMadeForMixin() || cls->IsInternal() || hasField(*cls, name) || cls->SourceMethod(name))
			return nullptr;
		auto* method = ownMethod(*cls, name);
		if (!method)
			continue;
		if (cls == receiver || cls->IsSubtypeOf(type) || method->MergedWith() || method->CallableFunctionsWithItsCode().size() != 1
			|| !method->ClassesWithLostMethod().empty() || (signatureOf(*method).IsNull() && !method->ArgumentsFromCallers().areAllKnown))
			return nullptr;
		const auto bases = type.TypesOfObjects();
		const auto sharesBase = [&](const DartClass* base) {
			return base != &type && !base->IsInternal() && base->IsAbstract() && cls->IsSubtypeOf(*base);
		};
		return std::ranges::any_of(bases, sharesBase) ? method : nullptr;
	}
	return nullptr;
}

bool hasOrInheritsMember(const DartClass& cls, const std::string& name) {
	for (const auto* declaring = &cls; declaring != nullptr; declaring = declaring->Parent())
		if (hasMember(*declaring, name) || (declaring->IsMadeForMixin() && hasMember(*declaring->Mixin(), name)))
			return true;
	return false;
}

bool takesTypedParameters(const DartFunction& method) {
	const auto& type = signatureOf(method);
	return !type.IsNull() && type.NumParameters() > type.num_implicit_parameters();
}

bool canOverride(const FunctionDeclaration& method, const FunctionDeclaration& overridden) {
	const auto parameterFor = [](const Parameter& parameter, size_t index, const std::vector<Parameter>& others) {
		const auto other = parameter.isNamed ? std::ranges::find(others, parameter.name, &Parameter::name) : others.begin() + std::min(index, others.size());
		return other != others.end() && other->isNamed == parameter.isNamed ? &*other : nullptr;
	};
	for (size_t i = 0; i < overridden.parameters.size(); ++i) {
		const auto& passed = overridden.parameters[i];
		const auto* own = parameterFor(passed, i, method.parameters);
		if (own == nullptr || (own->type.text != passed.type.text && own->type.text != "dynamic") || (own->isRequired && !passed.isRequired))
			return false;
	}
	for (size_t i = 0; i < method.parameters.size(); ++i)
		if (method.parameters[i].isRequired && parameterFor(method.parameters[i], i, overridden.parameters) == nullptr)
			return false;
	// Without a return type, an override gets that of the member it overrides.
	return (method.returnType == overridden.returnType || method.returnType == "dynamic") && method.typeParameters == overridden.typeParameters;
}

// Returns nothing when the implementations have no declaration in common, when a class below the type would not compile with it,
// or when the calls may be meant for the implementing class.
std::optional<DartCode> abstractMember(const DartClass& type, const std::string& name, const std::map<CalledMember, int>& callerCounts, const std::vector<DartClass*>& classes, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction) {
	std::vector<const FunctionCode*> implementations;
	const DartClass* implementingClass = nullptr;
	bool mayCopyTypes = type.NumTypeParameters() == 0;
	const auto* inherited = inheritedImplementation(type, name);
	for (const auto* cls : classes) {
		if (cls == nullptr || cls == &type || !cls->IsSubtypeOf(type) || (name.starts_with('_') && &cls->Library() != &type.Library()))
			continue;
		if (!cls->IsAbstract() && !hasOrInheritsMember(*cls, name))
			return std::nullopt;
		const auto* method = ownMethod(*cls, name);
		if (!method && inherited && cls == type.ConcreteSubtypes().front())
			method = inherited;
		if (method == nullptr) {
			mayCopyTypes &= !hasField(*cls, name);
			continue;
		}
		const auto implementation = codeOfFunction.find(method);
		const bool generic = cls->NumTypeParameters() != 0 || type.NumTypeParameters() != 0 || method->Class().NumTypeParameters() != 0;
		if (implementation == codeOfFunction.end() || !implementation->second.declaration || !implementation->second.declarationWithoutReturnType
			|| (takesTypedParameters(*method) && generic))
			return std::nullopt;
		mayCopyTypes &= !generic;
		implementations.push_back(&implementation->second);
		implementingClass = cls;
	}
	// After a cast to the implementing class that the compiler dropped, a call looks like one on the type.
	const auto moreCallsOn = [&](const DartClass* cls) {
		const auto calls = callerCounts.find({ cls, name });
		return calls != callerCounts.end() && calls->second >= callerCounts.at({ &type, name });
	};
	if (implementations.size() == 1 && (moreCallsOn(implementingClass) || (inherited && moreCallsOn(&inherited->Class()))))
		return std::nullopt;
	const auto declarationForAll = [&](std::optional<FunctionDeclaration> FunctionCode::* declaration) -> std::optional<DartCode> {
		for (const auto* overridden : implementations)
			if (std::ranges::all_of(implementations, [&](const FunctionCode* method) { return canOverride(*(method->*declaration), *(overridden->*declaration)); }))
				return *(overridden->*declaration);
		return std::nullopt;
	};
	const auto withTypes = mayCopyTypes ? declarationForAll(&FunctionCode::declaration) : std::nullopt;
	auto result = withTypes ? withTypes : declarationForAll(&FunctionCode::declarationWithoutReturnType);
	// This is a source compatibility declaration, not a recovered function
	// or a new signature. Keep the implementation's signature status in facts.
	if (result && inherited)
		result->text = "/* inferred from inherited implementation */ " + result->text;
	return result;
}

// Passes the class made for a `with` if dart/ writes the function in the mixin instead, and null otherwise.
void forEachCode(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const MixinMembers& mixinMembers, const std::function<void(const FunctionCode&, const DartClass*)>& visit) {
	const std::function<void(const FunctionCode&, const DartClass*)> visitWithClosures = [&](const FunctionCode& code, const DartClass* classWithoutCode) {
		visit(code, classWithoutCode);
		for (const auto& closure : code.closures)
			visitWithClosures(closure, classWithoutCode);
	};
	for (const auto& [dartFn, code] : codeOfFunction)
		visitWithClosures(code, mixinMembers.replacedFunctions.contains(dartFn) ? &dartFn->Class() : nullptr);
}

}  // namespace

std::map<const DartClass*, std::vector<DartCode>> AbstractFieldGetters(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const MixinMembers& mixinMembers) {
	std::set<FieldReadOnType> fields;
	forEachCode(codeOfFunction, mixinMembers, [&](const FunctionCode& code, const DartClass* classWithoutCode) {
		for (const auto& [type, offset] : code.fieldsReadOnTypes)
			fields.insert({ type == classWithoutCode ? type->Mixin() : type, offset });
	});
	const auto name = [](int32_t offset) { return std::format("field_{:x}", offset); };
	std::erase_if(fields, [&](const FieldReadOnType& field) {
		const auto* subtype = onlySubtypeWithFieldAt(*field.type, field.offset);
		const bool isInMixinOfType = subtype != nullptr && mixinMembers.replacedFields.contains({ subtype, field.offset }) && field.type->IsSubtypeOf(*subtype->Mixin());
		return subtype == nullptr || isInMixinOfType || subtype->DeclaredFieldName(field.offset) != name(field.offset);
	});
	std::map<const DartClass*, std::vector<DartCode>> gettersOfClass;
	for (const auto& [type, offset] : fields)
		if (std::ranges::none_of(type->TypesOfObjects() | std::views::drop(1), [&](const DartClass* supertype) { return fields.contains({ supertype, offset }); }))
			gettersOfClass[type].push_back({ "get " + name(offset) + ";" });
	return gettersOfClass;
}

std::map<const DartClass*, std::vector<DartCode>> AbstractMembers(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const std::vector<DartClass*>& classes, const MixinMembers& mixinMembers) {
	std::map<CalledMember, int> callerCounts;
	forEachCode(codeOfFunction, mixinMembers, [&](const FunctionCode& code, const DartClass* classWithoutCode) {
		for (const auto& [type, name] : code.calledMembers)
			++callerCounts[{ type == classWithoutCode ? type->Mixin() : type, name }];
	});
	auto declared = mixinMembers.declaredMembers;
	std::map<const DartClass*, std::vector<DartCode>> membersOfClass;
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
