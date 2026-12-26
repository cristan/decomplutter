#pragma once
#include "DartCode.h"
#include "DartDispatchTable.h"
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class DartApp;
class DartClass;
class DartFunction;
class FunctionContexts;
class FunctionInstructions;
class GdtCallInstr;
struct FnParams;
struct FunctionCode;

// A method, getter or setter that code calls on a value declared as the type, such as LocalSend's `Ref` and `redux`.
struct CalledMember {
	const DartClass* type;
	std::string name;

	auto operator<=>(const CalledMember&) const = default;
};

std::set<CalledMember> MembersCalledOnTypes(const FunctionInstructions& code, const FnParams& params, const DartClass* thisClass, FunctionContexts& contexts,
	const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& dispatchedMembersOf, const DartApp& app);

// Returns declarations, such as `redux<TypeArg0, TypeArg1>(dynamic arg0);`, of members that code calls on a type while dart/ has them only in classes below it.
std::map<const DartClass*, std::vector<DartCode>> AbstractMembers(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, const std::vector<DartClass*>& classes);
