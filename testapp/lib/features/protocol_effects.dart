import 'dart:typed_data';

import 'support.dart';

class ProtocolReader {
  ProtocolReader(this.bytes);

  final ByteData bytes;

  @neverInline
  int readByte() => bytes.getUint8(0);

  @neverInline
  int readShort() => bytes.getInt16(0, Endian.big);
}

@neverInline
int protocolResponseStatus(ByteData bytes) {
  final reader = ProtocolReader(bytes);
  final status = reader.readByte();
  if (status == 0) {
    return reader.readShort();
  }
  return status;
}

@entryPoint
int exerciseProtocolEffects() => protocolResponseStatus(ByteData(2));
