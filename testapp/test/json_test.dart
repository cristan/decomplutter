import 'package:test/test.dart';
import 'package:testapp/features/json.dart';

void main() {
  test('reads data that was saved as text', () {
    expect(jsonDecodeObject('{"appName": "LocalSend", "general": {"accept": "Accept"}}'), {'appName': 'LocalSend', 'general': {'accept': 'Accept'}});
  });

  test('finds a name deep inside data', () {
    expect(dynamicJsonChain({'data': {'items': [{'name': 'LocalSend'}, {'name': 'Aves'}]}}), 'LocalSend');
  });

  test('map literal', () {
    final user = User(
      id: 578822531,
      name: 'localsend',
      balance: 1.0,
      active: true,
      tags: ['dart', 'file-sharing', 'flutter', 'flutter-apps'],
      address: Address(street: 'Kulas Light'),
      createdAt: DateTime.parse('2022-12-16T00:46:07Z'),
    );
    expect(toJson(user), {
      'id': 578822531,
      'name': 'localsend',
      'balance': 1.0,
      'active': true,
      'tags': ['dart', 'file-sharing', 'flutter', 'flutter-apps'],
      'address': {'street': 'Kulas Light', 'city': null},
      'createdAt': '2022-12-16T00:46:07.000Z',
    });
  });
}
