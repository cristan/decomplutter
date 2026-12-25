import 'package:test/test.dart';
import 'package:testapp/features/closures.dart';

void main() {
  test('builds the address for an upload', () {
    expect(closureInStaticField('https', '0.0.0.0'), 'https://0.0.0.0:8080/api/localsend/v2/prepare-upload');
  });
}
