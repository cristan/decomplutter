#include "pch.h"
#include "DispatchedMembers.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartEmitter.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <optional>
#include <string>
#include <vector>

namespace {

bool mayTakeArguments(const DispatchTarget& target, const dart::ArgumentsDescriptor& arguments) {
	const auto& func = dart::Function::Handle(target.method);
	if (func.IsGetterFunction() || func.IsImplicitGetterFunction() || func.IsSetterFunction() || func.IsImplicitSetterFunction())
		return false;
	const auto& withType = dart::Function::Handle(functionWithType(func));
	return withType.signature() == dart::FunctionType::null() || withType.AreValidArguments(arguments, nullptr);
}

// A call passes an arguments descriptor only through a selector with a generic method or one with optional parameters,
// and type arguments only to a generic one.
bool mayHaveOptionalOrTypeParameters(const DispatchTarget& target, const dart::ArgumentsDescriptor& arguments) {
	const auto& withType = dart::Function::Handle(functionWithType(dart::Function::Handle(target.method)));
	if (withType.signature() == dart::FunctionType::null())
		return true;
	return arguments.TypeArgsLen() != 0 ? withType.IsGeneric() : withType.IsGeneric() || withType.HasOptionalParameters();
}

// An offset can hold the methods of unrelated selectors, such as String.contains and LocalSend's runFix.
// The methods of one selector have one name, but one of them can have optional parameters that another doesn't.
std::optional<std::string> nameOfTargetTakingArguments(const std::vector<DispatchTarget>& targets, const dart::ArgumentsDescriptor& arguments) {
	std::set<std::string> takingNames, namesWithDescriptor;
	for (const auto& target : targets) {
		const bool takes = mayTakeArguments(target, arguments);
		const bool withDescriptor = mayHaveOptionalOrTypeParameters(target, arguments);
		if (target.name.empty()) {
			if (takes && withDescriptor)
				return std::nullopt;
			continue;
		}
		if (takes)
			takingNames.insert(target.name);
		if (withDescriptor)
			namesWithDescriptor.insert(target.name);
	}
	std::erase_if(takingNames, [&](const std::string& name) { return !namesWithDescriptor.contains(name); });
	return takingNames.size() == 1 ? std::optional(*takingNames.begin()) : std::nullopt;
}

}  // namespace

std::set<DispatchedMember> DispatchedMembersOf(const GdtCallInstr* call, const FunctionInstructions& code, const DartApp& app) {
	const auto& members = app.DispatchedMembersAt(call->Offset());
	const auto& descriptor = dart::Array::Handle(ArgumentsDescriptorIn(code.ConstantReadAt(call->Start(), A64::Register::R4)));
	const auto& targets = app.DispatchTargetsAt(call->Offset());
	if (members.size() < 2 || descriptor.IsNull() || !targets)
		return members;
	const auto name = nameOfTargetTakingArguments(*targets, dart::ArgumentsDescriptor(descriptor));
	return name ? std::set{ DispatchedMember{ *name } } : members;
}
