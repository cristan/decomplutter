#pragma once

#include <stdexcept>

// A cycle has no canonical replacement. Do not silently return an
// intermediate value, even for chains longer than a typical function.
template<typename Node, typename Next>
Node* FollowReplacementChain(Node* start, Next next) {
	Node* slow = start;
	Node* fast = start;
	while (fast != nullptr) {
		auto* middle = next(fast);
		if (middle == nullptr)
			return fast;
		fast = next(middle);
		if (fast == nullptr)
			return middle;
		slow = next(slow);
		if (slow == fast)
			throw std::logic_error("SSA replacement cycle");
	}
	return nullptr;
}
