# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

import copy
from dataclasses import dataclass
from enum import Enum
from sys import intern
from typing import TYPE_CHECKING, cast

from ..bridge import CODON, Codon, abstractmethod
from . import nodes as ast

if TYPE_CHECKING:
    from ..cache import Cache


def mangle(
    module: str = "",
    cls: str = "",
    func: str = "",
    var: str = "",
    overload: int = 0,
    identifier: int = 0,
    no_core: bool = False,
):
    if module == "std.internal.core":
        module = ""

    if cls and func:
        assert not var
        method = func
        if not module:
            return f"{cls}.{method}:{overload}"
        number = f".{identifier}" if "." not in cls else ""
        return ("" if not module else f"{module}.") + cls + number + f".{method}:{overload}"
    elif func:
        assert not var
        if not (no_core or module):
            return f"{func}:{overload}"
        number = f".{identifier}" if "." not in func else ""
        return ("" if not module else f"{module}.") + func + number + f":{overload}"
    elif cls:
        assert not var
        if not module:
            return cls
        number = f".{identifier}" if "." not in cls else ""
        return ("" if not module else f"{module}.") + cls + number
    else:
        assert var
        number = f".{identifier}" if "." not in var else ""
        return ("" if not module else f"{module}.") + var + number


class Stdlib:
    Any = mangle(cls="Any")
    Array = mangle(cls="Array")
    BaseException = mangle(cls="BaseException", module="std.internal.types.error")
    Bool = ".bool"
    Callable = ".Callable"
    Capsule = ".Capsule"
    Complex = mangle(cls="complex", module="std.internal.types.complex")
    Complex64 = mangle(cls="complex64", module="std.internal.types.complex")
    Coroutine = ".Coroutine"
    Dict = mangle(var="Dict")
    Float = ".float"
    Float16 = ".float16"
    Function = ".Function"
    Generator = ".Generator"
    Int = ".Int"
    List = mangle(cls="List", module="std.internal.types.collections.list")
    FixedDict = ".FixedDict"
    LiteralTuple = ".LiteralTuple"
    NDArray = mangle(cls="ndarray", module="std.numpy.ndarray")
    NoneType = ".NoneType"
    Object = ".object"
    Optional = ".Optional"
    Ptr = ".Ptr"
    PyError = mangle(cls="PyError", module="std.internal.python")
    Range = mangle(cls="range", module="std.internal.types.range")
    Set = mangle(cls="Set", module="std.internal.types.collections.set")
    Slice = mangle(cls="Slice", module="std.internal.types.slice")
    String = ".str"
    ThreadLocal = mangle(cls="ThreadLocal", module="std.threading")
    Tuple = ".Tuple"
    Type = ".type"
    TypeWrap = ".TypeWrap"
    UInt = ".UInt"
    Union = ".Union"
    UnrealizedType = ".unrealized_type"
    Vec = mangle(cls="Vec", module="std.simd")
    CallableTrait = ".CallableTrait"
    TypeTrait = ".TypeTrait"

    Argv = mangle(var="__argv__")
    Argc = mangle(var="__argc__")
    OptionalUnwrap = mangle(func="unwrap", module="std.internal.types.optional")
    Float32 = ".float32"
    Float128 = ".float128"
    BFloat16 = ".bfloat16"
    Int64 = ".Int[64]"
    UInt8 = ".UInt[8]"
    AsyncGenerator = ".AsyncGenerator"
    ByRef = ".ByRef"
    Bytes = ".bytes"
    ByVal = ".ByVal"
    ClassVar = ".ClassVar"
    Ellipsis = ".ellipsis"
    HasAttr = ".hasattr"
    HasAttrDynamic = ".hasattr_dynamic"
    GetAttr = "._getattr"
    SetAttr = ".setattr"
    CompileError = ".compile_error"
    Import = ".Import"
    Internal = ".__internal__"
    InternalArray = ".__array__"
    IsInstance = ".isinstance"
    IsSubclass = ".issubclass"
    StaticIsInstance = mangle(func="isinstance", module="std.internal.static")
    Literal = ".Literal"
    LiteralBool = ".Literal.bool"
    LiteralInt = ".Literal.Int[64]"
    LiteralStr = ".Literal.str"
    Magic = ".__magic__"
    NTuple = ".__NTuple__"
    Overload = ".overload"
    Partial = ".Partial"
    PtrOf = ".__ptr__"
    PyObject = ".pyobj"
    RTTIType = ".RTTIType"
    Super = ".super"
    SuperF = ".superf"
    SuperType = ".Super"


