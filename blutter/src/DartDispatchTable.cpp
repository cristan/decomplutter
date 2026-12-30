#include "pch.h"
#include "DartDispatchTable.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "DartLibrary.h"
PRAGMA_WARNING(push, 0)
#include <vm/dispatch_table.h>
PRAGMA_WARNING(pop)
#include <algorithm>
#include <ranges>
#include <unordered_set>

void DartDispatchTable::RegisterMethod(const dart::Function& method)
{
	methodsOfCode[method.entry_point() - app.base()].push_back(method.ptr());
	DispatchedMember member{ method.UserVisibleNameCString(), method.IsGetterFunction() || method.IsImplicitGetterFunction() || method.IsMethodExtractor() };
	methodsOfMember[member].push_back(method.ptr());
	memberOfMethod.emplace(method.ptr().untag(), std::move(member));
}

const DispatchedMember& DartDispatchTable::memberOf(dart::FunctionPtr method) const
{
	return memberOfMethod.at(method.untag());
}

void DartDispatchTable::Load(const dart::DispatchTable& table)
{
	const auto* entries = table.ArrayOrigin() - dart::DispatchTable::kOriginElement;
	dispatchEntries = std::span(entries, table.length());
	isObfuscated = app.IsObfuscated();
	for (intptr_t i = 0; i < table.length(); i++)
		dispatchIndexesOfCode[entries[i] - app.base()].push_back(i - dart::DispatchTable::kOriginElement);
	for (const auto* dartCls : classes)
		for (const auto* ancestor = dartCls; ancestor != nullptr; ancestor = ancestor->Parent())
			classAndSubclassIds[ancestor->Id()].insert(dartCls->Id());
}

// The dispatch table holds a method at its selector's offset from the id of each class that runs it:
// its own class and the subclasses that don't override it.
// A method's offset is taken when exactly one offset puts every entry holding the method at its class or a subclass.
void DartDispatchTable::FindSelectorOffsets()
{
	std::unordered_map<const DartFunction*, std::vector<int64_t>> indexesOf;
	for (const auto& [addr, indexes] : dispatchIndexesOfCode)
		if (auto* fn = app.FunctionStartingAt(addr); fn != nullptr && !fn->IsStub())
			indexesOf.emplace(fn->AsFunction(), indexes);
	for (const auto& [dartFn, indexes] : indexesOf) {
		if (const auto restored = offsetOfRestoredMethod.find(dartFn->Ptr().untag()); restored != offsetOfRestoredMethod.end()) {
			selectorOffsets.emplace(dartFn, restored->second);
			continue;
		}
		const auto& cids = classAndSubclassIds[dartFn->Class().Id()];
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

bool DartDispatchTable::Contains(const DartFunction& dartFn) const
{
	return dispatchIndexesOfCode.contains(dartFn.Address());
}

const DispatchTargets& DartDispatchTable::TargetsAt(int64_t offset) const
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
			const bool hasFunction = registered != nullptr && !registered->IsStub() && registered->AsFunction()->HasFunctionObject();
			targets.hasUnknownMethod |= !hasFunction && !isDispatchTableNullError(*addr);
			continue;
		}
		for (const auto methodPtr : methods->second) {
			const auto& method = dart::Function::Handle(methodPtr);
			const auto* declaring = classes[method.Owner().untag()->id()];
			if ((receiverClass != declaring && !receiverClass->IsSubclassOf(*declaring)) || !checked.insert(methodPtr.untag()).second)
				continue;
			const auto& fittingOffsets = fittingOffsetsOf(memberOf(methodPtr)).offsetsOfMethod.at(methodPtr.untag());
			if (std::ranges::find(fittingOffsets, offset) == fittingOffsets.end())
				continue;
			targets.methods[memberOf(methodPtr)].push_back(methodPtr);
		}
	}
	return targets;
}

std::vector<std::pair<uint32_t, uint64_t>> DartDispatchTable::CodeOfClassesAt(int64_t offset) const
{
	std::vector<std::pair<uint32_t, uint64_t>> addrOfClass;
	for (const auto* receiverClass : classes) {
		const auto addr = receiverClass != nullptr ? dispatchEntryAddress(offset, receiverClass->Id()) : std::nullopt;
		if (addr && !receiverClass->IsAbstract() && !isDispatchTableNullError(*addr))
			addrOfClass.emplace_back(receiverClass->Id(), *addr);
	}
	return addrOfClass;
}

std::set<DartFnBase*> DartDispatchTable::EntriesAt(int64_t offset) const
{
	std::set<DartFnBase*> entries;
	for (const auto addr : std::views::values(CodeOfClassesAt(offset)))
		entries.insert(app.FunctionStartingAt(addr));
	return entries;
}

