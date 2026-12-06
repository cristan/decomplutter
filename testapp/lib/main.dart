import 'package:flutter/widgets.dart';
import 'package:testapp/language_features.dart';

void main() {
  runApp(const MainApp());
}

class MainApp extends StatelessWidget {
  const MainApp({super.key});

  @override
  Widget build(BuildContext context) {
    return Center(
      child: Text(greet('World'), textDirection: TextDirection.ltr),
    );
  }
}
