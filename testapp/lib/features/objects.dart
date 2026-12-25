import 'support.dart';

@neverInline
bool identicalCheck(Object a, Object b) => identical(a, b);

@neverInline
int dynamicPropertyGet(dynamic value) => value.length;

@neverInline
dynamic dynamicMethodCall(dynamic value) => value.toUpperCase();

@neverInline
dynamic dynamicIndex(dynamic value) => value[0];

@neverInline
Type runtimeType(Object value) => value.runtimeType;

@neverInline
bool runtimeTypeComparison(Object value) => value.runtimeType == List<String>;

@neverInline
String objectToString(Object value) => value.toString();

@neverInline
bool callAfterCallInBranch(Object value, bool isUsed) {
  if (isUsed) {
    use(value);
  }
  return hasEmptyText(value);
}

@neverInline
bool hasEmptyText(Object value) => value.toString().isEmpty;

class _Unchanged {
  const _Unchanged();
}

const unchanged = _Unchanged();

@neverInline
bool symbolComparison(Symbol field) => field == #alias;

@neverInline
int objectHashCode(Object value) => value.hashCode;

@entryPoint
void exerciseObjects() {
  use(identicalCheck(unknown(), unknown()));
  use(dynamicPropertyGet(unknown()));
  use(dynamicMethodCall(unknown()));
  use(dynamicIndex(unknown()));
  use(runtimeType(unknown()));
  use(runtimeTypeComparison(unknown()));
  use(objectToString(unknown()));
  use(callAfterCallInBranch(unknown(), unknown()));
  use(symbolComparison(unknown()));
  use(objectHashCode(unknown()));
}
