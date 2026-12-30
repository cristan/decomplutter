import 'support.dart';

@neverInline
DateTime now() => DateTime.now();

@neverInline
int microsecondsNow() => DateTime.now().microsecondsSinceEpoch;

@neverInline
DateTime dateFromParts(int year, int month, int day) => DateTime(year, month, day);

@neverInline
DateTime parseDate(String text) => DateTime.parse(text);

@neverInline
String formatDate(DateTime date) => '${date.year}-${date.month.toString().padLeft(2, '0')}-${date.day.toString().padLeft(2, '0')}';

@neverInline
String isoString(DateTime date) => date.toIso8601String();

@neverInline
DateTime addDuration(DateTime date, int days) => date.add(Duration(days: days));

@neverInline
int daysBetween(DateTime from, DateTime to) => to.difference(from).inDays;

@neverInline
bool isBefore(DateTime a, DateTime b) => a.isBefore(b);

@neverInline
int millisecondsSinceEpoch(DateTime date) => date.millisecondsSinceEpoch;

@neverInline
DateTime toUtc(DateTime date) => date.toUtc();

@neverInline
Duration durationFromParts(int minutes, int seconds) => Duration(minutes: minutes, seconds: seconds);

@neverInline
int durationInSeconds(Duration duration) => duration.inSeconds;

@neverInline
bool durationComparison(Duration a, Duration b) => a > b;

@neverInline
bool isLeapYear(DateTime date) {
  final feb29 = DateTime(date.year, 2, 29);
  return feb29.month == 2;
}

@neverInline
bool isSameDay(DateTime first, DateTime second) =>
    first.year == second.year && first.month == second.month && first.day == second.day;

@entryPoint
void exerciseDateTime() {
  use(now());
  use(microsecondsNow());
  use(dateFromParts(unknown(), unknown(), unknown()));
  use(parseDate(unknown()));
  use(formatDate(unknown()));
  use(isoString(unknown()));
  use(addDuration(unknown(), unknown()));
  use(daysBetween(unknown(), unknown()));
  use(isBefore(unknown(), unknown()));
  use(millisecondsSinceEpoch(unknown()));
  use(toUtc(unknown()));
  use(durationFromParts(unknown(), unknown()));
  use(durationInSeconds(unknown()));
  use(durationComparison(unknown(), unknown()));
  use(isLeapYear(unknown()));
  use(isSameDay(unknown(), unknown()));
}
