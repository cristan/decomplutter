#pragma once
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

class DartApp;
class DartFunction;
class FunctionInstructions;

// Finds the parameters and results that are doubles in some call, and the static fields that some function sets to a double.
class BoxedDoubles {
public:
	explicit BoxedDoubles(const DartApp& app) : app(app) {}

	void AddFunction(DartFunction& dartFn, const FunctionInstructions& code);
	void RecordParametersAndResults();

private:
	// A parameter, by its index, or the result of the function.
	using ParameterOrResult = std::pair<DartFunction*, std::optional<int>>;

	const DartApp& app;
	std::map<ParameterOrResult, std::set<ParameterOrResult>> passedOnTo;
	std::vector<ParameterOrResult> pending;
};
