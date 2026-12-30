#pragma once
#include "SourceValues.h"

namespace source {

// Finds which public functions of the Dart SDK do the same as a call of a private one and the code around it.
class PrivateCallFinder {
public:
	explicit PrivateCallFinder(const DartSource& source) : source(source), evaluator(source) {}

	// Returns the public functions of the library whose code ends in a private call, such as `map[key] = value`, which ends in `_set`.
	std::vector<InlinedMember> MembersEndingInPrivateCalls(const Library& library);

private:
	// What a function does when its arguments meet the conditions.
	struct Path {
		std::vector<Value> conditions;
		Value result;
		// The call before the result.
		std::optional<Value> effect;

		const Value& CallOrResult() const { return effect ? *effect : result; }
	};
	struct Frame {
		const Library* library;
		const Class* cls;
		std::map<std::string, Value> variables;
		std::vector<Value> effects = {};
		std::vector<Value> valuesOfLocals = {};
	};
	struct FoundFunction {
		const Library* library;
		const Class* cls;
		const Function* function;
	};

	void AddMembersOf(std::vector<InlinedMember>& members, InlinedMember::Kind kind, const Library& library, const Class* cls, const Function& function);
	std::optional<InlinedMember> MemberFor(const Path& path, InlinedMember::Kind kind, const Library& library, const Class* cls, const Function& function, const std::vector<Parameter>& parameters) const;
	bool IsNameable(const Class& cls, const std::string& instanceMember);
	std::vector<FoundFunction> FunctionsCalledBy(const Value& call) const;
	// Returns the arguments for which the called function declares a type, with that type.
	std::vector<std::pair<Value, std::string>> TypesShownBy(const Value& call) const;

	std::vector<Path> PathsOf(const FoundFunction& function, std::map<std::string, Value> arguments);
	std::vector<Path> Paths(const std::vector<Statement>& statements, Frame frame, const std::vector<Value>& conditions);
	std::vector<Path> PathsThrough(const std::vector<Statement>& statements, Frame& frame, const std::vector<Value>& conditions);
	// Returns nothing when the code does more than a Path can hold.
	static std::vector<Path> PathsEndingIn(Value result, const Frame& frame, const std::vector<Value>& conditions);

	// These throw NotFollowed for code that they don't follow.
	Value ValueOf(const Expression& expression, Frame& frame);
	Value ValueOfConditional(const Expression& expression, Frame& frame);
	Value Calculated(const std::string& symbol, Value left, Value right) const;
	Value Named(const std::string& name, Frame& frame);
	Value Member(const Expression& expression, Frame& frame);
	Value Call(const Expression& expression, Frame& frame);
	Value CallOf(const std::string& name, Function::Accessor accessor, std::vector<Value> arguments, const Frame& frame);
	Value CallOn(const Value& object, const std::string& name, Function::Accessor accessor, std::vector<Value> arguments, const Frame& frame, const Class* cls = nullptr);
	Value CallTo(const FoundFunction& function, std::vector<Value> arguments);
	bool IsCast(const FoundFunction& function) const;
	Value Created(const Class& cls, const std::string& name, std::vector<Value> arguments, Frame& frame);

	// Returns the constant or static field that a name stands for.
	std::optional<Value> ConstantOf(const Expression& expression, const Frame& frame) const;
	// Returns the function that `owner.name` stands for when the owner is a class or an import's prefix.
	std::optional<FoundFunction> StaticFunctionOf(const std::string& owner, const std::string& name, Function::Accessor accessor, const Frame& frame) const;
	Value WithInlined(Value call);
	// Returns the results of the paths without conditions or effects, for each function that the call can run.
	std::vector<Value> BodiesOf(const Value& call);

	const DartSource& source;
	const SourceEvaluator evaluator;
	std::vector<const Function*> functionsBeingFollowed;
	// By library and class, the names of the instance members in a public supertype of the class, or of a class that uses it.
	std::map<const Library*, std::map<std::string, std::set<std::string>>> publicInstanceMembers;
};

}  // namespace source
