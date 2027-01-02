#include "pch.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartFunction.h"
#include "FieldStore.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "IntCalculation.h"
#include "LateFieldRead.h"
#include "ListAccess.h"
#include "Operation.h"
#include "SourceClasses.h"
#include "TypeArguments.h"
#include "VarValue.h"
#include "il.h"
#include <charconv>
#include <limits>
#include <ranges>

namespace {

class InlinedMemberCall : public Operation {
public:
	struct Argument {
		FieldValue value;
		SsaValue* readValue;
		std::function<std::optional<Expression>(const ValueWriter&, Consumed&)> write;
		// Null when it isn't known.
		const VarValue* constant = nullptr;
	};

	// The comparisons that use the result of the private call, such as those with null for `regExp.hasMatch(text)`.
	struct Comparisons {
		std::set<uint64_t> addrs;
		bool isTrueWhenEqual;
	};

	InlinedMemberCall(const InlinedMember& member, uint64_t statementAddr, SsaValue* result, std::optional<PassedTypeArguments> typeArguments, std::map<std::string, Argument> argumentOfParameter,
		std::map<const SsaValue*, std::string> fieldsOfResult, Comparisons comparisons, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, statementAddr, result, member.kind == InlinedMember::Kind::Constructor ? newObjectName(member.className)
			: callResultName(member.name, member.parameters.size() > 1 ? argumentOfParameter.at(member.parameters[1].name).constant : nullptr)),
		member(member), typeArguments(std::move(typeArguments)), argumentOfParameter(std::move(argumentOfParameter)), fieldsOfResult(std::move(fieldsOfResult)), comparisons(std::move(comparisons)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		using Kind = InlinedMember::Kind;
		std::vector<DartText> texts;
		DartText arguments;
		for (const auto* parameter : passedParameters()) {
			const auto value = argumentOfParameter.at(parameter->name).write(writeValue, consumed);
			if (!value)
				return std::nullopt;
			const bool isReceiver = member.HasReceiver() && texts.empty();
			texts.push_back(isReceiver ? operandText(*value, kPrimaryPrecedence) : value->text);
			if (!isReceiver)
				arguments += (arguments == "" ? "" : ", ") + (parameter->isNamed ? parameter->name + ": " : "") + value->text;
		}
		// Inlined, `super.reversed` is the same code as `reversed`, which can run the app's override.
		const std::string overrideComment = member.isOverriddenByApp ? " /* " + member.className + "." + member.name + " */" : "";
		if (member.kind == Kind::Operator)
			return DartCall{ texts[0] + "[" + texts[1] + "]" + (texts.size() == 3 ? " = " + texts[2] : "") + overrideComment };
		const DartText argumentPart = member.kind == Kind::Getter || member.kind == Kind::StaticGetter ? "" : "(" + arguments + ")";
		if (member.HasReceiver())
			return DartCall{ texts[0] + "." + member.name + argumentPart + overrideComment };
		if (member.className.empty())
			return DartCall{ member.name + argumentPart };
		const auto typesText = typeArguments ? typeArguments->WriteForNewObject(writeValue, writeClassName, consumed) : "";
		if (!typesText)
			return std::nullopt;
		const auto type = writeClassName(*member.cls, consumed) + *typesText;
		DartCall call{ .text = type + (member.name.empty() ? "" : "." + member.name) + argumentPart, .namedClass = member.cls };
		if (member.kind == Kind::Constructor)
			call.createdType = type;
		return call;
	}

	std::vector<SsaValue*> ReadValues() const override {
		auto values = typeArguments ? typeArguments->ReadValues() : std::vector<SsaValue*>{};
		for (const auto* parameter : passedParameters())
			if (SsaValue* value = argumentOfParameter.at(parameter->name).readValue)
				values.push_back(value);
		return values;
	}

	std::map<const SsaValue*, std::string> FieldsOfResult() const override { return fieldsOfResult; }
	bool CanMixWithAssembly() const override {
				return member.kind != InlinedMember::Kind::Operator || member.name != "[]" || member.object.text != "?:";
			}

	std::optional<bool> IsTrueWhenEqualAt(uint64_t addr) const override { return comparisons.addrs.contains(addr) ? std::optional(comparisons.isTrueWhenEqual) : std::nullopt; }

private:
	const InlinedMember& member;
	// Only used for a constructor of a generic class.
	std::optional<PassedTypeArguments> typeArguments;
	std::map<std::string, Argument> argumentOfParameter;
	std::map<const SsaValue*, std::string> fieldsOfResult;
	Comparisons comparisons;

