"""Finds which public functions of the Dart SDK do the same as a call of a private one and the code around it."""
from __future__ import annotations

import collections
import functools
import itertools
from dataclasses import dataclass, field, replace

from dart_declarations import Constructor, Declaration, Function, Library, Parameter
from source_values import UNKNOWN, Argument, Call, Instance, Scope, StaticMember

NEGATIONS = {'==': '!=', '!=': '==', '<': '>=', '>=': '<', '>': '<=', '<=': '>'}
# The value of a body that returns nothing.
NOTHING = object()


class NotFollowed(Exception):
    """The code does something that this module doesn't follow."""


@dataclass(frozen=True)
class Operation:
    # An operator, `length`, `field` for a field that only the VM knows, or a type test such as `is String`.
    symbol: str
    operands: tuple


@dataclass(frozen=True)
class NamedArgument:
    name: str
    value: object


@dataclass(frozen=True)
class Alternatives:
    """The code that a call can compile to: the call itself, or an inlined function's body."""
    values: tuple


@dataclass(frozen=True)
class NewObject:
    """The object of a constructor with a body, in that body."""


@dataclass
class Path:
    """What a function does when its arguments meet the conditions."""
    conditions: list
    result: object
    # The call before the result, if any.
    effect: Call | None


@dataclass
class PublicMember:
    # 'getter', 'method', 'operator', 'function', 'static getter' or 'constructor'.
    kind: str
    class_name: str
    function: Function | Constructor
    parameters: list[Parameter]
    path: Path


@dataclass
class Frame:
    library: Library
    declaration: Declaration | None
    variables: dict
    effects: list = field(default_factory=list)
    # The values of the local variables.
    locals: list = field(default_factory=list)


def is_constant(value) -> bool:
    return value is None or type(value) in (bool, int, str)


def negated(condition):
    if type(condition) is bool:
        return not condition
    if isinstance(condition, Operation) and condition.symbol in NEGATIONS:
        return replace(condition, symbol=NEGATIONS[condition.symbol])
    if isinstance(condition, Operation) and condition.symbol in ('&&', '||'):
        return Operation('||' if condition.symbol == '&&' else '&&', tuple(negated(operand) for operand in condition.operands))
    return Operation('!', (condition,))


def conditions_in(condition) -> list:
    """Returns the conditions that all hold when the condition does."""
    if isinstance(condition, Operation) and condition.symbol == '&&':
        return [part for operand in condition.operands for part in conditions_in(operand)]
    return [condition]


def with_object(value, created: Instance):
    """Returns the value with the created object in place of NewObject."""
    if isinstance(value, NewObject):
        return created
    if isinstance(value, Call):
        return replace(value, arguments=tuple(with_object(argument, created) for argument in value.arguments))
    if isinstance(value, (Operation, Alternatives)):
        name = 'operands' if isinstance(value, Operation) else 'values'
        return replace(value, **{name: tuple(with_object(part, created) for part in getattr(value, name))})
    return value


def parts_of(value):
    """Yields the value and everything it is made from."""
    yield value
    parts = value.operands if isinstance(value, Operation) else value.arguments if isinstance(value, Call) else value.values if isinstance(value, (Alternatives, Instance)) \
        else (value.value,) if isinstance(value, NamedArgument) else ()
    for part in parts:
        yield from parts_of(part)


def choices(value) -> list:
    """Returns the value for each alternative of its outermost call."""
    if isinstance(value, Alternatives):
        return [choice for alternative in value.values for choice in choices(alternative)]
    if isinstance(value, Operation) and value.symbol in ('[]', '==', '!='):
        return [replace(value, operands=operands) for operands in itertools.product(*map(choices, value.operands))]
    return [value]


