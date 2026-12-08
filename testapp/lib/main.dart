import 'package:flutter/widgets.dart';
import 'package:testapp/language_features.dart';
import 'package:testapp/unused_parameters.dart';

void main() {
  runApp(const MainApp());
}

class MainApp extends StatelessWidget {
  const MainApp({super.key});

  @override
  Widget build(BuildContext context) {
    return Center(
      child: Text(greet(exerciseUnusedParameters(DateTime.now().toString())), textDirection: TextDirection.ltr),
    );
  }
}