std::string DartDispatchTable::NamesOfCodeAt(uint64_t addr) const
{
	const auto methods = methodsOfCode.find(addr);
	if (methods == methodsOfCode.end())
		return "a function without a known name";
	std::set<std::string> names;
	for (const auto methodPtr : methods->second) {
		const auto& method = dart::Function::Handle(methodPtr);
		const auto& declaring = classes[method.Owner().untag()->id()]->DeclaringClass();
		const auto& member = memberOf(methodPtr);
		names.insert(std::format("{}{}.{} of {}", member.isGetterOrTearOff ? "get " : "", declaring.Name(), member.name, declaring.Library().url));
	}
	std::string text;
	for (const auto& name : names)
		text += (text.empty() ? "" : " or ") + name;
	return text;
}

// Every class has `==`, so no unrelated method shares its offset.
// Methods that share the code of a `==` make it seem to be at their offsets too.
bool DartDispatchTable::UnrelatedMethodsOftenShare(int64_t offset) const
{
	const auto& methods = TargetsAt(offset).methods;
	const auto equals = methods.find({ "==" });
	const bool isOffsetOfEquals = equals != methods.end() && std::ranges::any_of(equals->second, [&](dart::FunctionPtr method) { return likeliestOffset(dart::Function::Handle(method)) == offset; });
	return !isOffsetOfEquals && offset <= dart::DispatchTable::kLargestSmallOffset - dart::DispatchTable::kOriginElement;
}

const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& DartDispatchTable::MembersAt(int64_t offset) const
{
	const auto [known, isNew] = dispatchedMembersAtOffset.try_emplace(offset);
	const auto& targets = TargetsAt(offset);
	// A call at an offset that unrelated methods share can reach one without a name.
	if (!isNew || (UnrelatedMethodsOftenShare(offset) && targets.hasUnknownMethod))
		return known->second;
	const auto hasOwnEntry = [&](dart::FunctionPtr method) {
		return std::ranges::any_of(classAndSubclassIds.at(dart::Function::Handle(method).Owner().untag()->id()), [&](uint32_t cid) {
			return !classes[cid]->IsAbstract() && !entryBelongsToOtherClass(offset, *classes[cid], [&](const auto& other, const auto& otherClass, int64_t) { return isSubtypeOfOwner(otherClass, other.ptr()); });
		});
	};
	std::map<DispatchedMember, std::vector<dart::FunctionPtr>> membersWithSeveralLikelyOffsets;
	for (const auto& [member, methods] : targets.methods)
		for (const auto method : methods) {
			const auto likeliest = likeliestOffset(dart::Function::Handle(method));
			if (likeliest == offset)
				known->second[member].push_back(method);
			else if (!likeliest && hasOwnEntry(method))
				membersWithSeveralLikelyOffsets[member].push_back(method);
		}
	if (known->second.size() > 1)
		for (const auto& [member, methods] : membersWithSeveralLikelyOffsets)
			std::ranges::copy(methods, std::back_inserter(known->second[member]));
	return known->second;
}

const std::map<DispatchedMember, std::vector<dart::FunctionPtr>>& DartDispatchTable::membersOnType(const DartClass& type, int64_t offset) const
{
	const auto [known, isNew] = membersOnTypeAtOffset.try_emplace({ &type, offset });
	auto& methodsOfMembers = known->second;
	if (!isNew)
		return methodsOfMembers;
	std::vector<const DartClass*> receiverClasses;
	for (const auto* receiverClass : type.ConcreteSubtypes()) {
		const auto addr = dispatchEntryAddress(offset, receiverClass->Id());
		if (!addr || isDispatchTableNullError(*addr))
			continue;
		bool hasKnownMethod = false;
		if (const auto methods = methodsOfCode.find(*addr); methods != methodsOfCode.end())
			for (const auto method : methods->second)
				if (isSubtypeOfOwner(*receiverClass, method) && likeliestOffset(dart::Function::Handle(method)) == offset) {
					methodsOfMembers[memberOf(method)].push_back(method);
					hasKnownMethod = true;
				}
		if (hasKnownMethod || !entryBelongsToOtherClass(offset, *receiverClass, [&](const auto& method, const auto& other, int64_t) { return isSubtypeOfOwner(other, method.ptr()); }))
			receiverClasses.push_back(receiverClass);
	}
	std::erase_if(methodsOfMembers, [&](const auto& memberAndMethods) {
		return !std::ranges::all_of(receiverClasses, [&](const DartClass* receiverClass) {
			return std::ranges::any_of(memberAndMethods.second, [&](dart::FunctionPtr method) { return isSubtypeOfOwner(*receiverClass, method); });
		});
	});
	return methodsOfMembers;
}

