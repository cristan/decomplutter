import 'package:test/test.dart';
import 'package:testapp/features/records_and_patterns.dart';

void main() {
  test('says whether both, one or none are true', () {
    expect(switchOnRecord(true, true), 'both');
    expect(switchOnRecord(true, false), 'one');
    expect(switchOnRecord(false, true), 'one');
    expect(switchOnRecord(false, false), 'none');
  });

  test('greets a stranger when there is no name', () {
    expect(nullCheckPattern('LocalSend'), 'Hello, LocalSend');
    expect(nullCheckPattern(null), 'Hello, stranger');
  });
}
