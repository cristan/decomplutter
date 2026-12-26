#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

inline std::string escapedSelectorName(const std::string& value)
{
	std::string escaped;
	for (const unsigned char ch : value) {
		switch (ch) {
		case '\\': escaped += "\\\\"; break;
		case '"': escaped += "\\\""; break;
		case '\n': escaped += "\\n"; break;
		case '\r': escaped += "\\r"; break;
		case '\t': escaped += "\\t"; break;
		default:
			if (ch < 0x20)
				escaped += "?";
			else
				escaped.push_back(static_cast<char>(ch));
		}
	}
	return escaped;
}

// Append deterministic evidence to the raw GDT expression.  The output is a
// diagnostic only and must never be consumed as a resolved call name.
inline std::string appendDispatchSelectorDiagnostic(
	std::string raw,
	std::vector<std::string> candidateNames,
	std::size_t unnamedTargets,
	std::size_t unknownTargetEntries,
	bool scanPerformed)
{
	std::ranges::sort(candidateNames);
	candidateNames.erase(std::unique(candidateNames.begin(), candidateNames.end()), candidateNames.end());
	const auto shown = std::min<std::size_t>(candidateNames.size(), 8);
	raw += "  ; selector-diagnostic candidates=[";
	for (std::size_t i = 0; i < shown; ++i) {
		if (i != 0)
			raw += ",";
		raw += "\"" + escapedSelectorName(candidateNames[i]) + "\"";
	}
	if (candidateNames.size() > shown) {
		if (shown != 0)
			raw += ",";
		raw += "...";
	}
	raw += "] unnamed-targets=" + std::to_string(unnamedTargets);
	raw += " unknown-table-entries=" + std::to_string(unknownTargetEntries);
	if (!scanPerformed)
		raw += " status=not-scanned-by-emitter";
	else if (unknownTargetEntries != 0)
		raw += " status=incomplete-unknown-table-entries";
	else if (unnamedTargets != 0)
		raw += " status=incomplete-unnamed-targets";
	else if (candidateNames.empty())
		raw += " status=no-known-candidates";
	else if (candidateNames.size() != 1)
		raw += " status=ambiguous-candidate-names";
	else
		raw += " status=single-global-name-candidate-callsite-not-proven";
	return raw;
}

struct DispatchCallsiteArgumentDiagnostic {
	std::size_t argumentCount{ 0 };
	std::size_t positionalCount{ 0 };
	std::size_t typeArgumentCount{ 0 };
	std::vector<std::string> namedArguments;
	std::vector<std::string> signatureCompatibleNames;
	std::vector<std::string> signatureUnknownNames;
	std::size_t signatureCompatibleUnnamedTargets{ 0 };
	std::size_t signatureUnknownTargets{ 0 };
	std::size_t signatureUnknownUnnamedTargets{ 0 };
	std::size_t unknownTableEntries{ 0 };
	std::string resolvedReceiverType;
	std::string resolvedMethodName;
	std::string receiverTypeUnresolvedReason;
};

// Append only call-site arity evidence. A method name remains a candidate even
// when its signature accepts the descriptor, because the receiver's runtime CID
// is not known from this static diagnostic.
inline std::string appendDispatchCallsiteArgumentDiagnostic(
	std::string raw,
	DispatchCallsiteArgumentDiagnostic info)
{
	std::ranges::sort(info.namedArguments);
	info.namedArguments.erase(std::unique(info.namedArguments.begin(), info.namedArguments.end()), info.namedArguments.end());
	std::ranges::sort(info.signatureCompatibleNames);
	info.signatureCompatibleNames.erase(std::unique(info.signatureCompatibleNames.begin(), info.signatureCompatibleNames.end()), info.signatureCompatibleNames.end());
	std::ranges::sort(info.signatureUnknownNames);
	info.signatureUnknownNames.erase(std::unique(info.signatureUnknownNames.begin(), info.signatureUnknownNames.end()), info.signatureUnknownNames.end());

	raw += "  ; callsite-args count=" + std::to_string(info.argumentCount);
	raw += " positional=" + std::to_string(info.positionalCount);
	raw += " type-args=" + std::to_string(info.typeArgumentCount);
	raw += " named=[";
	for (std::size_t i = 0; i < info.namedArguments.size(); ++i) {
		if (i != 0)
			raw += ",";
		raw += "\"" + escapedSelectorName(info.namedArguments[i]) + "\"";
	}
	raw += "] signature-compatible-candidates=[";
	for (std::size_t i = 0; i < info.signatureCompatibleNames.size(); ++i) {
		if (i != 0)
			raw += ",";
		raw += "\"" + escapedSelectorName(info.signatureCompatibleNames[i]) + "\"";
	}
	raw += "] signature-unknown-candidates=[";
	for (std::size_t i = 0; i < info.signatureUnknownNames.size(); ++i) {
		if (i != 0)
			raw += ",";
		raw += "\"" + escapedSelectorName(info.signatureUnknownNames[i]) + "\"";
	}
	raw += "] signature-compatible-unnamed=" + std::to_string(info.signatureCompatibleUnnamedTargets);
	raw += " signature-unknown=" + std::to_string(info.signatureUnknownTargets);
	raw += " signature-unknown-unnamed=" + std::to_string(info.signatureUnknownUnnamedTargets);
	raw += " unknown-table-entries=" + std::to_string(info.unknownTableEntries);
	if (!info.resolvedMethodName.empty()) {
		raw += " receiver-type-proof=\"" + escapedSelectorName(info.resolvedReceiverType) + "\"";
		raw += " resolved-method=\"" + escapedSelectorName(info.resolvedMethodName) + "\"";
		raw += " status=resolved-by-receiver-type-and-arguments";
	}
	else if (!info.receiverTypeUnresolvedReason.empty()) {
		if (info.resolvedReceiverType.empty()) {
			raw += " receiver-type-unproven=\"" + escapedSelectorName(info.receiverTypeUnresolvedReason) + "\"";
			raw += " status=receiver-type-evidence-unresolved";
		}
		else {
			raw += " receiver-type-proof=\"" + escapedSelectorName(info.resolvedReceiverType) + "\"";
			raw += " target-unresolved=\"" + escapedSelectorName(info.receiverTypeUnresolvedReason) + "\"";
			raw += " status=receiver-type-proven-target-unresolved";
		}
	}
	else {
		raw += " status=callsite-signature-evidence-unresolved";
	}
	return raw;
}
