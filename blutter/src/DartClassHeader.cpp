#include "pch.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "Util.h"
#include "DartTypes.h"
#include "DartApp.h"
#include <sstream>
#include <unordered_set>
#include <optional>
#include <vm/symbols.h>

std::string classIdComment(const DartClass& dartCls)
{
	return std::format("// class id: {:#x}, size: {:#x}{}{}", dartCls.Id(), dartCls.Size(),
		dartCls.Parent() == nullptr ? "" : std::format(", field offset: {:#x}", dartCls.Parent()->Size()),
		dartCls.NameBeforeRenaming().empty() ? "" : ", name in the app: " + dartCls.NameBeforeRenaming());
}

// Returns the comments that dart/ has for a class it doesn't declare: the classIdComment, then its declaration.
std::string classHeadComment(DartClass& dartCls)
{
	std::ostringstream head;
	dartCls.PrintHead(head);
	std::istringstream lines(head.str());
	std::string comment = classIdComment(dartCls);
	for (std::string line; std::getline(lines, line);)
		comment += "\n// " + line;
	return comment;
}

// Returns whether an SDK or Flutter class is known to have its source name:
// in obfuscated apps, when the VM or its library's source has that name.
bool hasSourceName(const DartClass& dartCls, bool isObfuscated)
{
	static const std::unordered_set<std::string_view> vmSymbols{
#define SYMBOL_LITERAL(symbol, literal) literal,
		PREDEFINED_SYMBOLS_LIST(SYMBOL_LITERAL)
#undef SYMBOL_LITERAL
	};
	return !isObfuscated || vmSymbols.contains(dartCls.Name()) || (dartCls.Source() != nullptr && dartCls.Mixin() == nullptr);
}

bool isDeclaredInDartFolder(const DartClass& dartCls, bool isObfuscated)
{
	return !dartCls.IsInternal() || (!hasSourceName(dartCls, isObfuscated) && !dartCls.IsTopClass() && !dartCls.CombinesClasses());
}

bool isCommentedInDartFolder(const DartClass& dartCls, bool isObfuscated)
{
	return !isDeclaredInDartFolder(dartCls, isObfuscated) && !dartCls.IsTopClass();
}

bool hasSourceName(const DartFunction& dartFn, bool isObfuscated)
{
	auto name = dartFn.Name().substr(dartFn.Name().rfind('.') + 1);
	if (name.ends_with('='))
		name.pop_back();
	return !isObfuscated || !Util::IsDartIdentifier(name) || dartFn.Class().Library().sourceNames.contains(name);
}

bool isWrittenInDartFolder(const DartFunction& dartFn, bool isObfuscated)
{
	return isDeclaredInDartFolder(dartFn.Class(), isObfuscated) || (!isNonImplicitClosure(dartFn) && !hasSourceName(dartFn, isObfuscated));
}

// Returns whether the files of other libraries can import a class by its own name.
bool isNameableOutsideItsLibrary(const DartClass& dartCls, bool isObfuscated)
{
	if (dartCls.Name().starts_with('_'))
		return false;
	static const std::unordered_set<std::string_view> classesOfHttpThatIoDoesNotExport{ "HttpProfiler", "ServerSocketBase", "WebSocketProfiler" };
	const auto& url = dartCls.Library().url;
	const bool isExported = url == "dart:_http" ? !classesOfHttpThatIoDoesNotExport.contains(dartCls.Name()) : !url.starts_with("dart:_");
	return isDeclaredInDartFolder(dartCls, isObfuscated) || (hasSourceName(dartCls, isObfuscated) && isExported);
}

// Classes of different libraries can have the same name.
bool isNameableIn(const DartLibrary& library, const DartClass& named, bool isObfuscated)
{
	return &named.Library() == &library || (isNameableOutsideItsLibrary(named, isObfuscated)
		&& std::ranges::find(library.classes, named.Name(), &DartClass::Name) == library.classes.end());
}

