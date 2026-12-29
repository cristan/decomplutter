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

const DartClass* closestSharedSuperclass(const std::set<const DartClass*>& classes);

// The classes' source fields must be set before.
void recordFieldsReachedByArguments(DartApp& app, DecompilationContext& context);

class FieldAndArgumentTypes {
public:
	explicit FieldAndArgumentTypes(const DartApp& app) : app(app) {}

	void AddFunction(DartFunction& dartFn, const FunctionInstructions& code);
	void RecordTypesOfCallResults();

private:
	using Field = std::pair<DartClass*, int32_t>;
	struct ReturnedObjects {
		std::set<const DartClass*> classes;
		std::set<const DartFunction*> callees;
		bool hasObjectsOfUnknownClass = false;
	};

	const DartApp& app;
	std::unordered_map<DartFunction*, ReturnedObjects> objectsReturnedBy;
	std::unordered_map<DartFunction*, std::set<Field>> fieldsHoldingResultOf;

	void addReturnedObjects(DartFunction& dartFn, const FunctionInstructions& code);
	void inferReturnClasses();
};
