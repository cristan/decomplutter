import 'package:test/test.dart';
import 'package:testapp/features/records_and_patterns.dart';

import 'never_constant.dart';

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

  test('writes the fields of a created record', () {
    expect(recordOfThree('LocalSend', 53317, true).toString(), '(LocalSend, 53317, true)');
    expect(recordWithNullAndNamedField('0.0.0.0', 53317, true).toString(), '(0.0.0.0, 53317, null, https: true)');
  });

  test('writes the names of the fields of a record created on two paths', () {
    expect(recordFieldsOnTwoPaths(true, 16, null), 'left: null, right: 16');
    expect(recordFieldsOnTwoPaths(false, 16, null), 'left: 16, right: null');
  });

  test('writes the names of the fields of a closure parameter', () {
    expect(recordFieldsInClosure([('0.0.0.0', 53317)]), ['0.0.0.0:53317']);
    expect(namedRecordFieldsInClosure([(ip: '0.0.0.0', port: 53317)]), ['0.0.0.0:53317']);
    expect(doubleRecordFieldsInClosure([(400.0, 500.0)]), [200000.0]);
  });

  test('uses the default multicast address when the list is null', () {
    expect(multicastAddresses(neverConstant(null)).toString(), '[(group: 224.0.0.167, port: 53317)]');
  });

  test('greets a stranger when there is no name', () {
    expect(nullCheckPattern('LocalSend'), 'Hello, LocalSend');
    expect(nullCheckPattern(null), 'Hello, stranger');
  });
}