// Returns what a class extends, mixes in and implements, such as `ScrollPositionWithSingleContext`, nothing and `PageMetrics`
// for the extended_image package's _PagePosition.
// Leaves out Object and the superclass of an enum.
ClassHierarchy classHierarchy(const DartClass& dartCls, DartTypeDb& typeDb)
{
	// For `extends A with B, C` the compiler makes a class that extends A and adds B, and one that extends that and adds C.
	// Those have the same type parameters as the class they are made for, or none.
	const auto* cls = &dartCls;
	const auto supertype = [&](dart::TypePtr typePtr) -> std::optional<DartCode> {
		const auto& named = typeDb.FindOrAdd(typePtr)->Class();
		if (named.Id() == dart::kInstanceCid || !Util::IsDartIdentifier(named.Name()))
			return std::nullopt;
		const DartTypeScope scope{ cls, {}, &dartCls };
		const auto name = scope.NameOf(named);
		auto type = dartType(typePtr, typeDb, scope).value_or(DartCode{ name, { &named } });
		if (&named.Library() != &dartCls.Library() && std::ranges::find(dartCls.Library().classes, name, &DartClass::Name) != dartCls.Library().classes.end())
			type.text += std::format(" /* of {} */", named.Library().url);
		return type;
	};

	ClassHierarchy hierarchy;
	auto& interfaces = dart::Array::Handle();
	const auto interfaceAt = [&](intptr_t i) { return supertype(dart::Type::RawCast(interfaces.At(i))); };
	for (;; cls = cls->Parent()) {
		interfaces = dart::Class::Handle(cls->Ptr()).interfaces();
		// The last interface of a class with a mixin is that mixin.
		const intptr_t numInterfaces = interfaces.Length() - (cls->Mixin() != nullptr);
		for (intptr_t i = 0; cls == &dartCls && i < numInterfaces; ++i)
			if (const auto interface = interfaceAt(i))
				hierarchy.interfaces.push_back(*interface);
		if (const auto mixin = cls->Mixin() != nullptr ? interfaceAt(numInterfaces) : std::nullopt)
			hierarchy.mixins.insert(hierarchy.mixins.begin(), *mixin);
		if (cls->Parent() == nullptr || !cls->Parent()->IsMadeForMixin())
			break;
	}
	if (cls->Parent() == nullptr || dart::Class::Handle(dartCls.Ptr()).is_enum_class())
		return hierarchy;
	if (cls->Parent()->CombinesClasses()) {
		// For `on A, B` the compiler makes a class that implements A and B.
		cls = cls->Parent();
		interfaces = dart::Class::Handle(cls->Ptr()).interfaces();
		for (intptr_t i = 0; i < interfaces.Length(); ++i)
			if (const auto superclass = interfaceAt(i))
				hierarchy.superclasses.push_back(*superclass);
	}
	else if (const auto superclass = supertype(dart::Class::Handle(cls->Ptr()).super_type()))
		hierarchy.superclasses.push_back(*superclass);
	return hierarchy;
}

namespace {

// Returns the type parameters of a class with their bounds, such as `<E, T extends Iterable<E>>`, or nothing when it has none.
DartCode typeParameters(DartClass& dartCls, DartTypeDb& typeDb)
{
	DartCode typeParams;
	const auto& params = dart::TypeParameters::Handle(dart::Class::Handle(dartCls.Ptr()).type_parameters());
	for (intptr_t i = 0; !params.IsNull() && i < params.Length(); i++) {
		auto bound = dartType(params.BoundAt(i), typeDb, DartTypeScope{ &dartCls });
		typeParams.text += std::format("{}{}{}", i == 0 ? "<" : ", ", TypeParameterName(params, i),
			bound && bound->text != "Object?" ? " extends " + bound->text : "");
		if (bound)
			typeParams.namedClasses.merge(bound->namedClasses);
	}
	if (!typeParams.text.empty())
		typeParams.text += ">";
	return typeParams;
}

}  // namespace

