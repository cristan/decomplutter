"""Parses the classes and constants that Dart source declares, without the bodies of functions."""
from __future__ import annotations

import re
from dataclasses import dataclass, field

TOKEN = re.compile(r'''
    (?P<skip>\s+|//[^\n]*|/\*.*?\*/)
  | (?P<string>r?(?:\'\'\'|"""|\'|"))
  | (?P<name>[A-Za-z_$][\w$]*)
  | (?P<number>0[xX][\da-fA-F_]+|\d[\d_]*(?:\.\d[\d_]*)?(?:[eE][+-]?\d+)?|\.\d+)
  | (?P<symbol>=>|\?\?|\?\.|==|!=|<=|>=|&&|\|\||~/|<<|\.\.\.|\.\.|.)
''', re.VERBOSE | re.DOTALL)

MODIFIERS = {'external', 'static', 'late', 'final', 'const', 'var', 'covariant', 'abstract'}
CLASS_MODIFIERS = {'abstract', 'base', 'interface', 'final', 'sealed', 'mixin'}
OPENING = {'(': ')', '[': ']', '{': '}'}
BINARY_PRECEDENCE = {'??': 1, '||': 2, '&&': 3, '==': 4, '!=': 4, '<': 5, '>': 5, '<=': 5, '>=': 5,
                     '|': 6, '^': 7, '&': 8, '<<': 9, '>>': 9, '+': 10, '-': 10, '*': 11, '/': 11, '~/': 11, '%': 11}


# By parameter, the arguments and fields its value goes to,
# such as `('ButtonStyle', 'padding')`, `('super', 0)` or, for one of `this`, `('', 'padding')`.
Destinations = dict[str, set[tuple]]
# Of a value that can go anywhere.
UNKNOWN = {('?', '')}


class UnsupportedSyntax(Exception):
    pass


@dataclass
class Token:
    kind: str
    text: str
    start: int
    end: int
    # For an opening bracket, the index of the token that closes it.
    closing: int = -1


@dataclass
class Parameter:
    name: str
    type: str
    # 'this' or 'super' for one that sets a field or is passed on, such as `this.child`.
    target: str | None
    is_named: bool
    is_required: bool
    default: tuple | None


@dataclass
class Constructor:
    name: str
    is_const: bool
    parameters: list[Parameter]
    # The expressions that the initializer list sets fields to.
    fields: dict[str, tuple] = field(default_factory=dict)
    super_name: str = ''
    super_arguments: tuple[list, dict] = field(default_factory=lambda: ([], {}))
    # The constructor of the same class that it redirects to, if any.
    redirect_name: str | None = None
    redirect_arguments: tuple[list, dict] | None = None
    is_external: bool = False
    native_name: str | None = None
    used_names: set[str] = field(default_factory=set)
    destinations: Destinations = field(default_factory=dict)
    # What a factory returns when it does nothing else, or what body_testing_override returns.
    returned_expression: tuple | None = None
    body: list[tuple] | None = None


@dataclass
class Field:
    name: str
    type: str
    value: tuple | None
    is_late: bool = False
    is_final: bool = False


@dataclass
class Function:
    name: str
    # 'get' or 'set' for a getter or setter, and '' for others.
    accessor: str
    is_static: bool
    is_abstract: bool
    is_generic: bool
    type: str
    parameters: list[Parameter]
    # The parsed expression that it returns without doing anything else, such as `('null check', ('name', '_widget'))` for `T get widget => _widget!;`.
    returned_expression: tuple | None
    # The name by which the VM finds the function's native code, such as `DateTime_currentTimeMicros`, if it has any.
    native_name: str | None
    used_names: set[str]
    destinations: Destinations
    # The parsed statements, such as `('return', ('name', 'result'))`, with `('unparsed',)` in place of a block's remaining code that Parser can't parse.
    body: list[tuple] | None = None
    is_external: bool = False

    @property
    def returns_with_null_check(self) -> bool:
        return self.returned_expression is not None and self.returned_expression[0] == 'null check'

    @property
    def returned_variable(self) -> str | None:
        expression = self.returned_expression[1] if self.returns_with_null_check else self.returned_expression
        return expression[1] if expression is not None and expression[0] == 'name' else None

    @property
    def variable_with_fallback(self) -> tuple[str, str] | None:
        """Returns the variable and the fallback for a body such as `=> _outline ?? onBackground`."""
        expression = self.returned_expression
        if expression is None or expression[:2] != ('binary', '??') or expression[2][0] != 'name' or expression[3][0] != 'name':
            return None
        return expression[2][1], expression[3][1]

    @property
    def variable_tested_for_null(self) -> str | None:
        """Returns the variable for a body such as `=> _element != null`."""
        expression = self.returned_expression
        if expression is None or expression[:2] != ('binary', '!=') or expression[2][0] != 'name' or expression[3] != ('value', None):
            return None
        return expression[2][1]


