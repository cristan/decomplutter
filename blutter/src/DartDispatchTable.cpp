#include "pch.h"
#include "DartDispatchTable.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartFunction.h"
PRAGMA_WARNING(push, 0)
#include <vm/dispatch_table.h>
PRAGMA_WARNING(pop)
#include <algorithm>
#include <unordered_set>

static DispatchedMember memberOf(const dart::Function& method)
{
	return { method.UserVisibleNameCString(), method.IsGetterFunction() || method.IsImplicitGetterFunction() || method.IsMethodExtractor() };
}

void DartDispatchTable::RegisterMethod(const dart::Function& method)
{
	methodsOfCode[method.entry_point() - app.base()].push_back(method.ptr());
	methodsOfMember[memberOf(method)].push_back(method.ptr());
}

// The dispatch table holds a method at its selector's offset from the id of each class that runs it:
// its own class and the subclasses that don't override it.
// A method's offset is taken when exactly one offset puts every entry holding the method at its class or a subclass.
// Code without a Function object is left out, as the class made up for it would match any entry.
void DartDispatchTable::Load(const dart::DispatchTable& table)
{
	const auto* entries = table.ArrayOrigin() - dart::DispatchTable::kOriginElement;
	dispatchEntries = std::span(entries, table.length());
	for (intptr_t i = 0; i < table.length(); i++)
		dispatchIndexesOfCode[entries[i] - app.base()].push_back(i - dart::DispatchTable::kOriginElement);
	std::unordered_map<const DartFunction*, std::vector<int64_t>> indexesOf;
	for (intptr_t i = 0; i < table.length(); i++)
		if (auto* fn = app.FunctionStartingAt(entries[i] - app.base()); fn != nullptr && !fn->IsStub() && fn->AsFunction()->Ptr() != dart::Function::null())
			indexesOf[fn->AsFunction()].push_back(i - dart::DispatchTable::kOriginElement);

	for (const auto* dartCls : classes)
		if (dartCls != nullptr && dartCls->Parent() != nullptr)
			directSubclassIds[dartCls->Parent()->Id()].push_back(dartCls->Id());
	std::unordered_map<uint32_t, std::unordered_set<int64_t>> classAndSubclassIdsOf;
	const auto classAndSubclassIds = [&](uint32_t cid) -> const std::unordered_set<int64_t>& {
		if (const auto ids = classAndSubclassIdsOf.find(cid); ids != classAndSubclassIdsOf.end())
			return ids->second;
		std::unordered_set<int64_t> ids;
		std::vector<uint32_t> pending{ cid };
		while (!pending.empty()) {
			const auto id = pending.back();
			pending.pop_back();
			ids.insert(id);
			if (const auto subclasses = directSubclassIds.find(id); subclasses != directSubclassIds.end())
				pending.insert(pending.end(), subclasses->second.begin(), subclasses->second.end());
		}
		return classAndSubclassIdsOf.emplace(cid, std::move(ids)).first->second;
	};

	for (const auto& [dartFn, indexes] : indexesOf) {
		const auto& cids = classAndSubclassIds(dartFn->Class().Id());
		const auto first = std::ranges::min(indexes);
		std::vector<int64_t> offsets;
		for (const auto cid : cids) {
			const auto offset = first - cid;
			if (std::ranges::all_of(indexes, [&](int64_t index) { return cids.contains(index - offset); }))
				offsets.push_back(offset);
		}
		if (offsets.size() == 1)
			selectorOffsets.emplace(dartFn, offsets.front());
	}
}

std::optional<int64_t> DartDispatchTable::SelectorOffset(const DartFunction& dartFn) const
{
	if (const auto offset = selectorOffsets.find(&dartFn); offset != selectorOffsets.end())
		return offset->second;
	return std::nullopt;
}

const DispatchTargets& DartDispatchTable::DispatchTargetsAt(int64_t offset) const
{
	const auto [known, isNew] = dispatchTargetsAtOffset.try_emplace(offset);
	auto& targets = known->second;
	if (!isNew)
		return targets;
	std::unordered_set<const dart::UntaggedFunction*> checked;
	for (const auto* receiverClass : classes) {
		const auto addr = receiverClass != nullptr ? dispatchEntryAddress(offset, receiverClass->Id()) : std::nullopt;
		if (!addr || receiverClass->IsAbstract())
			continue;
		const auto methods = methodsOfCode.find(*addr);
		if (methods == methodsOfCode.end()) {
			auto* registered = app.FunctionStartingAt(*addr);
			const bool hasFunction = registered != nullptr && !registered->IsStub() && registered->AsFunction()->Ptr() != dart::Function::null();
			targets.hasUnknownMethod |= !hasFunction && !isDispatchTableNullError(*addr);
			continue;
		}
		for (const auto methodPtr : methods->second) {
			const auto& method = dart::Function::Handle(methodPtr);
			const auto* declaring = classes[method.Owner().untag()->id()];
			if ((receiverClass != declaring && !receiverClass->IsSubclassOf(*declaring)) || !checked.insert(methodPtr.untag()).second || !selectorFitsOffset(method, offset))
				continue;
			targets.methods[memberOf(method)].push_back(methodPtr);
		}
	}
	return targets;
}

