#include "pch.h"
#include "ObfuscatedNames.h"
#include "CodeAnalyzer.h"
#include <fstream>
#include <map>
#include <sstream>
#include <tuple>
#include <unordered_set>
#include <vm/symbols.h>

namespace {

struct NativeFunction {
	std::string className;
	std::string name;
	std::vector<std::string> namedParameters;
};

// By library, native name and whether the function's name is private, all of which the obfuscator keeps.
using NativeFunctions = std::map<std::tuple<std::string, std::string, bool>, NativeFunction>;

using RestoredNames = std::unordered_map<std::string, std::string>;

NativeFunctions readNativeFunctions(const std::filesystem::path& path) {
	NativeFunctions functions;
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);) {
		std::istringstream columns(line);
		std::string kind, library, nativeName;
		NativeFunction function;
		if (std::getline(columns, kind, '\t') && kind == "native" && std::getline(columns, library, '\t') && std::getline(columns, nativeName, '\t')
			&& std::getline(columns, function.className, '\t') && std::getline(columns, function.name, '\t')) {
			for (std::string parameter; columns >> parameter;)
				function.namedParameters.push_back(parameter);
			const bool isPrivate = function.name.starts_with('_');
			functions.try_emplace({ library, nativeName, isPrivate }, std::move(function));
		}
	}
	return functions;
}

class HeapVisitor : public dart::ObjectVisitor {
public:
	void VisitObject(dart::ObjectPtr obj) override { objects.push_back(obj); }

	std::vector<dart::ObjectPtr> objects;
};

std::unordered_set<std::string> namesInApp(const std::vector<dart::ObjectPtr>& objects) {
	std::unordered_set<std::string> names;
	for (const auto object : objects) {
		if (object->IsFunction())
			names.insert(dart::Function::Handle(dart::Function::RawCast(object)).UserVisibleNameCString());
		else if (object->IsField())
			names.insert(dart::Field::Handle(dart::Field::RawCast(object)).UserVisibleNameCString());
		else if (object->IsClass())
			names.insert(dart::Class::Handle(dart::Class::RawCast(object)).ScrubbedNameCString());
	}
	return names;
}

RestoredNames restoredNames(const std::vector<dart::ObjectPtr>& objects, const NativeFunctions& nativeFunctions) {
	RestoredNames names;
	const auto obfuscatedNames = namesInApp(objects);
	// The obfuscator can have given a short name such as `_now` to something else.
	const auto add = [&](const std::string& obfuscatedName, const std::string& name) {
		if (!obfuscatedNames.contains(name))
			names.emplace(obfuscatedName, name);
	};
	auto& function = dart::Function::Handle();
	for (const auto object : objects) {
		if (!object->IsFunction())
			continue;
		function = dart::Function::RawCast(object);
		if (!function.is_native() || function.is_external())
			continue;
		const auto& cls = dart::Class::Handle(function.Owner());
		const std::string visibleName = function.UserVisibleNameCString();
		// A named factory's name starts with its class, such as `bool.fromEnvironment`.
		const auto name = visibleName.substr(visibleName.rfind('.') + 1);
		const std::string library = dart::String::Handle(dart::Library::Handle(cls.library()).url()).ToCString();
		const auto source = nativeFunctions.find({ library, dart::String::Handle(function.native_name()).ToCString(), name.starts_with('_') });
		if (source == nativeFunctions.end())
			continue;
		add(name, source->second.name);
		if (!source->second.className.empty())
			add(cls.ScrubbedNameCString(), source->second.className);
		const auto& signature = dart::FunctionType::Handle(function.signature());
		const auto& namedParameters = source->second.namedParameters;
		for (size_t i = 0; i < namedParameters.size(); ++i)
			add(dart::String::Handle(signature.ParameterNameAt(signature.num_fixed_parameters() + (intptr_t)i)).ToCString(), namedParameters[i]);
	}
	return names;
}

// Returns for example `get:_groupCount@0150898` for `get:_CZc@0150898`.
dart::StringPtr restored(dart::StringPtr symbol, const RestoredNames& names) {
	std::string name = dart::String::Handle(symbol).ToCString();
	bool isRestored = false;
	for (size_t start = name.rfind(':') + 1; start < name.size();) {
		auto end = std::min(name.find_first_of(".@", start), name.size());
		if (const auto known = names.find(name.substr(start, end - start)); known != names.end()) {
			name.replace(start, end - start, known->second);
			end = start + known->second.size();
			isRestored = true;
		}
		start = end + 1;
	}
	return isRestored ? dart::Symbols::New(dart::Thread::Current(), name.c_str()) : symbol;
}

void restoreStrings(dart::ArrayPtr arrayPtr, const RestoredNames& names) {
	const auto& array = dart::Array::Handle(arrayPtr);
	auto& element = dart::Object::Handle();
	for (intptr_t i = 0; i < array.Length(); ++i) {
		element = array.At(i);
		if (element.IsString()) {
			element = restored(dart::String::Cast(element).ptr(), names);
			array.SetAt(i, element);
		}
	}
}

}  // namespace

std::unordered_map<std::string, std::string> RestoreObfuscatedNames(const std::filesystem::path& sourceClassesFile) {
	HeapVisitor visitor;
	{
		dart::HeapIterationScope heapIteration(dart::Thread::Current());
		heapIteration.IterateOldObjects(&visitor);
	}
	const auto names = restoredNames(visitor.objects, readNativeFunctions(sourceClassesFile));
	for (const auto object : visitor.objects) {
		switch (object->GetClassId()) {
		case dart::kFunctionCid: {
			auto* function = dart::Function::RawCast(object).untag();
			function->set_name(restored(function->name(), names));
			break;
		}
		case dart::kFieldCid: {
			auto* field = dart::Field::RawCast(object).untag();
			field->set_name(restored(field->name(), names));
			break;
		}
		case dart::kClassCid: {
			auto* cls = dart::Class::RawCast(object).untag();
			cls->set_name(restored(cls->name(), names));
			break;
		}
		case dart::kUnlinkedCallCid: {
			auto* call = dart::UnlinkedCall::RawCast(object).untag();
			call->set_target_name(restored(call->target_name(), names));
			break;
		}
		case dart::kFunctionTypeCid:
			restoreStrings(dart::FunctionType::RawCast(object).untag()->named_parameter_names(), names);
			break;
		case dart::kArrayCid:
		case dart::kImmutableArrayCid:
			if (IsArgumentsDescriptor(dart::Array::Handle(dart::Array::RawCast(object))))
				restoreStrings(dart::Array::RawCast(object), names);
			break;
		}
	}
	return names;
}
