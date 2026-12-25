import 'package:test/test.dart';
import 'package:testapp/features/type_system.dart';

void main() {
  test('reports success or failure with its message', () {
    expect(sealedClassSwitch(Success('Finished')), 'Success: Finished');
    expect(sealedClassSwitch(Failure('The recipient has rejected the request.')), 'Failure: The recipient has rejected the request.');
  });

  test('takes the first of a list, or the fallback when it is empty', () {
    expect(genericExtension([]), 'nobody');
    expect(genericExtension(['LocalSend']), 'LocalSend');
  });

  test('tells a text from a list', () {
    expect(isCheck('LocalSend'), true);
    expect(isCheck(['LocalSend']), false);
  });
}
