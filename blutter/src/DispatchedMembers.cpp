#include "pch.h"
#include "DispatchedMembers.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartEmitter.h"
#include "DartExpression.h"
#include "DartLibrary.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

struct PassedArgumentCounts {
	bool haveDescriptor;
	bool haveTypeArguments;
	int minCount;
	int maxCount;
	int maxInCpuRegisters;
	int maxInFpuRegisters;
};

std::optional<PassedArgumentCounts> argumentsPassedBy(const GdtCallInstr* call, const FunctionInstructions& code, const ArgumentsInRegisters& inRegisters) {
	if (const auto& descriptor = dart::Array::Handle(ArgumentsDescriptorIn(code.ConstantReadAt(call->Start(), A64::Register::R4))); !descriptor.IsNull()) {
		const dart::ArgumentsDescriptor arguments(descriptor);
		const int count = (int)arguments.Count();
		const int inRegistersCount = count - (int)arguments.Size();
		return PassedArgumentCounts{ true, arguments.TypeArgsLen() != 0, count, count, inRegistersCount, inRegistersCount };
	}
	if (const auto slot = code.SlotOfReceiver(call))
		return PassedArgumentCounts{ false, false, *slot + 1, *slot + 1, 0, 0 };
	if (code.HasStackArguments(call))
		return std::nullopt;
	const int maxInCpuRegisters = inRegisters.maxInCpuRegisters + inRegisters.possibleLeftoverCount;
	return PassedArgumentCounts{ false, false, inRegisters.MinInCpuRegisters() + (int)inRegisters.writtenFpuRegisterIndexes.size(), maxInCpuRegisters + inRegisters.maxInFpuRegisters,
		maxInCpuRegisters, inRegisters.maxInFpuRegisters };
}

// The tree shaker never removes the parameter of a setter or an operator.
std::optional<int> argumentCountFromKind(const dart::Function& method) {
	if (method.IsGetterFunction() || method.IsImplicitGetterFunction() || method.IsMethodExtractor())
		return 1;
	if (method.IsSetterFunction() || method.IsImplicitSetterFunction())
		return 2;
	const auto known = kOperators.find(method.UserVisibleNameCString());
	return known != kOperators.end() ? std::optional(1 + known->second.argumentCount) : std::nullopt;
}

MethodArguments argumentsOf(dart::FunctionPtr methodPtr, const DartApp& app) {
	const auto& method = dart::Function::Handle(methodPtr);
	const auto& cls = *app.GetClass(method.Owner().untag()->id());
	const auto& type = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(method)).signature());
	const auto* source = cls.SourceMethod(method.UserVisibleNameCString());
	const auto& smiClass = *app.GetClass(dart::kSmiCid);
	auto* registered = app.FunctionOf(method);
	auto* analyzed = registered != nullptr && !registered->IsStub() && registered->AsFunction()->GetAnalyzedData() != nullptr ? registered->AsFunction() : nullptr;
	const auto& declaring = cls.Mixin() != nullptr ? *cls.Mixin() : cls;
	MethodArguments arguments{
		.mayReadDescriptor = analyzed == nullptr || ReadsArgumentsDescriptor(*analyzed),
		.isRegularMethodOutsideSdk = method.IsRegularFunction() && !declaring.Library().url.starts_with("dart:"),
		.count = argumentCountFromKind(method),
		.isKnownToReturnVoid = type.IsNull() ? source != nullptr && source->returnType == "void" : dart::AbstractType::Handle(type.result_type()).IsVoidType(),
		.isMethodOfSmi = &cls == &smiClass || smiClass.IsSubclassOf(cls),
	};
	if (arguments.count || (source != nullptr && source->hasFixedParameters))
		arguments.haveNoOptionalOrTypeParameters = true;
	else if (!type.IsNull())
		arguments.haveNoOptionalOrTypeParameters = !type.IsGeneric() && type.NumOptionalParameters() == 0;
	else if (analyzed != nullptr && arguments.mayReadDescriptor)
		arguments.haveNoOptionalOrTypeParameters = false;
	if (!arguments.count && !type.IsNull() && *arguments.haveNoOptionalOrTypeParameters)
		arguments.count = 1 + (int)(type.NumParameters() - type.num_implicit_parameters());
	if (!kPassesArgumentsInRegisters || method.IsMethodExtractor())
		arguments.areOnStack = true;
	else if ((method.IsGetterFunction() || method.IsImplicitGetterFunction()) && !cls.IsInternal())
		arguments.areOnStack = false;
	if (analyzed != nullptr)
		arguments.readRegisters = ArgumentRegistersReadBy(*analyzed);
	return arguments;
}

bool mayTake(const MethodArguments& method, const PassedArgumentCounts& passed) {
	if ((!passed.haveDescriptor && method.haveNoOptionalOrTypeParameters == false) || (method.count && (*method.count < passed.minCount || *method.count > passed.maxCount)))
		return false;
	if (method.areOnStack && *method.areOnStack != (passed.maxInCpuRegisters == 0))
		return false;
	return std::ranges::all_of(method.readRegisters, [&](A64::Register reg) {
		const auto isPassed = [&](const auto& order, int firstRegister, int maxCount) {
			return std::ranges::any_of(order | std::views::take(maxCount), [&](auto argumentReg) { return (int)reg == firstRegister + (int)argumentReg; });
		};
		return isPassed(dart::DartCallingConvention::kCpuRegistersForArgs, A64::Register::R0, passed.maxInCpuRegisters)
			|| isPassed(dart::DartCallingConvention::kFpuRegistersForArgs, A64::Register::V0, passed.maxInFpuRegisters);
	});
}

