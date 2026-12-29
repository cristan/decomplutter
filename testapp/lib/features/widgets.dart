import 'dart:typed_data';
import 'dart:ui' as ui;

// The apps import material.dart, and Flutter versions before 3.47 have nothing to replace it with.
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

import 'support.dart';

class GreetingCard extends StatelessWidget {
  final String name;
  final VoidCallback onTap;

  const GreetingCard({super.key, required this.name, required this.onTap});

  @override
  Widget build(BuildContext context) {
    return GestureDetector(
      onTap: onTap,
      child: Padding(
        padding: const EdgeInsets.all(16),
        child: Text('Hello, $name', style: Theme.of(context).textTheme.titleLarge),
      ),
    );
  }
}

class CounterPage extends StatefulWidget {
  final int start;

  const CounterPage({super.key, required this.start});

  @override
  State<CounterPage> createState() => _CounterPageState();
}

class _CounterPageState extends State<CounterPage> {
  late int _count;
  bool _loading = false;

  @override
  void initState() {
    super.initState();
    _count = widget.start;
  }

  @neverInline
  void increment() {
    setState(() {
      _count++;
    });
  }

  @neverInline
  Future<void> reload() async {
    setState(() => _loading = true);
    await Future<void>.delayed(const Duration(seconds: 1));
    if (!mounted) {
      return;
    }
    setState(() => _loading = false);
  }

  @override
  Widget build(BuildContext context) {
    if (_loading) {
      return const Center(child: CircularProgressIndicator());
    }
    return Column(
      children: [
        Text('$_count'),
        ElevatedButton(onPressed: increment, child: const Text('Increment')),
        IconButton(onPressed: reload, icon: const Icon(Icons.refresh)),
        for (var index = 0; index < _count; index++) Text('Item $index'),
      ],
    );
  }
}

@neverInline
Widget statelessBuild(String name, BuildContext context) => GreetingCard(name: name, onTap: () {}).build(context);

@neverInline
Widget statefulWidgetConstructor(int start) => CounterPage(start: start);

@neverInline
Widget inlinedWidgetConstructor(Widget child) => SizedBox.expand(child: child);

@neverInline
Color themeColor(BuildContext context) => Theme.of(context).colorScheme.primary;

@neverInline
MaterialColor materialColor() => Colors.red;

@neverInline
Widget textWithFontFamily(String text) => Text(text, style: const TextStyle(fontFamily: 'RobotoMono'));

@neverInline
Future<void> navigation(BuildContext context, String route) => Navigator.of(context).pushNamed(route);

@neverInline
Size screenSize(BuildContext context) => MediaQuery.of(context).size;

@neverInline
double widthOfScreen(BuildContext context) => MediaQuery.of(context).size.width;

class CartModel extends ChangeNotifier {
  final List<String> _items = [];

  int get count => _items.length;

  @neverInline
  void add(String item) {
    _items.add(item);
    notifyListeners();
  }
}

// Keeps an inherited ChangeNotifier initialization in the AOT constructor
// while requiring the emitter to preserve app-owned field initializers.
class MixinConstructorFixture with ChangeNotifier {
  final List<int> values = <int>[];
  final ScrollController controller = ScrollController();

  @neverInline
  MixinConstructorFixture() {
    notifyListeners();
  }

  @neverInline
  int length() => values.length + (controller.hasClients ? 1 : 0);
}

// A same-library private static initializer is not an inherited SDK bootstrap
// and must remain visible to the recovery logic.
class PrivateStaticConstructorFixture {
  static final List<int> _privateValues = <int>[];
  final List<int> values = <int>[];

  @neverInline
  PrivateStaticConstructorFixture() {
    values.addAll(_privateValues);
  }
}

@neverInline
int changeNotifier(String item) {
  final cart = CartModel();
  var notifications = 0;
  cart.addListener(() => notifications++);
  cart.add(item);
  return cart.count + notifications;
}

@entryPoint
@neverInline
int exerciseMixinConstructor() {
  final fixture = MixinConstructorFixture();
  final privateFixture = PrivateStaticConstructorFixture();
  return fixture.length() + privateFixture.values.length;
}

@neverInline
ValueNotifier<int> valueNotifier(int start) => ValueNotifier(start)..value += 1;

@neverInline
FocusNode focusNodeWithLabel(String label) => FocusNode(debugLabel: label);

