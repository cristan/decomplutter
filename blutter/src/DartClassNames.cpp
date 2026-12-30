#include "pch.h"
#include "DartClassNames.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "DartSignature.h"
#include "Util.h"
#include <algorithm>
#include <map>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

// Obfuscated classes can share a name or be called `is`.
// In other apps, classes made for a `with` have a `&` in their name.
static void renameClassesWithUnusableNames(const std::vector<DartClass*>& classes, const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	for (auto* dartCls : classes)
		if (dartCls != nullptr && !dartCls->IsInternal() && dartCls->Name().find('&') != std::string::npos) {
			auto newName = dartCls->Name();
			std::ranges::replace(newName, '&', '_');
			dartCls->Rename(newName);
		}
	if (!isObfuscated)
		return;
	std::vector<DartClass*> publicClasses;
	std::unordered_set<std::string> takenNames;
	for (const auto* dartLib : libs)
		for (auto* dartCls : dartLib->classes) {
			takenNames.insert(dartCls->Name());
			if (!dartCls->Name().starts_with('_') && !dartCls->IsTopClass())
				publicClasses.push_back(dartCls);
		}
	std::ranges::stable_sort(publicClasses, {}, [](const DartClass* dartCls) {
		return !dartCls->IsInternal() ? 1 : hasSourceName(*dartCls, true) ? 0 : 2;
	});
	std::unordered_set<std::string> namesOfEarlierClasses;
	for (auto* dartCls : publicClasses) {
		if ((namesOfEarlierClasses.insert(dartCls->Name()).second && !Util::IsKeyword(dartCls->Name())) || (dartCls->IsInternal() && hasSourceName(*dartCls, true)))
			continue;
		const auto newName = Util::FreePublicName(dartCls->Name(), [&](const std::string& name) { return takenNames.contains(name); });
		dartCls->Rename(newName);
		takenNames.insert(newName);
	}
}

// A file can't import two classes with one name.
static void renameClassesWithSharedNames(const std::vector<DartLibrary*>& libs)
{
	std::map<std::string, std::vector<DartClass*>> classesOfName;
	std::unordered_map<const DartLibrary*, ptrdiff_t> functionCounts;
	std::unordered_set<std::string> takenNames;
	for (const auto* dartLib : libs)
		for (auto* dartCls : dartLib->classes) {
			takenNames.insert(dartCls->Name());
			functionCounts[dartLib] += std::ranges::count_if(dartCls->Functions(), [](const DartFunction* fn) { return fn->Size() > 0; });
			if (!dartCls->IsInternal() && !dartCls->IsTopClass() && !dartCls->Name().starts_with('_'))
				classesOfName[dartLib->url.substr(0, dartLib->url.find('/') + 1) + dartCls->Name()].push_back(dartCls);
		}
	for (auto& [_, namesakes] : classesOfName) {
		std::ranges::sort(namesakes, {}, [&](const DartClass* dartCls) { return std::pair(-functionCounts.at(&dartCls->Library()), dartCls->Library().url); });
		for (auto* dartCls : namesakes | std::views::drop(1)) {
			int number = 2;
			while (!takenNames.insert(dartCls->Name() + "_" + std::to_string(number)).second)
				++number;
			dartCls->Rename(dartCls->Name() + "_" + std::to_string(number));
		}
	}
}

// Picks the typedef name of each private class dart/ declares, unique among all classes, top-level members and typedefs.
static void pickTypeAliasNames(const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	std::unordered_set<std::string> takenNames;
	for (const auto* dartLib : libs) {
		for (const auto* dartCls : dartLib->classes)
			takenNames.insert(dartCls->Name());
		for (const auto* field : dartLib->topClass->Fields())
			takenNames.insert(field->Name());
		for (const auto* fn : dartLib->topClass->Functions())
			if (fn->Size() > 0)
				takenNames.insert(fn->Name());
	}
	for (const auto* dartLib : libs) {
		for (auto* dartCls : dartLib->classes) {
			if (!dartCls->Name().starts_with('_') || !isDeclaredInDartFolder(*dartCls, isObfuscated))
				continue;
			dartCls->SetNameInOtherLibraries(Util::FreePublicName(dartCls->Name(), [&](const std::string& name) { return takenNames.contains(name); }));
			takenNames.insert(dartCls->NameInOtherLibraries());
		}
	}
}

