#pragma once
#include "DartApp.h"
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

struct ArgumentCounts;
struct ClassHead;
struct DartCode;
struct FieldsConstructor;
struct UnboxedRecordReturns;
#ifndef NO_CODE_ANALYSIS
struct AsmText;
struct FunctionCode;
struct DecompilationContext;
struct Captures;
struct ContextWrites;
struct SignatureClues;
class FunctionContexts;
class FunctionInstructions;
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
	UnboxedRecordReturns unboxedRecordReturns();
	std::unordered_map<uint64_t, ArgumentsInRegisters> findRegisterParametersFromCalls();
	static void addRegisterParameters(DartFunction& dartFn);
	static void findTypeArgumentsParameter(DartFunction& dartFn);
	std::unordered_map<const DartFunction*, ArgumentCounts> argumentCountsFromCallers();
	std::map<std::pair<int64_t, std::string>, int> dispatchParameterCounts();
	std::unordered_map<DartFunction*, std::set<DartFunction*>> closureLoaders();
	std::unordered_map<DartFunction*, std::vector<DartFunction*>> closuresByParent(const std::unordered_map<DartFunction*, std::set<DartFunction*>>& loaders);
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> enumConstants();
	DartFunction* wrappedFunction(const DartFunction& dartFn);
	std::unordered_map<const DartClass*, ClassHead> classHeads(const std::unordered_set<const DartClass*>& mixins);
	void declareVariablesWithoutFieldObject(const std::set<const DartField*>& variables);
#ifndef NO_CODE_ANALYSIS
	DecompilationContext decompilationContext(bool isObfuscated, const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures,
		const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure, std::unordered_map<DartFunction*, std::set<DartFunction*>> loaders);
	std::string annotationOf(const AsmText& asmText);
	FunctionCode functionCode(DartFunction* dartFn, DecompilationContext& context, const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf);
	std::unordered_map<const DartFunction*, FunctionCode> codeWrittenByProcesses(const std::vector<DartFunction*>& functions, DecompilationContext& context,
		const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf);
	void writeFunctionsWithoutName(std::vector<DartFunction*>& functions, std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, DecompilationContext& context,
		const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf);
	const Captures& capturesOf(DartFunction* closure, DecompilationContext& context);
	const std::unordered_multimap<const DartFnBase*, Captures>& capturesOfCreatedClosures(DartFunction* creator, DecompilationContext& context);
	FunctionContexts contextsOf(const FunctionInstructions& code, DartFunction* dartFn, const Captures& captures, DecompilationContext& context);
	static void addParametersFromCallers(DartFunction& dartFn, const DecompilationContext& context);
	static void nameParametersFromLast(DartFunction& dartFn, const DecompilationContext& context);
	void numberAndNameParameters(const DecompilationContext& context);
	void numberParametersOfFunctionsWithDoubles(bool isObfuscated);
	void findWhetherEvenNumbersAreSmis(const DecompilationContext& context);
	void findTypesOfUnboxedFields(const DecompilationContext& context);
	void findStaticFieldsWithDoubles(const DecompilationContext& context);
	std::set<DartFunction*> findFunctionsReturningEvenInts(const DecompilationContext& context);
	void findWhetherReturnedIntsAreUnboxed(DecompilationContext& context);
	void findWhereDoublesArePassed(const DecompilationContext& context);
	static void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context);
	void nameCheckedParameters(const DecompilationContext& context);
	void nameInheritedParameters(bool isObfuscated);
	ContextWrites contextWrites(const DartFnBase* closure, DecompilationContext& context);
#endif
	DartCode enumFieldValue(const dart::Instance& enumValue, int32_t offset, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);
	std::vector<DartCode> enumDeclarations(const DartClass& dartCls, const std::vector<dart::InstancePtr>& constants, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);

	std::string dumpInstance(dart::Object& obj, bool simpleForm, int depth);
	std::string dumpInstanceFields(dart::Object& obj, DartClass& dartCls, intptr_t ptr, intptr_t offset, bool simpleForm, int depth);

	void applyStruct4Ida(std::ostream& of);

	const std::string& getQuoteString(dart::Object& obj);

	DartApp& app;
	// map for object ptr to unescape string with quote
	std::unordered_map<intptr_t, std::string> quoteStringCache;
};