@dataclass
class Declaration:
    kind: str
    name: str
    library: 'Library'
    superclass: str = ''
    mixins: list[str] = field(default_factory=list)
    # The types after `implements`, and after the `on` of a mixin.
    interfaces: list[str] = field(default_factory=list)
    is_abstract: bool = False
    fields: list[Field] = field(default_factory=list)
    constants: dict[str, Field] = field(default_factory=dict)
    static_fields: set[str] = field(default_factory=set)
    abstract_fields: set[str] = field(default_factory=set)
    enum_values: list[str] = field(default_factory=list)
    # Without the factories.
    constructors: dict[str, Constructor] = field(default_factory=dict)
    factories: list[Constructor] = field(default_factory=list)
    functions: list[Function] = field(default_factory=list)
    is_fully_parsed: bool = True
    is_mixin_alias: bool = False

    def constructor_named(self, name: str) -> Constructor | None:
        return self.constructors.get('' if name == 'new' else name)

    def creator_named(self, name: str) -> Constructor | None:
        return next((creator for creator in [*self.constructors.values(), *self.factories] if creator.name == name), None)


@dataclass
class Import:
    uri: str
    prefix: str | None
    shown: set[str] | None
    hidden: set[str]


@dataclass
class Library:
    uri: str
    imports: list[Import] = field(default_factory=list)
    exports: list[Import] = field(default_factory=list)
    declarations: dict[str, Declaration] = field(default_factory=dict)
    constants: dict[str, Field] = field(default_factory=dict)
    functions: list[Function] = field(default_factory=list)
    # The names of typedefs of function types, such as `VoidCallback`.
    function_types: set[str] = field(default_factory=set)
    # The types that other typedefs name, such as `WidgetStatePropertyAll<T>` by `MaterialStatePropertyAll`.
    named_types: dict[str, str] = field(default_factory=dict)
    names: set[str] = field(default_factory=set)
    # The names that code outside asserts reads.
    names_read: set[str] = field(default_factory=set)

    def is_dropped(self, declared: Field) -> bool:
        """Returns whether an app lacks the field because nothing reads it."""
        return declared.name.startswith('_') and declared.name not in self.names_read


def is_function_type(type_name: str) -> bool:
    depth = 0
    for part in re.findall(r'\w+|[<({[\]})>]', type_name):
        if part == 'Function' and depth == 0:
            return True
        depth += (part in '<({[') - (part in ']})>')
    return False


def end_of_string(source: str, start: int, quote: str) -> int:
    is_raw = quote.startswith('r')
    quote = quote.lstrip('r')
    position = start
    while not source.startswith(quote, position):
        if source[position] == '\\' and not is_raw:
            position += 2
        elif source.startswith('${', position) and not is_raw:
            depth = 1
            position += 2
            while depth:
                match = TOKEN.match(source, position)
                position = match.end()
                if match.lastgroup == 'string':
                    position = end_of_string(source, position, match.group())
                elif match.group() in ('{', '}'):
                    depth += 1 if match.group() == '{' else -1
        else:
            position += 1
    return position + len(quote)


def tokenize(source: str) -> list[Token]:
    tokens = []
    open_brackets = []
    position = 0
    while position < len(source):
        match = TOKEN.match(source, position)
        start, position = position, match.end()
        if match.lastgroup == 'skip':
            continue
        if match.lastgroup == 'string':
            position = end_of_string(source, position, match.group())
        token = Token(match.lastgroup, source[start:position], start, position)
        if token.kind == 'symbol' and token.text in OPENING:
            open_brackets.append(token)
        elif token.kind == 'symbol' and token.text in OPENING.values():
            open_brackets.pop().closing = len(tokens)
        tokens.append(token)
    tokens.append(Token('end', '', len(source), len(source)))
    return tokens


def forwarded(parameters: list[Parameter]) -> tuple[list, dict]:
    """Returns the arguments of a call that passes on all of the parameters, in the form in which Parser returns them."""
    return [('name', parameter.name) for parameter in parameters if not parameter.is_named], {parameter.name: ('name', parameter.name) for parameter in parameters if parameter.is_named}