void pickClassNames(const std::vector<DartClass*>& classes, const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	renameClassesWithUnusableNames(classes, libs, isObfuscated);
	renameClassesWithSharedNames(libs);
	pickTypeAliasNames(libs, isObfuscated);
}

namespace {

void addMemberNames(const DartClass& dartCls, std::unordered_set<std::string>& names)
{
	for (const auto* field : dartCls.Fields())
		names.insert({ field->Name(), field->NameInOtherLibraries() });
	for (const auto* fn : dartCls.Functions())
		names.insert({ fn->Name().substr(0, fn->Name().find('=')), fn->NameInOtherLibraries() });
	if (dartCls.Source() == nullptr)
		return;
	for (const auto& field : dartCls.Source()->fields)
		names.insert(field.name);
	for (const auto& [name, _] : dartCls.Source()->methods)
		names.insert(name);
}

// Returns the names in the class, its supertypes and its subtypes: an added member with such a name would override one or be overridden.
std::unordered_set<std::string> memberNamesOfObjects(const DartClass& dartCls)
{
	std::unordered_set<const DartClass*> types;
	for (const auto* type : dartCls.TypesOfObjects())
		types.insert(type);
	for (const auto* subtype : dartCls.ConcreteSubtypes())
		for (const auto* type : subtype->TypesOfObjects())
			types.insert(type);
	std::unordered_set<std::string> names;
	for (const auto* type : types)
		addMemberNames(*type, names);
	return names;
}

bool canHavePublicName(const DartFunction& dartFn)
{
	if (!dartFn.Name().starts_with('_') || !Util::IsDartIdentifier(dartFn.Name()) || !dartFn.HasFunctionObject() || dartFn.Size() <= 0)
		return false;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const bool isStaticTearOff = func.IsImplicitStaticClosureFunction() && !isNamedAfterItsClass(dartFn);
	// A class that implements this one would no longer compile, because it needs all public members.
	const bool isMissingInSubtype = !func.is_static() && std::ranges::any_of(dartFn.Class().ConcreteSubtypes(), [&](const DartClass* subtype) { return !subtype->HasOrInherits(dartFn); });
	return (func.IsRegularFunction() || func.IsGetterFunction() || isStaticTearOff) && !func.is_extension_member() && !isMissingInSubtype;
}

} // namespace

void pickPublicNamesOfFunctions(const std::vector<DartLibrary*>& libs, bool isObfuscated)
{
	// A new top-level name must differ from all members too, because those hide it in the code of their class.
	std::unordered_set<std::string> topLevelNames, allNames;
	for (const auto* dartLib : libs)
		for (const auto* dartCls : dartLib->classes) {
			topLevelNames.insert(dartCls->Name());
			topLevelNames.insert(dartCls->NameInOtherLibraries());
			addMemberNames(*dartCls, dartCls->IsTopClass() ? topLevelNames : allNames);
		}
	allNames.insert(topLevelNames.begin(), topLevelNames.end());
	for (const auto* dartLib : libs)
		for (auto* dartCls : dartLib->classes) {
			// A copy of a mixin's method has no public name yet: dart/ writes it in the mixin or in a class that nothing in dart/ extends.
			if (!isDeclaredInDartFolder(*dartCls, isObfuscated) || dartCls->IsMadeForMixin() || std::ranges::none_of(dartCls->Functions(), [](const DartFunction* fn) { return canHavePublicName(*fn); }))
				continue;
			auto namesOfObjects = dartCls->IsTopClass() ? std::unordered_set<std::string>{} : memberNamesOfObjects(*dartCls);
			const auto isTaken = [&](const std::string& name) { return dartCls->IsTopClass() ? allNames.contains(name) : topLevelNames.contains(name) || namesOfObjects.contains(name); };
			// The functions include tear-offs, which are named after what they tear off.
			std::unordered_map<std::string, std::string> publicNameOf;
			for (auto* fn : dartCls->Functions()) {
				if (!canHavePublicName(*fn))
					continue;
				const auto [publicName, isNew] = publicNameOf.try_emplace(fn->Name());
				if (isNew) {
					publicName->second = Util::FreePublicName(fn->Name(), isTaken);
					allNames.insert(publicName->second);
					(dartCls->IsTopClass() ? topLevelNames : namesOfObjects).insert(publicName->second);
				}
				fn->SetNameInOtherLibraries(publicName->second);
			}
		}
}