	std::vector<const SourceClass::Parameter*> passedParameters() const {
		std::vector<const SourceClass::Parameter*> passed, omittedPositional;
		for (const auto& parameter : member.parameters) {
			const bool isDefault = !parameter.isRequired && argumentOfParameter.at(parameter.name).value.constantText == parameter.defaultValue && !parameter.defaultValue.empty();
			if (isDefault && !parameter.isNamed)
				omittedPositional.push_back(&parameter);
			if (isDefault)
				continue;
			if (!parameter.isNamed)
				std::ranges::move(std::exchange(omittedPositional, {}), std::back_inserter(passed));
			passed.push_back(&parameter);
		}
		return passed;
	}
};

// Returns the offsets of the fields in the source, the superclass's first, or nothing for a dropped field or one whose offset isn't certain.
std::optional<std::vector<std::optional<int32_t>>> offsetsOfSourceFields(const DartClass& cls) {
	if (cls.Parent() == nullptr)
		return std::vector<std::optional<int32_t>>{};
	auto offsets = offsetsOfSourceFields(*cls.Parent());
	if (!offsets || (cls.Source() == nullptr && cls.Size() == cls.Parent()->Size()))
		return offsets;
	if (cls.Source() == nullptr)
		return std::nullopt;
	offsets->insert(offsets->end(), cls.OffsetsOfSourceFields().begin(), cls.OffsetsOfSourceFields().end());
	return offsets;
}

int64_t lengthInDart(const std::string& utf8) {
	// Dart counts UTF-16 units. A character of four UTF-8 bytes takes two of them.
	return std::ranges::count_if(utf8, [](unsigned char byte) { return (byte & 0xc0) != 0x80; }) + std::ranges::count_if(utf8, [](unsigned char byte) { return byte >= 0xf0; });
}

// What an int can be, or 1 or 0 for a bool.
struct IntRange {
	int64_t first;
	int64_t last;

	bool IsKnown() const { return first == last; }
};

std::optional<IntRange> rangeOfConstant(const std::string& text) {
	if (text == "true" || text == "false")
		return IntRange{ text == "true", text == "true" };
	int64_t number = 0;
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
	return error == std::errc() && end == text.data() + text.size() ? std::optional(IntRange{ number, number }) : std::nullopt;
}

std::optional<IntRange> calculate(const std::string& symbol, const IntRange& left, const IntRange& right) {
	const auto known = [](int64_t number) { return std::optional(IntRange{ number, number }); };
	const auto whether = [&](bool holds, bool fails) { return holds || fails ? known(holds) : std::nullopt; };
	if (symbol == "<=")
		return whether(left.last <= right.first, left.first > right.last);
	if (symbol == "<")
		return whether(left.last < right.first, left.first >= right.last);
	if (symbol == ">=" || symbol == ">")
		return calculate(symbol == ">=" ? "<=" : "<", right, left);
	if (!left.IsKnown() || !right.IsKnown())
		return std::nullopt;
	if (symbol == "==" || symbol == "!=")
		return known((left.first == right.first) == (symbol == "=="));
	if (symbol == "||")
		return known(left.first != 0 || right.first != 0);
	return symbol == "+" ? known(left.first + right.first) : symbol == "-" ? known(left.first - right.first) : symbol == "&" ? known(left.first & right.first) : std::nullopt;
}

class InlinedMemberFinder {
	using Argument = InlinedMemberCall::Argument;
	using Part = InlinedMember::Part;

public:
	InlinedMemberFinder(const FunctionInstructions& code, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts, const InlinedMember& member)
		: code(code), fieldsConstructorOfClassId(fieldsConstructorOfClassId), contexts(contexts), member(member) {}

	std::unique_ptr<Operation> CallCreating(SsaValue* object) {
		if (!isObject(object, member.object) || !usesValuesOnlyInMember() || isMemberItself())
			return nullptr;
		const bool isGetter = member.kind == InlinedMember::Kind::Getter;
		if (!isGetter && !std::ranges::all_of(typeArguments, [&](const auto& types) { return code.ConstantOf(types.read) != nullptr; }))
			return nullptr;
		if (isGetter)
			addInstantiationsFromReceiver();
		if (member.nullMember)
			addReadOfNullMember();
		if (!code.RunsNothingElseBetween(instructionAddrs))
			return nullptr;
		if (!std::ranges::all_of(std::views::keys(fieldsOfResult), [&](const SsaValue* value) { return isOnlyUsedAfter(*instructionAddrs.rbegin(), value); }))
			return nullptr;
		return memberCall(*instructionAddrs.rbegin(), object);
	}

	std::unique_ptr<Operation> CallEndingIn(CallInstr* call) {
		if (member.object.text == "?:")
			return callReplacingResultOf(call);
		const bool isCompared = member.object.kind == Part::Operation;
		if (isCompared && member.object.text == "[]")
			return nullptr;
		result = member.returned == InlinedMember::Returned::FirstArgument ? code.FirstArgument(call) : code.ResultOfCallAt(call->Start());
		if (isCompared && result == nullptr)
			return nullptr;
		if (isCompared)
			comparisons = { comparisonAddrsOf(result), member.object.text == "==" };
		if (!isCall(call, *member.PrivateCall()) || (isCompared && !comparesResultWith(*std::ranges::find_if(member.object.parts, [&](const Part& part) { return &part != member.PrivateCall(); }))))
			return nullptr;
		if (!usesValuesOnlyInMember() || !meetsConditions() || isMemberItself() || !runsNothingElseDuringEffects())
			return nullptr;
		return memberCall(call->Start(), member.returned == InlinedMember::Returned::Nothing ? nullptr : result);
	}

