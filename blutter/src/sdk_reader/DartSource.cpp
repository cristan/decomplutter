#include "pch.h"
#include "DartSource.h"
#include "SourceParser.h"
#include <algorithm>
#include <atomic>
#include <fstream>
#include <iterator>
#include <thread>

namespace source {

namespace {

using Path = std::filesystem::path;

std::string textOf(const Path& path) {
	std::ifstream file(path, std::ios::binary);
	if (!file)
		throw std::runtime_error("cannot read " + path.string());
	return { std::istreambuf_iterator<char>(file), {} };
}

// The paths are those of the library, without its parts, and of its patches.
Library readLibrary(const std::string& url, const std::vector<Path>& paths) {
	Library library{ .url = url };
	for (const auto& path : paths) {
		std::vector<Path> files{ path };
		for (size_t i = 0; i < files.size(); ++i)
			for (const auto& part : addDeclarationsOf(textOf(files[i]), library))
				files.push_back(files[i].parent_path() / part);
	}
	return library;
}

std::map<std::string, std::vector<Path>> filesOfLibraries(const Path& sdkLibDir, const std::optional<Path>& flutterDir) {
	std::map<std::string, std::vector<Path>> files;
	for (const auto& [name, paths] : pathsOfVmLibraries(textOf(sdkLibDir / "libraries.json")))
		for (const auto& path : paths)
			files["dart:" + name].push_back(sdkLibDir / path);
	if (!flutterDir)
		return files;
	// Flutter before 3.29 has it in another repository.
	if (const auto dartUi = *flutterDir / "engine/src/flutter/lib/ui/ui.dart"; std::filesystem::exists(dartUi))
		files["dart:ui"] = { dartUi };
	const auto packageDir = *flutterDir / "packages/flutter/lib";
	for (const auto& entry : std::filesystem::recursive_directory_iterator(packageDir))
		if (entry.path().extension() == ".dart")
			files["package:flutter/" + entry.path().lexically_relative(packageDir).generic_string()] = { entry.path() };
	return files;
}

std::string importedUrl(const Library& library, const std::string& url) {
	if (url.find(':') != std::string::npos)
		return url;
	const std::string scheme = "package:";
	return scheme + (Path(library.url.substr(scheme.size())).parent_path() / url).lexically_normal().generic_string();
}

NamedDeclaration declaredIn(const Library& library, const std::string& name) {
	NamedDeclaration declared{ library.ClassNamed(name) };
	if (declared.cls == nullptr)
		declared.constant = fieldNamed(library.constants, name);
	const auto type = library.namedTypes.find(name);
	if (declared.cls == nullptr && declared.constant == nullptr && type != library.namedTypes.end())
		declared.type = &type->second;
	const bool isFound = declared.cls != nullptr || declared.constant != nullptr || declared.type != nullptr || library.functionTypes.contains(name)
		|| std::ranges::find(library.functions, name, &Function::name) != library.functions.end();
	declared.library = isFound ? &library : nullptr;
	return declared;
}

}  // namespace

DartSource::DartSource(const Path& sdkLibDir, const std::optional<Path>& flutterDir) {
	const auto filesOfLibrary = filesOfLibraries(sdkLibDir, flutterDir);
	std::vector<std::pair<Library*, const std::vector<Path>*>> toRead;
	for (const auto& [url, files] : filesOfLibrary)
		toRead.emplace_back(&libraries[url], &files);
	for (auto& [url, library] : libraries)
		library.url = url;
	std::atomic<size_t> next = 0;
	std::vector<std::exception_ptr> errors(std::max(1u, std::thread::hardware_concurrency()));
	std::vector<std::thread> threads;
	for (auto& error : errors)
		threads.emplace_back([&] {
			try {
				for (size_t i = next++; i < toRead.size(); i = next++)
					*toRead[i].first = readLibrary(toRead[i].first->url, *toRead[i].second);
			}
			catch (...) {
				error = std::current_exception();
			}
		});
	for (auto& thread : threads)
		thread.join();
	for (const auto& error : errors)
		if (error)
			std::rethrow_exception(error);
	dartCore = { .url = "dart:core", .library = LibraryAt("dart:core") };
	for (auto& [url, library] : libraries) {
		for (auto& cls : library.classes)
			cls.library = &library;
		for (auto* directives : { &library.imports, &library.exports })
			for (auto& directive : *directives)
				directive.library = LibraryAt(importedUrl(library, directive.url));
	}
}

const Library* DartSource::LibraryAt(const std::string& url) const {
	const auto library = libraries.find(url);
	return library != libraries.end() ? &library->second : nullptr;
}

NamedDeclaration DartSource::Imported(const std::vector<const Import*>& directives, const std::string& name, std::set<const Library*>& visited) {
	for (const auto* directive : directives) {
		if (directive->library == nullptr || directive->hidden.contains(name) || (directive->shown && !directive->shown->contains(name)) || !visited.insert(directive->library).second)
			continue;
		if (const auto declared = declaredIn(*directive->library, name); declared.library != nullptr)
			return declared;
		std::vector<const Import*> exports;
		for (const auto& exported : directive->library->exports)
			exports.push_back(&exported);
		if (const auto declared = Imported(exports, name, visited); declared.library != nullptr)
			return declared;
	}
	return {};
}

NamedDeclaration DartSource::Resolve(const Library& library, const std::string& name, const std::string& prefix) const {
	const auto [known, isNew] = resolvedNames[&library].try_emplace(prefix + "." + name);
	if (!isNew)
		return known->second;
	NamedDeclaration declared;
	if (prefix.empty())
		declared = declaredIn(library, name);
	if (declared.library == nullptr && !name.starts_with('_')) {
		std::vector<const Import*> directives;
		for (const auto& import : library.imports)
			if (import.prefix == prefix)
				directives.push_back(&import);
		if (prefix.empty())
			directives.push_back(&dartCore);
		std::set<const Library*> visited;
		declared = Imported(directives, name, visited);
	}
	return known->second = declared;
}

NamedDeclaration DartSource::ResolveType(const Library& library, const std::string& type) const {
	const auto name = withoutTypeArguments(type);
	const auto dot = name.rfind('.');
	const auto declared = dot == std::string::npos ? Resolve(library, name) : Resolve(library, name.substr(dot + 1), name.substr(0, dot));
	return declared.type != nullptr ? ResolveType(*declared.library, *declared.type) : declared;
}

const Class* DartSource::ClassNamed(const Library& library, const std::string& type) const {
	return ResolveType(library, type).cls;
}

bool DartSource::IsTypeOfFunctions(const Library& library, const std::string& type) const {
	if (isFunctionType(type))
		return true;
	const auto declared = ResolveType(library, type);
	return declared.library != nullptr && declared.cls == nullptr && declared.constant == nullptr;
}

std::vector<const Class*> DartSource::LayersOf(const Class& cls) const {
	std::vector<const Class*> layers;
	if (!cls.superclass.empty() && cls.superclass != "Object") {
		const auto* superclass = ClassNamed(*cls.library, cls.superclass);
		if (superclass != nullptr)
			layers = LayersOf(*superclass);
		if (layers.empty())
			return {};
	}
	for (const auto& mixin : cls.mixins) {
		layers.push_back(ClassNamed(*cls.library, mixin));
		if (layers.back() == nullptr)
			return {};
	}
	layers.push_back(&cls);
	return layers;
}

std::vector<const Class*> DartSource::SupertypesOf(const Class& cls) const {
	std::vector<const Class*> found{ &cls };
	for (size_t i = 0; i < found.size(); ++i) {
		const auto& current = *found[i];
		std::vector<std::string> types{ current.superclass };
		types.insert(types.end(), current.mixins.begin(), current.mixins.end());
		types.insert(types.end(), current.interfaces.begin(), current.interfaces.end());
		for (const auto& type : types)
			if (const auto* supertype = ClassNamed(*current.library, type); supertype != nullptr && std::ranges::find(found, supertype) == found.end())
				found.push_back(supertype);
	}
	return found;
}

std::vector<std::pair<const Class*, const Field*>> DartSource::FieldsOf(const Class& cls) const {
	std::vector<std::pair<const Class*, const Field*>> fields;
	for (const auto* layer : LayersOf(cls))
		for (const auto& field : layer->fields)
			if (!layer->library->IsDropped(field))
				fields.emplace_back(layer, &field);
	return fields;
}

std::pair<const Class*, const Constructor*> DartSource::ConstructorOfSuper(const Class& cls, const Constructor& constructor) const {
	const auto* superclass = ClassNamed(*cls.library, cls.superclass);
	return { superclass, superclass != nullptr ? superclass->ConstructorNamed(constructor.superName) : nullptr };
}

std::optional<DartSource::ConstructorParameter> DartSource::ParameterPassedOn(const ConstructorParameter& passed) const {
	const auto [superclass, above] = ConstructorOfSuper(*passed.cls, *passed.constructor);
	if (above == nullptr)
		return std::nullopt;
	const auto& parameters = passed.constructor->parameters;
	const auto end = std::ranges::find(parameters, passed.parameter->name, &Parameter::name);
	auto position = std::ranges::count_if(parameters.begin(), end, [](const Parameter& parameter) { return parameter.target == Parameter::Target::Super && !parameter.isNamed; });
	for (const auto& candidate : above->parameters)
		if (candidate.isNamed == passed.parameter->isNamed && (candidate.isNamed ? candidate.name == passed.parameter->name : position-- == 0))
			return ConstructorParameter{ superclass, above, &candidate };
	return std::nullopt;
}

std::pair<const Library*, std::string> DartSource::TypeOfParameter(const ConstructorParameter& declared) const {
	const auto& [cls, constructor, parameter] = declared;
	if (!parameter->type.empty())
		return { cls->library, parameter->type };
	if (parameter->target == Parameter::Target::Field) {
		const auto* field = fieldNamed(cls->fields, parameter->name);
		return { cls->library, field != nullptr ? field->type : "" };
	}
	const auto passedOn = parameter->target == Parameter::Target::Super ? ParameterPassedOn(declared) : std::nullopt;
	return passedOn ? TypeOfParameter(*passedOn) : std::pair{ cls->library, std::string() };
}

}  // namespace source