std::vector<dart::FunctionPtr> DartDispatchTable::MethodsOnType(const DispatchedMember& member, const DartClass& type, int64_t offset) const
{
	const auto& methods = membersOnType(type, offset);
	const auto found = methods.find(member);
	return found != methods.end() ? found->second : std::vector<dart::FunctionPtr>();
}

std::vector<dart::FunctionPtr> DartDispatchTable::MethodsOnUnknownType(const DispatchedMember& member, int64_t offset) const
{
	const auto& targets = TargetsAt(offset);
	const auto methods = targets.methods.find(member);
	if (targets.hasUnknownMethod || methods == targets.methods.end())
		return {};
	const bool haveAllMethods = std::ranges::all_of(typesThatMayDeclare(member.name, methods->second), [&](const DartClass* type) { return type->ConcreteSubtypes().empty() || membersOnType(*type, offset).contains(member); });
	return haveAllMethods ? methods->second : std::vector<dart::FunctionPtr>();
}

bool DartDispatchTable::ObjectsOfTypeMayHave(const DispatchedMember& member, const DartClass& type, int64_t offset) const
{
	const auto [known, isNew] = typeMayHaveMemberAtOffset.try_emplace({ member, &type, offset }, true);
	if (!isNew || type.ConcreteSubtypes().empty())
		return known->second;
	const auto& methods = methodsOfMember.at(member);
	const auto typesWithMember = typesThatMayDeclare(member.name, methods);
	const auto hasMemberAtOtherOffset = [&](const DartClass& cls) {
		return std::ranges::any_of(methods, [&](dart::FunctionPtr method) {
			return isSubtypeOfOwner(cls, method) && likeliestOffset(dart::Function::Handle(method)).value_or(offset) != offset;
		});
	};
	return known->second = std::ranges::any_of(type.ConcreteSubtypes(), [&](const DartClass* cls) {
		const bool mayInherit = !hasMemberAtOtherOffset(*cls) && std::ranges::any_of(cls->TypesOfObjects(), [&](const DartClass* typeOfObject) {
			return typeOfObject->Source() != nullptr ? mayDeclare(*typeOfObject, member.name) : typesWithMember.contains(typeOfObject);
		});
		return mayInherit || membersOnType(*cls, offset).contains(member);
	});
}

bool DartDispatchTable::ObjectsOfTypeMayReceiveCallAt(int64_t offset, const DartClass& type) const
{
	return type.ConcreteSubtypes().empty() || std::ranges::any_of(type.ConcreteSubtypes(), [&](const DartClass* cls) {
		const auto addr = dispatchEntryAddress(offset, cls->Id());
		if (!addr || isDispatchTableNullError(*addr))
			return false;
		const auto mayBeCalled = [&](const DispatchedMember& member) { return ObjectsOfTypeMayHave(member, *cls, offset); };
		const auto mayRun = [&](const auto& method, const auto& other, int64_t ownOffset) { return !other.IsAbstract() && ObjectsOfTypeMayHave(memberOf(method.ptr()), other, ownOffset); };
		return !entryBelongsToOtherClass(offset, *cls, mayRun) || std::ranges::any_of(TargetsAt(offset).methods | std::views::keys, mayBeCalled);
	});
}

bool DartDispatchTable::mayDeclare(const DartClass& type, const std::string& memberName) const
{
	return !hasSourceNames(type) || hasMemberInSource(type, memberName);
}

// In an obfuscated app, only the members of Object still have the names that the source has.
bool DartDispatchTable::hasSourceNames(const DartClass& type) const
{
	const bool isObject = type.Parent() == nullptr;
	return type.Source() != nullptr && (!isObfuscated || isObject);
}

bool DartDispatchTable::hasMemberInSource(const DartClass& type, const std::string& memberName) const
{
	if (!hasSourceNames(type))
		return false;
	const auto* method = type.SourceMethod(memberName);
	return (method != nullptr && !method->isStatic) || std::ranges::find(type.Source()->fields, memberName, &SourceClass::Variable::name) != type.Source()->fields.end();
}

std::set<const DartClass*> DartDispatchTable::typesThatMayDeclare(const std::string& memberName, const std::vector<dart::FunctionPtr>& methods) const
{
	std::set<const DartClass*> types;
	for (const auto method : methods)
		for (const auto* type : classes[dart::Function::Handle(method).Owner().untag()->id()]->TypesOfObjects())
			if (mayDeclare(*type, memberName))
				types.insert(type);
	return types;
}

