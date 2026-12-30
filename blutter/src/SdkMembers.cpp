#include "pch.h"
#include "SdkMembers.h"
#include "ArgumentNames.h"
#include "AsmWriter.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartExpression.h"
#include "DartSignature.h"
#include "DecompilationContext.h"
#include "EvaluationOrder.h"
#include "FunctionAnalysis.h"
#include "LostTypes.h"
#include "Operation.h"
#include "ValueTypes.h"
#include <algorithm>
#include <ranges>
#include <set>
#include <unordered_map>

namespace {

using InstanceMember = SourceClass::InstanceMember;
using ResultType = InstanceMember::ResultType;

struct Implementation {
	uint32_t classId;
	// The class or superclass that the member comes from.
	const DartClass* declaring;
	const InstanceMember* member;
};

// All members that override each other or implement the same declaration.
struct Selector {
	DispatchedMember member;
	std::vector<const InstanceMember*> members;
	std::vector<const SourceClass::Method*> methods;
	std::vector<Implementation> implementations;
	std::set<const SourceClass*> classesWithMember;
};

struct Call {
	uint64_t addr;
	// The class of the receiver and its supertypes, or nothing when the class is unknown.
	std::vector<const SourceClass*> receiverTypes;
	bool isOnSdkClass;
	std::vector<PassedArgument> arguments;
	std::optional<PassedArgumentCounts> counts;
	// Whether the code reads a field or the class of the result.
	bool isResultNotBool;
};

struct ReturnedByCode {
	bool neverReturns;
	bool isBool;
};

using SourceClassMap = std::map<std::pair<std::string, std::string>, SourceClass>;

std::map<std::string, Selector> selectorsOf(const std::vector<DartClass*>& classes, const SourceClassMap& sourceClasses) {
	std::map<std::string, Selector> selectors;
	for (const auto& cls : std::views::values(sourceClasses)) {
		for (const auto& member : cls.instanceMembers) {
			auto& selector = selectors[member.selector];
			selector.member = { member.name, member.isGetter };
			selector.members.push_back(&member);
			if (const auto method = cls.methods.find(member.name); method != cls.methods.end())
				selector.methods.push_back(&method->second);
		}
		for (const auto& supertype : cls.supertypes)
			for (const auto& member : sourceClasses.at(supertype).instanceMembers)
				selectors[member.selector].classesWithMember.insert(&cls);
	}
	for (const auto* cls : classes) {
		if (cls == nullptr || cls->IsAbstract() || cls->Source() == nullptr)
			continue;
		std::vector<const DartClass*> superclasses;
		for (const auto* declaring = cls; declaring->Parent() != nullptr; declaring = declaring->Parent())
			superclasses.insert(superclasses.begin(), declaring);
		if (superclasses.size() != cls->Source()->layers.size())
			continue;
		std::map<std::string, Implementation> found;
		for (size_t i = 0; i < superclasses.size(); ++i)
			for (const auto& member : sourceClasses.at(cls->Source()->layers[i]).instanceMembers)
				if (!member.isAbstract)
					found.insert_or_assign(member.selector, Implementation{ cls->Id(), superclasses[i], &member });
		for (const auto& [name, implementation] : found)
			selectors[name].implementations.push_back(implementation);
	}
	return selectors;
}

// Leaves out the receiver and the parameters that the compiler may have dropped.
int fewestArguments(const Selector& selector) {
	int fewest = INT_MAX;
	for (const auto* method : selector.methods)
		if (!method->isAbstract)
			fewest = std::min(fewest, method->usedRequiredParameterCount);
	return fewest != INT_MAX ? fewest : 0;
}

MemberArgumentCount argumentCountOf(const Selector& selector) {
	const auto& name = selector.member.name;
	if (const auto known = kOperators.find(name); known != kOperators.end())
		return { 1 + known->second.argumentCount, 1 + known->second.argumentCount };
	if (selector.member.isGetterOrTearOff)
		return { 1, 1 };
	if (name.ends_with('='))
		return { 2, 2 };
	return { std::nullopt, 1 + (int)std::ranges::max(selector.methods | std::views::transform([](const auto* method) { return method->parameters.size(); })) };
}

bool isMemberOfAny(const Selector& selector, const auto& types) {
	return std::ranges::any_of(types, [&](const SourceClass* type) { return selector.classesWithMember.contains(type); });
}

bool fitsCall(const Selector& selector, const Call& call, int countWithoutDescriptor) {
	if (!call.receiverTypes.empty() && !isMemberOfAny(selector, call.receiverTypes))
		return false;
	const auto count = argumentCountOf(selector);
	if (call.isResultNotBool && std::ranges::all_of(selector.members, [](const InstanceMember* member) { return member->resultType == ResultType::Bool; }))
		return false;
	const bool isGeneric = std::ranges::any_of(selector.members, &InstanceMember::isGeneric);
	if (call.counts) {
		const int lowest = call.counts->haveDescriptor ? 1 + fewestArguments(selector) : countWithoutDescriptor;
		const int highest = call.counts->haveDescriptor ? *count.highest : countWithoutDescriptor;
		if (highest < call.counts->minCount || lowest > call.counts->maxCount)
			return false;
		const bool takesDouble = std::ranges::any_of(selector.methods, [](const auto* method) { return std::ranges::any_of(method->parameters, [](const auto& parameter) { return parameter.type.starts_with("double"); }); });
		if (count.exact && !takesDouble && call.counts->maxInCpuRegisters != 0 && call.counts->maxInCpuRegisters < *count.exact)
			return false;
		if ((call.counts->haveTypeArguments && !isGeneric) || (call.counts->haveDescriptor ? std::ranges::all_of(selector.methods, &SourceClass::Method::hasFixedParameters) : isGeneric))
			return false;
	}
	// An overriding method without types has those of the method that it overrides.
	const auto hasTypes = [](const SourceClass::Method* method) { return std::ranges::none_of(method->parameters, [](const auto& parameter) { return parameter.type.empty(); }); };
	auto typedMethods = selector.methods | std::views::filter(hasTypes);
	return selector.member.isGetterOrTearOff || typedMethods.empty() || std::ranges::any_of(typedMethods, [&](const auto* method) { return mayTake(*method, call.arguments); });
}

// Every class that has the member has an entry at its offset, and those that inherit it from one class run the same code.
bool fitsCode(const Selector& selector, const std::map<uint32_t, uint64_t>& codeOfClass, const std::function<std::optional<ReturnedByCode>(uint64_t)>& returnedBy) {
	std::map<const DartClass*, std::pair<uint64_t, const InstanceMember*>> codeOfDeclaringClass;
	for (const auto& [classId, declaring, member] : selector.implementations) {
		const auto code = codeOfClass.find(classId);
		if (code == codeOfClass.end() || codeOfDeclaringClass.try_emplace(declaring, code->second, member).first->second.first != code->second)
			return false;
	}
	return std::ranges::all_of(codeOfDeclaringClass | std::views::values, [&](const auto& codeAndMember) {
		const auto& [code, member] = codeAndMember;
		const auto returned = returnedBy(code);
		return !returned || (returned->neverReturns == member->onlyThrows && !(returned->isBool && member->resultType == ResultType::NotBool));
	});
}

}  // namespace

