#pragma once
#include <cstdint>
#include <optional>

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

bool RunsLateFieldInitializer(ILInstr* il);

std::optional<LateFieldRead> FindLateFieldRead(const FunctionInstructions& code, SsaValue* value);

// Right before the call to the stub, the code loads the field's Field object.
const DartField& FieldReadBy(const FunctionInstructions& code, const LateFieldRead& read);
