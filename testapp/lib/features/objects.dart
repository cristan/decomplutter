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
String objectToString(Object value) => value.toString();

@neverInline
int objectHashCode(Object value) => value.hashCode;

@entryPoint
void exerciseObjects() {
  use(identicalCheck(unknown(), unknown()));
  use(dynamicPropertyGet(unknown()));
  use(dynamicMethodCall(unknown()));
  use(dynamicIndex(unknown()));
  use(runtimeType(unknown()));
  use(objectToString(unknown()));
  use(objectHashCode(unknown()));
}
