/// Keeps a function in the app, called from outside Dart code, so the compiler doesn't know its callers.
const entryPoint = pragma('vm:entry-point', 'call');

/// Keeps a function a function of its own, also where it's called.
const neverInline = pragma('vm:never-inline');

/// Makes the code of a function part of the functions that call it.
const preferInline = pragma('vm:prefer-inline');

final _values = <Object?>[];
final _used = <Object?>[];

@entryPoint
void setUnknownValues(List<Object?> values) => _values.addAll(values);

/// Returns a value of the type a call needs, which the compiler can't know in advance.
@neverInline
T unknown<T>() => _values.removeLast() as T;

/// Keeps a result in use, so the compiler can't leave out the call that returns it.
@neverInline
void use(Object? result) => _used.add(result);
