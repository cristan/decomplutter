#pragma once
#include "DartApp.h"
#include <filesystem>
#include <unordered_set>

#ifndef NO_CODE_ANALYSIS
struct FunctionCode;
struct DecompilationContext;
#endif

class DartDumper
{
public:
	DartDumper(DartApp& app) : app(app) {};

	void Dump4Ida(std::filesystem::path outDir);

	std::vector<std::pair<intptr_t, std::string>> DumpStructHeaderFile(std::string outFile);

	void DumpCode(const std::filesystem::path& dartDir);

	std::string ObjectToString(dart::Object& obj, bool simpleForm = false, int depth = 0);
	static std::string getFunctionName4Ida(const DartFunction& dartFn, const std::string& cls_prefix);

private:
	std::string getPoolObjectDescription(intptr_t offset);
	std::unordered_set<DartFnBase*> functionsWithUnboxedRecordReturn();
	std::unordered_set<int64_t> dispatchSelectorsWithUnboxedRecordReturn();
	std::unordered_map<const DartFunction*, int> stackArgumentCounts();
	std::unordered_map<int64_t, std::string> dispatchGetterAndOperatorNames();
	std::map<std::pair<int64_t, std::string>, int> dispatchParameterCounts();
	std::unordered_map<DartFunction*, std::vector<DartFunction*>> closuresByParent();
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> enumConstants();
	DartFunction* wrappedFunction(const DartFunction& dartFn);
#ifndef NO_CODE_ANALYSIS
	FunctionCode functionCode(DartFunction* dartFn, DecompilationContext& context);
#endif
	std::optional<std::vector<std::string>> dartEnumLines(DartClass& dartCls, const std::vector<dart::InstancePtr>& constants);

	std::string dumpInstance(dart::Object& obj, bool simpleForm, int depth);
	std::string dumpInstanceFields(dart::Object& obj, DartClass& dartCls, intptr_t ptr, intptr_t offset, bool simpleForm, int depth);

	void applyStruct4Ida(std::ostream& of);

	const std::string& getQuoteString(dart::Object& obj);

	DartApp& app;
	// map for object ptr to unescape string with quote
	std::unordered_map<intptr_t, std::string> quoteStringCache;
};