// Methods with one name at one offset mostly override each other,
// so they most likely take the same arguments.
bool anyMayTake(const std::vector<MethodArguments>& methods, const PassedArgumentCounts& passed) {
	// Assumes that native code can't call these methods outside the SDK:
	// if it could, they would take all their arguments on the stack.
	const bool needDescriptorWhenOnStack = kPassesArgumentsInRegisters && std::ranges::all_of(methods, &MethodArguments::isRegularMethodOutsideSdk);
	if (needDescriptorWhenOnStack && !passed.haveDescriptor && passed.maxInCpuRegisters == 0)
		return false;
	const auto takes = [&](const MethodArguments& method) { return mayTake(method, passed); };
	return std::ranges::all_of(methods, takes) || std::ranges::any_of(methods, [&](const MethodArguments& method) {
		return (method.haveNoOptionalOrTypeParameters || method.areOnStack || !method.readRegisters.empty()) && takes(method);
	});
}

bool usesResultAsObject(const FunctionInstructions& code, const GdtCallInstr* call) {
	const auto* result = code.ResultOfCallAt(call->Start());
	return std::ranges::any_of(code.Reaching().useOf, [&](const auto& use) {
		const auto* il = use.second == result ? code.InstructionAt(use.first.first) : nullptr;
		return il != nullptr && (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadClassId || il->Kind() == ILInstr::StoreField);
	});
}

}  // namespace

std::optional<int> HighestArgumentCount(dart::FunctionPtr methodPtr, const DartApp& app) {
	const auto& method = dart::Function::Handle(methodPtr);
	if (const auto count = argumentCountFromKind(method))
		return count;
	const auto& type = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(method)).signature());
	if (!type.IsNull())
		return 1 + (int)(type.NumParameters() - type.num_implicit_parameters());
	const auto* source = app.GetClass(method.Owner().untag()->id())->SourceMethod(method.UserVisibleNameCString());
	return source != nullptr ? std::optional(1 + (int)source->parameters.size()) : std::nullopt;
}

std::set<DispatchedMember> DispatchedMembers::Of(const GdtCallInstr* call, const FunctionInstructions& code, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsInRegisters) const {
	const auto inRegisters = argumentsInRegisters.find(call->Start());
	const auto passed = inRegisters != argumentsInRegisters.end() ? argumentsPassedBy(call, code, inRegisters->second) : std::nullopt;
	const bool areMethodsWithDescriptorKnown = passed && passed->haveDescriptor && !app.DispatchTable().TargetsAt(call->Offset()).hasUnknownMethod;
	std::set<DispatchedMember> members, membersReadingDescriptor;
	const auto& argumentsOfMembers = argumentsOfMembersAt(call->Offset());
	const bool isResultUsed = argumentsOfMembers.size() > 1 && code.IsReachable(call->Start()) && usesResultAsObject(code, call);
	const auto isOfSmi = [](const auto& memberAndMethods) { return std::ranges::any_of(memberAndMethods.second, &MethodArguments::isMethodOfSmi); };
	const auto* classIdLoad = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0);
	const bool mayReceiveSmi = classIdLoad != nullptr && classIdLoad->mayBeSmi && std::ranges::any_of(argumentsOfMembers, isOfSmi);
	for (const auto& [member, methods] : argumentsOfMembers) {
		if (mayReceiveSmi && std::ranges::none_of(methods, &MethodArguments::isMethodOfSmi))
			continue;
		if (isResultUsed && std::ranges::all_of(methods, &MethodArguments::isKnownToReturnVoid))
			continue;
		if (passed && !anyMayTake(methods, *passed))
			continue;
		// A call passes a descriptor when any method of its selector has optional or type parameters.
		if (areMethodsWithDescriptorKnown && std::ranges::all_of(methods, [](const MethodArguments& method) { return method.haveNoOptionalOrTypeParameters == true; }))
			continue;
		members.insert(member);
		if (std::ranges::any_of(methods, &MethodArguments::mayReadDescriptor))
			membersReadingDescriptor.insert(member);
	}
	// A generic method that never uses its type arguments doesn't read the descriptor.
	return areMethodsWithDescriptorKnown && !passed->haveTypeArguments && !membersReadingDescriptor.empty() ? membersReadingDescriptor : members;
}

const std::map<DispatchedMember, std::vector<MethodArguments>>& DispatchedMembers::argumentsOfMembersAt(int64_t offset) const {
	const auto [known, isNew] = argumentsOfMembersAtOffset.try_emplace(offset);
	if (isNew)
		for (const auto& [member, methods] : app.DispatchTable().MembersAt(offset))
			for (const auto method : methods)
				known->second[member].push_back(argumentsOf(method, app));
	return known->second;
}