class Parser:
    def __init__(self, source: str, library: Library):
        self.source = source
        self.library = library
        self.tokens = tokenize(source)
        library.names.update(token.text for token in self.tokens if token.kind == 'name')
        self.at = 0
        self.parts = []
        self.positions_of_declared_variables = set()

    @property
    def token(self) -> Token:
        return self.tokens[self.at]

    def is_next(self, text: str, ahead: int = 0) -> bool:
        token = self.tokens[min(self.at + ahead, len(self.tokens) - 1)]
        return token.text == text and token.kind != 'string'

    def take(self, text: str) -> bool:
        if not self.is_next(text):
            return False
        self.at += 1
        return True

    def expect(self, text: str) -> None:
        if not self.take(text):
            raise UnsupportedSyntax(f'{self.library.uri}: expected {text} at {self.source[self.token.start:self.token.start + 40]!r}')

    def name(self) -> str:
        if self.token.kind != 'name':
            raise UnsupportedSyntax(f'{self.library.uri}: expected a name at {self.source[self.token.start:self.token.start + 40]!r}')
        self.at += 1
        return self.tokens[self.at - 1].text

    def text_since(self, start: int) -> str:
        return ' '.join(self.source[self.tokens[start].start:self.tokens[self.at - 1].end].split())

    def skip_brackets(self) -> None:
        self.at = self.token.closing + 1

    def skip_until(self, *ends: str) -> None:
        while self.token.kind != 'end' and not (self.token.kind == 'symbol' and self.token.text in ends):
            if self.is_next('<') and self.try_parse(self.type_arguments_of_expression):
                continue
            self.at = (self.token.closing if self.token.closing != -1 else self.at) + 1

    def native_name(self) -> str | None:
        """Skips the metadata of a declaration and returns the name that `@pragma("vm:external-name", ...)` in it gives."""
        native_name = None
        while self.take('@'):
            self.name()
            while self.take('.'):
                self.name()
            self.try_parse(self.type_arguments)
            if self.is_next('('):
                if self.tokens[self.at + 1].text[1:-1] == 'vm:external-name':
                    native_name = self.tokens[self.at + 3].text[1:-1]
                self.skip_brackets()
        return native_name

    def skip_metadata(self) -> None:
        self.native_name()

    def try_parse(self, parse):
        start = self.at
        try:
            return parse()
        except UnsupportedSyntax:
            self.at = start
            return None

    def type_arguments(self) -> None:
        self.expect('<')
        while not self.take('>'):
            self.skip_metadata()
            self.type()
            if self.take('extends'):
                self.type()
            if not self.is_next('>'):
                self.expect(',')

    def type(self) -> str:
        start = self.at
        if self.is_next('('):
            self.skip_brackets()
        elif not self.is_next('Function'):
            self.name()
            if self.take('.'):
                self.name()
            if self.is_next('<'):
                self.type_arguments()
        self.take('?')
        while self.take('Function'):
            if self.is_next('<'):
                self.type_arguments()
            if self.is_next('('):
                self.skip_brackets()
            self.take('?')
        return self.text_since(start)

    def types(self) -> list[str]:
        types = [self.type()]
        while self.take(','):
            types.append(self.type())
        return types

    def file(self) -> None:
        while self.token.kind != 'end':
            native_name = self.native_name()
            if not self.try_parse(self.directive) and not self.try_parse(self.class_declaration) and not self.try_parse(self.type_definition) \
                    and not self.try_parse(lambda: self.constant_declaration(self.library)) and not self.try_parse(lambda: self.function(self.library, native_name)):
                self.skip_body()
        self.library.names_read.update(name for name, positions in self.positions_since(0).items()
                                       if any(position not in self.positions_of_declared_variables and self.tokens[position + 1].text != '=' for position in positions))

    def directive(self) -> bool:
        keyword = self.name()
        if keyword not in ('import', 'export', 'part', 'library'):
            raise UnsupportedSyntax(keyword)
        uri = self.token.text[1:-1] if self.token.kind == 'string' else None
        directive = Import(uri, None, None, set())
        while not self.take(';'):
            if self.take('as'):
                directive.prefix = self.name()
            elif self.is_next('show') or self.is_next('hide'):
                is_shown = self.name() == 'show'
                names = {self.name()}
                while self.take(','):
                    names.add(self.name())
                if is_shown:
                    directive.shown = names
                else:
                    directive.hidden = names
            else:
                self.at += 1
        if keyword == 'part' and uri is not None:
            self.parts.append(uri)
        elif keyword != 'library' and uri is not None:
            (self.library.imports if keyword == 'import' else self.library.exports).append(directive)
        return True

    def type_definition(self) -> bool:
        self.expect('typedef')
        name = self.name()
        if self.is_next('<'):
            self.type_arguments()
        self.expect('=')
        named_type = self.type()
        self.expect(';')
        if is_function_type(named_type):
            self.library.function_types.add(name)
        else:
            self.library.named_types[name] = named_type
        return True

    def class_declaration(self) -> bool:
        modifiers = set()
        while self.token.text in CLASS_MODIFIERS and self.tokens[self.at + 1].text in CLASS_MODIFIERS | {'class'}:
            modifiers.add(self.name())
        keyword = self.name()
        if keyword not in ('class', 'mixin', 'enum'):
            raise UnsupportedSyntax(keyword)
        declaration = Declaration(keyword, self.name(), self.library, is_abstract=bool(modifiers & {'abstract', 'sealed'}))
        if self.is_next('<'):
            self.type_arguments()
        declaration.is_mixin_alias = keyword == 'class' and self.take('=')
        if declaration.is_mixin_alias or self.take('extends'):
            declaration.superclass = self.type()
        if self.take('on'):
            declaration.interfaces = self.types()
        if self.take('with'):
            declaration.mixins = self.types()
        if self.take('implements'):
            declaration.interfaces += self.types()
        if declaration.is_mixin_alias:
            self.declares_constructor = False
            if not declaration.mixins:
                raise UnsupportedSyntax('mixin application without a mixin')
            self.expect(';')
        elif not self.take(';'):
            self.class_body(declaration)
        declared = self.library.declarations.setdefault(declaration.name, declaration)
        if declared is not declaration:
            self.patch(declared, declaration)
        return True

    def patch(self, declared: Declaration, patch: Declaration) -> None:
        """Adds what a patch of the Dart SDK declares to the class it is for."""
        declared.fields += patch.fields
        declared.constants |= patch.constants
        declared.static_fields |= patch.static_fields
        declared.functions += patch.functions
        declared.factories += patch.factories
        declared.is_fully_parsed &= patch.is_fully_parsed
        if self.declares_constructor:
            declared.constructors |= patch.constructors

    def class_body(self, declaration: Declaration) -> None:
        end = self.token.closing
        self.expect('{')
        if declaration.kind == 'enum':
            while not self.is_next(';') and self.at < end:
                self.skip_metadata()
                declaration.enum_values.append(self.name())
                self.skip_until(',', ';', '}')
                self.take(',')
            self.take(';')
        self.declares_constructor = False
        self.position_of_name = {}
        while self.at < end:
            self.member(declaration)
        if not self.declares_constructor:
            declaration.constructors[''] = Constructor('', False, [])
        # The compiler puts a field at the place of an earlier constructor with the same name, such as `FilteringTextInputFormatter.allow`.
        declaration.fields.sort(key=lambda declared: self.position_of_name[declared.name])
        self.at = end + 1

    def member(self, declaration: Declaration) -> None:
        native_name = self.native_name()
        for parse in (lambda scope: self.constructor(scope, native_name), self.constant_declaration, self.instance_field, lambda scope: self.function(scope, native_name)):
            if self.try_parse(lambda: parse(declaration)):
                return
        self.skip_body()
        declaration.is_fully_parsed = False

    def skip_body(self) -> None:
        self.skip_until(';', '{', '=>')
        if self.is_next('{'):
            self.skip_brackets()
        else:
            self.skip_until(';')
            self.at += 1

    def function(self, scope: Declaration | Library, native_name: str | None) -> bool:
        is_external = self.take('external')
        is_static = self.take('static')
        returned_type = ''
        if not self.is_accessor() and not self.is_next('operator') and not self.is_next('(', 1):
            returned_type = self.type()
        accessor = self.name() if self.is_accessor() else ''
        name = self.operator_name() if self.take('operator') else self.name()
        is_generic = self.is_next('<')
        if is_generic:
            self.type_arguments()
        parameters = self.parameters() if accessor != 'get' else []
        body_start = self.at
        is_abstract = self.is_next(';') and not is_external
        body = self.body()
        returned_expression = self.try_parse(self.body_returning_expression)
        if returned_expression is None:
            self.skip_body()
        destinations = self.destinations_since(body_start, parameters) if is_static or scope is self.library or any(parameter.is_named for parameter in parameters) else {}
        scope.functions.append(Function(name, accessor, is_static, is_abstract, is_generic, returned_type, parameters, returned_expression, native_name, set(self.positions_since(body_start)), destinations, body, is_external))
        return True

    def body(self) -> list[tuple] | None:
        """Parses the body that starts here without skipping it."""
        start = self.at
        body = self.try_parse(self.block) if self.is_next('{') else self.try_parse(lambda: [('return', self.body_returning_expression())])
        self.at = start
        return body

    def block(self) -> list[tuple]:
        statements = []
        end = self.token.closing
        self.expect('{')
        while self.at < end:
            parsed = self.try_parse(self.statement)
            if parsed is None:
                statements.append(('unparsed',))
                self.at = end
            else:
                statements += parsed
        self.expect('}')
        return statements

    def statement(self) -> list[tuple]:
        if self.is_next('{'):
            return self.block()
        if self.take('assert'):
            self.skip_brackets()
            self.expect(';')
            return []
        if self.take('if'):
            self.expect('(')
            condition = self.expression()
            self.expect(')')
            return [('if', condition, self.statement(), self.statement() if self.take('else') else [])]
        if self.take('throw'):
            self.skip_until(';')
            self.at += 1
            return [('throw',)]
        if self.take('return'):
            returned = ('return', None if self.is_next(';') else self.expression())
            self.expect(';')
            return [returned]
        if local := self.try_parse(self.local_variable):
            return [local]
        evaluated = ('expression', self.expression())
        self.expect(';')
        return [evaluated]

    def local_variable(self) -> tuple:
        is_untyped = self.take('final') or self.take('var')
        if not is_untyped or not self.is_next('=', 1):
            self.type()
        name = self.name()
        self.expect('=')
        value = self.expression()
        self.expect(';')
        return ('local', name, value)

    def positions_since(self, start: int) -> dict[str, list[int]]:
        """Returns where the code since a token uses each name, except in asserts, which the compiler leaves out of an app."""
        positions = {}
        position = start
        while position < self.at:
            token = self.tokens[position]
            if token.text == 'assert':
                position = self.tokens[position + 1].closing
            for name in [token.text] if token.kind == 'name' else re.findall(r'\w+', token.text) if token.kind == 'string' and '$' in token.text else []:
                positions.setdefault(name, []).append(position)
            position += 1
        return positions

    def destinations_since(self, start: int, parameters: list[Parameter]) -> Destinations:
        positions = self.positions_since(start)
        destinations = {}
        for parameter in parameters:
            found = destinations[parameter.name] = set()
            names = [parameter.name]
            for name in names:
                for position in positions.get(name, []):
                    found |= self.destinations_at(position, start)
                names += {target for callee, target in found if callee == ''}.difference(names)
        return destinations

    def destinations_at(self, position: int, start: int) -> set[tuple[str, str | int]]:
        """Returns the destinations of the value at a token, where `('', name)` can also be a local variable."""
        previous, following = self.tokens[position - 1].text, self.tokens[position + 1].text
        if previous in ('.', '?.') or following == '=' or (following == ':' and previous in ('(', ',')):
            return set()
        destinations = set()
        is_in_block = False
        while True:
            opening = next((before for before in range(position - 1, start - 1, -1) if self.tokens[before].closing > position), start - 1)
            bracket = self.tokens[opening].text if opening >= start else '{'
            statement = []
            positional = 0
            at = opening + 1
            while at < position:
                token = self.tokens[at]
                if token.text == '<':
                    end_of_function, self.at = self.at, at
                    self.try_parse(self.type_arguments_of_expression)
                    at, self.at = max(self.at, at + 1), end_of_function
                    continue
                if token.text in (',', ';') or (token.text == '{' and bracket == '{'):
                    positional += token.text == ',' and [other.text for other in statement[1:2]] != [':']
                    statement = []
                else:
                    statement.append(token)
                at = max(token.closing, at) + 1
            texts = [token.text for token in statement]
            is_block = opening < start or (bracket == '{' and self.is_block(opening))
            if is_in_block:
                if not is_block or (texts and texts[0] not in ('if', 'else', 'for', 'while', 'switch', 'try', 'catch', 'finally', ':', 'async')):
                    return UNKNOWN
            elif '..' in texts or ('=' in texts and not is_block):
                return UNKNOWN
            elif is_block:
                if '=' in texts:
                    target = re.fullmatch(r'(?:.* )?(this \. |(?<!\. ))([\w$]+)( [^\w. ]+)*', ' '.join(texts[:texts.index('=')]))
                    if target is None:
                        return UNKNOWN
                    destinations.add(('', target[2]))
                elif not {'return', '=>', 'throw', 'super', 'this'}.intersection(texts) and texts not in (['if'], ['while']) and not (following == ';' and texts):
                    # Any other statement, such as a call, can store the value anywhere.
                    return UNKNOWN
            elif bracket == '(':
                callee = re.sub('<.*>', '', re.search(r'(?:[\w.]|<[\w<>,.? ]*>)*$', self.source[max(0, self.tokens[opening].start - 200):self.tokens[opening].start])[0])
                if callee.startswith('.'):
                    return UNKNOWN
                if callee not in ('', 'if', 'for', 'while', 'switch', 'return'):
                    destinations.add((callee, texts[0] if texts[1:2] == [':'] else positional))
            if opening < start:
                return destinations
            is_in_block |= is_block
            position = opening

    def is_block(self, opening: int) -> bool:
        at = opening + 1
        while at < self.tokens[opening].closing:
            if self.tokens[at].text == ';':
                return True
            at = max(self.tokens[at].closing, at) + 1
        return False

    def operator_name(self) -> str:
        start = self.at
        self.skip_until('(')
        name = self.text_since(start)
        return 'unary-' if name == '-' and self.tokens[self.at + 1].text == ')' else name

    def body_returning_expression(self) -> tuple:
        has_block = self.take('{')
        while has_block and self.is_next('assert'):
            self.skip_until(';')
            self.at += 1
        self.expect('return' if has_block else '=>')
        expression = self.expression()
        self.expect(';')
        if has_block:
            self.expect('}')
        return expression

    def redirection(self, parameters: list[Parameter]) -> tuple:
        self.expect('=')
        callee = ('name', self.name())
        if self.is_next('<'):
            self.type_arguments()
        if self.take('.'):
            callee = ('member', callee, self.name())
        self.expect(';')
        return ('call', callee, *forwarded(parameters))

    def body_testing_override(self) -> tuple:
        """Returns what is compared with null and what is returned then by a body like `{ final overrides = IOOverrides.current; if (overrides == null) { return _File(path); } return overrides.createFile(path); }`."""
        end = self.token.closing
        self.expect('{')
        self.take('final')
        self.type()
        name = self.name()
        self.expect('=')
        tested = self.expression()
        for text in (';', 'if', '(', name, '==', 'null', ')', '{', 'return'):
            self.expect(text)
        expression = self.expression()
        for text in (';', '}', 'return', name, '.'):
            self.expect(text)
        self.at = end + 1
        return ('without override', tested, expression)

    def is_accessor(self) -> bool:
        return (self.is_next('get') or self.is_next('set')) and self.tokens[self.at + 1].kind == 'name'

    def constant_declaration(self, scope: Declaration | Library) -> bool:
        self.take('static')
        self.expect('const')
        scope.constants |= {constant.name: constant for constant in self.variables()}
        return True

    def instance_field(self, declaration: Declaration) -> bool:
        modifiers = set()
        while self.token.text in MODIFIERS:
            modifiers.add(self.name())
        declared = self.variables()
        for variable in declared:
            variable.is_late = 'late' in modifiers
            variable.is_final = 'final' in modifiers
            self.position_of_name.setdefault(variable.name, self.at)
        if not modifiers & {'static', 'external', 'abstract'}:
            declaration.fields += declared
        if 'abstract' in modifiers:
            declaration.abstract_fields.update(variable.name for variable in declared)
        if 'static' in modifiers:
            declaration.static_fields.update(variable.name for variable in declared)
        return True

    def variables(self) -> list[Field]:
        is_untyped = any(self.is_next(end, 1) for end in ('=', ';', ','))
        declared_type = '' if is_untyped else self.type()
        declared = []
        while True:
            self.positions_of_declared_variables.add(self.at)
            name = self.name()
            value = None
            if self.take('='):
                value = self.expression_until(',', ';')
            declared.append(Field(name, declared_type, value))
            if self.take(';'):
                return declared
            self.expect(',')

    def constructor(self, declaration: Declaration, native_name: str | None) -> bool:
        is_external = self.take('external')
        is_const = self.take('const')
        is_factory = self.take('factory')
        self.expect(declaration.name)
        if not self.is_next('(') and not self.is_next('.'):
            raise UnsupportedSyntax('type')
        self.declares_constructor = True
        name = self.name() if self.take('.') else ''
        self.position_of_name.setdefault(name, self.at)
        constructor = Constructor(name, is_const, self.parameters(), is_external=is_external, native_name=native_name)
        body_start = self.at
        if is_factory:
            constructor.body = self.body()
            redirects = self.is_next('=')
            constructor.returned_expression = self.try_parse(lambda: self.redirection(constructor.parameters)) if redirects \
                else self.try_parse(self.body_returning_expression) or self.try_parse(self.body_testing_override)
            if constructor.returned_expression is None:
                self.skip_body()
            redirected = re.sub('<.*>', '', self.source[self.tokens[body_start + 1].start:self.tokens[self.at - 1].start])
            constructor.used_names = {parameter.name for parameter in constructor.parameters} if redirects else set(self.positions_since(body_start))
            constructor.destinations = {parameter.name: {(redirected, parameter.name if parameter.is_named else index)} for index, parameter in enumerate(constructor.parameters)} if redirects \
                else self.destinations_since(body_start, constructor.parameters)
            declaration.factories.append(constructor)
            return True
        if self.take(':'):
            while True:
                self.initializer(constructor)
                if not self.take(','):
                    break
        if self.take(';'):
            constructor.body = []
        else:
            constructor.body = self.body()
            end = self.token.closing
            self.expect('{')
            self.at = end + 1
        constructor.used_names = set(self.positions_since(body_start)) | {parameter.name for parameter in constructor.parameters if parameter.target}
        constructor.destinations = self.destinations_since(body_start, constructor.parameters)
        superclass_constructor = f'super.{constructor.super_name}' if constructor.super_name else 'super'
        passed_in_order = [parameter.name for parameter in constructor.parameters if parameter.target == 'super' and not parameter.is_named]
        for parameter in constructor.parameters:
            if parameter.target:
                constructor.destinations[parameter.name].add(('', parameter.name) if parameter.target == 'this'
                                                             else (superclass_constructor, parameter.name if parameter.is_named else passed_in_order.index(parameter.name)))
        declaration.constructors[constructor.name] = constructor
        return True

    def initializer(self, constructor: Constructor) -> None:
        if self.is_next('assert'):
            self.at += 1
            self.skip_brackets()
            return
        is_super = self.is_next('super')
        if is_super or (self.is_next('this') and (self.is_next('(', 1) or self.is_next('(', 3))):
            self.at += 1
            name = self.name() if self.take('.') else ''
            if is_super:
                constructor.super_name, constructor.super_arguments = name, self.arguments()
            else:
                constructor.redirect_name, constructor.redirect_arguments = name, self.arguments()
            return
        if self.take('this'):
            self.expect('.')
        name = self.name()
        self.expect('=')
        constructor.fields[name] = self.expression_until(',', ';', '{')
        if self.is_next('{') and self.tokens[self.token.closing + 1].text in (',', ';'):
            self.skip_until(',', ';')
            constructor.fields[name] = ('unsupported',)

    def parameters(self) -> list[Parameter]:
        parameters = []
        section = '('
        self.expect('(')
        while not self.take(')'):
            if section == '(' and (self.take('{') or self.take('[')):
                section = self.tokens[self.at - 1].text
            parameters.append(self.parameter(is_named=section == '{', is_optional=section != '('))
            self.take(',')
            if section != '(':
                self.take(OPENING[section])
        return parameters

    def parameter(self, is_named: bool, is_optional: bool) -> Parameter:
        self.skip_metadata()
        is_required = self.take('required') or not is_optional
        self.take('covariant')
        self.take('final')
        sets_or_passes_on = lambda: self.token.text in ('this', 'super') and self.is_next('.', 1)
        is_untyped_function = self.token.kind == 'name' and not self.is_next('Function') and self.is_next('(', 1)
        is_untyped = is_untyped_function or sets_or_passes_on() or any(self.is_next(end, 1) for end in (',', '=', ')', '}', ']'))
        declared_type = '' if is_untyped else self.type()
        target = None
        if sets_or_passes_on():
            target = self.name()
            self.expect('.')
        name = self.name()
        if self.is_next('('):
            start = self.at
            parameters = self.parameters()
            parameters_text = self.text_since(start)
            if all(parameter.is_required and not parameter.is_named for parameter in parameters):
                parameters_text = f"({', '.join(parameter.type or 'dynamic' for parameter in parameters)})"
            declared_type = f"{declared_type} Function{parameters_text}{'?' if self.take('?') else ''}".lstrip()
        default = self.expression_until(',', '}', ']') if self.take('=') else None
        return Parameter(name, declared_type, target, is_named, is_required, default)

    def expression_until(self, *ends: str) -> tuple:
        start = self.at
        expression = self.try_parse(self.expression)
        if expression is not None and self.token.kind == 'symbol' and self.token.text in ends + (')',):
            return expression
        self.at = start
        self.skip_until(*ends, ')')
        return ('unsupported',)

    def expression(self) -> tuple:
        condition = self.binary(1)
        if not self.take('?'):
            return condition
        if_true = self.expression()
        self.expect(':')
        return ('conditional', condition, if_true, self.expression())

    def operator(self) -> str:
        if self.token.kind != 'symbol':
            return ''
        if self.is_next('>') and self.is_next('>', 1) and self.tokens[self.at + 1].start == self.token.end:
            return '>>'
        return self.token.text

    def binary(self, min_precedence: int) -> tuple:
        left = self.type_operation(self.unary(), min_precedence)
        while (precedence := BINARY_PRECEDENCE.get(operator := self.operator(), 0)) >= min_precedence:
            self.at += 2 if operator == '>>' else 1
            left = ('binary', operator, left, self.binary(precedence + 1))
            left = self.type_operation(left, min_precedence)
        return left

    def type_operation(self, operand: tuple, min_precedence: int) -> tuple:
        while min_precedence <= BINARY_PRECEDENCE['<'] and (self.is_next('is') or self.is_next('as')):
            kind = self.name()
            is_negated = kind == 'is' and self.take('!')
            type_name = self.type()
            # `value is String ? 1 : 2` has no nullable type.
            if type_name.endswith('?') and self.token.text not in (')', ']', '}', ',', ';', ':', '?', '&&', '||', '=='):
                self.at -= 1
                type_name = type_name[:-1]
            operand = (kind, operand, type_name)
            if is_negated:
                operand = ('unary', '!', operand)
        return operand

    def unary(self) -> tuple:
        for operator in ('-', '!', '~'):
            if self.take(operator):
                return ('unary', operator, self.unary())
        self.take('const') or self.take('new')
        operand = self.primary()
        while True:
            if self.take('.'):
                operand = ('member', operand, self.name())
            elif self.is_next('('):
                operand = ('call', operand, *self.arguments())
            elif self.take('!'):
                operand = ('null check', operand)
            elif self.take('['):
                operand = ('element', operand, self.expression())
                self.expect(']')
            else:
                return operand

    def primary(self) -> tuple:
        token = self.token
        if token.kind == 'number':
            self.at += 1
            text = token.text.replace('_', '')
            return ('value', int(text, 16) if text[:2] in ('0x', '0X') else int(text) if text.isdigit() else float(text))
        if token.kind == 'string':
            text = ''
            is_plain = True
            while self.token.kind == 'string':
                is_plain &= re.fullmatch(r'''(['"])[^\\$'"\n]*\1''', self.token.text) is not None
                text += self.token.text[1:-1]
                self.at += 1
            return ('value', text) if is_plain else ('unsupported',)
        if self.take('('):
            inner = self.expression()
            self.expect(')')
            return inner
        if self.take('.'):
            return ('shorthand', self.name())
        if self.is_next('<'):
            self.type_arguments()
        if self.is_next('{'):
            self.skip_brackets()
            return ('unsupported',)
        if self.is_next('['):
            end = self.token.closing
            self.at += 1
            elements = []
            while self.at < end:
                elements.append(self.expression())
                self.take(',')
            self.at = end + 1
            return ('list', elements)
        name = self.name()
        if name in ('null', 'true', 'false'):
            return ('value', {'null': None, 'true': True, 'false': False}[name])
        if self.is_next('<'):
            self.try_parse(self.type_arguments_of_expression)
        return ('name', name)

    def type_arguments_of_expression(self) -> bool:
        self.type_arguments()
        if self.token.text not in ('(', '.', '[', '{'):
            raise UnsupportedSyntax('comparison')
        return True

    def arguments(self) -> tuple[list, dict]:
        positional, named = [], {}
        end = self.token.closing
        self.expect('(')
        while self.at < end:
            name = self.name() if self.token.kind == 'name' and self.is_next(':', 1) else None
            if name is not None:
                self.expect(':')
            value = self.expression_until(',')
            if name is None:
                positional.append(value)
            else:
                named[name] = value
            self.take(',')
        self.at = end + 1
        return positional, named
