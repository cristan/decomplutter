#include "pch.h"
#include "DispatchedMembers.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartEmitter.h"
#include "DartExpression.h"
#include "DartLibrary.h"
#include "Disassembler.h"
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
	const int implicitCount = (int)method.NumImplicitParameters();
	if (method.IsGetterFunction() || method.IsImplicitGetterFunction() || method.IsMethodExtractor())
		return implicitCount;
	if (method.IsSetterFunction() || method.IsImplicitSetterFunction())
		return implicitCount + 1;
	const auto known = kOperators.find(method.UserVisibleNameCString());
	return known != kOperators.end() ? std::optional(1 + known->second.argumentCount) : std::nullopt;
}

MethodArguments argumentsOf(dart::FunctionPtr methodPtr, const DartApp& app, CodeAnalyzer& analyzer) {
	const auto& method = dart::Function::Handle(methodPtr);
	const auto& cls = *app.GetClass(method.Owner().untag()->id());
	const auto& type = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(method)).signature());
	const auto* source = cls.SourceMethod(method.UserVisibleNameCString());
	auto* registered = app.FunctionOf(method);
	auto* dartFn = registered != nullptr && !registered->IsStub() ? registered->AsFunction() : nullptr;
	auto* analyzed = dartFn != nullptr && dartFn->GetAnalyzedData() != nullptr ? dartFn : nullptr;
	const auto codeWithoutAnalysis = dartFn != nullptr && analyzed == nullptr ? analyzer.MachineCodeOf(*dartFn) : std::vector<MachineInstr>();
	const auto& declaring = cls.Mixin() != nullptr ? *cls.Mixin() : cls;
	MethodArguments arguments{
		.mayReadDescriptor = analyzed == nullptr || ReadsArgumentsDescriptor(*analyzed),
		.isRegularMethodOutsideSdk = method.IsRegularFunction() && !declaring.Library().url.starts_with("dart:"),
		.count = argumentCountFromKind(method),
		.highestCount = HighestArgumentCount(methodPtr, app),
		.readRegisters = analyzed != nullptr ? ArgumentRegistersReadBy(*analyzed) : ArgumentRegistersReadBy(codeWithoutAnalysis, app),
		.isSetter = method.IsSetterFunction() || method.IsImplicitSetterFunction(),
		.isKnownToReturnVoid = type.IsNull() ? source != nullptr && source->returnType == "void" : dart::AbstractType::Handle(type.result_type()).IsVoidType(),
	};
	if (arguments.count || (source != nullptr && source->hasFixedParameters))
		arguments.haveNoOptionalOrTypeParameters = true;
	else if (!type.IsNull())
		arguments.haveNoOptionalOrTypeParameters = !type.IsGeneric() && type.NumOptionalParameters() == 0;
	else if (analyzed != nullptr ? arguments.mayReadDescriptor : ReadsArgumentsDescriptor(codeWithoutAnalysis, app))
		arguments.haveNoOptionalOrTypeParameters = false;
	if (!arguments.count && !type.IsNull() && *arguments.haveNoOptionalOrTypeParameters)
		arguments.count = arguments.highestCount;
	if (!kPassesArgumentsInRegisters || method.IsMethodExtractor())
		arguments.areOnStack = true;
	else if ((method.IsGetterFunction() || method.IsImplicitGetterFunction()) && !cls.IsInternal())
		arguments.areOnStack = false;
	return arguments;
}

bool mayTake(const MethodArguments& method, const PassedArgumentCounts& passed) {
	if ((!passed.haveDescriptor && method.haveNoOptionalOrTypeParameters == false) || (method.count && *method.count > passed.maxCount) || (method.highestCount && *method.highestCount < passed.minCount))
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
		return (method.haveNoOptionalOrTypeParameters || method.areOnStack || method.highestCount || !method.readRegisters.empty()) && takes(method);
	});
}

bool usesResult(const FunctionInstructions& code, const GdtCallInstr* call) {
	return std::ranges::count(code.Reaching().useOf | std::views::values, code.ResultOfCallAt(call->Start())) != 0;
}

bool usesResultAsObject(const FunctionInstructions& code, const GdtCallInstr* call) {
	const auto* result = code.ResultOfCallAt(call->Start());
	return std::ranges::any_of(code.Reaching().useOf, [&](const auto& use) {
		const auto* il = use.second == result ? code.InstructionAt(use.first.first) : nullptr;
		return il != nullptr && (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadClassId || il->Kind() == ILInstr::StoreField);
	});
}

std::set<int64_t> offsetsOfCallsOnResultOf(const GdtCallInstr* call, const FunctionInstructions& code) {
	const auto* result = code.ResultOfCallAt(call->Start());
	std::set<int64_t> offsets;
	for (const auto& il : code.All()) {
		const auto* load = il->Kind() == ILInstr::GdtCall ? code.ClassIdLoadReadAt(il->Start(), A64::Register::R0) : nullptr;
		if (load != nullptr && code.ValueReadAt(load->Start(), load->objReg) == result)
			offsets.insert(static_cast<const GdtCallInstr*>(il)->Offset());
	}
	return offsets;
}

}  // namespace

