#pragma once
#include <compare>
#include <string>

class DartLibrary;

// An import such as `import 'strings_ar.g.dart' deferred as l_ar;`.
struct DeferredImport {
	std::string prefix;
	const DartLibrary* library;

	auto operator<=>(const DeferredImport&) const = default;
};
