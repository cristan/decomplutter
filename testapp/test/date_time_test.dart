import 'package:test/test.dart';
import 'package:testapp/features/date_time.dart';

void main() {
  test('writes a date as text', () {
    expect(isoString(DateTime.parse('2026-12-04 15:16:04 -0800')), '2026-12-04T23:16:04.000Z');
  });

  test('leaves a time that is already in UTC unchanged', () {
    expect(isoString(toUtc(DateTime.parse('2026-12-04T23:16:04.000Z'))), '2026-12-04T23:16:04.000Z');
  });

  test('tells which of two dates comes first', () {
    expect(isBefore(DateTime.parse('2026-12-04'), DateTime.parse('2026-12-26')), true);
    expect(isBefore(DateTime.parse('2026-12-26'), DateTime.parse('2026-12-04')), false);
  });

  test('counts the days from one date to another', () {
    expect(daysBetween(DateTime.parse('2026-12-04'), DateTime.parse('2026-12-26')), 22);
  });

  test('DateTime.now', () {
    final before = DateTime.now();
    final time = now();
    expect([time.isUtc, isBefore(time, before)], [false, false]);
  });

  test('DateTime.now().microsecondsSinceEpoch', () {
    final before = microsecondsNow();
    expect([before > DateTime.parse('2026-12-04').microsecondsSinceEpoch, now().microsecondsSinceEpoch >= before], [true, true]);
  });

  test('DateTime.year, month and day', () {
    expect(isSameDay(DateTime.parse('2026-12-04'), DateTime.parse('2026-12-04')), true);
    expect(isSameDay(DateTime.parse('2026-12-04'), DateTime.parse('2026-12-26')), false);
  });
}
