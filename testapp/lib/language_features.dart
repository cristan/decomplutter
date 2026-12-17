@pragma('vm:entry-point', 'call')
String greet(String name) => 'Hello, $name!';

@pragma('vm:entry-point', 'call')
int area(int width, int height) => width * height;

@pragma('vm:entry-point', 'call')
double fahrenheit(double celsius) => celsius * 9 / 5 + 32;

@pragma('vm:entry-point', 'call')
String sign(int number) {
  if (number < 0) {
    return 'negative';
  }
  if (number == 0) {
    return 'zero';
  }
  return 'positive';
}

@pragma('vm:entry-point', 'call')
int sumUpTo(int limit) {
  var total = 0;
  for (var number = 1; number <= limit; number++) {
    total += number;
  }
  return total;
}

@pragma('vm:entry-point', 'call')
int sum(List<int> numbers) {
  var total = 0;
  for (final number in numbers) {
    total += number;
  }
  return total;
}

@pragma('vm:entry-point', 'call')
int lengthOrZero(String? text) => text?.length ?? 0;

@pragma('vm:never-inline')
String? valueAt(Map<String, String> values, String key) => values[key];

@pragma('vm:entry-point', 'call')
String valueOrDefault(Map<String, String> values, String key) => valueAt(values, key) ?? 'none';

@pragma('vm:entry-point', 'call')
String requiredValue(Map<String, String> values, String key) => valueAt(values, key)!;

final defaults = {'theme': 'dark'};

class Settings {
  @pragma('vm:never-inline')
  String? valueOf(String key) => defaults[key];

  @pragma('vm:never-inline')
  String valueOrKey(String key) => defaults[key] ?? key;
}

extension SettingsWithFallbacks on Settings {
  @pragma('vm:never-inline')
  String get theme => valueOf('theme') ?? 'light';

  @pragma('vm:never-inline')
  String get language => valueOf('language') ?? 'en';
}

@pragma('vm:entry-point', 'call')
String defaultTheme() => Settings().theme;

@pragma('vm:entry-point', 'call')
String defaultLanguage() => Settings().language;

@pragma('vm:entry-point', 'call')
String defaultOrKey(String key) => Settings().valueOrKey(key);

final defaultThemeResult = 'The default theme is ${defaultTheme()}';

class ThemeDescription {
  String? name;
  String? sentence;

  @pragma('vm:never-inline')
  void fill() {
    name = defaultTheme();
    sentence = defaultThemeResult;
  }
}

@pragma('vm:entry-point', 'call')
String describeTheme() {
  final description = ThemeDescription()..fill();
  return '${description.name}: ${description.sentence}';
}

@pragma('vm:entry-point', 'call')
String? Function(String) valueOfTearOff() => Settings().valueOf;

@pragma('vm:entry-point', 'call')
Map<String, Object?> themeChange({Object? newMap}) => {
  'old': {'theme': defaultTheme()},
  'new': newMap,
};

enum Flavor { development, production }

class AppConfig {
  static Flavor? flavor;
  static late Map<String, dynamic> config;

  @pragma('vm:never-inline')
  static dynamic get theme => config['theme'];

  @pragma('vm:never-inline')
  static dynamic get language => config['language'];

  @pragma('vm:never-inline')
  static void setEnvironment(String theme) {
    flavor = Flavor.production;
    config = {'theme': theme, 'language': 'en'};
  }
}

@pragma('vm:entry-point', 'call')
String themeAndLanguage(String theme) {
  AppConfig.setEnvironment(theme);
  return '${AppConfig.theme} ${AppConfig.language}';
}

@pragma('vm:entry-point', 'call')
Flavor? currentFlavor() => AppConfig.flavor;

class Session {
  String status = 'signed out';
  late final String token = _signIn();

  @pragma('vm:never-inline')
  String _signIn() {
    status = 'signed in';
    return 'secret';
  }

  @pragma('vm:never-inline')
  Map<String, Object> toMap() {
    final token = this.token;
    final status = this.status;
    return {'status': status, 'token': token};
  }
}

@pragma('vm:entry-point', 'call')
Map<String, Object> sessionDetails() => Session().toMap();

class ApiRoutes {
  static final prepareUpload = (String scheme, String ip) => '$scheme://$ip:8080/api/localsend/v2/prepare-upload';
}

@pragma('vm:entry-point', 'call')
String prepareUploadUrl(String scheme, String ip) => ApiRoutes.prepareUpload(scheme, ip);