bool DartDispatchTable::entryBelongsToOtherClass(int64_t offset, const DartClass& cls, const std::function<bool(const dart::Function& method, const DartClass& other, int64_t ownOffset)>& mayRun) const
{
	const auto methods = methodsOfCode.find(*dispatchEntryAddress(offset, cls.Id()));
	return methods != methodsOfCode.end() && std::ranges::any_of(methods->second, [&](dart::FunctionPtr methodPtr) {
		const auto& method = dart::Function::Handle(methodPtr);
		const auto ownOffset = likeliestOffset(method);
		if (!ownOffset || *ownOffset == offset)
			return false;
		const size_t otherId = offset + cls.Id() - *ownOffset;
		return otherId < classes.size() && classes[otherId] != nullptr && mayRun(method, *classes[otherId], *ownOffset);
	});
}

bool DartDispatchTable::isSubtypeOfOwner(const DartClass& cls, dart::FunctionPtr method) const
{
	const auto* declaring = classes[dart::Function::Handle(method).Owner().untag()->id()];
	return &cls == declaring || cls.IsSubclassOf(*declaring);
}

// Methods can share code and so fit offsets of other selectors.
// The offset of their own selector is most likely the one that fits most methods with their name.
std::optional<int64_t> DartDispatchTable::likeliestOffset(const dart::Function& method) const
{
	const auto& [offsetsOfMethod, methodCountAtOffset] = fittingOffsetsOf(memberOf(method.ptr()));
	const auto& offsets = offsetsOfMethod.at(method.ptr().untag());
	const auto methodCount = [&](int64_t offset) { return methodCountAtOffset.at(offset); };
	const auto likeliest = std::ranges::max_element(offsets, {}, methodCount);
	return likeliest != offsets.end() && std::ranges::count(offsets, methodCount(*likeliest), methodCount) == 1 ? std::optional(*likeliest) : std::nullopt;
}

const DartDispatchTable::FittingOffsets& DartDispatchTable::fittingOffsetsOf(const DispatchedMember& member) const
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
	return known->second;
}

std::vector<int64_t> DartDispatchTable::offsetsThatFit(const dart::Function& method) const
{
	if (const auto restored = offsetOfRestoredMethod.find(method.ptr().untag()); restored != offsetOfRestoredMethod.end())
		return { restored->second };
	std::vector<int64_t> offsets, offsetsWithUnnamedOverrides;
	const auto indexes = dispatchIndexesOfCode.find(method.entry_point() - app.base());
	if (indexes == dispatchIndexesOfCode.end())
		return offsets;
	const int64_t lowestOffset = -dart::DispatchTable::kOriginElement - (int64_t)classes.size();
	std::vector<bool> isChecked(dispatchEntries.size() + classes.size());
	for (const int64_t cid : classAndSubclassIds.at(method.Owner().untag()->id()))
		if (!classes[cid]->IsAbstract())
			for (const int64_t index : indexes->second) {
				const int64_t offset = index - cid;
				if (isChecked[offset - lowestOffset])
					continue;
				isChecked[offset - lowestOffset] = true;
				const auto overrides = overridesAt(method, offset);
				if (overrides == Overrides::HaveItsName)
					offsets.push_back(offset);
				else if (overrides == Overrides::MayHaveLostItsName)
					offsetsWithUnnamedOverrides.push_back(offset);
			}
	return !offsets.empty() ? offsets : offsetsWithUnnamedOverrides;
}

// A selector's offset puts a method of its name at the entry of each concrete class that inherits the method:
// the method itself, or one that overrides it, which can have lost its name.
DartDispatchTable::Overrides DartDispatchTable::overridesAt(const dart::Function& method, int64_t offset) const
{
	auto overrides = Overrides::HaveItsName;
	const std::string& name = memberOf(method.ptr()).name;
	const int64_t declaringId = method.Owner().untag()->id();
	for (const int64_t cid : classAndSubclassIds.at(declaringId)) {
		if (classes[cid]->IsAbstract())
			continue;
		const auto addr = dispatchEntryAddress(offset, cid);
		if (!addr)
			return Overrides::AreOtherMembers;
		const auto methods = methodsOfCode.find(*addr);
		if (methods == methodsOfCode.end()) {
			if (isDispatchTableNullError(*addr))
				return Overrides::AreOtherMembers;
			continue;
		}
		const auto hasName = [&](dart::FunctionPtr atEntry) { return memberOf(atEntry).name == name; };
		const auto isInherited = [&](dart::FunctionPtr atEntry) { return isSubtypeOfOwner(*classes[cid], atEntry); };
		if (std::ranges::any_of(methods->second, hasName))
			continue;
		if (cid == declaringId || std::ranges::any_of(methods->second, isInherited))
			return Overrides::AreOtherMembers;
		overrides = Overrides::MayHaveLostItsName;
	}
	return overrides;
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