@dataclass(init=False)
class Type:
    """
    An abstract type class that describes methods needed for the type inference.
    (Hindley-Milner's Algorithm W inference; see https://github.com/tomprimozic/type-systems).

    Type instances are mutable.
    """

    class Behaviour(Enum):
        Runtime = 0
        Int = 1
        String = 2
        Bool = 3

        @staticmethod
        def literal_from_string(value: str):
            if value in {"int", "Int", "Int[64]"}:
                return Type.Behaviour.Int
            if value == "str":
                return Type.Behaviour.String
            if value == "bool":
                return Type.Behaviour.Bool
            return Type.Behaviour.Runtime

        def __str__(self):
            if self is Type.Behaviour.Int:
                return "int"
            if self is Type.Behaviour.String:
                return "str"
            if self is Type.Behaviour.Bool:
                return "bool"
            return "runtime"

        def literal_name(self):
            if self is Type.Behaviour.Int:
                return Stdlib.LiteralInt
            if self is Type.Behaviour.String:
                return Stdlib.LiteralStr
            if self is Type.Behaviour.Bool:
                return Stdlib.LiteralBool
            return ""

    @dataclass(init=False)
    class UnifyContext:
        """
        A structure that keeps the list of unification steps that can be undone later.
        Needed because the unify() is destructive.
        """

        # List of unbound types that have been changed.
        linked: list[Type]
        # List of unbound types whose level has been changed.
        leveled: list[tuple[Type, int]]
        # List of assigned traits.
        traits: list[Type]
        # List of unbound types whose static status has been changed.
        statics: list[Type]

        def __init__(
            self,
            linked: list[Type] | None = None,
            leveled: list[tuple[Type, int]] | None = None,
            traits: list[Type] | None = None,
            statics: list[Type] | None = None,
        ):
            self.linked = [] if linked is None else linked
            self.leveled = [] if leveled is None else leveled
            self.traits = [] if traits is None else traits
            self.statics = [] if statics is None else statics

        def undo(self):
            """
            Undo a destructive unification.
            """
            for value in reversed(self.linked):
                if isinstance(value, Link):
                    value.kind = Link.Kind.Unbound
                    value.type = None
            for value, old_level in reversed(self.leveled):
                if isinstance(value, Link):
                    assert value.kind is Link.Kind.Unbound, f"not unbound [{value.info}]"
                    value.level = old_level
            for value in self.traits:
                if isinstance(value, Link):
                    value.trait = None
            for value in self.statics:
                if isinstance(value, Link):
                    value._static_kind = Type.Behaviour.Runtime

    cache: Cache
    info: ast.Node.SrcInfo | None

    def __init__(self, cache: Cache, info: ast.Node.SrcInfo | None = None):
        self.cache = cache
        self.info = info

    @abstractmethod
    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        """
        Unifies a given type with the current type.
        @param typ A given type.
        @param undo A reference to Unification structure to track the unification steps
        and allow later undoing of the unification procedure.
        @return Unification score: -1 for failure, anything >= 0 for success.
        Higher score translates to a "better" unification.
        ⚠️ Destructive operation if undo is not null!
        (both the current and a given type are modified).
        """

    @abstractmethod
    def generalize(self, level: int) -> Type:
        """
        Generalize all unbound types whose level is below the provided level.
        This method replaces all unbound types with a generic types (e.g. ?1 -> T1).
        Note that the generalized type keeps the unbound type's ID.
        """

    @dataclass(init=False)
    class InstantiateContext:
        cache: dict[int, Type]
        _cache: Cache

        def __init__(self, cache: Cache):
            self.cache = {}
            self._cache = cache

        def next_unbound(self) -> int:
            i = self._cache.unbound_count
            self._cache.unbound_count += 1
            return i

    # Instantiate all generic types. Inverse of generalize(): it replaces all
    # generic types with new unbound types (e.g. T1 -> ?1234).
    # Note that the instantiated type has a distinct and unique ID.
    # @param atLevel Level of the instantiation.
    # @param unboundCount A reference of the unbound counter to ensure that no two
    # unbound types share the same ID.
    # @param cache A reference to a lookup table to ensure that all instances of a
    # generic point to the same unbound type (e.g. dict[T, list[T]] should
    # be instantiated as dict[?1, list[?1]]).
    @abstractmethod
    def instantiate(self, level: int, ctx: InstantiateContext) -> Type:
        pass

    # Get the final type (follow through all Link links).
    # For example, for (a->b->c->d) it returns d.
    def follow(self) -> Type:
        """
        Get the final type (follow through all LinkType links).
        For example, for (a->b->c->d) it returns d.
        """
        return self

    @abstractmethod
    def has_unbounds(self, include_generics: bool) -> bool:
        """
        Check if type has unbound/generic types.
        """
        return False

    @abstractmethod
    def get_unbounds(self, include_generics: bool) -> list[Link]:
        """
        Obtain the list of internal unbound types.
        """

    @abstractmethod
    def can_realize(self) -> bool:
        """
        True if a type is realizable.
        """

    @abstractmethod
    def is_instantiated(self) -> bool:
        """
        True if a type is completely instantiated (has no unbounds or generics).
        """

    def __repr__(self):
        return self.to_string(2)

    def __bool__(self):
        # Always True; do not use __len__
        return True

    def __str__(self) -> str:
        return self.to_string(0)

    @abstractmethod
    def to_string(self, mode: int) -> str:
        """
        Pretty-print facility. mode is [0: pretty, 1: llvm, 2: debug]
        """

    @abstractmethod
    def realized_name(self) -> str:
        """
        Print the realization string.
        Similar to toString, but does not print the data unnecessary for realization
        (e.g. the function return type).
        """

    @property
    def cls(self) -> Class | None:
        t = self.follow()
        if isinstance(t, Class):
            c = cast(Class, t)
            return c.canonical_optional() or c
        return None

    @property
    def require_cls(self) -> Class:
        if c := self.cls:
            return c
        raise ValueError("expected a Class")

    @property
    def func(self) -> Function | None:
        t = self.follow()
        if isinstance(t, Function):
            return cast(Function, t)
        return None

    @property
    def require_func(self) -> Function:
        if c := self.func:
            return c
        raise ValueError("expected a Function")

    @property
    def union(self) -> Union | None:
        t = self.follow()
        if isinstance(t, Union):
            return cast(Union, t)
        return None

    @property
    def require_union(self) -> Union:
        if c := self.union:
            return c
        raise ValueError("expected a Union")

    @property
    def literal(self) -> Literal | None:
        t = self.follow()
        if isinstance(t, Literal):
            return cast(Literal, t)
        return None

    @property
    def link(self) -> Link | None:
        # TODO: why not follow here?
        if isinstance(self, Link):
            return cast(Link, self)
        return None

    @property
    def require_link(self) -> Link:
        if c := self.link:
            return c
        raise ValueError("expected a Link")

    @property
    def unbound(self) -> Link | None:
        t = self.follow()
        if isinstance(t, Link) and cast(Link, t).kind is Link.Kind.Unbound:
            return cast(Link, t)
        return None

    @property
    def int(self) -> int | None:
        t = self.follow()
        if isinstance(t, IntLiteral):
            return cast(IntLiteral, t).value
        return None

    @property
    def str(self) -> str | None:
        t = self.follow()
        if isinstance(t, StrLiteral):
            return cast(StrLiteral, t).value
        return None

    @property
    def bool(self) -> bool | None:
        t = self.follow()
        if isinstance(t, BoolLiteral):
            return cast(BoolLiteral, t).value
        return None

    @property
    def require_int(self) -> int:
        if (c := self.int) is not None:
            return c
        raise ValueError("expected an IntLiteral")

    @property
    def require_str(self) -> str:
        if (c := self.str) is not None:
            return c
        raise ValueError("expected an IntLiteral")

    @property
    def require_bool(self) -> bool:
        if (c := self.bool) is not None:
            return c
        raise ValueError("expected an IntLiteral")

    @property
    def partial(self) -> Class | None:
        cls = self.cls
        return cls.partial if cls else None

    def __eq__(self, value):
        if isinstance(value, str):
            if cls := self.follow().cls:
                return cls.name == value
            return False
        else:
            return self is value

    def __ne__(self, value):
        return not self.__eq__(value)

    @property
    def static_kind(self) -> Type.Behaviour:
        t = self.follow()
        if isinstance(t, IntLiteral):
            return Type.Behaviour.Int
        if isinstance(t, StrLiteral):
            return Type.Behaviour.String
        if isinstance(t, BoolLiteral):
            return Type.Behaviour.Bool
        if isinstance(t, Link):
            return cast(Link, t)._static_kind
        return Type.Behaviour.Runtime

    def __or__(self, other: Type):
        return self.unify(other, None) >= 0

    def __ior__(self, other: Type | None):
        if other:
            undo = Type.UnifyContext()
            if self.unify(other, undo) < 0:
                undo.undo()
                raise TypeError("cannot unify")
        return self

    @property
    def is_runtime(self):
        return self.static_kind is Type.Behaviour.Runtime

    def __hash__(self):
        return id(self)


