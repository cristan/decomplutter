// The apps import material.dart, and Flutter versions before 3.47 have nothing to replace it with.
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:testapp/features.dart';

void main() {
  runApp(const MainApp());
}

class MainApp extends StatelessWidget {
  const MainApp({super.key});

  @override
  Widget build(BuildContext context) {
    final leafRuntimeValue = leafRuntimeImmediateCopyProbe(
      DateTime.now().millisecond,
    );
    final collectionValue = listTakeSkip([1, 2, 3]).join(',');
    final protocolValue = exerciseProtocolEffects();
    return MaterialApp(
      home: Center(
        child: Text(
          '${exerciseUnusedParameters(DateTime.now().toString())} $leafRuntimeValue $collectionValue $protocolValue',
        ),
      ),
    );
  }
}
