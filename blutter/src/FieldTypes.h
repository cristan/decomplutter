#pragma once
#include <cstdint>
#include <set>
#include <unordered_map>
#include <utility>

class DartApp;
class DartClass;
class DartFunction;
class FunctionInstructions;
struct DecompilationContext;
struct SsaValue;

// Returns kIllegalCid when the class isn't known. All strings get the class of one-byte strings, and all integers that of Mint.
intptr_t classIdOf(const FunctionInstructions& code, const SsaValue* value);

// The classes' source fields must be set before.
void recordFieldsReachedByArguments(DartApp& app, DecompilationContext& context);

class FieldAndArgumentTypes {
public:
	explicit FieldAndArgumentTypes(const DartApp& app) : app(app) {}

	void AddFunction(DartFunction& dartFn, const FunctionInstructions& code);
	void RecordTypesOfCallResults();

private:
	using Field = std::pair<DartClass*, int32_t>;

	const DartApp& app;
	std::unordered_map<const DartFunction*, std::set<const DartClass*>> createdClassesReturnedBy;
	std::unordered_map<const DartFunction*, std::set<Field>> fieldsHoldingResultOf;
};
