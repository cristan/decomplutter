#pragma once
#include "SourceValues.h"

namespace source {

// Returns what the code of a value does, or nothing when that isn't known.
std::optional<InlinedMember::Part> partOf(const Value& value);

SourceClass::Parameter inlinedParameterOf(const Parameter& parameter, const Value& defaultValue);

}  // namespace source