class PrivateCalls:
    def __init__(self, source):
        self.source = source
        self.functions_being_followed = []

    def members_ending_in_private_calls(self, library: Library) -> list[PublicMember]:
        members = []
        for declaration in [None, *library.declarations.values()]:
            is_nameable = not library.uri.startswith('dart:_') and (declaration is None or not declaration.name.startswith('_'))
            for function in (declaration or library).functions:
                is_instance_member = declaration is not None and not function.is_static
                # decomplutter adds no import for a top-level function, so the Dart it writes can only call those of dart:core.
                if function.is_generic or function.name.startswith('_') or function.accessor == 'set' or (declaration is None and library.uri != 'dart:core') or not (function.name in self.public_instance_members(library.uri)[declaration.name] if is_instance_member else is_nameable):
                    continue
                if not function.name.isidentifier() and function.name != '[]=':
                    continue
                kind = 'operator' if function.name == '[]=' else 'getter' if function.accessor and is_instance_member else 'method' if is_instance_member else 'static getter' if function.accessor else 'function'
                members += self.members_of(kind, library, declaration, function)
            for factory in declaration.factories if declaration is not None and is_nameable else ():
                if not factory.name.startswith('_'):
                    members += self.members_of('constructor', library, declaration, factory)
        return members

    @functools.cache
    def public_instance_members(self, uri: str) -> dict[str, set[str]]:
        """Returns, by class of the library, the names of the instance members that a public supertype has."""
        names = collections.defaultdict(set)
        for user in self.source.library(uri).declarations.values():
            supertypes = self.source.supertypes(user)
            public_names = {function.name for supertype in supertypes if not supertype.name.startswith('_') and not supertype.library.uri.startswith('dart:_') for function in supertype.functions if not function.is_static}
            for supertype in supertypes:
                if supertype.library.uri == uri:
                    names[supertype.name] |= public_names
        return names

    def members_of(self, kind: str, library: Library, declaration: Declaration | None, function: Function | Constructor):
        this = [Parameter('this', declaration.name, None, False, True, None)] if kind in ('getter', 'method', 'operator') else []
        parameters = this + function.parameters
        arguments = {parameter.name: Argument(parameter.name, type=parameter.type) for parameter in parameters}
        for path in self.paths_of(library, declaration, function, arguments):
            for followed in [replace(path, effect=value) if path.effect else replace(path, result=value) for value in choices(path.effect or path.result)]:
                if not self.ends_in_private_call(followed):
                    continue
                # public_factories has the constructors that only call a private one.
                if kind == 'constructor' and followed.effect is None and self.creates_object(followed.result):
                    continue
                known_types = {parameter: type_name for part in parts_of(followed.effect or followed.result) if isinstance(part, Call) for parameter, type_name in self.types_shown_by(part)}
                conditions = [condition for condition in followed.conditions
                              if not (isinstance(condition, Operation) and condition.symbol.startswith('is ') and known_types.get(condition.operands[0]) == condition.symbol.removeprefix('is '))]
                used = {part.parameter for value in (followed.result, followed.effect) for part in parts_of(value) if isinstance(part, Argument)}
                tested = {part.parameter for condition in conditions for part in parts_of(condition) if isinstance(part, Argument)}
                can_be_tested = not any(isinstance(part, Call) or (isinstance(part, Operation) and part.symbol.startswith('is ')) for condition in conditions for part in parts_of(condition))
                if can_be_tested and used | tested >= arguments.keys():
                    yield PublicMember(kind, declaration.name if declaration is not None else '', function, parameters, replace(followed, conditions=conditions))

    def types_shown_by(self, call: Call):
        """Yields the arguments for which the called function declares a type, with that type."""
        for library, declaration, function in self.functions_called(call):
            parameters = [parameter for parameter in function.parameters if not parameter.is_named]
            passed = call.arguments[1:] if declaration is not None and isinstance(function, Function) and not function.is_static else call.arguments
            for parameter, argument in zip(parameters, passed):
                if isinstance(argument, Argument):
                    yield argument, parameter.type

    @staticmethod
    def ends_in_private_call(path: Path) -> bool:
        """Returns whether the code of the path ends with a private call, apart from what it does with the call's result."""
        value = path.effect or path.result
        if isinstance(value, Operation) and value.symbol == '[]':
            value = value.operands[0]
        elif isinstance(value, Operation) and value.symbol in ('==', '!='):
            value = next((operand for operand in value.operands if isinstance(operand, Call)), None)
        return isinstance(value, Call) and (value.function.library.startswith('dart:_') or value.function.name.startswith('_'))

    def creates_object(self, call) -> bool:
        return isinstance(call, Call) and any(isinstance(function, Constructor) for _, _, function in self.functions_called(call))

    def functions_called(self, call: Call):
        library = self.source.library(call.function.library) if call.function.library else None
        for class_name in call.function.class_name.split(' ') if library is not None else ():
            declaration = library.declarations.get(class_name)
            for function in [*(declaration or library).functions, *(declaration.factories if declaration is not None else [])]:
                if call.function.name in (function.name, f'{class_name}.{function.name}'):
                    yield library, declaration, function

    def bodies_of(self, call: Call) -> list:
        """Returns the results of the paths without conditions or effects, for each function that the call can run."""
        bodies = []
        for library, declaration, function in self.functions_called(call):
            is_instance_member = declaration is not None and isinstance(function, Function) and not function.is_static
            names = (['this'] if is_instance_member else []) + [parameter.name for parameter in function.parameters if not parameter.is_named]
            if any(isinstance(argument, NamedArgument) for argument in call.arguments) or len(names) != len(call.arguments):
                continue
            if any(function is followed for followed in self.functions_being_followed):
                continue
            # The type can be a type parameter of the class that calls the function.
            types = {parameter.name: parameter.type for parameter in function.parameters}
            arguments = {name: replace(argument, type=types[name]) if name in types and isinstance(argument, Argument) and self.source.class_named(library, argument.type) is None else argument
                         for name, argument in zip(names, call.arguments)}
            self.functions_being_followed.append(function)
            bodies += [path.result for path in self.paths_of(library, declaration, function, arguments)
                       if not path.conditions and path.effect is None and path.result is not NOTHING and path.result not in bodies]
            self.functions_being_followed.pop()
        return bodies

    def paths_of(self, library: Library, declaration: Declaration | None, function: Function | Constructor, arguments: dict) -> list[Path]:
        if function.body is None:
            return []
        return self.paths(function.body, Frame(library, declaration, dict(arguments)), [])

    def paths(self, statements: list[tuple], frame: Frame, conditions: list) -> list[Path]:
        frame = replace(frame, variables=dict(frame.variables), effects=list(frame.effects), locals=list(frame.locals))
        try:
            for index, statement in enumerate(statements):
                kind = statement[0]
                if kind in ('throw', 'unparsed'):
                    return []
                if kind == 'local':
                    frame.variables[statement[1]] = self.value(statement[2], frame)
                    frame.locals.append(frame.variables[statement[1]])
                elif kind == 'expression':
                    frame.effects.append(self.value(statement[1], frame))
                elif kind == 'if':
                    condition = self.value(statement[1], frame)
                    return [path for holds, branch in ((condition, statement[2]), (negated(condition), statement[3])) if holds is not False
                            for path in self.paths(branch + statements[index + 1:], frame, conditions + ([holds] if holds is not True else []))]
                elif statement[1] is not None and statement[1][0] == 'conditional':
                    try:
                        return self.path_with(self.value(statement[1], frame), frame, conditions)
                    except NotFollowed:
                        _, condition, if_true, if_false = statement[1]
                        return self.paths([('if', condition, [('return', if_true)], [('return', if_false)])], frame, conditions)
                else:
                    return self.path_with(self.value(statement[1], frame) if statement[1] is not None else NOTHING, frame, conditions)
            return self.path_with(NOTHING, frame, conditions)
        except NotFollowed:
            return []

    @staticmethod
    def path_with(result, frame: Frame, conditions: list) -> list[Path]:
        if len(frame.effects) > 1 or (frame.effects and not isinstance(frame.effects[0], Call)):
            return []
        used = [part for value in (*conditions, *frame.effects, result) for part in parts_of(value)]
        if any(isinstance(part, (Call, Alternatives)) and part not in used for value in frame.locals for part in parts_of(value)):
            return []
        return [Path([part for condition in conditions for part in conditions_in(condition)], result, frame.effects[0] if frame.effects else None)]

    def value(self, expression: tuple, frame: Frame):
        kind = expression[0]
        if kind == 'value' and is_constant(expression[1]):
            return expression[1]
        if kind == 'name':
            return self.named(expression[1], frame)
        if kind == 'member':
            return self.member(expression, frame)
        if kind == 'call':
            return self.call(expression, frame)
        if kind == 'element':
            return Operation('[]', (self.value(expression[1], frame), self.value(expression[2], frame)))
        if kind == 'as':
            return self.value(expression[1], frame)
        if kind == 'is':
            return Operation('is ' + expression[2], (self.value(expression[1], frame),))
        if kind == 'unary' and expression[1] == '!':
            return negated(self.value(expression[2], frame))
        if kind == 'unary' and expression[1] == '-' and type(number := self.value(expression[2], frame)) is int:
            return -number
        if kind == 'binary' and expression[1] in ('==', '!=', '<', '<=', '>', '>=', '&&', '||', '+', '-', '&'):
            return self.calculated(expression[1], self.value(expression[2], frame), self.value(expression[3], frame))
        if kind == 'conditional':
            condition = self.value(expression[1], frame)
            if type(condition) is bool:
                return self.value(expression[2 if condition else 3], frame)
            if_true, if_false = self.value(expression[2], frame), self.value(expression[3], frame)
            if if_true is True and if_false is False:
                return condition
            if if_true is False and if_false is True:
                return negated(condition)
            # Such as `value == null ? value as T : value`.
            if if_true == if_false:
                return if_true
        raise NotFollowed(kind)

    def calculated(self, symbol: str, left, right):
        if type(left) is int and type(right) is int and symbol in ('+', '-', '&'):
            return self.source.operate(symbol, left, right)
        if symbol in ('==', '!='):
            if is_constant(left) and is_constant(right):
                return (left == right) == (symbol == '==')
            for value, other in ((left, right), (right, left)):
                if value is None and isinstance(other, Argument) and other.type and self.source.is_never_null(self.source.library('dart:core'), other.type):
                    return symbol == '!='
        if symbol in ('&&', '||'):
            decisive = symbol == '||'
            if left is decisive or right is decisive:
                return decisive
            if type(left) is bool or type(right) is bool:
                return right if type(left) is bool else left
        return Operation(symbol, (left, right))

    def constant(self, expression: tuple, frame: Frame):
        """Returns the constant or static field that a name stands for, or UNKNOWN."""
        value = self.source.evaluate(expression, Scope(frame.library, frame.declaration))
        return value if is_constant(value) or isinstance(value, StaticMember) else UNKNOWN

    def named(self, name: str, frame: Frame):
        if name in frame.variables:
            return frame.variables[name]
        value = self.constant(('name', name), frame)
        return value if value is not UNKNOWN else self.call_of(name, 'get', (), frame)

    def member(self, expression: tuple, frame: Frame):
        _, owner, name = expression
        if owner == ('name', 'this'):
            return self.call_of(name, 'get', (), frame)
        if owner[0] == 'name' and owner[1] not in frame.variables:
            value = self.constant(expression, frame)
            if value is not UNKNOWN:
                return value
            if found := self.static_function(owner, name, 'get', frame):
                return self.call_to(*found, ())
        return self.call_on(self.value(owner, frame), name, 'get', (), frame)

    def call(self, expression: tuple, frame: Frame):
        _, callee, positional, named = expression
        arguments = (*(self.value(argument, frame) for argument in positional), *(NamedArgument(name, self.value(argument, frame)) for name, argument in named.items()))
        if callee == ('name', 'identical'):
            return self.calculated('==', *arguments)
        if callee[0] == 'name' and callee[1] not in frame.variables:
            declared, _ = self.source.resolve(frame.library, callee[1])
            return self.created(declared, '', arguments, frame) if isinstance(declared, Declaration) else self.call_of(callee[1], '', arguments, frame)
        if callee[0] != 'member':
            raise NotFollowed('call')
        _, owner, name = callee
        if owner == ('name', 'this'):
            return self.call_of(name, '', arguments, frame)
        if owner[0] == 'name' and owner[1] not in frame.variables:
            if found := self.static_function(owner, name, '', frame):
                return self.call_to(*found, arguments)
            declared, _ = self.source.resolve(frame.library, owner[1])
            if isinstance(declared, Declaration):
                return self.created(declared, name, arguments, frame)
        return self.call_on(self.value(owner, frame), name, '', arguments, frame)

    def static_function(self, owner: tuple, name: str, accessor: str, frame: Frame):
        """Returns the function that `owner.name` stands for when the owner is a class or an import's prefix."""
        if any(directive.prefix == owner[1] for directive in frame.library.imports):
            _, library = self.source.resolve(frame.library, name, owner[1])
            functions, declaration = library.functions if library is not None else [], None
        else:
            declaration, library = self.source.resolve(frame.library, owner[1])
            functions = declaration.functions if isinstance(declaration, Declaration) else []
        function = next((function for function in functions if function.name == name and function.accessor == accessor and (function.is_static or declaration is None)), None)
        return (library, declaration, function) if function is not None else None

    def call_of(self, name: str, accessor: str, arguments: tuple, frame: Frame):
        """Returns the call of what a name without an owner, or one after `this.`, stands for."""
        for declaration in self.source.supertypes(frame.declaration) if frame.declaration is not None else ():
            if accessor == 'get' and name in declaration.abstract_fields and 'this' in frame.variables:
                return Operation('field', (frame.variables['this'],))
            for function in declaration.functions:
                if function.name == name and function.accessor == accessor:
                    if function.is_static:
                        return self.call_to(declaration.library, declaration, function, arguments)
                    if 'this' in frame.variables:
                        return self.call_on(frame.variables['this'], name, accessor, arguments, frame, declaration)
        _, library = self.source.resolve(frame.library, name)
        function = next((function for function in library.functions if function.name == name and function.accessor == accessor), None) if library is not None else None
        if function is None:
            raise NotFollowed(name)
        return self.call_to(library, None, function, arguments)

    def call_to(self, library: Library, declaration: Declaration | None, function: Function, arguments: tuple):
        return self.with_inlined(Call(StaticMember(library.uri, declaration.name if declaration is not None else '', function.name), arguments))

    def call_on(self, value, name: str, accessor: str, arguments: tuple, frame: Frame, declaration: Declaration | None = None):
        if name == 'length' and accessor == 'get':
            return Operation('length', (value,))
        declaring = [other for other in frame.library.declarations.values() if any(function.name == name and function.accessor == accessor and not function.is_static for function in other.functions)]
        if not name.startswith('_'):
            return Call(StaticMember('', '', name), (value, *arguments))
        if declaration is None and isinstance(value, Argument) and value.type:
            declaration = self.source.class_named(frame.library, value.type)
        roots = [supertype for supertype in self.source.supertypes(declaration) if any(supertype is other for other in declaring)] if declaration is not None else []
        if roots:
            root = roots[-1]
            declaring = [other for other in declaring if any(supertype is root for supertype in self.source.supertypes(other))]
        elif len(declaring) != 1:
            raise NotFollowed(name)
        functions = [function for other in declaring for function in other.functions if function.name == name and function.accessor == accessor]
        if accessor == 'get' and all(function.is_abstract or (function.is_external and function.native_name is None) for function in functions):
            return Operation('field', (value,))
        return self.with_inlined(Call(StaticMember(frame.library.uri, ' '.join(other.name for other in declaring), name), (value, *arguments)))

    def with_inlined(self, call: Call):
        bodies = self.bodies_of(call)
        return Alternatives((call, *bodies)) if bodies else call

    def created(self, declaration: Declaration, name: str, arguments: tuple, frame: Frame):
        if any(factory.name == name for factory in declaration.factories):
            class_name = declaration.name
            return Call(StaticMember(declaration.library.uri, class_name, f'{class_name}.{name}' if name else class_name), arguments)
        constructor = declaration.constructor_named(name)
        if constructor is None or constructor.body is None or declaration.is_abstract:
            raise NotFollowed(name)
        positional = [argument for argument in arguments if not isinstance(argument, NamedArgument)]
        created = self.source.instance(declaration, name, positional, {argument.name: argument.value for argument in arguments if isinstance(argument, NamedArgument)})
        if not isinstance(created, Instance) or UNKNOWN in created.values:
            raise NotFollowed(name)
        if constructor.body:
            names = [parameter.name for parameter in constructor.parameters if not parameter.is_named]
            in_body = self.paths(constructor.body, Frame(declaration.library, declaration, {'this': NewObject(), **dict(zip(names, positional))}), [])
            if len(in_body) != 1 or in_body[0].conditions or in_body[0].effect is None:
                raise NotFollowed(name)
            frame.effects.append(with_object(in_body[0].effect, created))
        return created
