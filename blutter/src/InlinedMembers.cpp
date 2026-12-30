#include "pch.h"
#include "InlinedMembers.h"
#include <algorithm>

const InlinedMember::Part* InlinedMember::PrivateCall() const {
	const auto call = object.kind == Part::Operation ? std::ranges::find(object.parts, Part::Call, &Part::kind) : object.parts.end();
	return object.kind == Part::Call ? &object : call != object.parts.end() ? &*call : nullptr;
}
