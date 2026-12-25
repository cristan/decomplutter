import 'package:test/test.dart';
import 'package:testapp/features/json.dart';

void main() {
  test('reads data that was saved as text', () {
    expect(jsonDecodeObject('{"appName": "LocalSend", "general": {"accept": "Accept"}}'), {'appName': 'LocalSend', 'general': {'accept': 'Accept'}});
  });
}