	std::unique_ptr<Operation> CallReading(const ListAccess& access, uint64_t statementAddr, SsaValue* element, const std::set<uint64_t>& addrsOfRead) {
		const auto& index = access.index.constant;
		auto* call = code.DefinitionOf(access.array);
		if (member.object.text != "[]" || !index || member.object.parts[1].text != std::to_string(*index) || !isCall(call, member.object.parts[0]))
			return nullptr;
		instructionAddrs.insert(addrsOfRead.begin(), addrsOfRead.end());
		if (const auto* load = access.check ? LengthLoadOf(code, access.check->length, access.list.LengthOffset()) : nullptr)
			instructionAddrs.insert(load->Start());
		return code.IsOnlyUsedBy(access.array, instructionAddrs) && usesValuesOnlyInMember() && meetsConditions() && !isMemberItself() ? memberCall(statementAddr, element) : nullptr;
	}

private:
	const FunctionInstructions& code;
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId;
	FunctionContexts& contexts;
	const InlinedMember& member;
	std::set<uint64_t> instructionAddrs;
	// Those that give the same value wherever they run.
	std::set<uint64_t> calculationAddrs;
	std::vector<const SsaValue*> valuesUsedOnlyByMember;
	std::map<const SsaValue*, std::string> fieldsOfResult;
	struct TypeArguments {
		RegisterRead read;
		size_t first;
	};
	// Those of each generic object that it creates, and of each generic factory or function that it calls.
	std::vector<TypeArguments> typeArguments;
	std::map<std::string, Argument> argumentOfParameter;
	SsaValue* result = nullptr;
	InlinedMemberCall::Comparisons comparisons;

	std::unique_ptr<Operation> callReplacingResultOf(CallInstr* call) {
		const int block = code.BlockOf(call->Start());
		const auto branch = code.EqualityBranchAtEndOf(block);
		result = code.ResultOfCallAt(call->Start());
		if (!branch || result == nullptr)
			return nullptr;
		const auto& constant = member.object.parts[2];
		const auto nullGuard = constant.kind == Part::Constant && constant.text == "null" ? nullGuardAfterSentinel(block, *branch, constant) : std::nullopt;
		const bool projectsNullGuard = nullGuard.has_value();
		SsaValue* replaced = projectsNullGuard ? result : resultOrConstantWhereEqual(*branch, constant);
		comparisons.addrs.insert(branch->compare->Start());
		if (nullGuard)
			comparisons.addrs.insert(nullGuard->compare->Start());
		if (!replaced) {
			if (!nullGuard)
				return nullptr;
			replaced = result;
		}
		if ((!projectsNullGuard && comparisonAddrsOf(result) != comparisons.addrs) || !isCall(call, *member.PrivateCall()) || !isResultComparedWith(member.object.parts[1], branch->compare->Start()))
			return nullptr;
		comparisons = {};
		return usesValuesOnlyInMember() && meetsConditions() && !isMemberItself() && runsNothingElseDuringEffects() ? memberCall(call->Start(), replaced) : nullptr;
	}

	// If the sentinel and a following null check share a null successor, the
	// source ternary replaces only the sentinel comparison. Keep the null test.
	std::optional<EqualityBranch> nullGuardAfterSentinel(int block, const EqualityBranch& sentinel, const Part& constant) {
		if (constant.kind != Part::Constant || constant.text != "null")
			return std::nullopt;
		const auto& blocks = code.Cfg().Blocks();
		const auto& first = blocks[block];
		if (!first.branch || first.succs.size() != 2 || first.branch->trueTarget != sentinel.targetWhereEqual || code.BlockOf(sentinel.targetWhereEqual) != first.succs[0])
			return std::nullopt;
		const int next = first.succs[1];
		const auto guard = code.EqualityBranchAtEndOf(next);
		const auto instructions = code.InstructionsIn(next);
		if (!guard || guard->targetWhereEqual != sentinel.targetWhereEqual || blocks[next].preds != std::vector{ block }
			|| instructions.size() != 2 || instructions[0]->Kind() != ILInstr::Compare || instructions[1]->Kind() != ILInstr::ConditionalBranch
			|| guard->compare != instructions[0].get() || !guard->compare->rhs.IsNull()
			|| code.ValueReadAt(guard->compare->Start(), guard->compare->lhs.reg) != result)
			return std::nullopt;
		comparisons.addrs.insert(guard->compare->Start());
		instructionAddrs.insert({ sentinel.compare->Start(), first.branch->terminatorAddr });
		return guard;
	}

	SsaValue* resultOrConstantWhereEqual(const EqualityBranch& branch, const Part& constant) const {
		const auto& blocks = code.Cfg().Blocks();
		const int equalBlock = code.BlockOf(branch.targetWhereEqual);
		if (blocks[equalBlock].preds != std::vector{ code.BlockOf(branch.compare->Start()) } || blocks[equalBlock].succs.size() != 1)
			return nullptr;
		const auto isConstant = [&](const SsaValue* value) {
			return value->kind == SsaValue::Def && code.BlockOf(value->defAddr) == equalBlock && sourceConstantText(code.LoadedConstant(value), fieldsConstructorOfClassId) == constant.text;
		};
		const auto joined = std::ranges::find_if(result->users, [&](const SsaValue* user) {
			return user->replacedBy == nullptr && user->operands.size() == 2 && user->block == blocks[equalBlock].succs[0] && std::ranges::any_of(user->operands, isConstant);
		});
		return joined != result->users.end() ? *joined : nullptr;
	}

