#pragma once
#include <string>
#include <unordered_set>

class DartClass;

class DartLibrary
{
public:
	DartLibrary(const dart::Library& lib);
	// for creating non-existed library. needed for native classes
	DartLibrary(intptr_t nullId) : id((uint32_t)nullId), isInternal(true), ptr(nullptr), topClass(NULL) {}
	DartLibrary() = delete;
	DartLibrary(const DartLibrary&) = delete;
	DartLibrary(DartLibrary&&) = delete;
	DartLibrary& operator=(const DartLibrary&) = delete;
	~DartLibrary();

	std::string GetName();
	DartClass* AddClass(const dart::Class& cls);

	std::string FilePath(const std::string& baseDir);
	// Such as `path_library` for package:path/path.dart.
	std::string ImportPrefix() const;
	// Whether it is the library where Dart 3.11 and later put the classes made for a `with`.
	bool IsMixinDeduplication() const;

	uint32_t id; // it is array index. store it in object to get the index quicker
	// Whether the Dart SDK or Flutter declares it.
	bool isInternal;
	const dart::LibraryPtr ptr;
	std::string url;
	// Every name in the source of the library, or none when that source is unknown.
	std::unordered_set<std::string> sourceNames;
	std::vector<DartClass*> classes;
	DartClass* topClass;
	// fields and functions are in topClass (named "::")
	//std::vector<DartField*> fields;
	//std::vector<DartFunction*> functions;
};

