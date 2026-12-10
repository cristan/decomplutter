#pragma once
#include <string>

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

	const std::string& Url() { return url; }
	std::string GetName();
	DartClass* AddClass(const dart::Class& cls);

	std::string FilePath(const std::string& baseDir);

	uint32_t id; // it is array index. store it in object to get the index quicker
	bool isInternal;
	const dart::LibraryPtr ptr;
	std::string url;
	std::vector<DartClass*> classes;
	DartClass* topClass;
	// fields and functions are in topClass (named "::")
	//std::vector<DartField*> fields;
	//std::vector<DartFunction*> functions;
};

