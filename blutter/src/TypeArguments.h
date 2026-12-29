#pragma once
#include "DartCode.h"
#include "DartExpression.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

class FunctionContexts;
struct SsaValue;
struct VarTypeArgument;

// The type arguments that a function call or the allocation of an object takes.
class PassedTypeArguments {
public:
	// An object also has the type arguments of its superclasses, so those of its own class start at `first`.
	PassedTypeArguments(const FunctionInstructions& code, FunctionContexts& contexts, const RegisterRead& read, size_t first, size_t count);

	// Returns such as `<T, List<R>>` with type parameters of the function or of its class, or nothing when the code can't name them.
	std::optional<std::string> Names(const ClassNameWriter& writeClassName, Consumed& consumed) const;
	// Returns where they come from, such as `<list.field_8>`, `<List<X0>> of arg0` or `<List<Y0>> of <typeArguments>`,
	// with `X` for type parameters of a class and `Y` for those of a function.
	std::optional<DartText> Origin(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const;
	std::optional<DartText> Comment(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const;
	// Returns their names, or such as `<dynamic>/* <list.field_8> */`, since Dart could infer other types without `<dynamic>`.
	std::optional<std::string> WriteForNewObject(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const;
	// Returns the value that the comment mentions, or nothing when the type arguments have names or their value isn't known.
	std::vector<SsaValue*> ReadValues() const;
	// Returns the type arguments when they are constant, otherwise the constant they are made from, such as `<T?>`, or null when there is none.
	const VarValue* ConstantSource() const;

private:
	const FunctionInstructions& code;
	FunctionContexts& contexts;
	RegisterRead read;
	size_t first;
	size_t count;
	SsaValue* value;
	const VarValue* constant;

	// Constant type arguments such as `<List<X0>>`, and what holds the ones that fill in its type parameters.
	struct UnnamedSources {
		const VarValue& constant;
		DartTypeScope scope;
		std::vector<TypeArgumentsHolder> holders;
		std::set<uint64_t> instructionAddrs;
	};
	// Returns nothing when the type arguments aren't made from constant ones.
	std::optional<UnnamedSources> unnamedSources() const;
};

struct AsyncReturnType {
	DartCode type;
	std::set<uint64_t> instructionAddrs;
};
std::optional<AsyncReturnType> ReturnTypeSetUpByInitAsyncCall(const FunctionInstructions& code, FunctionContexts& contexts, CallInstr* call);

// Returns the instructions that make the type arguments at `read` from those of `object`, or nothing when they are made otherwise.
std::optional<std::set<uint64_t>> InstructionsInstantiatingFromObject(const FunctionInstructions& code, const RegisterRead& read, const SsaValue* object);

struct InstantiatedTypeArgument {
	// The type before the code fills in its type parameters, such as `List<Y0>`.
	const DartAbstractType& type;
	uint64_t callAddr;
	std::set<uint64_t> instructionAddrs;
};
// Returns nothing when the value doesn't hold type arguments made from constant ones.
std::optional<InstantiatedTypeArgument> TypeArgumentInstantiatedAt(const FunctionInstructions& code, const SsaValue* value, size_t index);

// Returns nothing when the object's class isn't generic.
std::optional<PassedTypeArguments> TypeArgumentsOfObjectAllocatedAt(const FunctionInstructions& code, FunctionContexts& contexts, uint64_t addr, const DartClass& cls);

// Returns DartClass::TypeArgumentsOfObjects for the class of `this`, or null when there is no `this` or the function's name, and with it its class, is a guess.
const DartTypeArguments* TypeArgumentsOfThis(const FunctionInstructions& code, const FunctionContexts& contexts);

// Returns whether the value holds the type arguments of the function, or of the one around a closure.
// Adds the instructions that read them to `instructionAddrs`.
bool HoldsOwnTypeArguments(const FunctionInstructions& code, const SsaValue* value, std::set<uint64_t>& instructionAddrs);

// They can only be written when `typeArguments` holds the function's own type arguments. Otherwise they only hide those of the class.
void AddTypeParametersOfFunction(DartTypeScope& scope, const FunctionInstructions& code, const SsaValue* typeArguments, std::set<uint64_t>& instructionAddrs);

// Returns the bounds that the function uses when it is called without type arguments, or null when its code has none.
const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code);

// Returns all type arguments of the function, such as `<T, R>`, or `typeArguments` without known names. Returns nothing for other values.
std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, Consumed& consumed);
