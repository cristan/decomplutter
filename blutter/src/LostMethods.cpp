#include "pch.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartDispatchTable.h"
#include "DartFunction.h"
#include "DartStub.h"
PRAGMA_WARNING(push, 0)
#include <vm/stub_code.h>
PRAGMA_WARNING(pop)
#include <algorithm>
#include <array>
#include <map>
#include <ranges>
#include <set>
#include <span>

std::set<int64_t> DartDispatchTable::offsetsWithEntriesFor(const LostMethodOfClass& method) const
{
	const auto indexes = dispatchIndexesOfCode.find(method.addr);
	if (indexes == dispatchIndexesOfCode.end())
		return {};
	std::vector<int64_t> cids;
	std::ranges::copy_if(classAndSubclassIds.at(method.cls->Id()), std::back_inserter(cids), [&](int64_t cid) { return !classes[cid]->IsAbstract(); });
	const auto hasEntriesAt = [&](int64_t offset) {
		return std::ranges::all_of(cids, [&](int64_t cid) {
			const auto addr = dispatchEntryAddress(offset, cid);
			return addr && !isDispatchTableNullError(*addr);
		});
	};
	std::set<int64_t> offsets;
	for (const auto index : indexes->second)
		for (const auto cid : cids)
			if (hasEntriesAt(index - cid))
				offsets.insert(index - cid);
	return offsets;
}

std::vector<LostMethodOfClass> DartDispatchTable::LostMethodsWithOffset(const std::vector<LostMethodOfClass>& methods) const
{
	struct MethodsWithName {
		std::set<const DartClass*> classes;
		std::set<uint64_t> implementationAddrs;
	};
	std::map<int64_t, std::map<intptr_t, MethodsWithName>> methodsAtOffset;
	for (const auto& method : methods)
		for (const auto offset : offsetsWithEntriesFor(method)) {
			auto& withName = methodsAtOffset[offset][(intptr_t)method.name];
			withName.classes.insert(method.cls);
			if (!method.mayBeInlined)
				withName.implementationAddrs.insert(method.addr);
		}
	std::vector<LostMethodOfClass> withOffsets;
	for (const auto& method : methods) {
		const auto methodCount = [&](int64_t offset) { return methodsAtOffset.at(offset).at((intptr_t)method.name).implementationAddrs.size(); };
		const auto offsets = offsetsWithEntriesFor(method);
		const auto likeliest = std::ranges::max_element(offsets, {}, methodCount);
		if (likeliest == offsets.end() || methodCount(*likeliest) < 3 || std::ranges::count(offsets, methodCount(*likeliest), methodCount) != 1)
			continue;
		// A class has one member at an offset, but two of its members can share code. The one with more implementations there fits best.
		const bool isOffsetOfOtherName = std::ranges::any_of(methodsAtOffset.at(*likeliest), [&](const auto& nameAndMethods) {
			return nameAndMethods.first != (intptr_t)method.name && nameAndMethods.second.classes.contains(method.cls) && nameAndMethods.second.implementationAddrs.size() >= methodCount(*likeliest);
		});
		if (!isOffsetOfOtherName)
			withOffsets.push_back({ method.cls, method.name, method.addr, method.wrapper, method.mayBeInlined, *likeliest });
	}
	return withOffsets;
}

// These setters are private, but an explicit instantiation may name a private member as a template argument.
using FunctionSetter = void (dart::Function::*)(const dart::Function&) const;
template <FunctionSetter setParentFunctionOf, FunctionSetter setTearOffOf>
struct PrivateSetters {
	friend void setParentFunction(const dart::Function& tearOff, const dart::Function& method) { (tearOff.*setParentFunctionOf)(method); }
	friend void setTearOff(const dart::Function& method, const dart::Function& tearOff) { (method.*setTearOffOf)(tearOff); }
};
template struct PrivateSetters<&dart::Function::set_parent_function, &dart::Function::set_implicit_closure_function>;
void setParentFunction(const dart::Function& tearOff, const dart::Function& method);
void setTearOff(const dart::Function& method, const dart::Function& tearOff);

static dart::FunctionPtr wrappedMethod(const dart::Function& wrapper)
{
	return wrapper.IsDynamicInvocationForwarder() ? wrapper.ForwardingTarget() : wrapper.parent_function();
}

static dart::StringPtr nameOfWrappedMethod(const dart::Function& wrapper)
{
	const auto& name = dart::String::Handle(wrapper.name());
	return wrapper.IsDynamicInvocationForwarder() ? dart::Function::DemangleDynamicInvocationForwarderName(name) : name.ptr();
}