@dataclass(init=False, eq=False)
class Link(Type):
    class Kind(Enum):
        Unbound = 0
        Generic = 1
        Link = 2

    # Enumeration describing the current state.
    kind: Link.Kind = Kind.Unbound
    # The unique identifier of an unbound or generic type.
    id: int = 0
    # The type-checking level of an unbound type.
    level: int = 0
    # The type to which Link points to. nullptr if unknown (unbound or generic).
    type: Type | None = None
    _static_kind: Type.Behaviour = Type.Behaviour.Runtime
    # Optional trait that unbound type requires prior to unification.
    trait: Type | None = None
    # The generic name of a generic type, if applicable.
    # Used for pretty-printing.
    generic_name: str = ""
    # Type that will be used if an unbound is not resolved.
    default_type: Type | None = None
    # Set if this type can be used unrealized as function argument
    # during function realization.
    pass_through: bool = False

    def __init__(
        self,
        kind: Link.Kind = Kind.Unbound,
        id: int = 0,
        level: int = 0,
        type: Type | None = None,
        static_kind: Type.Behaviour = Type.Behaviour.Runtime,
        trait: Type | None = None,
        generic_name: str = "",
        default_type: Type | None = None,
        pass_through: bool = False,
        **kwargs,
    ):
        super().__init__(**kwargs)
        self.kind = kind
        self.id = id
        self.level = level
        self.type = type
        self._static_kind = static_kind
        self.trait = trait
        self.generic_name = generic_name
        self.default_type = default_type
        self.pass_through = pass_through

        if self.type is not None and self.kind is Link.Kind.Unbound:
            self.kind = Link.Kind.Link
        assert (self.type is not None) == (self.kind is Link.Kind.Link), "inconsistent link state"

    def occurs(self, what: Type, undo: Type.UnifyContext | None):
        """
        Checks if a current (unbound) type occurs within a given type.
        Needed to prevent a recursive unification (e.g. ?1 with list[?1]).
        """
        # Closure captures and function signatures share earlier types. Visit each node
        # once per check, including its level adjustment, rather than expanding the DAG.
        visited: set[int] = set()

        def check(typ: Type) -> bool:
            if id(typ) in visited:
                return False
            visited.add(id(typ))
            match typ:
                case Link(kind=Link.Kind.Unbound, id=uid) if uid == self.id:
                    return True
                case Link(kind=Link.Kind.Unbound, trait=trait) if trait is not None and check(
                    trait
                ):
                    return True
                case Link(kind=Link.Kind.Unbound, level=level) as link:
                    if undo is not None and level > self.level:
                        undo.leveled.append((link, level))
                        link.level = self.level
                    return False
                case Link(kind=Link.Kind.Link, type=type):
                    assert type is not None, "type is None"
                    return check(type)
                case Literal():
                    return False
                case Class(generics=generics):
                    return any(g.type and check(g.type) for g in generics)
                case CallableTrait(args=args):
                    return any(a is not None and check(a) for a in args)
                case TypeTrait(type=tt):
                    return tt is not None and check(tt)
                case _:
                    return False

        return check(what)

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        # Case 1: Just follow the link
        if self.kind is Link.Kind.Link and self.type:
            # Case: Just follow the link
            return self.type.unify(what, undo)
        # Case: Unbound unification
        if self._static_kind is not what.static_kind:
            if self._static_kind is Type.Behaviour.Runtime:
                # other one is; move this to non-static equivalent
                # Case 3: Unbound unification
                if undo is not None:
                    undo.statics.append(self)
                    self._static_kind = what.static_kind
            else:
                return -1
        if isinstance(what, Link):
            if what.kind is Link.Kind.Link:
                assert what.type, "link is null"
                return what.type.unify(self, undo)
            if self.kind is not what.kind:
                # Identical unbound types get a score of 1
                return -1
            if self.id == what.id:
                # Generics must have matching IDs unless we are doing non-destructive unification
                return 1
            if self.kind is Link.Kind.Generic:
                return -1 if undo else 1
            # Always merge a newer type into the older type (e.g. keep the types with
            # lower IDs around).
            if self.id < what.id:
                # Always merge a newer type into the older type
                # (e.g. keep the types with lower id around).
                return what.unify(self, undo)
        elif self.kind is Link.Kind.Generic:
            return -1

        # Generics must be handled by now; only unbounds can be unified!
        assert self.kind is Link.Kind.Unbound, "not an unbound"
        # Ensure that we do not have recursive unification! (e.g. unify ?1 with list[?1])
        if self.occurs(what, undo):
            return -1
        # Handle traits
        if self.trait and self.trait.unify(what, undo) == -1:
            return -1
        # ⚠️ Unification: destructive part.
        # Link current type to typ and ensure that this modification is recorded in undo.
        if undo:
            undo.linked.append(self)
            self.kind = Link.Kind.Link
            ## WARNING: destructive part!
            what = what.follow()
            assert (
                not isinstance(what, Link)
                or what.kind is not Link.Kind.Unbound
                or what.id <= self.id
            ), "type unification is not consistent"
            self.type = what
            # Link current type to what and ensure that this modification is recorded in undo.
            if self.type is not None and isinstance(self.type, Link) and self.trait:
                link_type = self.type
                if link_type.kind is Link.Kind.Unbound and not link_type.trait:
                    undo.traits.append(link_type)
                    link_type.trait = self.trait
        return 0

    def __copy__(self):
        return Codon.shallow_copy(self)

    def __bool__(self) -> bool:
        return True

    def generalize(self, level: int) -> Type:
        if self.kind is Link.Kind.Generic:
            return self
        if self.kind is Link.Kind.Unbound:
            if self.level >= level:
                return Link(
                    kind=Link.Kind.Generic,
                    id=self.id,
                    static_kind=self._static_kind,
                    trait=None if self.trait is None else self.trait.generalize(level),
                    generic_name=self.generic_name,
                    default_type=None
                    if self.default_type is None
                    else self.default_type.generalize(level),
                    pass_through=self.pass_through,
                    cache=self.cache,
                    info=self.info,
                )
            # We need to preserve the pointers as something else might be pointing
            # to this unbound.
            return self
        if self.kind is Link.Kind.Link and self.type:
            return self.type.generalize(level)
        assert False, "link is null"

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        if self.kind is Link.Kind.Link and self.type:
            return self.type.instantiate(level, ctx)
        if self.kind is not Link.Kind.Generic:
            return self
        if self.id not in ctx.cache:
            link = copy.copy(self)
            link.kind = Link.Kind.Unbound
            link.id = ctx.next_unbound()
            link.level = level
            link.trait = None if self.trait is None else self.trait.instantiate(level, ctx)
            link.default_type = (
                None if self.default_type is None else self.default_type.instantiate(level, ctx)
            )
            ctx.cache[self.id] = link
        return ctx.cache[self.id]

    def follow(self) -> Type:
        if self.kind is not Link.Kind.Link or self.type is None:
            return self
        return self.type.follow()

    def has_unbounds(self, include_generics: bool):
        if self.kind is Link.Kind.Link and self.type:
            return self.type.has_unbounds(include_generics)
        return self.kind is Link.Kind.Unbound or (
            include_generics and self.kind is Link.Kind.Generic
        )

    def get_unbounds(self, include_generics: bool) -> list[Link]:
        if self.kind is Link.Kind.Link and self.type:
            return self.type.get_unbounds(include_generics)
        return [self] if self.has_unbounds(include_generics) else []

    def can_realize(self):
        return self.kind is Link.Kind.Link and self.type is not None and self.type.can_realize()

    def is_instantiated(self):
        return self.kind is Link.Kind.Link and self.type is not None and self.type.is_instantiated()

    def to_string(self, mode: int) -> str:
        if self.kind is Link.Kind.Link and self.type:
            return self.type.to_string(mode)
        if mode == 2:
            generic = "" if not self.generic_name else f"{self.generic_name}:"
            prefix = "?" if self.kind is Link.Kind.Unbound else "#"
            trait = "" if self.trait is None else f":{self.trait.to_string(mode)}"
            static = (
                ""
                if self._static_kind is Type.Behaviour.Runtime
                else f":S{list(Type.Behaviour).index(self._static_kind)}"
            )
            return f"{generic}{prefix}{self.id}{trait}{static}"
        if self.trait:
            return self.trait.to_string(mode)
        if self.generic_name:
            return self.generic_name
        return "?" if mode else "<unknown type>"

    def realized_name(self) -> str:
        if self.kind in {Link.Kind.Unbound, Link.Kind.Generic}:
            return f"#{self.generic_name}"
        assert self.type, "unexpected generic link"
        return self.type.realized_name()