	bool usesValuesOnlyInMember() const {
		return std::ranges::all_of(valuesUsedOnlyByMember, [&](const SsaValue* value) { return code.IsOnlyUsedBy(value, instructionAddrs); });
	}

	bool runsNothingElseDuringEffects() const {
		std::set<uint64_t> addrs;
		std::ranges::set_difference(instructionAddrs, calculationAddrs, std::inserter(addrs, addrs.end()));
		return addrs.size() == 1 || code.RunsNothingElseBetween(addrs);
	}

	bool meetsConditions() const {
		const auto receiver = argumentOfParameter.find("this");
		if (receiver != argumentOfParameter.end() && receiver->second.value.constantText == "null")
			return false;
		return std::ranges::all_of(member.conditions, [&](const Part& condition) {
			const auto holds = rangeOf(condition);
			return holds && holds->IsKnown() && holds->first != 0;
		});
	}

	std::unique_ptr<Operation> memberCall(uint64_t statementAddr, SsaValue* value) {
		const bool takesTypes = member.kind == InlinedMember::Kind::Constructor && member.cls->NumTypeParameters() != 0;
		if (takesTypes && (typeArguments.empty() || !std::ranges::all_of(typeArguments, [&](const auto& types) { return readSameValue(types.read, typeArguments.front().read); })))
			return nullptr;
		if (!std::ranges::all_of(member.parameters, [&](const auto& parameter) { return argumentOfParameter.contains(parameter.name); }))
			return nullptr;
		auto passedTypes = takesTypes ? std::optional(PassedTypeArguments(code, contexts, typeArguments.front().read, typeArguments.front().first, member.cls->NumTypeParameters())) : std::nullopt;
		return std::make_unique<InlinedMemberCall>(member, statementAddr, value, std::move(passedTypes), std::move(argumentOfParameter), std::move(fieldsOfResult), std::move(comparisons), instructionAddrs);
	}

	bool readSameValue(const RegisterRead& read, const RegisterRead& other) const {
		const auto *constant = code.ConstantOf(read), *otherConstant = code.ConstantOf(other);
		return constant != nullptr && otherConstant != nullptr ? constant->ToString() == otherConstant->ToString() : code.ValueOf(read) != nullptr && code.ValueOf(read) == code.ValueOf(other);
	}