std::set<DartFnBase*> DartDispatchTable::DispatchEntriesAt(int64_t offset) const
{
	std::unordered_set<uint64_t> addrs;
	for (const auto* receiverClass : classes) {
		const auto addr = receiverClass != nullptr ? dispatchEntryAddress(offset, receiverClass->Id()) : std::nullopt;
		if (addr && !receiverClass->IsAbstract())
			addrs.insert(*addr);
	}
	std::set<DartFnBase*> entries;
	for (const auto addr : addrs)
		if (!isDispatchTableNullError(addr))
			entries.insert(app.FunctionStartingAt(addr));
	return entries;
}

// The selector at offset 0 is `==`, which every class has.
bool DartDispatchTable::UnrelatedMethodsOftenShare(int64_t dispatchOffset)
{
	return dispatchOffset != 0 && dispatchOffset <= dart::DispatchTable::kLargestSmallOffset - dart::DispatchTable::kOriginElement;
}

const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& DartDispatchTable::DispatchedMembersAt(int64_t offset) const
{
	const auto [known, isNew] = dispatchedMembersAtOffset.try_emplace(offset);
	const auto& targets = DispatchTargetsAt(offset);
	// A call at an offset that unrelated methods share can reach one without a name.
	if (!isNew || (UnrelatedMethodsOftenShare(offset) && targets.hasUnknownMethod))
		return known->second;
	for (const auto& [member, methods] : targets.methods)
		for (const auto method : methods)
			if (isLikeliestOffset(member, method, offset))
				known->second[member].push_back(method);
	return known->second;
}

// Methods can share code and so fit offsets of other selectors.
// The offset of their own selector is most likely the one that fits most methods with their name.
bool DartDispatchTable::isLikeliestOffset(const DispatchedMember& member, dart::FunctionPtr method, int64_t offset) const
{
	const auto [known, isNew] = fittingOffsetsOfMember.try_emplace(member);
	auto& [offsetsOfMethod, methodCountAtOffset] = known->second;
	if (isNew)
		for (const auto methodPtr : methodsOfMember.at(member)) {
			auto offsets = offsetsThatFit(dart::Function::Handle(methodPtr));
			for (const int64_t fitting : offsets)
				++methodCountAtOffset[fitting];
			offsetsOfMethod.emplace(methodPtr.untag(), std::move(offsets));
		}
	return std::ranges::all_of(offsetsOfMethod.at(method.untag()), [&](int64_t other) { return other == offset || methodCountAtOffset.at(other) < methodCountAtOffset.at(offset); });
}

std::vector<int64_t> DartDispatchTable::offsetsThatFit(const dart::Function& method) const
{
	std::vector<int64_t> offsets;
	const auto indexes = dispatchIndexesOfCode.find(method.entry_point() - app.base());
	if (indexes == dispatchIndexesOfCode.end())
		return offsets;
	const int64_t lowestOffset = -dart::DispatchTable::kOriginElement - (int64_t)classes.size();
	std::vector<bool> isChecked(dispatchEntries.size() + classes.size());
	std::vector<uint32_t> pending{ (uint32_t)method.Owner().untag()->id() };
	while (!pending.empty()) {
		const auto cid = pending.back();
		pending.pop_back();
		if (!classes[cid]->IsAbstract())
			for (const int64_t index : indexes->second) {
				const int64_t offset = index - cid;
				if (isChecked[offset - lowestOffset])
					continue;
				isChecked[offset - lowestOffset] = true;
				if (selectorFitsOffset(method, offset))
					offsets.push_back(offset);
			}
		if (const auto subclasses = directSubclassIds.find(cid); subclasses != directSubclassIds.end())
			pending.insert(pending.end(), subclasses->second.begin(), subclasses->second.end());
	}
	return offsets;
}

// A selector's offset puts a method of its name at the entry of each concrete class that inherits the method:
// the method itself, or one that overrides it, which can be a method that blutter has no Function object of.
bool DartDispatchTable::selectorFitsOffset(const dart::Function& method, int64_t offset) const
{
	const std::string name = method.UserVisibleNameCString();
	std::vector<uint32_t> pending{ (uint32_t)method.Owner().untag()->id() };
	while (!pending.empty()) {
		const auto cid = pending.back();
		pending.pop_back();
		if (const auto subclasses = directSubclassIds.find(cid); subclasses != directSubclassIds.end())
			pending.insert(pending.end(), subclasses->second.begin(), subclasses->second.end());
		if (classes[cid]->IsAbstract())
			continue;
		const auto addr = dispatchEntryAddress(offset, cid);
		if (!addr)
			return false;
		const auto methods = methodsOfCode.find(*addr);
		if (methods == methodsOfCode.end()) {
			if (isDispatchTableNullError(*addr))
				return false;
			continue;
		}
		if (std::ranges::none_of(methods->second, [&](dart::FunctionPtr atEntry) { return dart::Function::Handle(atEntry).UserVisibleNameCString() == name; }))
			return false;
	}
	return true;
}

std::optional<uint64_t> DartDispatchTable::dispatchEntryAddress(int64_t offset, int64_t cid) const
{
	const int64_t index = offset + cid + dart::DispatchTable::kOriginElement;
	if (index < 0 || index >= (int64_t)dispatchEntries.size())
		return std::nullopt;
	return dispatchEntries[index] - app.base();
}

bool DartDispatchTable::isDispatchTableNullError(uint64_t addr) const
{
	const auto* stub = app.FunctionStartingAt(addr);
	return stub != nullptr && stub->IsStub() && stub->Name() == "DispatchTableNullError";
}