@dataclass(init=False)
class Generic:
    """
    A generic type declaration.
    Each generic is defined by its unique ID.
    """

    name: str
    # Pointer to realized type (or generic LinkType).
    type: Type
    # Unique generic ID.
    id: int = 0
    static_kind: Type.Behaviour = Type.Behaviour.Runtime

    def __init__(self, name: str, type: Type, id=0, static_kind=Type.Behaviour.Runtime):
        self.name = intern(name)
        self.type = type
        self.id = id
        self.static_kind = static_kind

    def __copy__(self):
        return Codon.shallow_copy(self)

    def __bool__(self) -> bool:
        return True

    def generalize(self, level: int):
        if self.is_runtime and (literal := self.type.literal):
            value = literal.runtime_type.generalize(level)
        else:
            value = self.type.generalize(level)
        return Generic(self.name, value, self.id, self.static_kind)

    def instantiate(self, level: int, ctx: Type.InstantiateContext):
        value: Type | None = None
        if self.is_runtime and (literal := self.type.literal):
            value = literal.runtime_type.instantiate(level, ctx)
        else:
            value = self.type.instantiate(level, ctx)
        return Generic(self.name, value, self.id, self.static_kind)

    def to_string(self, mode: int) -> str:
        assert self.type, "generic type is null"
        if self.is_runtime and mode != 2 and (literal := self.type.literal):
            return literal.runtime_type.to_string(mode)
        return self.type.to_string(mode)

    def realized_name(self) -> str:
        assert self.type, "generic type is null"
        if self.is_runtime and (literal := self.type.literal):
            return literal.runtime_type.realized_name()
        return self.type.realized_name()

    def __str__(self):
        name = "" if not self.name else f"{self.name} = "
        return f"({name}{self.type})"

    @property
    def is_runtime(self):
        return self.static_kind is Type.Behaviour.Runtime


