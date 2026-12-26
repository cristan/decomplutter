import 'package:test/test.dart';
import 'package:testapp/features/async.dart';

void main() {
  test('gives the value that a timer sets later', () async {
    expect(await completer(53317), 53317);
  });
}
