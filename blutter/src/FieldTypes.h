#pragma once
#include <cstdint>
#include <set>
#include <unordered_map>
#include <utility>

class DartApp;
class DartClass;
class DartFunction;
class FunctionInstructions;

class FieldTypes {
public:
	explicit FieldTypes(const DartApp& app) : app(app) {}

	void AddFunction(DartFunction& dartFn, const FunctionInstructions& code);
	void RecordTypesOfCallResults();

private:
	using Field = std::pair<DartClass*, int32_t>;

	const DartApp& app;
	std::unordered_map<const DartFunction*, std::set<const DartClass*>> createdClassesReturnedBy;
	std::unordered_map<const DartFunction*, std::set<Field>> fieldsHoldingResultOf;
};