@dataclass(init=False, eq=False)
class Class(Type):
    """
    A generic class reference type. All Codon types inherit from this class.
    """

    class Flag(Enum):
        Missing = 0
        Included = 1
        Default = 2

    name: str = ""
    generics: list[Generic]
    is_tuple: bool = False
    literal_tuple: bool = False
    _cached_name: str = ""
    # Fully generalized concrete types should be reused.
    immutable: bool = False

    def __init__(
        self,
        name: str = "",
        generics: list[Generic] | None = None,
        is_tuple: bool = False,
        literal_tuple: bool = False,
        _cached_name: str = "",
        immutable: bool = False,
        base: Class | None = None,
        cache: Cache | None = None,
        info: ast.Node.SrcInfo | None = None,
    ):
        resolved_cache = cache if cache is not None else (base.cache if base is not None else None)
        assert resolved_cache is not None
        super().__init__(cache=resolved_cache, info=info)
        if base:
            self.name = base.name
            # C++ copies the Generic values, retaining their shared Type pointers.
            self.generics = [copy.copy(g) for g in base.generics]
            self.is_tuple = base.is_tuple
            self.literal_tuple = base.literal_tuple
            self._cached_name = base._cached_name
        else:
            self.name = intern(name)
            self.generics = [] if generics is None else generics
            self.is_tuple = is_tuple
            self.literal_tuple = literal_tuple
            self._cached_name = _cached_name
        self.immutable = immutable

    def freeze(self):
        if self.immutable:
            return True
        # Do not freeze mutable function signatures, unions, NTuple expansion, or
        # stored templates.
        if not Codon.is_exact_type(self, Class) or self.name in {
            Stdlib.UnrealizedType,
            Stdlib.NTuple,
        }:
            return False

        def stable(generic):
            if not generic.type:
                return False
            if generic.type.literal:
                return True
            # Links that point to frozen types are fixed in realize() during typechecking
            if generic.type.link:
                return False
            child = generic.type.cls
            return child is not None and child.freeze()

        if not all(stable(g) for g in self.generics):
            return False
        self.immutable = True
        return True

    def canonical_optional(self) -> Class | None:
        if self.name == Stdlib.Optional and len(self.generics) == 1 and self[0]:
            member = self[0].cls
            # Preserve provisional args until inference resolves or defaults them.
            if (
                member
                and member.can_realize()
                and member.name in {Stdlib.Optional, Stdlib.NoneType}
            ):
                return member
        return None

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if canonical := self.canonical_optional():
            return canonical.unify(what, undo)
        elif isinstance(what, Link):
            return what.unify(self, undo)
        if not what.cls:
            return -1
        what = what.require_cls
        if self.literal_tuple != what.literal_tuple:
            return -1
        # A defaulted None also resolves the original optional slot.
        if (
            self.name == Stdlib.Optional
            and what.name == Stdlib.NoneType
            and len(self.generics) == 1
            and self[0].unbound
        ):
            return self[0].unify(what, undo)
        if self.name == Stdlib.NoneType and what.name == Stdlib.Optional:
            return what.unify(self, undo)
        if self.name == what.name == Stdlib.UnrealizedType:
            if self[0] is what[0]:
                return 0
            # instantiate + unify!
            left = self[0].instantiate(0, Type.InstantiateContext(self.cache))
            right = what[0].instantiate(0, Type.InstantiateContext(self.cache))
            return left.unify(right, undo)
        score = 3
        if self.name == what.name == Stdlib.NTuple:
            self_n, what_n = self[0], what[0]
            self_i, what_i = self_n.int, what_n.int
            if self_i is not None and what_i is not None:
                self_t, what_t = self[1].require_cls, what[1].require_cls
                count = self_i * len(self_t.generics)
                if count != what_i * len(what_t.generics):
                    return -1
                for i in range(count):
                    # Check generics.
                    if (
                        part := self_t[i % len(self_t.generics)].unify(
                            what_t[i % len(what_t.generics)], undo
                        )
                    ) < 0:
                        return part
                    score += part
                return score
        elif what.name == Stdlib.NTuple:
            return what.unify(self, undo)
        elif self.name == Stdlib.NTuple and what.name == Stdlib.Tuple:
            self_n = self[0]
            if (count := self_n.int) is not None:
                self_t = self[1].require_cls
                if count * len(self_t.generics) != len(what.generics):
                    return -1
                for idx in range(len(self_t.generics) * count):
                    if (part := self_t[idx % len(self_t.generics)].unify(what[idx], undo)) < 0:
                        return part
                    score += part
            else:
                count = len(what.generics)
                # If we are unifying NT[N, T] and T[X, X, ...], we assume that N is number of X
                if (part := self_n.unify(IntLiteral(value=count, cache=self.cache), undo)) < 0:
                    return part

                from ..passes.typecheck.utils import generate_tuple, instantiate

                # If we are unifying NT[N, T] and T[X, X, ...], we assume that N is number of X's
                ctx = self.cache.type_ctx
                assert ctx
                tuple_type = generate_tuple(ctx, 1)
                if count:
                    tup = instantiate(ctx, tuple_type, [what[0]]).require_cls
                    for generic in what.generics[1:]:
                        if (part := tup[0].unify(generic.type, undo)) < 0:
                            return part
                        score += part
                else:
                    tup = instantiate(ctx, tuple_type).require_cls
                if (part := self[1].unify(tup, undo)) < 0:
                    return part
            return score

        if self.name != what.name:
            return -1
        if len(self.generics) != len(what.generics):
            return -1
        for left, right in zip(self.generics, what.generics):
            if self.literal_tuple and left.static_kind != right.static_kind:
                return -1
            if (part := left.type.unify(right.type, undo)) < 0:
                return part
            score += part
        return score

    def generalize(self, level: int) -> Type:
        if self.immutable or (not self.generics and Codon.is_exact_type(self, Class)):
            return self
        # A plain monomorphic leaf has no inference variables or generic slots to
        # substitute. Derived function/union types must retain their own behavior.
        # UnrealizedType needs this to avoid recursive references.
        if self.name == Stdlib.UnrealizedType and self.generics and self[0] and self[0].cls:
            return self
        return Class(
            self.name,
            [g.generalize(level) for g in self.generics],
            self.is_tuple,
            self.literal_tuple,
            cache=self.cache,
            info=self.info,
        )

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        if self.immutable or (not self.generics and Codon.is_exact_type(self, Class)):
            return self
        # Share unrealized links as in generalize(), rather than copying their graphs.
        if self.name == Stdlib.UnrealizedType and self.generics and self[0] and self[0].cls:
            return self
        return Class(
            self.name,
            [g.instantiate(level, ctx) for g in self.generics],
            self.is_tuple,
            self.literal_tuple,
            cache=self.cache,
            info=self.info,
        )

    def has_unbounds(self, include_generics: bool):
        if self.name == Stdlib.UnrealizedType:
            return False
        return any(
            generic.type.has_unbounds(include_generics) for generic in self.generics if generic.type
        )

    def get_unbounds(self, include_generics: bool) -> list[Link]:
        result: list[Link] = []
        if self.name == Stdlib.UnrealizedType:
            return result
        for generic in self.generics:
            if generic.type:
                result = generic.type.get_unbounds(include_generics) + result
        return result

    def can_realize(self):
        if self.cache is not None and self.name in self.cache.incomplete_classes:
            return False
        if self.name == Stdlib.Type and not self.has_unbounds(include_generics=False):
            return True
        if self.name == Stdlib.UnrealizedType:
            return bool(self[0].cls)
        return all(generic.type.can_realize() for generic in self.generics if generic.type)

    def is_instantiated(self):
        if self.name == Stdlib.UnrealizedType:
            return bool(self[0].cls)
        return all(generic.type.is_instantiated() for generic in self.generics if generic.type)

    def to_string(self, mode: int) -> str:
        if canonical := self.canonical_optional():
            return canonical.to_string(mode)
        if self.name == Stdlib.Partial and self[3].cls and mode != 2:
            # Name: function[full_args](instantiated_args...)
            known = self.partial_mask
            function = self.partial_func
            positional = [generic.to_string(mode) for generic in self[1].require_cls.generics]

            values = []
            ai, gi = 0, 0
            for i in range(len(known)):
                if function.ast[i].is_value():
                    values.append(
                        (positional[ai] if known[i] is Class.Flag.Included else "...")
                        if ai < len(positional)
                        else "..."
                    )
                    ai += int(known[i] is Class.Flag.Included)
                else:
                    s = function.func_generics[gi].to_string(mode)
                    values.append(
                        (
                            s
                            if known[i] is Class.Flag.Included
                            else ("..." + ("" if not mode else s))
                        )
                        if ai < len(positional)
                        else "..."
                    )
                    gi += 1
            # unused *args (by default always 0 in mask)
            last = self[1].require_cls.generics[-1].type.cls if positional else None
            if positional and not (last and last.name == Stdlib.Tuple and not last.generics):
                values.append(positional[-1])
            if keywords := self[2].cls:
                shape, fields = keywords[0].int, keywords[1].cls
                if shape is not None and fields is not None:
                    assert 0 <= shape < len(self.cache.generated_tuple_names), f"bad id: {shape}"
                    for index, name in enumerate(self.cache.generated_tuple_names[shape]):
                        values.append(f"{name}={fields.generics[index].to_string(mode)}")
            fn_name = function.ast.name
            if mode == 0:
                fn_name = self.cache.rev(fn_name)
            return f"{fn_name}({','.join(values)})"
        else:
            values = [
                g.to_string(2 if self.literal_tuple and not g.is_runtime else mode)
                for g in self.generics
                if g.name
            ]
            name = self.name
            # Special formatting for Functions and Tuples
            if mode == 0:
                name = self.cache.rev(name)
            if self.literal_tuple:
                name = "LiteralTuple" if mode == 0 else Stdlib.LiteralTuple
            result = name if not values else f"{name}[{','.join(values)}]"
            return "int" if result == "Int[64]" else result

    def realized_name(self) -> str:
        if canonical := self.canonical_optional():
            return canonical.realized_name()
        if self._cached_name:
            return self._cached_name
        if self.name == Stdlib.Partial:
            result = self.to_string(1)
        else:
            values = []
            if self.name == Stdlib.Union and self[0].cls:
                values = [
                    "|".join(sorted({g.realized_name() for g in self[0].require_cls.generics}))
                ]
            else:
                values = [
                    g.to_string(2) if self.literal_tuple and not g.is_runtime else g.realized_name()
                    for g in self.generics
                    if g.name
                ]
            if self.literal_tuple:
                result = f"{Stdlib.LiteralTuple}[{','.join(values)}]"
            else:
                result = self.name if not values else f"{self.name}[{','.join(values)}]"
        if self.can_realize():
            self._cached_name = result
        return result

    def __getitem__(self, key) -> Type:
        return self.generics[key].type

    def __iter__(self):
        for g in self.generics:
            yield g.type

    def __len__(self):
        return len(self.generics)

    @property
    def partial(self) -> Class | None:
        if self.name == Stdlib.Partial and self[3].require_cls[0].func:
            return self
        return None

    @property
    def partial_func(self) -> Function:
        assert self.partial, "not a partial"
        return self[3].require_cls[0].require_func

    @property
    def partial_mask(self) -> list[Flag]:
        assert self.partial, "not a partial"
        return [Class.Flag(int(p)) for p in self[0].require_str.removeprefix("v")]

    @property
    def is_partial_virtual(self):
        assert self.partial, "not a partial"
        return self[0].require_str.startswith("v")

    @property
    def is_partial_empty(self):
        assert self.partial, "not a partial"
        args, kwargs = self[1].require_cls, self[2].require_cls
        return (
            len(args) == 1
            and not args[0].require_cls.generics
            and not kwargs[1].require_cls.generics
        )