static dart::FunctionPtr newMethod(const LostMethodOfClass& lost, uint64_t entryPoint, const dart::Code& code)
{
	const auto& wrapper = dart::Function::Handle(lost.wrapper);
	const auto& name = dart::String::Handle(lost.name);
	const auto kind = dart::Field::IsGetterName(name) ? dart::UntaggedFunction::kGetterFunction
		: dart::Field::IsSetterName(name) ? dart::UntaggedFunction::kSetterFunction
		: dart::UntaggedFunction::kRegularFunction;
	const auto& method = dart::Function::Handle(dart::Function::New(dart::FunctionType::Handle(wrapper.signature()), name, kind,
		false, false, false, false, false, dart::Class::Handle(wrapper.Owner()), dart::TokenPosition::kNoSource));
	method.SetInstructionsSafe(code);
	*reinterpret_cast<dart::uword*>(dart::UntaggedObject::ToAddr(method.ptr()) + dart::Function::entry_point_offset()) = entryPoint;
	if (wrapper.IsImplicitInstanceClosureFunction()) {
		// A tear-off has `Object?` for each covariant parameter, so its signature isn't the method's.
		method.set_signature(dart::FunctionType::Handle());
		setTearOff(method, wrapper);
	}
	return method.ptr();
}

std::vector<dart::FunctionPtr> DartApp::restoreLostMethods(const std::vector<dart::FunctionPtr>& funcPtrs)
{
	const auto onlyFunctionCalledBy = [&](uint64_t addr, int64_t size) {
		auto calledAddrs = directlyCalledAddrs(addr, size);
		std::erase_if(calledAddrs, [&](uint64_t calledAddr) { return stubs.contains(calledAddr); });
		return calledAddrs.size() == 1 ? std::optional(calledAddrs.front()) : std::nullopt;
	};
	const auto returnsNull = [&](uint64_t addr, int64_t size) {
		constexpr uint32_t moveNullToResult = 0xaa1603e0, leaveFrame = 0xaa1d03ef;
		const std::span instructions(reinterpret_cast<const uint32_t*>(base() + addr), size / 4);
		return !std::ranges::search(instructions, std::array{ moveNullToResult, leaveFrame }).empty();
	};
	const auto sizeByEntryPoint = instructionsTableEntries().sizeByEntryPoint;
	std::unordered_map<uint64_t, size_t> onlyCallersOf, wrappersOf;
	for (const auto& [addr, size] : sizeByEntryPoint)
		if (const auto called = onlyFunctionCalledBy(addr, size))
			++onlyCallersOf[*called];

	std::vector<LostMethodOfClass> candidates;
	std::set<uint64_t> wrapperAddrs;
	auto& func = dart::Function::Handle();
	for (const auto funcPtr : funcPtrs) {
		func = funcPtr;
		if (!(func.IsImplicitInstanceClosureFunction() || func.IsDynamicInvocationForwarder()) || !func.HasCode() || wrappedMethod(func) != dart::Function::null())
			continue;
		const auto addr = func.entry_point() - base();
		const auto entry = sizeByEntryPoint.find(addr);
		const auto size = entry != sizeByEntryPoint.end() ? entry->second : functions.at(addr)->Size();
		const auto called = onlyFunctionCalledBy(addr, size);
		if (!called)
			continue;
		if (wrapperAddrs.insert(addr).second)
			++wrappersOf[*called];
		const auto& name = dart::String::Handle(nameOfWrappedMethod(func));
		// A wrapper that returns null itself has an inlined method, so it calls another one. Only the forwarder of `[]=` also does that otherwise.
		const bool hasInlinedMethod = !name.Equals("[]=") && returnsNull(addr, size);
		// Inlining a method that returns the result of another one leaves no trace.
		// It happens to methods without other callers, which are mostly private, so those are skipped.
		if (!hasInlinedMethod && !dart::Library::IsPrivate(name))
			candidates.push_back({ classes.at(func.Owner().untag()->id()), name.ptr(), *called, funcPtr });
	}
	// A function that isn't a wrapper and only calls addr may be the method itself.
	for (auto& candidate : candidates)
		candidate.mayBeInlined = onlyCallersOf[candidate.addr] > wrappersOf[candidate.addr];
	auto lostMethods = dispatchTable.LostMethodsWithOffset(candidates);

	// Only forwarders have the signature of their method, so they come first.
	std::ranges::stable_partition(lostMethods, [&](const LostMethodOfClass& lost) { func = lost.wrapper; return func.IsDynamicInvocationForwarder(); });
	std::vector<dart::FunctionPtr> restoredMethods;
	std::map<std::tuple<const DartClass*, uint64_t, intptr_t>, dart::FunctionPtr> restoredMethodOf;
	for (const auto& lost : lostMethods) {
		const auto [restored, isNew] = restoredMethodOf.try_emplace({ lost.cls, lost.addr, (intptr_t)lost.name });
		if (isNew) {
			const auto nameless = functions.find(lost.addr);
			restored->second = newMethod(lost, base() + lost.addr, nameless != functions.end() ? dart::Code::Handle(nameless->second->Code()) : dart::StubCode::UnknownDartCode());
			dispatchTable.RegisterRestoredMethod(dart::Function::Handle(restored->second), lost.offset);
			restoredMethods.push_back(restored->second);
		}
		func = lost.wrapper;
		const auto& method = dart::Function::Handle(restored->second);
		if (func.IsDynamicInvocationForwarder())
			func.SetForwardingTarget(method);
		else
			setParentFunction(func, method);
	}
	for (const auto& lost : lostMethods)
		if (const auto nameless = functions.find(lost.addr); nameless != functions.end() && !nameless->second->HasFunctionObject()) {
			std::erase(recoveredLibrary().topClass->functions, nameless->second);
			functions.erase(nameless);
		}
	return restoredMethods;
}
