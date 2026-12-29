#pragma once
#include "DartCode.h"
#include "DartDispatchTable.h"
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class DartClass;
class DartFunction;
class FunctionContexts;
class FunctionInstructions;
class ValueTypes;
struct DecompilationContext;
struct FunctionCode;
struct MixinMembers;

// A method, getter or setter that code calls on a value declared as the type, such as LocalSend's `Ref` and `redux`.
struct CalledMember {
	const DartClass* type;
	std::string name;

	auto operator<=>(const CalledMember&) const = default;
};

// Such as `field_8` of `Greeter`, which is `name` in its only concrete class `Host`.
struct FieldReadOnType {
	const DartClass* type;
	int32_t offset;

	auto operator<=>(const FieldReadOnType&) const = default;
};

std::set<FieldReadOnType> FieldsReadOnTypes(const FunctionInstructions& code, ValueTypes& types, const DecompilationContext& decompilationContext);
std::set<CalledMember> MembersCalledOnTypes(const FunctionInstructions& code, FunctionContexts& contexts, ValueTypes& types, const DecompilationContext& decompilationContext);

// Returns declarations, such as `redux<TypeArg0, TypeArg1>(dynamic arg0);`, of members that code calls on a type while dart/ has them only in classes below it.
std::map<const DartClass*, std::vector<DartCode>> AbstractMembers(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const std::vector<DartClass*>& classes, const MixinMembers& mixinMembers);

// Returns declarations, such as `get field_8;`, of fields that code reads on a type while only its one concrete class has them.
std::map<const DartClass*, std::vector<DartCode>> AbstractFieldGetters(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const MixinMembers& mixinMembers);