@dataclass(init=False, eq=False)
class Literal(Class):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)

    def can_realize(self):
        return True

    def is_instantiated(self):
        return True

    def realized_name(self) -> str:
        return self.to_string(0)

    @abstractmethod
    def get_static_expr(self) -> ast.Expr:
        pass

    @property
    def runtime_type(self) -> Class:
        name = Stdlib.Int64 if isinstance(self, IntLiteral) else self.name
        cls = self.cache.find_class(name)
        assert cls
        return cls


@dataclass(init=False, eq=False)
class IntLiteral(Literal):
    value: int = 0

    def __init__(self, value: int = 0, **kwargs):
        super().__init__(**kwargs)
        self.name = Stdlib.Int
        self._cached_name = Stdlib.Int64
        self.value = value if CODON else (value + (1 << 63)) % (1 << 64) - (1 << 63)

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if isinstance(what, IntLiteral):
            return 1 if self.value == what.value else -1
        elif isinstance(what, Class):
            return self.runtime_type.unify(what, undo)
        elif isinstance(what, Link):
            return what.unify(self, undo)
        else:
            return -1

    def generalize(self, level: int) -> Type:
        return self

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        return self

    def to_string(self, mode: int):
        return f"{self.value}" if mode < 2 else f"Literal[{self.value}]"

    def get_static_expr(self) -> ast.Expr:
        return ast.IntExpr(self.value)


@dataclass(init=False, eq=False)
class StrLiteral(Literal):
    value: str = ""

    def __init__(self, value: str = "", **kwargs):
        super().__init__(**kwargs)
        self.name = Stdlib.String
        self.value = value

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if isinstance(what, StrLiteral):
            return 1 if self.value == what.value else -1
        elif isinstance(what, Class):
            return super().unify(what, undo)
        elif isinstance(what, Link):
            return what.unify(self, undo)
        else:
            return -1

    def generalize(self, level: int) -> Type:
        return self

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        return self

    def to_string(self, mode: int):
        # TODO: use value!r after cpp equality pass
        escapes = {
            7: "\\a",
            8: "\\b",
            12: "\\f",
            10: "\\n",
            13: "\\r",
            9: "\\t",
            11: "\\v",
            39: "\\'",
            92: "\\\\",
        }
        value = "".join(
            escapes.get(c, f"\\x{c:x}" if c < 32 or c >= 127 else chr(c))
            for c in self.value.encode("utf-8", errors="surrogateescape")
        )
        return f"'{value}'" if mode < 2 else f"Literal['{value}']"

    def get_static_expr(self) -> ast.Expr:
        return ast.StringExpr(value=self.value)


@dataclass(init=False, eq=False)
class BoolLiteral(Literal):
    value: bool = False

    def __init__(self, value: bool = False, **kwargs):
        super().__init__(**kwargs)
        self.name = Stdlib.Bool
        self.value = value

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if isinstance(what, BoolLiteral):
            return 1 if self.value == what.value else -1
        elif isinstance(what, Class):
            return super().unify(what, undo)
        elif isinstance(what, Link):
            return what.unify(self, undo)
        else:
            return -1

    def generalize(self, level: int) -> Type:
        return self

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        return self

    def to_string(self, mode: int):
        # Use 0/1 for now for compactness
        # TODO: use True/False
        return str(int(self.value)) if mode < 2 else f"Literal[{self.value}]"

    def get_static_expr(self) -> ast.Expr:
        return ast.BoolExpr(self.value)


