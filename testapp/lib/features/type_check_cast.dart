import 'support.dart';

@neverInline
List<int> checkedListSublist(Object? value) {
  final List<int> receiver = value as List<int>;
  return receiver.sublist(1, 3);
}

@neverInline
List<int> checkedListPhiSublist(Object? left, Object? right, bool useLeft) {
  final List<int> checkedLeft = left as List<int>;
  final List<int> checkedRight = right as List<int>;
  final List<int> receiver = useLeft ? checkedLeft : checkedRight;
  return receiver.sublist(1, 3);
}

@neverInline
int checkedListSublistThenLength(Object? value) {
  final List<int> receiver = value as List<int>;
  return receiver.sublist(1, 3).length;
}

@neverInline
int uncheckedListPhiSublistLength(Object? checked, Object? unchecked, bool useChecked) {
  final dynamic receiver = useChecked ? checked as List<int> : unchecked;
  return receiver.sublist(1, 3).length;
}

@neverInline
int nullableListSublistLength(Object? value) {
  final List<int>? receiver = value as List<int>?;
  return receiver?.sublist(1, 3).length ?? 0;
}

@neverInline
int falseListTypeTestSublistLength(Object? value) {
  if (value is List<int>) {
    return 0;
  }
  final dynamic receiver = value;
  return receiver.sublist(1, 3).length;
}

@neverInline
String falseListTypeTestToString(Object value) {
  if (value is List<int>) {
    return 'list';
  }
  return value.toString();
}

@entryPoint
void typeCheckCastDispatchEntrypoints() {
  use(checkedListSublist(unknown()));
  use(checkedListPhiSublist(unknown(), unknown(), unknown()));
  use(checkedListSublistThenLength(unknown()));
  use(uncheckedListPhiSublistLength(unknown(), unknown(), unknown()));
  use(nullableListSublistLength(unknown()));
  use(falseListTypeTestSublistLength(unknown()));
  use(falseListTypeTestToString(unknown()));
}
