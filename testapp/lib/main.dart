import 'package:material_ui/material_ui.dart';
import 'package:testapp/language_features.dart';

void main() {
  runApp(const MainApp());
}

class MainApp extends StatelessWidget {
  const MainApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      home: Scaffold(body: Center(child: Text(greet('World')))),
    );
  }
}