	bool isObject(const SsaValue* value, const Part& part) {
		ILInstr* allocation = code.DefinitionOf(value);
		if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != part.cls->Id())
			return false;
		const auto initialized = code.ObjectAllocatedBy(static_cast<CallInstr*>(allocation));
		const auto offsets = offsetsOfSourceFields(*part.cls);
		if (initialized.HasFieldOnlySetLater() || !offsets || offsets->size() != part.parts.size())
			return false;
		if (part.cls->NumTypeParameters() != 0)
			typeArguments.push_back({ { allocation->Start(), A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg } }, part.cls->FirstTypeParameterIndex() });
		instructionAddrs.insert(initialized.instructionAddrs.begin(), initialized.instructionAddrs.end());
		std::map<int32_t, FieldStore> storeOfField;
		for (const auto& [offset, store] : initialized.storeOfField)
			storeOfField[offset] = { store->Start(), store->valReg, code.ValueReadAt(store->Start(), store->valReg), code.ConstantIntStoredBy(*store) };
		auto valueOfField = fieldValuesOf(code, *part.cls, storeOfField, fieldsConstructorOfClassId);
		for (size_t i = 0; i < offsets->size(); ++i) {
			const auto offset = (*offsets)[i];
			// The compiler drops a field that always holds the same value, and the offset of another can be uncertain.
			if (!offset && part.parts[i].kind != Part::Constant)
				return false;
			if (!offset)
				continue;
			const auto store = storeOfField.find(*offset);
			const auto write = [store = store != storeOfField.end() ? std::optional(store->second) : std::nullopt, offset = *offset, cls = part.cls](const ValueWriter& writeValue, Consumed& consumed) {
				return store ? storedValue(*cls, offset, *store, writeValue, consumed) : literal("null");
			};
			const auto stored = valueOfField.extract(*offset);
			if (!isValue({ stored.empty() ? FieldValue{ "null", nullptr } : stored.mapped(), store != storeOfField.end() ? store->second.value : nullptr, write }, part.parts[i]))
				return false;
		}
		return std::ranges::all_of(valueOfField, [](const auto& unexplained) { return unexplained.second.constantText == "null"; });
	}

	bool isValue(const Argument& argument, const Part& part) {
		if (part.kind == Part::Argument)
			return argumentOfParameter.try_emplace(part.text, argument).first->second.value.Equals(argument.value);
		if (part.kind == Part::Constant)
			return argument.value.constantText == part.text;
		if (part.kind == Part::Alternatives)
			return std::ranges::any_of(part.parts, [&](const Part& alternative) {
				const auto before = std::tuple(instructionAddrs, valuesUsedOnlyByMember, typeArguments, argumentOfParameter);
				const bool isMatch = isValue(argument, alternative);
				if (!isMatch)
					std::tie(instructionAddrs, valuesUsedOnlyByMember, typeArguments, argumentOfParameter) = before;
				return isMatch;
			});
		if (part.kind == Part::Operation && !argument.value.constantText.empty())
			return isKnownToBe(part, argument.value.constantText);
		if (argument.readValue == nullptr)
			return false;
		if (part.kind == Part::Operation)
			return isCalculated(argument.readValue, part);
		if (part.kind == Part::StaticField) {
			auto read = FindStaticFieldRead(code, argument.readValue);
			if (!read || &read->field->cls != part.cls || read->field->Name() != part.member.name)
				return false;
			if (code.IsOnlyUsedBy(argument.readValue, instructionAddrs))
				instructionAddrs.merge(read->instructionAddrs);
			return true;
		}
		if (part.kind == Part::Object && !part.fieldName.empty())
			fieldsOfResult.emplace(argument.readValue, part.fieldName);
		else if (argument.readValue != result)
			valuesUsedOnlyByMember.push_back(argument.readValue);
		return part.kind == Part::Object ? isObject(argument.readValue, part) : isResultOfCall(argument.readValue, part);
	}

	bool isResultOfCall(SsaValue* value, const Part& part) {
		SsaValue* returned = code.WithoutIntConversion(value);
		if (!isCall(code.DefinitionOf(returned), part))
			return false;
		instructionAddrs.insert(value->defAddr);
		if (returned != value)
			valuesUsedOnlyByMember.push_back(returned);
		return true;
	}

	static bool isNamed(const DartClass& cls, const std::string& name) {
		return name.empty() ? cls.IsTopClass() : cls.Name() == name || cls.Name().ends_with("&" + name);
	}

	bool runs(ILInstr* call, const InlinedMember::StaticMember& function) const {
		if (function.libraryUrl.empty() && call != nullptr && call->Kind() == ILInstr::GdtCall)
			return std::ranges::any_of(std::views::keys(code.App().DispatchTable().MembersAt(static_cast<const GdtCallInstr*>(call)->Offset())), [&](const auto& called) { return called.name == function.name; });
		const auto* callee = calledFunction(call);
		if (callee == nullptr || !callee->HasFunctionObject() || callee->Name() != function.name)
			return false;
		if (function.libraryUrl.empty())
			return true;
		// Several classes can declare a method that the source calls.
		auto classNames = std::views::split(function.className, ' ') | std::views::transform([](const auto& name) { return std::string(name.begin(), name.end()); });
		return callee->Class().Library().url == function.libraryUrl
			&& (function.className.empty() ? callee->Class().IsTopClass() : std::ranges::any_of(classNames, [&](const std::string& name) { return isNamed(callee->Class(), name); }));
	}

	bool isCall(ILInstr* call, const Part& part) {
		if (!runs(call, part.member))
			return false;
		instructionAddrs.insert(call->Start());
		auto* callee = calledFunction(call);
		const bool hasTypeArgumentsInSlot = code.SlotOfTypeArguments(call).has_value();
		const bool isFactory = callee != nullptr && dart::Function::Handle(callee->Ptr()).IsFactory();
		if (const auto read = isFactory || hasTypeArgumentsInSlot ? code.ReadOfFactoryTypeArguments(call) : std::nullopt; read && (!isFactory || callee->Class().NumTypeParameters() != 0))
			typeArguments.push_back({ *read, hasTypeArgumentsInSlot ? 0 : callee->Class().FirstTypeParameterIndex() });
		if (callee != nullptr && callee->ArgumentsFromCallers().maxInFpuRegisters != 0)
			return false;
		const int firstIndex = isFactory && !hasTypeArgumentsInSlot ? (int)dart::Function::Handle(callee->Ptr()).NumImplicitParameters() : 0;
		const auto indexOfNamed = indexesOfNamedArguments(call);
		std::vector<std::pair<int, const Part*>> passed;
		for (const auto& argument : part.parts) {
			const auto named = argument.kind == Part::NamedArgument ? indexOfNamed.find(argument.text) : indexOfNamed.end();
			passed.push_back({ named != indexOfNamed.end() ? named->second : firstIndex + (int)passed.size(), &argument });
		}
		// The other arguments can be calculated from the ones that are parameters of the member.
		std::ranges::stable_partition(passed, [](const auto& argument) { return argument.second->kind == Part::Argument; });
		return std::ranges::all_of(passed, [&](const auto& argument) {
			const auto& [index, value] = argument;
			// The compiler leaves out an argument for which all calls pass the same constant.
			if (value->kind == Part::NamedArgument && value->parts[0].kind == Part::Constant && !isPassed(call, index))
				return true;
			const auto& passedPart = value->kind == Part::NamedArgument ? value->parts[0] : *value;
			// A source wrapper can append positional constants that the compiler omits at the private call.
			if (&part == member.PrivateCall() && index >= (int)member.parameters.size() && passedPart.kind == Part::Constant && !isPassed(call, index)
				&& std::ranges::none_of(member.parameters, &SourceClass::Parameter::isNamed))
				return true;
			const auto read = code.ReadOfArgument(call, index);
			if (read && passedPart.kind != Part::Argument)
				instructionAddrs.insert(read->addr);
			const auto found = read ? argumentAt(*read, isUnboxedInt(call, *read, passedPart)) : std::nullopt;
			return found && isValue(*found, passedPart);
		});
	}

	std::map<std::string, int> indexesOfNamedArguments(const ILInstr* call) const {
		std::map<std::string, int> indexOf;
		if (const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(call)); !descriptor.IsNull()) {
			const dart::ArgumentsDescriptor arguments(descriptor);
			for (intptr_t i = 0; i < arguments.NamedCount(); ++i)
				indexOf[dart::String::Handle(arguments.NameAt(i)).ToCString()] = (int)arguments.PositionAt(i);
		}
		return indexOf;
	}

	bool isPassed(ILInstr* call, int index) const {
		if (const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(call)); !descriptor.IsNull())
			return index < dart::ArgumentsDescriptor(descriptor).Count();
		if (const auto slot = code.SlotOfFirstStackArgument(call))
			return index <= *slot;
		auto* callee = calledFunction(call);
		return callee == nullptr || index < (int)callee->ArgumentsFromCallers().maxInCpuRegisters;
	}

	std::optional<bool> isUnboxedInt(ILInstr* call, const RegisterRead& read, const Part& part) const {
		auto* callee = calledFunction(call);
		const bool isInRegister = read.addr == call->Start();
		if (const auto isUnboxed = callee != nullptr && isInRegister ? callee->ArgumentsFromCallers().intEvidence[(int)read.reg].IsUnboxed() : std::nullopt)
			return isUnboxed;
		const auto parameter = std::ranges::find(member.parameters, part.text, &SourceClass::Parameter::name);
		return part.kind == Part::Argument && parameter != member.parameters.end() && !parameter->isInt ? std::optional(false) : std::nullopt;
	}

	// Returns nothing for an even number other than 0 when it isn't known whether it is the int itself or a Smi, twice the int.
	std::optional<Argument> argumentAt(const RegisterRead& read, std::optional<bool> isUnboxedInt) const {
		const auto* constant = code.ConstantOf(read);
		if (const auto number = Immediate(constant)) {
			const bool isOdd = *number % 2 != 0;
			if (!isOdd && *number != 0 && !isUnboxedInt)
				return std::nullopt;
			const auto text = std::to_string(isOdd || isUnboxedInt == true ? *number : *number >> dart::kSmiTagSize);
			return Argument{ { text, nullptr }, nullptr, [text](const ValueWriter&, Consumed&) { return std::optional(literal(text)); }, constant };
		}
		SsaValue* value = code.ValueOf(read);
		const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
		const bool isMadeSmi = definition != nullptr && MayMakeSmi(definition);
		const auto written = isMadeSmi ? RegisterRead{ (uint64_t)definition->Start(), static_cast<const BinaryOpInstr*>(definition)->lhs.reg } : read;
		const auto write = [written](const ValueWriter& writeValue, Consumed& consumed) { return writeValue(written.addr, written.reg, consumed); };
		auto constantText = sourceConstantText(constant, fieldsConstructorOfClassId);
		if (constantText.empty() && constant != nullptr)
			constantText = constant->ToString();
		return Argument{ { constantText, value }, value, write, constant };
	}

	std::optional<IntRange> rangeOf(const Part& part) const {
		if (part.kind == Part::Constant)
			return rangeOfConstant(part.text);
		const auto argumentOf = [&](const Part& parameter) {
			const auto argument = parameter.kind == Part::Argument ? argumentOfParameter.find(parameter.text) : argumentOfParameter.end();
			return argument != argumentOfParameter.end() ? &argument->second : nullptr;
		};
		if (const auto* argument = argumentOf(part))
			return rangeOfConstant(argument->value.constantText);
		if (part.kind != Part::Operation)
			return std::nullopt;
		if (part.text == "length") {
			const auto* argument = argumentOf(part.parts[0]);
			const auto* constant = argument != nullptr ? argument->constant : nullptr;
			if (constant == nullptr || constant->RawTypeId() != dart::kStringCid)
				return IntRange{ 0, std::numeric_limits<int64_t>::max() };
			const int64_t length = lengthInDart(static_cast<const VarString*>(constant)->str);
			return IntRange{ length, length };
		}
		std::vector<std::optional<IntRange>> operands;
		std::ranges::transform(part.parts, std::back_inserter(operands), [&](const Part& operand) { return rangeOf(operand); });
		if (part.text == "!" && operands[0] && operands[0]->IsKnown())
			return IntRange{ operands[0]->first == 0, operands[0]->first == 0 };
		return operands.size() == 2 && operands[0] && operands[1] ? calculate(part.text, *operands[0], *operands[1]) : std::nullopt;
	}

	bool isKnownToBe(const Part& part, const std::string& constantText) const {
		const auto range = rangeOf(part);
		return range && range->IsKnown() && constantText == std::to_string(range->first);
	}

	bool isOnlyUsedByMember(const SsaValue* value) const {
		auto addrs = instructionAddrs;
		addrs.insert(comparisons.addrs.begin(), comparisons.addrs.end());
		for (const auto& [callAddr, reg] : code.Reaching().possibleLeftovers)
			if (code.Reaching().registerAtCall.at({ callAddr, reg }) == value)
				addrs.insert(callAddr);
		return code.IsOnlyUsedBy(value, addrs);
	}

	void addDefinition(const SsaValue* value) {
		if (isOnlyUsedByMember(value))
			instructionAddrs.insert(value->defAddr);
	}

	bool isCalculated(SsaValue* value, const Part& part) {
		addDefinition(value);
		SsaValue* number = code.WithoutIntConversion(value);
		addDefinition(number);
		const auto* lengthLoad = part.text == "length" ? code.FieldLoadOf(number) : nullptr;
		const bool canChange = part.text == "field" || (lengthLoad != nullptr && (int32_t)lengthLoad->offset + dart::kHeapObjectTag != dart::String::length_offset());
		if (!canChange)
			calculationAddrs.insert({ value->defAddr, number->defAddr });
		if (part.text == "length" || part.text == "field") {
			auto* load = code.FieldLoadOf(number);
			const auto object = load != nullptr && (part.text == "field" || code.ReadsLength(*load)) ? argumentAt({ (uint64_t)load->Start(), load->objReg }, std::nullopt) : std::nullopt;
			return object && isValue(*object, part.parts[0]);
		}
		const auto calculationOf = [&](const SsaValue* calculated) {
			ILInstr* definition = calculated != nullptr ? code.DefinitionOf(calculated) : nullptr;
			return definition != nullptr && definition->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(definition) : nullptr;
		};
		const auto* calculation = calculationOf(number);
		if (calculation != nullptr && MayMakeSmi(calculation)) {
			number = code.ValueReadAt(calculation->Start(), calculation->lhs.reg);
			calculation = calculationOf(number);
			if (calculation != nullptr) {
				addDefinition(number);
				calculationAddrs.insert(number->defAddr);
			}
		}
		static const std::map<std::string, BinaryOpInstr::Op> operators{ { "+", BinaryOpInstr::Op::Add }, { "-", BinaryOpInstr::Op::Sub }, { "&", BinaryOpInstr::Op::And } };
		const auto op = operators.find(part.text);
		return calculation != nullptr && op != operators.end() && calculation->op == op->second && isOperand(*calculation, calculation->lhs, part.parts[0]) && isOperand(*calculation, calculation->rhs, part.parts[1]);
	}

	bool isOperand(const BinaryOpInstr& calculation, const CompareInstr::Operand& operand, const Part& part) {
		if (operand.kind == CompareInstr::Operand::Imm)
			return isKnownToBe(part, std::to_string(operand.imm));
		const auto argument = argumentAt({ (uint64_t)calculation.Start(), operand.reg }, true);
		return argument && isValue(*argument, part);
	}

	std::set<uint64_t> comparisonAddrsOf(const SsaValue* value) const {
		std::set<uint64_t> addrs;
		for (const auto* il : code.All())
			if (const auto* compare = il->Kind() == ILInstr::Compare ? static_cast<const CompareInstr*>(il) : nullptr; compare != nullptr && (compare->op == CompareInstr::Op::Cmp || compare->op == CompareInstr::Op::Identical))
				if (compare->rhs.kind == CompareInstr::Operand::Reg && (code.ValueReadAt(compare->Start(), compare->lhs.reg) == value || code.ValueReadAt(compare->Start(), compare->rhs.reg) == value))
					addrs.insert(compare->Start());
		return addrs;
	}

	bool comparesResultWith(const Part& part) {
		std::set<uint64_t> readComparisons;
		for (const auto* il : code.All()) {
			const auto* branch = il->Kind() == ILInstr::ConditionalBranch ? static_cast<const ConditionalBranchInstr*>(il) : nullptr;
			const bool jumpsToNextInstruction = branch != nullptr && branch->trueTarget == branch->falseTarget;
			if (const auto* compare = code.ReadsFlags(il) && !jumpsToNextInstruction ? code.CompareReadBy(il) : nullptr)
				readComparisons.insert(compare->Start());
		}
		return !comparisons.addrs.empty() && std::ranges::includes(readComparisons, comparisons.addrs) && code.IsOnlyUsedBy(result, comparisons.addrs) && std::ranges::all_of(comparisons.addrs, [&](uint64_t addr) { return isResultComparedWith(part, addr); });
	}

	bool isResultComparedWith(const Part& part, uint64_t compareAddr) {
		const auto* compare = static_cast<const CompareInstr*>(code.InstructionAt(compareAddr));
		const auto other = argumentAt({ compareAddr, code.ValueReadAt(compareAddr, compare->lhs.reg) == result ? compare->rhs.reg : compare->lhs.reg }, std::nullopt);
		return other && isValue(*other, part);
	}

	bool isOnlyUsedAfter(uint64_t addr, const SsaValue* value) const {
		const auto isUsedBefore = [&](const auto& use) { return use.second == value && !instructionAddrs.contains(use.first.first) && !code.AlwaysRunsBefore(addr, use.first.first); };
		const auto isJoinedBefore = [&](const SsaValue* joined) {
			const auto ends = code.Cfg().EndsOfPathsInto(joined->block);
			for (size_t i = 0; i < ends.size(); ++i)
				if (finalReplacement(joined->operands[i]) == value && !code.AlwaysRunsBefore(addr, ends[i]))
					return true;
			return false;
		};
		return std::ranges::none_of(code.Reaching().useOf, isUsedBefore) && std::ranges::none_of(code.Reaching().registerAtCall, isUsedBefore)
			&& std::ranges::all_of(value->users, [&](const SsaValue* user) { return user->replacedBy != nullptr || (user->kind == SsaValue::Phi && !isJoinedBefore(user)); });
	}

	bool isMemberItself() const {
		const auto name = member.kind != InlinedMember::Kind::Constructor ? member.name : member.className + (member.name.empty() ? "" : "." + member.name);
		if (code.Function().Name() != name || !member.HasReceiver())
			return code.Function().Name() == name && isNamed(code.Function().Class(), member.className);
		const auto receiver = argumentOfParameter.find("this");
		return receiver != argumentOfParameter.end() && receiver->second.readValue != nullptr && contexts.IsThis(receiver->second.readValue);
	}

	// A getter such as `values` gives its result type arguments made from the receiver's, which calling it implies.
	void addInstantiationsFromReceiver() {
		const SsaValue* receiver = argumentOfParameter.at("this").readValue;
		for (const auto& types : typeArguments)
			if (auto addrs = InstructionsInstantiatingFromObject(code, types.read, receiver))
				instructionAddrs.merge(*addrs);
	}

	// There is no such call when the compiler inlined the read or left it out.
	void addReadOfNullMember() {
		ILInstr* lastCall = nullptr;
		for (const auto& il : code.InstructionsIn(code.BlockOf(*instructionAddrs.begin())))
			if (il->Start() < *instructionAddrs.begin() && callsOrStoresField(il.get()))
				lastCall = il.get();
		const auto* callee = calledFunction(lastCall);
		if (callee != nullptr && callee->Class().Name() == member.nullMember->className && callee->Name() == member.nullMember->name && callee->Class().Library().url == member.nullMember->libraryUrl
			&& code.IsOnlyUsedBy(code.ResultOfCallAt(lastCall->Start()), instructionAddrs))
			instructionAddrs.insert(lastCall->Start());
	}
};

}  // namespace

