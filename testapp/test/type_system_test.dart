import 'dart:io';

import 'package:test/test.dart';
import 'package:testapp/features/type_system.dart';

void main() {
  test('tells an error of a web request from other errors', () {
    expect(isHttpError(const HttpException('404')), true);
    expect(isHttpError(const FormatException('404')), false);
    expect(isHttpError(null), false);
  });

  test('reports success or failure with its message', () {
    expect(sealedClassSwitch(Success('Finished')), 'Success: Finished');
    expect(sealedClassSwitch(Failure('The recipient has rejected the request.')), 'Failure: The recipient has rejected the request.');
  });

  test('takes the first of a list, or the fallback when it is empty', () {
    expect(genericExtension([]), 'nobody');
    expect(genericExtension(['LocalSend']), 'LocalSend');
  });

  test('shows a side of zero as 0.0', () {
    expect(constantWithZeroDouble(false, 0.5), 'Side: 0.0');
    expect(constantWithZeroDouble(true, 0.5), 'Side: 0.5');
  });

  test('tells a text from a list', () {
    expect(isCheck('LocalSend'), true);
    expect(isCheck(['LocalSend']), false);
  });

  test('has a different icon for each kind of file', () {
    expect([shortMethodsOfSubclasses(Medium()), shortMethodsOfSubclasses(Photo()), shortMethodsOfSubclasses(Panorama())], ['file', 'image', 'wide image']);
  });

  test('tells whether a label has more than five letters', () {
    expect([readOfGenericField(Labeled('DCIM')), readOfGenericField(Labeled('Music')), readOfGenericField(Labeled('Documents'))], [false, false, true]);
  });

  test('shows the size of a file in kilobytes', () {
    expect(extensionGetterOnInt(599), '0.6 KB');
    expect(extensionGetterOnInt(443), '0.4 KB');
    expect(extensionGetterOnInt(44620095), '44620.1 KB');
  });
}