std::map<int64_t, SdkMember> recoveredSdkMembers(DartApp& app, const std::vector<DartClass*>& classes, const SourceClassMap& sourceClasses,
	const DecompilationContext& context, const std::function<FunctionContexts(const FunctionInstructions&)>& contextsOf) {
	const auto analyze = [&](DartFunction& fn, const std::function<void(const FunctionInstructions&, FunctionContexts&, ValueTypes&)>& use) {
		const FunctionAnalysis analysis(*fn.GetAnalyzedData(), context);
		auto contexts = contextsOf(analysis.code);
		const Operations operations;
		const ShownAssembly noAssembly;
		const EvaluationOrder order(analysis.code, operations, contexts, noAssembly, false);
		ValueTypes types(analysis.code, context, contexts, operations, order);
		use(analysis.code, contexts, types);
	};
	std::map<int64_t, std::vector<Call>> callsWithOffset;
	for (auto* fn : app.AllFunctions()) {
		const auto isUnnamedCall = [&](const auto& il) { return il->Kind() == ILInstr::GdtCall && app.DispatchTable().MembersAt(static_cast<const GdtCallInstr*>(&*il)->Offset()).empty(); };
		if (fn->GetAnalyzedData() == nullptr || std::ranges::none_of(fn->GetAnalyzedData()->il_insns, isUnnamedCall))
			continue;
		analyze(*fn, [&](const FunctionInstructions& code, FunctionContexts&, ValueTypes& types) {
			std::set<const SsaValue*> objects;
			for (const auto& [use, value] : code.Reaching().useOf) {
				const auto* reader = code.InstructionAt(use.first);
				if (reader != nullptr && (reader->Kind() == ILInstr::LoadField || reader->Kind() == ILInstr::LoadClassId || reader->Kind() == ILInstr::LoadTaggedClassIdMayBeSmi))
					objects.insert(value);
			}
			for (const auto* il : code.All() | std::views::filter(isUnnamedCall)) {
				const auto* call = static_cast<const GdtCallInstr*>(il);
				const auto inRegisters = context.argumentsOfDispatchCall.find(call->Start());
				const auto* result = code.ResultOfCallAt(call->Start());
				std::vector<const SourceClass*> receiverTypes;
				const auto* receiverClass = types.ClassOfReceiver(call);
				if (receiverClass != nullptr)
					std::ranges::transform(receiverClass->TypesOfObjects(), std::back_inserter(receiverTypes), &DartClass::Source);
				callsWithOffset[call->Offset()].push_back({ call->Start(), receiverTypes, receiverClass != nullptr && receiverClass->IsInternal(), types.ArgumentsAfterReceiver(call),
					inRegisters != context.argumentsOfDispatchCall.end() ? argumentsPassedBy(call, code, inRegisters->second) : std::nullopt, objects.contains(result) });
			}
		});
	}
	CodeAnalyzer analyzer(app);
	std::unordered_map<uint64_t, std::optional<ReturnedByCode>> returnedByCode;
	const auto returnedBy = [&](uint64_t addr) {
		const auto [known, isNew] = returnedByCode.try_emplace(addr);
		auto* fn = isNew ? app.FunctionStartingAt(addr) : nullptr;
		if (fn != nullptr && !fn->IsStub() && fn->AsFunction()->GetAnalyzedData() != nullptr)
			analyze(*fn->AsFunction(), [&](const FunctionInstructions& code, FunctionContexts& contexts, ValueTypes&) {
				const auto type = inferredReturnType(code, contexts, analyzer.MachineCodeOf(*fn->AsFunction()), context.returnTypesOfCallees, *app.TypeDb());
				known->second = { std::ranges::none_of(code.All(), [](const auto* il) { return il->Kind() == ILInstr::Return; }), type && type->text == "bool" };
			});
		return known->second;
	};
	const auto selectors = selectorsOf(classes, sourceClasses);
	std::map<int64_t, SdkMember> memberAtOffset;
	for (const auto& [offset, calls] : callsWithOffset) {
		std::set<const SourceClass*> typesOfSdkReceivers;
		for (const auto& call : calls)
			if (call.isOnSdkClass)
				typesOfSdkReceivers.insert(call.receiverTypes.begin(), call.receiverTypes.end());
		if (typesOfSdkReceivers.empty())
			continue;
		std::map<uint32_t, uint64_t> codeOfClass;
		for (const auto& [classId, addr] : app.DispatchTable().CodeOfClassesAt(offset))
			codeOfClass.emplace(classId, addr);
		std::vector<SdkMember> fitting;
		for (const auto& selector : std::views::values(selectors)) {
			if (!isMemberOfAny(selector, typesOfSdkReceivers))
				continue;
			const auto count = argumentCountOf(selector);
			std::optional<std::set<uint64_t>> fewestThatDoNotFit;
			for (int countWithoutDescriptor = count.exact.value_or(1 + fewestArguments(selector)); countWithoutDescriptor <= *count.highest; ++countWithoutDescriptor) {
				std::set<uint64_t> callsThatDoNotFit;
				for (const auto& call : calls)
					if (callsThatDoNotFit.size() * 100 <= calls.size() && !fitsCall(selector, call, countWithoutDescriptor))
						callsThatDoNotFit.insert(call.addr);
				// The arguments that are found for a call can be wrong, so up to 1% may not fit.
				if (callsThatDoNotFit.size() * 100 <= calls.size() && (!fewestThatDoNotFit || callsThatDoNotFit.size() < fewestThatDoNotFit->size()))
					fewestThatDoNotFit = std::move(callsThatDoNotFit);
			}
			if (fewestThatDoNotFit && fitsCode(selector, codeOfClass, returnedBy))
				fitting.push_back({ selector.member, selector.members.front()->selector, count, std::move(*fewestThatDoNotFit) });
		}
		if (fitting.size() == 1)
			memberAtOffset.emplace(offset, std::move(fitting.front()));
	}
	return memberAtOffset;
}