@dataclass(init=False, eq=False)
class Function(Class):
    """
    A generic type that represents a Codon function instantiation.
    It inherits ClassType that realizes Function[...].
    """

    # Canonical AST node.
    ast: ast.FunctionStmt
    # Function generics (e.g. T in def foo[T](...)).
    func_generics: list[Generic]
    # Enclosing class or a function.
    func_parent: Type | None = None

    def __init__(
        self,
        ast: ast.FunctionStmt,
        func_generics: list[Generic] | None = None,
        func_parent: Type | None = None,
        **kwargs,
    ):
        super().__init__(**kwargs)
        self.ast = ast
        self.func_generics = [] if func_generics is None else func_generics
        self.func_parent = func_parent

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if self is what:
            return 0
        score = 2
        if isinstance(what, Function):
            # Check if names and parents match.
            if self.func_name != what.func_name or (
                (self.func_parent is None) != (what.func_parent is None)
            ):
                return -1
            part = 0
            if self.func_parent and what.func_parent:
                if (part := self.func_parent.unify(what.func_parent, undo)) < 0:
                    return part
                score += part
            # Check if function generics match.
            assert len(self.func_generics) == len(what.func_generics), (
                f"generic size mismatch for {self.func_name}"
            )
            for left, right in zip(self.func_generics, what.func_generics):
                if (part := left.type.unify(right.type, undo)) < 0:
                    return part
                score += part
        part = super().unify(what, undo)
        return part if part < 0 else score + part

    def generalize(self, level: int) -> Type:
        return Function(
            self.ast,
            [g.generalize(level) for g in self.func_generics],
            None if self.func_parent is None else self.func_parent.generalize(level),
            name=self.name,
            generics=[g.generalize(level) for g in self.generics],
            is_tuple=self.is_tuple,
            cache=self.cache,
            info=self.info,
        )

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        func_generics: list[Generic] = []
        for g in self.func_generics:
            t = g.instantiate(level, ctx)
            func_generics.append(t)
            if ctx.cache and t and g.id in ctx.cache:
                ctx.cache[g.id] = t.type
        return Function(
            self.ast,
            func_generics,
            None if self.func_parent is None else self.func_parent.instantiate(level, ctx),
            name=self.name,
            generics=[g.instantiate(level, ctx) for g in self.generics],
            is_tuple=self.is_tuple,
            cache=self.cache,
            info=self.info,
        )

    def has_unbounds(self, include_generics: bool):
        if any(g.type.has_unbounds(include_generics) for g in self.func_generics if g.type):
            return True
        if self.func_parent and self.func_parent.has_unbounds(include_generics):
            return True
        if any(g.has_unbounds(include_generics) for g in self if g):
            return True
        ret = self.ret_type
        return ret is not None and ret.has_unbounds(include_generics)

    def get_unbounds(self, include_generics: bool) -> list[Link]:
        result: list[Link] = []
        for generic in self.func_generics:
            if generic.type:
                result = generic.type.get_unbounds(include_generics) + result
        if self.func_parent:
            result = self.func_parent.get_unbounds(include_generics) + result
        # Important: return type unbounds are not important, so skip them.
        for generic in self:
            if generic:
                result = generic.get_unbounds(include_generics) + result
        return result

    def can_realize(self):
        # Self must not defer __init__
        allow_passthrough = self.ast.has(ast.Attr.AllowPassThrough)

        def can_realize(typ: Type) -> bool:
            if typ.can_realize():
                return True
            if not allow_passthrough:
                return False
            return all(
                u.kind is not Link.Kind.Generic and u.pass_through
                for u in typ.get_unbounds(include_generics=True)
            )

        # Important: return type does not have to be realized.
        for arg in self:
            if not arg.func and not can_realize(arg):
                return False
        generics = all(
            not g.type
            or g.type.can_realize()
            or (
                allow_passthrough
                and g.name
                and self.cache.rev(g.name) == "Self"
                and can_realize(g.type)
            )
            for g in self.func_generics
        )
        return generics and (not self.func_parent or can_realize(self.func_parent))

    def replace_arg_types(self, replacements):
        """
        Replace non-null argument types, preserving shared tuples and cached names.
        """
        assert len(replacements) == len(self), "function argument count mismatch"
        args = Class(base=self.arg_type)
        args.generics = [copy.copy(g) for g in args.generics]
        for generic, replacement in zip(args.generics, replacements):
            if replacement:
                generic.type = replacement
        self.generics[0].type = args
        self._cached_name = ""

    def is_instantiated(self):
        ret_type = self.ret_type
        removed: Type | None = None
        if isinstance(ret_type, Function) and cast(Function, ret_type).func_parent is self:
            ret_fn = cast(Function, ret_type)
            removed = ret_fn.func_parent
            ret_fn.func_parent = None
        result = all(g.type.is_instantiated() for g in self.func_generics if g.type)
        if self.func_parent:
            result = result and self.func_parent.is_instantiated()
        result = result and super().is_instantiated()
        if removed:
            assert isinstance(ret_type, Function)
            ret_type.func_parent = removed
        return result

    def to_string(self, mode: int) -> str:
        generic_values: list[str] = []
        for generic in self.func_generics:
            if generic.name:
                assert generic.type
                if mode < 2:
                    generic_values.append(generic.type.to_string(mode))
                else:
                    generic_values.append(
                        f"{self.cache.rev(generic.name)}={generic.type.to_string(mode)}"
                    )
        values: list[str] = []
        ret = self.ret_type
        # Important: return type does not have to be realized.
        if mode == 2:
            assert ret, "function return type is null"
            values.append(f"RET={ret.to_string(mode)}")
        if mode < 2 or self.ast is None:
            for arg in self:
                values.append(arg.to_string(mode))
        else:
            sig_idx = 0
            for param in self.ast:
                if param.is_generic():
                    continue
                values.append(f"{param.name}={self[sig_idx].to_string(mode)}")
                sig_idx += 1
        merged = ",".join(generic_values)
        args = ",".join(values)
        merged = args if not merged else f"{merged};{args}"
        name = self.ast.name
        if mode == 0:
            name = self.cache.rev(name)
        if mode == 2 and self.func_parent:
            merged += f";{self.func_parent.to_string(mode)}"
        return name if not merged else f"{name}[{merged}]"

    def realized_name(self):
        generic_values = ",".join(g.realized_name() for g in self.func_generics if g.name)
        arg_values = []
        for arg in self.generics[0].type.require_cls.generics:
            arg_values.append(
                arg.type.realized_name() if isinstance(arg.type, Function) else arg.realized_name()
            )
        arguments = ",".join(arg_values)
        values = arguments if not generic_values else f"{arguments},{generic_values}"
        # Important: return type does not have to be realized.
        parent = "" if self.func_parent is None else f"{self.func_parent.realized_name()}:"
        suffix = "" if not values else f"[{values}]"
        return f"{parent}{self.func_name}{suffix}"

    @property
    def arg_type(self):
        return self.generics[0].type.require_cls

    @property
    def ret_type(self) -> Type:
        return self.generics[1].type

    @property
    def func_name(self) -> str:
        assert self.ast
        return self.ast.name

    def __getitem__(self, index: int) -> Type:
        return self.arg_type[index]

    def __iter__(self):
        for g in self.arg_type.generics:
            yield g.type

    def __len__(self):
        return len(self.arg_type.generics)


