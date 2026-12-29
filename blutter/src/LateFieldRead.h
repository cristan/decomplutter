#pragma once
#include <cstdint>
#include <optional>
#include <set>

class DartField;
class FunctionInstructions;
class ILInstr;
struct SsaValue;

// A read of a late field: the load of the field, the call to a stub for when the field isn't set,
// and the address where the code goes on with the field's value.
struct LateFieldRead {
	ILInstr* load;
	ILInstr* stubCall;
	uint64_t end;
};

// A read of a static field, with what sets the field first when it's late.
struct StaticFieldRead {
	const DartField* field;
	std::set<uint64_t> instructionAddrs;
};

bool RunsLateFieldInitializer(ILInstr* il);

std::optional<LateFieldRead> FindLateFieldRead(const FunctionInstructions& code, SsaValue* value);

std::optional<StaticFieldRead> FindStaticFieldRead(const FunctionInstructions& code, SsaValue* value);

// Right before the call to the stub, the code loads the field's Field object.
const DartField& FieldReadBy(const FunctionInstructions& code, const LateFieldRead& read);
