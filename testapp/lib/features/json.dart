import 'dart:convert';

import 'support.dart';

class Address {
  final String street;
  final String? city;

  Address({required this.street, this.city});

  factory Address.fromJson(Map<String, dynamic> json) => Address(
    street: json['street'] as String,
    city: json['city'] as String?,
  );

  Map<String, dynamic> toJson() => {'street': street, 'city': city};
}

class User {
  final int id;
  final String name;
  final double balance;
  final bool active;
  final List<String> tags;
  final Address address;
  final DateTime createdAt;

  User({
    required this.id,
    required this.name,
    required this.balance,
    required this.active,
    required this.tags,
    required this.address,
    required this.createdAt,
  });

  factory User.fromJson(Map<String, dynamic> json) => User(
    id: json['id'] as int,
    name: json['name'] as String,
    balance: (json['balance'] as num).toDouble(),
    active: json['active'] as bool? ?? false,
    tags: (json['tags'] as List<dynamic>).map((tag) => tag as String).toList(),
    address: Address.fromJson(json['address'] as Map<String, dynamic>),
    createdAt: DateTime.parse(json['createdAt'] as String),
  );

  Map<String, dynamic> toJson() => {
    'id': id,
    'name': name,
    'balance': balance,
    'active': active,
    'tags': tags,
    'address': address.toJson(),
    'createdAt': createdAt.toIso8601String(),
  };
}

// A json_serializable-shaped helper kept in the same library as its model.
// The public factory is legal to call from other libraries even when AOT
// inlines it to this private helper.
class GeneratedJsonFixture {
  final int value;

  const GeneratedJsonFixture(this.value);

  factory GeneratedJsonFixture.fromJson(Map<String, dynamic> json) =>
      _$GeneratedJsonFixtureFromJson(json);
}

GeneratedJsonFixture _$GeneratedJsonFixtureFromJson(Map<String, dynamic> json) =>
    GeneratedJsonFixture(json['value'] as int);

@neverInline
User fromJson(Map<String, dynamic> json) => User.fromJson(json);

@neverInline
Map<String, dynamic> toJson(User user) => user.toJson();

@neverInline
GeneratedJsonFixture fromGeneratedJsonSameLibrary(Map<String, dynamic> json) =>
    GeneratedJsonFixture.fromJson(json);

@neverInline
List<User> listFromJson(List<dynamic> json) => json.map((item) => User.fromJson(item as Map<String, dynamic>)).toList();

@neverInline
Map<String, dynamic> jsonDecodeObject(String text) => jsonDecode(text) as Map<String, dynamic>;

@neverInline
String jsonEncodeObject(User user) => jsonEncode(user.toJson());

@neverInline
String? readNestedValue(Map<String, dynamic> json) => (json['data'] as Map<String, dynamic>?)?['name'] as String?;

@neverInline
String dynamicJsonChain(dynamic json) => json['data']['items'][0]['name'] as String;

@entryPoint
void exerciseJson() {
  use(fromJson(unknown()));
  use(toJson(unknown()));
  use(fromGeneratedJsonSameLibrary(unknown()));
  use(listFromJson(unknown()));
  use(jsonDecodeObject(unknown()));
  use(jsonEncodeObject(unknown()));
  use(readNestedValue(unknown()));
  use(dynamicJsonChain(unknown()));
}