@dataclass(init=False, eq=False)
class Union(Class):
    def __init__(
        self,
        generics: list[Generic] | None = None,
        cache: Cache | None = None,
        info: ast.Node.SrcInfo | None = None,
    ):
        super().__init__(
            name=Stdlib.Union,
            generics=generics,
            is_tuple=True,
            cache=cache,
            info=info,
        )

    def generalize(self, level: int) -> Type:
        return Union(
            generics=cast(Class, super().generalize(level)).generics,
            cache=self.cache,
            info=self.info,
        )

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        return Union(
            generics=cast(Class, super().instantiate(level, ctx)).generics,
            cache=self.cache,
            info=self.info,
        )

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if isinstance(what, Union):
            if not self.can_realize() or not what.can_realize():
                # Do not hard-unify if we have unbounds
                return 0
            self_t = self.get_realization_types()
            what_t = what.get_realization_types()
            if len(self_t) != len(what_t):
                return -1
            score = 2
            for s, t in zip(self_t, what_t):
                if (part := s.unify(t, undo)) < 0:
                    return part
                score += part
            return score
        elif isinstance(what, Link):
            return what.unify(self, undo)
        else:
            return -1

    def to_string(self, mode: int) -> str:
        if mode == 2 or not self.generics or not self[0].cls:
            return super().to_string(mode)
        values = sorted({g.to_string(mode) for g in self[0].require_cls.generics})
        joined = "|".join(values)
        name = self.cache.rev(self.name) if mode == 0 else self.name
        return name if not joined else f"{name}[{joined}]"

    def realized_name(self) -> str:
        assert self.can_realize(), f"cannot realize {self.to_string(2)}"
        return super().realized_name()

    def get_realization_types(self) -> list[Class]:
        assert self.can_realize(), f"cannot realize {self.to_string(2)}"
        assert self.generics and self[0].cls, "union realization tuple is null"
        realization: dict[str, Class] = {}
        for generic in self[0].require_cls.generics:
            if generic.type:
                realization[generic.type.realized_name()] = generic.type.require_cls
        return [realization[key] for key in sorted(realization)]


@dataclass(init=False, eq=False)
class Trait(Type):
    def __init__(self, cache: Cache | None = None, info: ast.Node.SrcInfo | None = None):
        super().__init__(cache=cache, info=info)

    def can_realize(self):
        return False

    def is_instantiated(self):
        return False

    def realized_name(self):
        return ""


@dataclass(init=False, eq=False)
class CallableTrait(Trait):
    args: list[Type]

    def __init__(
        self,
        args: list[Type] | None = None,
        cache: Cache | None = None,
        info: ast.Node.SrcInfo | None = None,
    ):
        super().__init__(cache=cache, info=info)
        self.args = [] if args is None else args

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if what.cls:
            if what == Stdlib.NoneType:
                return 1
            if not self.args:
                return (
                    1
                    if (what == Stdlib.Function or what.partial or what == Stdlib.TypeWrap)
                    else -1
                )

            from ..passes.typecheck import overload

            assert self.cache is not None and self.cache.type_ctx is not None
            return (
                1
                if overload.match_callable(
                    self.cache.type_ctx,
                    what,
                    [
                        ast.CallExpr.Arg(value=ast.NoneExpr(type=g.type))
                        for g in self.args[0].require_cls.generics
                    ],
                    self.args[1],
                    undo,
                )
                >= 0
                else -1
            )
        if link := what.link:
            if link.kind is Link.Kind.Link:
                assert link.type
                return self.unify(link.type, undo)
            if link.kind is Link.Kind.Unbound:
                if link.trait is not None:
                    trait_u = link.trait
                    if not isinstance(trait_u, CallableTrait) or len(trait_u.args) != len(
                        self.args
                    ):
                        return -1
                    for arg, other in zip(self.args, trait_u.args):
                        if arg.unify(other, undo) == -1:
                            return -1
                return 1
        return -1

    def __copy__(self):
        return Codon.shallow_copy(self)

    def __bool__(self) -> bool:
        return True

    def generalize(self, level: int) -> Type:
        ret = copy.copy(self)
        ret.args = [arg.generalize(level) for arg in self.args]
        return ret

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        ret = copy.copy(self)
        ret.args = [arg.instantiate(level, ctx) for arg in self.args]
        return ret

    def to_string(self, mode: int):
        if len(self.args) < 2:
            return "CallableTrait[]"
        value = self.args[0].to_string(mode)
        input_value = value.removeprefix("Tuple")
        return f"CallableTrait[{input_value},{self.args[1].to_string(mode)}]"


@dataclass(init=False, eq=False)
class TypeTrait(Trait):
    type: Type

    def __init__(
        self, type: Type, cache: Cache | None = None, info: ast.Node.SrcInfo | None = None
    ):
        super().__init__(cache=cache if cache is not None else type.cache, info=info)
        self.type = type

    def unify(self, what: Type, undo: Type.UnifyContext | None = None) -> int:
        if self.type is None:
            return -1
        if what.cls:
            # does not make sense otherwise and results in infinite cycles
            return what.unify(self.type, undo)
        if what.unbound:
            return 0
        return -1

    def __copy__(self):
        return Codon.shallow_copy(self)

    def __bool__(self) -> bool:
        return True

    def generalize(self, level: int) -> Type:
        ret = copy.copy(self)
        ret.type = self.type.generalize(level)
        return ret

    def instantiate(self, level: int, ctx: Type.InstantiateContext) -> Type:
        ret = copy.copy(self)
        ret.type = self.type.instantiate(level, ctx)
        return ret

    def to_string(self, mode: int):
        cls = self.type.cls
        name = cls.name if cls else "-"
        return f"Trait[{name}]"
