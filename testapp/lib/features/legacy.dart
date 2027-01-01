// @dart=2.19
// A library written before Dart 3 can extend a base class without a modifier.
import 'dart:collection';

import 'support.dart';

abstract class Entry extends LinkedListEntry<Entry> {}

@entryPoint
@neverInline
Type entryType() => Entry;