std::unique_ptr<Operation> FindInlinedMemberCall(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	const auto* cls = code.ClassOfObjectCreatedBy(call);
	if (cls == nullptr)
		return nullptr;
	const InlinedMember* member = nullptr;
	std::unique_ptr<Operation> inlinedCall;
	for (const auto& candidate : code.App().InlinedMembersCreating(*cls)) {
		auto found = InlinedMemberFinder(code, fieldsConstructorOfClassId, contexts, candidate).CallCreating(code.ResultOfCallAt(call->Start()));
		if (found == nullptr)
			continue;
		if (member != nullptr && (member->name != candidate.name || (candidate.kind == InlinedMember::Kind::Constructor && member->className != candidate.className)))
			return nullptr;
		if (member == nullptr || candidate.isOverriddenByApp) {
			member = &candidate;
			inlinedCall = std::move(found);
		}
	}
	return inlinedCall;
}

namespace {

// Prefers a member without a receiver, because no class can override it.
// Returns null when several different ones fit.
std::unique_ptr<Operation> onlyFittingMember(const std::vector<InlinedMember>& candidates, const std::function<std::unique_ptr<Operation>(const InlinedMember&)>& find) {
	for (const bool hasReceiver : { false, true }) {
		const InlinedMember* member = nullptr;
		std::unique_ptr<Operation> call;
		for (const auto& candidate : candidates) {
			auto found = candidate.HasReceiver() == hasReceiver ? find(candidate) : nullptr;
			if (found == nullptr)
				continue;
			if (member != nullptr && (member->name != candidate.name || (!hasReceiver && member->className != candidate.className)))
				return nullptr;
			if (member == nullptr || candidate.isOverriddenByApp) {
				member = &candidate;
				call = std::move(found);
			}
		}
		if (call != nullptr)
			return call;
	}
	return nullptr;
}

}  // namespace

std::unique_ptr<Operation> FindInlinedMemberEndingIn(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	const auto* callee = calledFunction(call);
	return callee != nullptr ? onlyFittingMember(code.App().InlinedMembersCalling(callee->Name()), [&](const InlinedMember& candidate) {
		return InlinedMemberFinder(code, fieldsConstructorOfClassId, contexts, candidate).CallEndingIn(call);
	}) : nullptr;
}

std::unique_ptr<Operation> FindInlinedMemberReading(const FunctionInstructions& code, const ListAccess& access, uint64_t statementAddr, SsaValue* element, const std::set<uint64_t>& instructionAddrs,
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	const auto* callee = access.array != nullptr ? calledFunction(code.DefinitionOf(access.array)) : nullptr;
	return callee != nullptr ? onlyFittingMember(code.App().InlinedMembersCalling(callee->Name()), [&](const InlinedMember& candidate) {
		return InlinedMemberFinder(code, fieldsConstructorOfClassId, contexts, candidate).CallReading(access, statementAddr, element, instructionAddrs);
	}) : nullptr;
}
