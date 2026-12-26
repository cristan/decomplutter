import 'package:test/test.dart';
import 'package:testapp/features/records_and_patterns.dart';

import 'hidden_from_compiler.dart';

void main() {
  test('says whether both, one or none are true', () {
    expect(switchOnRecord(true, true), 'both');
    expect(switchOnRecord(true, false), 'one');
    expect(switchOnRecord(false, true), 'one');
    expect(switchOnRecord(false, false), 'none');
  });

  test('allows a fling in all directions or in none', () {
    expect(mayFlingLTRB(true).toString(), '(true, true, true, true)');
    expect(mayFlingLTRB(false).toString(), '(false, false, false, false)');
  });

  test('uses the default multicast address when the list is null', () {
    expect(multicastAddresses(hiddenFromCompiler(null)).toString(), '[(group: 224.0.0.167, port: 53317)]');
  });

  test('greets a stranger when there is no name', () {
    expect(nullCheckPattern('LocalSend'), 'Hello, LocalSend');
    expect(nullCheckPattern(null), 'Hello, stranger');
  });
}
