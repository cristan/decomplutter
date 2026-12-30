import 'classes.dart';
import 'collections.dart';
import 'fields.dart';
import 'support.dart';

@neverInline
int? nullableReturn(bool present) => present ? 1 : null;

@neverInline
bool isNull(String? text) => text == null;

@neverInline
int nullCheckWithEarlyReturn(String? text) {
  if (text == null) {
    return 0;
  }
  return text.length;
}

@neverInline
int? nullAwareAccess(String? text) => text?.length;

@neverInline
String? nullAwareMethodCall(String? text) => text?.toUpperCase();

@neverInline
int ifNull(int? value) => value ?? 0;

@neverInline
String ifNullWithIntInText(Object? size) => 'Size: ${size ?? -1}';

@neverInline
bool nullableIntEquality(int? a, int? b) => a == b;

@neverInline
int nullAwareAccessWithIfNull(String? text) => text?.length ?? 0;

@neverInline
String ifNullWithParameter(String? value, String fallback) => value ?? fallback;

@neverInline
bool isNotEmptyOrFalse(String? text) => text?.isNotEmpty ?? false;

@neverInline
String? checkOtherValue(bool present, String? other) {
  final value = present ? 'blue' : null;
  return other != null ? value : 'other';
}

@neverInline
String? optionalFallback(String key, bool useFallback) {
  final value = key == 'a' ? 'blue' : null;
  return useFallback ? value ?? 'other' : value;
}

@neverInline
int nullAssertion(int? value) => value!;

@neverInline
String ifNullOnCallResult(Map<String, String> values, String key) => mapLookup(values, key) ?? 'none';

@neverInline
String nullAssertionOnCallResult(Map<String, String> values, String key) => mapLookup(values, key)!;

@neverInline
Object nullAssertionBeforeFieldChange(Countdown countdown) {
  final label = countdown.label!;
  countdown.label = null;
  return label;
}

@neverInline
int? nullAwareIndex(List<int>? numbers) => numbers?[0];

@neverInline
List<int> nullAwareAssignment(List<int>? numbers) {
  numbers ??= [];
  numbers.add(1);
  return numbers;
}

@neverInline
int promotionByTypeTest(Object value) {
  if (value is String) {
    return value.length;
  }
  return 0;
}

@neverInline
List<String> nullAwareElements(String? first, String second) => [?first, second];

@neverInline
Object? ifNullInConditionalExpression(bool isSet, Object? setting) => isSet ? setting ?? false : false;

@neverInline
Object? takePath(ReceivedFile file) {
  final path = file.path;
  file.path = null;
  return path;
}

@neverInline
Object? sameCallAfterNullCheck(ReceivedFile file) => takePath(file) == null ? 'none' : takePath(file);

@neverInline
String? nullAssertionAfterNullAwareAccess(ThemeDescription description) =>
    description.sentence?.isNotEmpty ?? false ? '${description.name}: ${description.sentence!}' : description.name;

@entryPoint
void exerciseNullability() {
  use(nullableReturn(unknown()));
  use(isNull(unknown()));
  use(nullCheckWithEarlyReturn(unknown()));
  use(nullAwareAccess(unknown()));
  use(nullAwareMethodCall(unknown()));
  use(ifNull(unknown()));
  use(ifNullWithIntInText(unknown()));
  use(nullableIntEquality(unknown(), unknown()));
  use(nullAwareAccessWithIfNull(unknown()));
  use(ifNullWithParameter(unknown(), unknown()));
  use(isNotEmptyOrFalse(unknown()));
  use(checkOtherValue(unknown(), unknown()));
  use(optionalFallback(unknown(), unknown()));
  use(nullAssertion(unknown()));
  use(ifNullOnCallResult(unknown(), unknown()));
  use(nullAssertionOnCallResult(unknown(), unknown()));
  use(nullAssertionBeforeFieldChange(unknown()));
  use(nullAwareIndex(unknown()));
  use(nullAwareAssignment(unknown()));
  use(promotionByTypeTest(unknown()));
  use(nullAwareElements(unknown(), unknown()));
  use(ifNullInConditionalExpression(unknown(), unknown()));
  use(sameCallAfterNullCheck(unknown()));
  use(nullAssertionAfterNullAwareAccess(unknown()));
}