std::optional<int> HighestArgumentCount(dart::FunctionPtr methodPtr, const DartApp& app) {
	const auto& method = dart::Function::Handle(methodPtr);
	if (const auto count = argumentCountFromKind(method))
		return count;
	const auto& type = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(method)).signature());
	const int implicitCount = (int)method.NumImplicitParameters();
	if (!type.IsNull())
		return implicitCount + (int)(type.NumParameters() - type.num_implicit_parameters());
	const auto* source = app.GetClass(method.Owner().untag()->id())->SourceMethod(method.UserVisibleNameCString());
	return source != nullptr ? std::optional(implicitCount + (int)source->parameters.size()) : std::nullopt;
}

std::set<DispatchedMember> DispatchedMembers::Of(const GdtCallInstr* call, const FunctionInstructions& code, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsInRegisters) const {
	const auto inRegisters = argumentsInRegisters.find(call->Start());
	const auto passed = inRegisters != argumentsInRegisters.end() ? argumentsPassedBy(call, code, inRegisters->second) : std::nullopt;
	const auto& targets = app.DispatchTable().TargetsAt(call->Offset());
	const bool areMethodsWithDescriptorKnown = passed && passed->haveDescriptor && !targets.hasUnknownMethod;
	std::set<DispatchedMember> members, membersReadingDescriptor;
	const auto& argumentsOfMembers = argumentsOfMembersAt(call->Offset());
	const bool isReachableWithSeveralNames = argumentsOfMembers.size() > 1 && code.IsReachable(call->Start());
	const bool isResultUsed = isReachableWithSeveralNames && usesResult(code, call);
	const bool isResultUsedAsObject = isReachableWithSeveralNames && usesResultAsObject(code, call);
	const auto offsetsCalledOnResult = isReachableWithSeveralNames && !targets.hasUnknownMethod ? offsetsOfCallsOnResultOf(call, code) : std::set<int64_t>{};
	const auto resultMayReceiveItsCalls = [&](const DispatchedMember& member) {
		return std::ranges::all_of(offsetsCalledOnResult, [&](int64_t offset) {
			return std::ranges::any_of(targets.methods.at(member), [&](dart::FunctionPtr method) {
				const auto* returnedClass = app.ClassOfReturnType(dart::Function::Handle(method));
				return returnedClass == nullptr || app.DispatchTable().ObjectsOfTypeMayReceiveCallAt(offset, *returnedClass);
			});
		});
	};
	const auto smiMayHave = [&](const DispatchedMember& member) { return app.DispatchTable().ObjectsOfTypeMayHave(member, *app.GetClass(dart::kSmiCid), call->Offset()); };
	const auto* classIdLoad = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0);
	const bool mayReceiveSmi = classIdLoad != nullptr && classIdLoad->mayBeSmi && std::ranges::any_of(argumentsOfMembers | std::views::keys, smiMayHave);
	for (const auto& [member, methods] : argumentsOfMembers) {
		if (mayReceiveSmi && !smiMayHave(member))
			continue;
		if ((isResultUsed && std::ranges::all_of(methods, &MethodArguments::isSetter)) || (isResultUsedAsObject && std::ranges::all_of(methods, &MethodArguments::isKnownToReturnVoid)))
			continue;
		if (!resultMayReceiveItsCalls(member))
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

MemberArgumentCount DispatchedMembers::ArgumentCountOf(const DispatchedMember& member, int64_t offset) const {
	const auto& argumentsOfMembers = argumentsOfMembersAt(offset);
	const auto methods = argumentsOfMembers.find(member);
	if (methods == argumentsOfMembers.end() || std::ranges::any_of(methods->second, [](const MethodArguments& method) { return method.haveNoOptionalOrTypeParameters == false; }))
		return {};
	const auto sharedCount = [&](std::optional<int> MethodArguments::* count) {
		std::set<int> counts;
		for (const auto& method : methods->second)
			if (method.*count)
				counts.insert(*(method.*count));
		return counts.size() == 1 ? std::optional(*counts.begin()) : std::nullopt;
	};
	return { sharedCount(&MethodArguments::count), sharedCount(&MethodArguments::highestCount) };
}

const std::map<DispatchedMember, std::vector<MethodArguments>>& DispatchedMembers::argumentsOfMembersAt(int64_t offset) const {
	const auto [known, isNew] = argumentsOfMembersAtOffset.try_emplace(offset);
	if (!isNew)
		return known->second;
	CodeAnalyzer analyzer(app);
	for (const auto& [member, methods] : app.DispatchTable().MembersAt(offset))
		for (const auto method : methods)
			known->second[member].push_back(argumentsOf(method, app, analyzer));
	return known->second;
}
