#pragma once
#include "DartApp.h"
#include <filesystem>
#include <unordered_set>

class DartDumper
{
public:
	DartDumper(DartApp& app) : app(app) {};

	void Dump4Ida(std::filesystem::path outDir);

	std::vector<std::pair<intptr_t, std::string>> DumpStructHeaderFile(std::string outFile);

	void DumpCode(const char* asmDir, const std::filesystem::path& dartDir);

	void DumpObjectPool(const char* filename);
	void DumpObjectPoolXref(const char* filename);
	void DumpObjects(const char* filename);

	std::string ObjectToString(dart::Object& obj, bool simpleForm = false, bool nestedObj = false, int depth = 0);
	static std::string getFunctionName4Ida(const DartFunction& dartFn, const std::string& cls_prefix);

private:
	std::string getPoolObjectDescription(intptr_t offset, bool simpleForm = true, bool nestedObj = false);
	std::unordered_set<DartFnBase*> functionsWithUnboxedRecordReturn();
	std::unordered_set<int64_t> dispatchSelectorsWithUnboxedRecordReturn();
	std::unordered_map<DartFunction*, std::vector<DartFunction*>> closuresByParent();
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> enumConstants();
	DartFunction* wrappedFunction(const DartFunction& dartFn);
	std::optional<std::vector<std::string>> dartEnumLines(DartClass& dartCls, const std::vector<dart::InstancePtr>& constants);

	std::string dumpInstance(dart::Object& obj, bool simpleForm = false, bool nestedObj = false, int depth = 0);
	std::string dumpInstanceFields(dart::Object& obj, DartClass& dartCls, intptr_t ptr, intptr_t offset, bool simpleForm = false, bool nestedObj = false, int depth = 0);

	void applyStruct4Ida(std::ostream& of);

	const std::string& getQuoteString(dart::Object& obj);

	DartApp& app;
	// map for object ptr to unescape string with quote
	std::unordered_map<intptr_t, std::string> quoteStringCache;
};