@neverInline
Widget futureBuilder(Future<String> future) => FutureBuilder<String>(
  future: future,
  builder: (context, snapshot) {
    if (snapshot.hasError) {
      return Text('Error: ${snapshot.error}');
    }
    if (!snapshot.hasData) {
      return const CircularProgressIndicator();
    }
    return Text(snapshot.data!);
  },
);

@neverInline
Widget streamBuilder(Stream<int> stream) => StreamBuilder<int>(
  stream: stream,
  builder: (context, snapshot) => Text('${snapshot.data ?? 0}'),
);

@neverInline
Widget listViewBuilder(List<String> items) => ListView.builder(
  itemCount: items.length,
  itemBuilder: (context, index) => ListTile(title: Text(items[index]), onTap: () => debugPrint(items[index])),
);

@neverInline
Future<void> navigatorPush(BuildContext context, String name) =>
    Navigator.of(context).push(MaterialPageRoute<void>(builder: (context) => GreetingCard(name: name, onTap: () {})));

@neverInline
Future<bool?> showConfirmationDialog(BuildContext context, String question) => showDialog<bool>(
  context: context,
  builder: (context) => AlertDialog(
    title: Text(question),
    actions: [
      TextButton(onPressed: () => Navigator.of(context).pop(false), child: const Text('No')),
      TextButton(onPressed: () => Navigator.of(context).pop(true), child: const Text('Yes')),
    ],
  ),
);

class SearchField extends StatefulWidget {
  const SearchField({super.key});

  @override
  State<SearchField> createState() => _SearchFieldState();
}

class _SearchFieldState extends State<SearchField> {
  final _controller = TextEditingController();

  @override
  void dispose() {
    _controller.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) => TextField(controller: _controller, onChanged: (text) => setState(() {}));
}

@neverInline
Widget textFieldWithController() => const SearchField();

@neverInline
Widget rotated(double angle, Widget child) => Transform.rotate(angle: angle, child: child);

@neverInline
Shader focalGradient(
  Offset center,
  double radius,
  List<Color> colors,
  List<double>? stops,
  TileMode tileMode,
  Float64List? transform,
  Offset? focal,
  double? focalRadius,
) => focalRadius == null
    ? ui.Gradient.radial(center, radius, colors, stops, tileMode, transform, focal)
    : ui.Gradient.radial(center, radius, colors, stops, tileMode, transform, focal, focalRadius);

class FileSearch extends SearchDelegate<String> {
  FileSearch() : super(searchFieldLabel: 'Search files', keyboardType: TextInputType.url);

  @override
  Widget buildLeading(BuildContext context) => const CloseButton();

  @override
  List<Widget> buildActions(BuildContext context) => const [];

  @override
  Widget buildResults(BuildContext context) => Text(query);

  @override
  Widget buildSuggestions(BuildContext context) => Text(query);
}

@neverInline
Future<String?> openFileSearch(BuildContext context) => showSearch<String>(context: context, delegate: FileSearch());

@neverInline
Future<String?> openFileSearchWithQuery(BuildContext context, String query) => showSearch<String>(context: context, delegate: FileSearch(), query: query);

const _channel = MethodChannel('com.example.testapp/battery');

@neverInline
Future<int?> methodChannelCall(String unit) => _channel.invokeMethod<int>('getBatteryLevel', {'unit': unit});

@entryPoint
void exerciseWidgets() {
  use(statelessBuild(unknown(), unknown()));
  use(statefulWidgetConstructor(unknown()));
  use(inlinedWidgetConstructor(unknown()));
  use(themeColor(unknown()));
  use(materialColor());
  use(textWithFontFamily(unknown()));
  use(navigation(unknown(), unknown()));
  use(screenSize(unknown()));
  use(widthOfScreen(unknown()));
  use(changeNotifier(unknown()));
  use(valueNotifier(unknown()));
  use(focusNodeWithLabel(unknown()));
  use(futureBuilder(unknown()));
  use(streamBuilder(unknown()));
  use(listViewBuilder(unknown()));
  use(navigatorPush(unknown(), unknown()));
  use(showConfirmationDialog(unknown(), unknown()));
  use(textFieldWithController());
  use(rotated(unknown(), unknown()));
  use(focalGradient(unknown(), unknown(), unknown(), unknown(), unknown(), unknown(), unknown(), unknown()));
  use(openFileSearch(unknown()));
  use(openFileSearchWithQuery(unknown(), unknown()));
  use(methodChannelCall(unknown()));
}