// Returns the opening lines of a class's Dart source: a comment with its class id, size and where its fields start,
// then a header such as `class MainApp {` for the test app's MainApp, `enum FileStatus {` for LocalSend's FileStatus
// or `abstract interface class Ref {` for the refena package's Ref.
// A generic class's header has its type parameters, like `abstract class _UnorderedEquality<E, T extends Iterable<E>> {` in package:collection.
std::optional<DartCode> dartClassHeader(DartClass& dartCls, DartTypeDb& typeDb, bool isMixin)
{
	if (dartCls.Ptr() == dart::Class::null() || !Util::IsDartIdentifier(dartCls.Name()))
		return std::nullopt;
	const auto& cls = dart::Class::Handle(dartCls.Ptr());
	const auto keyword = cls.is_enum_class() ? "enum" : isMixin ? std::string(cls.is_base_class() ? "base mixin" : "mixin") : std::format("{}{}{}class", cls.is_sealed() ? "sealed " : cls.is_abstract() ? "abstract " : "",
		cls.is_base_class() ? "base " : cls.is_interface_class() ? "interface " : cls.is_final() ? "final " : "", cls.is_mixin_class() ? "mixin " : "");
	const auto typeParams = typeParameters(dartCls, typeDb);
	auto header = typeParams;
	header.text = std::format("{}\n{} {}{}", classIdComment(dartCls), keyword, dartCls.Name(), typeParams.text);
	const auto append = [&](std::string_view clause, const DartCode& type) {
		header.text += std::format("{}{}", clause, type.text);
		header.namedClasses.insert(type.namedClasses.begin(), type.namedClasses.end());
	};
	const auto hierarchy = classHierarchy(dartCls, typeDb);
	const bool isConcreteEmptyFfiStruct = !isMixin && dartCls.Fields().empty() && !cls.is_abstract()
		&& dartCls.Parent() != nullptr && dartCls.Parent()->Library().url == "dart:ffi"
		&& (dartCls.Parent()->Name() == "Struct" || dartCls.Parent()->Name().ends_with("Struct"));
	const auto opaque = isConcreteEmptyFfiStruct
		? std::ranges::find(dartCls.Library().classes, std::string("Opaque"), &DartClass::Name)
		: dartCls.Library().classes.end();
	if (isConcreteEmptyFfiStruct) {
		append(" extends ", opaque != dartCls.Library().classes.end() ? DartCode{ "Opaque", { *opaque } } : DartCode{ "Opaque" });
		for (const auto& interface : hierarchy.interfaces)
			append(&interface == &hierarchy.interfaces.front() ? " implements " : ", ", interface);
	}
	else
		for (const auto& superclass : hierarchy.superclasses)
			append(&superclass != &hierarchy.superclasses.front() ? ", " : isMixin ? " on " : " extends ", superclass);
	for (const auto& mixin : hierarchy.mixins)
		append(&mixin == &hierarchy.mixins.front() ? " with " : ", ", mixin);
	for (const auto& interface : hierarchy.interfaces)
		append(&interface == &hierarchy.interfaces.front() ? " implements " : ", ", interface);
	header.text += " {\n";
	return header;
}

// Returns the typedef that other libraries name a private class by, such as `typedef SearchFieldState = _SearchFieldState;` for the test app.
DartCode dartTypeAlias(DartClass& dartCls, DartTypeDb& typeDb)
{
	const auto& params = dart::TypeParameters::Handle(dart::Class::Handle(dartCls.Ptr()).type_parameters());
	std::string arguments;
	for (intptr_t i = 0; !params.IsNull() && i < params.Length(); i++)
		arguments += std::format("{}{}", i == 0 ? "<" : ", ", TypeParameterName(params, i));
	if (!arguments.empty())
		arguments += ">";
	auto alias = typeParameters(dartCls, typeDb);
	alias.text = std::format("// Added because code outside this library names this private class\ntypedef {}{} = {}{};", dartCls.NameInOtherLibraries(), alias.text, dartCls.Name(), arguments);
	return alias;
}

// Returns the opening line of the block that a member of an extension or extension type goes in,
// such as `extension FavoriteDevicesExt on dynamic {` for LocalSend's `FavoriteDevicesExt.findDevice`
// or `extension type JniFlutterPlugin(dynamic representation) {` for the jni_flutter package's `JniFlutterPlugin._class`,
// or nothing for other functions and for members whose names lost their extension, as in obfuscated apps.
std::optional<std::string> extensionHeader(const DartFunction& dartFn)
{
	if (dartFn.Ptr() == dart::Function::null())
		return std::nullopt;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	if (!func.is_extension_member() && !IsExtensionTypeMember(func))
		return std::nullopt;
	const auto member = extensionMember(dartFn.Name());
	if (!member)
		return std::nullopt;
	return func.is_extension_member() ? std::format("extension {} on dynamic {{\n", member->extension)
		: std::format("extension type {}(dynamic representation) {{\n", member->extension);
}
