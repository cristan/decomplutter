/// Prevents the compiler from working out what a call returns, as the test would then check nothing.
/// The compiler doesn't look inside lists.
T neverConstant<T>(T value) => [value].first;
