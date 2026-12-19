# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


import copy
import sys
from contextlib import contextmanager
from dataclasses import dataclass
from typing import TYPE_CHECKING, cast

from ... import ast, cache
from ...ast.types import Stdlib
from ...bridge import Codon
from ...error import ErrorMessage, ParserErrors, TypecheckError
from . import infer
from .classes import generate_tuple
from .ctx import TypeContext

if TYPE_CHECKING:
    from . import TypeVisitor


def unify(ctx: TypeContext, left: ast.types.Type, right: ast.types.Type):
    assert left, "lhs is nullptr"
    assert right, "rhs is nullptr"  # Type::operator<<
    undo = ast.types.Type.UnifyContext()
    if left.unify(right, undo) < 0:
        undo.undo()
        raise TypecheckError(ctx.info, f"'{left}' does not match expected type '{right}'")
    return left


def is_subtype_mro(ctx: TypeContext, sub: ast.types.Class | None, base: ast.types.Type | None) -> bool:
    if not sub or not base:
        return False
    cls_data = get_class(ctx, sub)
    if not cls_data:
        return False
    for umt in cls_data.mro:
        mt = instantiate(ctx, umt, sub)
        if can_unify(mt, base):
            return True
    return False


def can_unify(a: ast.types.Type | None, b: ast.types.Type | None) -> bool:
    if a is None or b is None:
        return False
    undo = ast.types.Type.UnifyContext()
    score = a.unify(b, undo)
    undo.undo()
    return score >= 0


def eval_static_true(typ: ast.types.Type | None) -> bool | None:
    if not typ or typ.is_runtime or not typ.can_realize():
        return None
    if isinstance(typ, ast.types.StrLiteral):
        return len(typ.value) > 0
    if isinstance(typ, ast.types.IntLiteral):
        return typ.value != 0
    if isinstance(typ, ast.types.BoolLiteral):
        return typ.value
    if (s := typ.str) is not None:
        return len(s) > 0
    if (i := typ.int) is not None:
        return i != 0
    if (b := typ.bool) is not None:
        return b
    return None


def unpack_tuple_types(
    visitor: TypeVisitor, expr: ast.Expr
) -> list[tuple[str, ast.types.Type]] | None:
    """
    Unpack a Tuple or KwTuple expression into (name, type) vector.
    Name is empty when handling Tuple; otherwise it matches names of KwTuple.
    """
    result: list[tuple[str, ast.types.Type]] = []
    match expr.orig or expr:
        case ast.TupleExpr(items=items):
            for idx, arg in enumerate(items):
                arg = visitor.visit_expr(arg)
                if not arg.cls:
                    return None
                items[idx] = arg
                assert arg.type
                result.append(("", arg.type))
            return result
        case ast.CallExpr():
            value = extract_class_type(visitor.ctx, expr.type)
            if (
                value != ast.types.Stdlib.FixedDict
                or not (tuple_values := value[1].cls)
                or not value[0].can_realize()
            ):
                return None
            assert tuple_values.name.startswith(Stdlib.Tuple), "bad FixedDict argument"
            tuple_id = value[0].require_int
            assert 0 <= tuple_id < len(visitor.ctx.cache.generated_tuple_names)
            names = visitor.ctx.cache.generated_tuple_names[tuple_id]
            for idx in range(len(tuple_values.generics)):
                if not (item_type := tuple_values[idx]):
                    return None
                result.append((names[idx], item_type))
            return result
        case _:
            return None


@dataclass
class RecordField:
    name: str
    path: list[str]


def get_record_fields(ctx: TypeContext, cls: ast.types.Class) -> list[RecordField]:
    if cls == ast.types.Stdlib.FixedDict:
        shape = cls[0].require_int
        assert 0 <= shape < len(ctx.cache.generated_tuple_names), f"bad id: {shape}"
        return [
            RecordField(name, ["_values", f"item{index + 1}"])
            for index, name in enumerate(ctx.cache.generated_tuple_names[shape])
        ]
    return [RecordField(field.name, [field.name]) for field in get_class_fields(ctx, cls)]


def get_record_field(expr: ast.Expr, field: RecordField) -> ast.Expr:
    for member in field.path:
        expr = ast.DotExpr(expr, member)
    return expr


def extract_record(ctx: TypeContext, expr: ast.Expr) -> list[tuple[str, ast.Expr]]:
    assert expr.cls
    return [
        (field.name, get_record_field(expr, field)) for field in get_record_fields(ctx, expr.cls)
    ]


def get_class_fields(ctx: TypeContext, cls: ast.types.Class) -> list[cache.ClassData.Field]:
    cls_data = get_class(ctx, cls.name)
    fields = [] if not cls_data else list(cls_data.fields)
    # Tuple has MAX_TUPLE fields; copy only the requested prefix, not the whole table.
    if cls.name == ast.types.Stdlib.Tuple:
        fields = fields[: len(cls.generics)]
    return fields


def get_class_field_types(ctx: TypeContext, cls: ast.types.Class) -> list[ast.types.Type]:
    result: list[ast.types.Type] = []
    with with_class_generics(ctx, cls):
        for field in get_class_fields(ctx, cls):
            field_type = instantiate_class_field(ctx, field, cls)
            if not field_type.can_realize() and field.type_expr is not None:
                type_expr = ctx.cache.typecheck(field.type_expr.clone(clean=True), ctx=ctx)
                field_type |= extract_type(ctx, type_expr)
            result.append(field_type)
    return result


def instantiate_class_field(ctx, field, cls):
    if field.type:
        typ = instantiate(ctx, field.type, cls)
        return get_underlying_static_type(ctx, typ) if cls.literal_tuple else typ
    # Deduced fields have a separate inference slot for each specialization.
    if cls.can_realize():
        realization = get_class(ctx, cls).realizations.get(ast.types.Class.realized_name(cls))
        if realization:
            for name, typ in realization.fields:
                if name == field.name:
                    return typ
    return instantiate_unbound(ctx)


def extract_type(ctx: TypeContext, value) -> ast.types.Type:
    match value:
        case ast.IdExpr(value=ast.types.Stdlib.Type):
            assert value.type
            return value.type
        case ast.InstantiateExpr(expr=ast.IdExpr(value=ast.types.Stdlib.Type)):
            # The expression for type[T] is type[type[T]].
            return value.type.require_cls[0]
        case ast.Expr():
            return extract_type(ctx, value.type)
        case ast.types.Type():
            result: ast.types.Type = cast(ast.types.Type, value)
            while result == ast.types.Stdlib.Type and not is_metaclass_type(result):
                result = result.require_cls[0]
            return result
        case ast.types.Stdlib.Type:
            return ctx[value].type
        case str():
            return extract_type(ctx, ctx[value].type)
        case _:
            raise TypecheckError("expected a type, expression, or canonical name")


def extract_class_type(ctx: TypeContext, value) -> ast.types.Class:
    cls = extract_type(ctx, value).cls
    assert cls, "bad class"
    return cls


def is_unbound(value) -> bool:
    if value is None:
        return False
    v = Codon.unwrap(value)
    typ: ast.types.Type | None = v.type if isinstance(v, ast.Expr) else v
    return typ is not None and typ.unbound is not None


def has_overloads(ctx: TypeContext, root: str) -> bool:
    overloads = ctx.cache.overloads.get(root)
    return bool(overloads) and len(overloads) > 1


def get_overloads(ctx: TypeContext, root: str):
    return ctx.cache.overloads[root]


def get_unmangled_name(ctx: TypeContext, name: str) -> str:
    if name in ctx.cache.reverse_identifier_lookup:
        return ctx.cache.rev(name)
    return name


def get_user_facing_name(ctx: TypeContext, name: str) -> str:
    result = get_unmangled_name(ctx, name)
    result = result.removeprefix("$")
    return result


def get_class(ctx: TypeContext, value) -> cache.ClassData | None:
    if isinstance(value, str):
        name = value
    else:
        name = value.require_cls.name
    return ctx.cache.classes.get(name)


def get_function(ctx: TypeContext, value) -> cache.FunctionData | None:
    if isinstance(value, str):
        name = value
    else:
        name = value.require_func.func_name
    return ctx.cache.functions.get(name)


def get_class_realization(ctx: TypeContext, typ: ast.types.Type) -> cache.ClassData.Realization:
    assert typ.can_realize(), "bad class"
    cls_data = get_class(ctx, typ)
    assert cls_data, "bad class"
    cls_obj = typ.require_cls
    realization = cls_data.realizations.get(cls_obj.realized_name())
    assert realization, f"bad class realization: {typ.to_string(2)}"
    return realization


def get_root_name(ctx: TypeContext, typ: ast.types.Function) -> str:
    fn = ctx.cache.functions.get(typ.func_name)
    assert fn and fn.root_name, "bad function"
    return fn.root_name


def is_type_expr(expr: ast.Expr | None):
    return bool(expr and expr.type and expr.type == ast.types.Stdlib.Type)


def is_function_expr(expr: ast.Expr | None, fn_name: str = ""):
    fn = expr.type.func if expr and expr.type else None
    return bool(fn and (not fn_name or fn.func_name == fn_name))


def get_import_module(ctx: TypeContext, name: str) -> cache.Import:
    module = ctx.cache.imports.get(name)
    assert module, "bad import"
    return module


def is_dispatch(value):
    if value is None:
        return False
    v = Codon.unwrap(value)
    if isinstance(v, str):
        return v.endswith(cache.FN_DISPATCH_SUFFIX)
    if isinstance(v, ast.FunctionStmt):
        return v.name.endswith(cache.FN_DISPATCH_SUFFIX)
    typ = v.func
    return bool(typ and typ.ast and typ.ast.name.endswith(cache.FN_DISPATCH_SUFFIX))


def is_dispatch_stmt(stmt: ast.FunctionStmt | None) -> bool:
    return bool(stmt and is_dispatch(stmt.name))


def is_dispatch_type(typ: ast.types.Type) -> bool:
    return bool(typ.func and is_dispatch_stmt(typ.func.ast))


def is_heterogenous(ctx: TypeContext, typ: ast.types.Class):
    if not typ or not typ.is_tuple:
        return False
    fields = []
    if typ == ast.types.Stdlib.Tuple and not typ.literal_tuple:
        fields = [g.type for g in typ.generics if g.type]
    else:
        fields = get_class_field_types(ctx, typ)
    if len(fields) > 1:
        first = fields[0].realized_name()
        for field in fields[1:]:
            if field.realized_name() != first:
                return True
    return False


def add_class_generics(
    ctx: TypeContext,
    typ: ast.types.Class,
    function: bool = False,
    only_mangled: bool = False,
    instantiate: bool = False,
) -> set[str]:
    added: set[str] = set()

    def add_generic(generic: ast.types.Generic):
        typ = generic.type
        if instantiate:
            if (link := typ.link) and link.kind is ast.types.Link.Kind.Generic:
                lx = copy.copy(link)
                lx.kind = ast.types.Link.Kind.Unbound
                typ = lx
        assert generic.static_kind is ast.types.Type.Behaviour.Runtime or not typ.is_runtime
        if generic.static_kind is ast.types.Type.Behaviour.Runtime and (
            typ != ast.types.Stdlib.Type or is_metaclass_type(typ)
        ):
            typ = instantiate_type_var(ctx, typ)
        name = generic.name if only_mangled else get_unmangled_name(ctx, generic.name)
        value = ctx.add_item(name, generic.name, typ)
        added.add(name)
        if name != generic.name:
            added.add(generic.name)
        value.generic = True

    if function and typ.func:
        parent = typ.func.func_parent
        while parent is not None:
            if isinstance(parent, ast.types.Function):
                # Add parent function generics
                for generic in parent.func_generics:
                    add_generic(generic)
                parent = parent.func_parent
            elif isinstance(parent, ast.types.Class):
                # Add parent class generics
                for generic in parent.generics:
                    add_generic(generic)
                break
            else:
                assert False, f"not a class: {parent}"
        for generic in typ.func.func_generics:
            add_generic(generic)
    else:
        for generic in typ.generics:
            add_generic(generic)
    return added


def instantiate_type_var(ctx: TypeContext, typ: ast.types.Type) -> ast.types.Type:
    # A local variable named "type" must not replace the standard type constructor.
    return instantiate(ctx, get_stdlib_type(ctx, ast.types.Stdlib.Type), [typ])


def get_metaclass_type(ctx):
    """
    Create the concrete type metaclass without the type[T] wrapper's generic.
    """
    typ = ast.types.Class(base=get_stdlib_type(ctx, ast.types.Stdlib.Type))
    typ.generics = []
    return typ


def is_metaclass_type(typ):
    """
    Identify the concrete, zero-argument type metaclass.
    """
    return bool(typ and typ == ast.types.Stdlib.Type and not typ.require_cls.generics)


def get_self_type(ctx, typ):
    receiver = get_underlying_static_type(ctx, typ).cls
    # python_pybridge: Function methods take a runtime function pointer. Binding
    # Self to a compile-time FuncType would erase their self argument from CIR.
    # TODO: why?!
    if receiver and receiver.func:
        return ast.types.Class(base=receiver)
    if receiver and receiver.literal_tuple:
        return get_tuple_storage_type(ctx, receiver)
    return receiver


def is_literal_tuple_param(ctx, param):
    return bool(
        param.type
        and param.type.type
        and param.get_name_with_stars()[0] == 1
        and extract_type(ctx, param.type) == ast.types.Stdlib.LiteralTuple
    )


def make_literal_tuple_type(
    ctx: TypeContext, elements: list[ast.types.Type], storage: ast.types.Class | None = None
) -> ast.types.Class:
    from .classes import generate_tuple

    if storage is None:
        storage = instantiate(ctx, generate_tuple(ctx, len(elements)), elements).require_cls
    pack = ast.types.Class(base=storage)
    pack.literal_tuple = True
    pack._cached_name = ""
    for index, element in enumerate(elements):
        if literal := element.literal:
            pack.generics[index].type = literal
            pack.generics[index].static_kind = literal.static_kind
    return pack


def get_tuple_storage_type(ctx, tuple_type):
    storage = ast.types.Class(base=tuple_type)
    storage.literal_tuple = False
    storage._cached_name = ""
    for element in storage.generics:
        element.type = get_underlying_static_type(ctx, element.type)
        element.static_kind = ast.types.Type.Behaviour.Runtime
    return storage


def cast_tuple_representation(ctx, value, target):
    annotation = ast.IdExpr(
        target.realized_name(), type=instantiate_type_var(ctx, target), done=True
    )
    return ast.CallExpr(
        ast.IdExpr(ast.types.mangle(cls=ast.types.Stdlib.Type, func="_force_value_cast")),
        [value, annotation],
    )


def register_global(ctx: TypeContext, name: str):
    if name not in ctx.cache.globals:
        ctx.cache.globals[name] = None


def get_stdlib_type(ctx: TypeContext, type_name: str) -> ast.types.Class:
    item = ctx.cache.type_ctx.get(type_name)
    if item is None:
        item = get_import_module(ctx, cache.STDLIB_IMPORT).ctx[type_name]
    typ = item.type
    if type_name == ast.types.Stdlib.Type:
        return typ.require_cls
    else:
        return extract_class_type(ctx, typ)


def extract_func_generic(typ: ast.types.Type, idx: int = 0) -> ast.types.Type:
    return typ.require_func.func_generics[idx].type


def get_class_method(ctx: TypeContext, typ: ast.types.Type, member: str) -> str:
    if class_data := get_class(ctx, typ):
        if method := class_data.methods.get(member):
            return method
    assert False, f"cannot find '{member}' in {typ}"


def get_temporary_var(ctx: TypeContext, prefix: str) -> str:
    return ctx.cache.get_temporary_var(prefix)


def get_param_type(typ: ast.types.Type | None) -> ast.Expr | None:
    if typ is None:
        return None
    if typ == ast.types.Stdlib.Type:
        return ast.IdExpr(ast.types.Stdlib.Type)
    if not typ.is_runtime:
        return ast.IdExpr(typ.static_kind.literal_name())
    return None


def has_side_effect(expr: ast.Expr):
    # TODO: What if StringExpr has a nested value as a f-string?
    # TODO: DotExpr(IdExpr)?!
    match expr:
        case ast.IdExpr():
            return False
        case ast.NoneExpr() | ast.BoolExpr() | ast.IntExpr() | ast.FloatExpr() | ast.StringExpr():
            return False
        case ast.EllipsisExpr() | ast.YieldExpr():
            return False
        case ast.InstantiateExpr():
            return False
        case _:
            return True


def get_head_expr(expr: ast.Expr) -> ast.Expr:
    result = expr
    while isinstance(result, ast.StmtExpr):
        result = result.expr
    return result


def is_import_fn(name: str):
    return name.startswith("%_import_")


def get_underlying_static_type(ctx: TypeContext, typ: ast.types.Type) -> ast.types.Type:
    if literal := typ.literal:
        return literal.runtime_type
    if not typ.is_runtime:
        return get_stdlib_type(ctx, typ.static_kind.literal_name()[len(Stdlib.Literal) :])
    return typ


def instantiate_unbound(
    ctx: TypeContext,
    info: ast.Node.SrcInfo | None = None,
    level: int | None = None,
    static_kind: ast.types.Type.Behaviour = ast.types.Type.Behaviour.Runtime,
    trait: ast.types.Type | None = None,
) -> ast.types.Link:
    """Create an unbound type with the provided typechecking level."""
    identifier = ctx.cache.unbound_count
    ctx.cache.unbound_count += 1
    return ast.types.Link(
        cache=ctx.cache,
        info=info or ctx.info,
        kind=ast.types.Link.Kind.Unbound,
        id=identifier,
        level=level or ctx.typecheck_level,
        static_kind=static_kind,
        trait=trait,
    )


def instantiate(
    ctx: TypeContext,
    root,
    generics=None,
    info: ast.Node.SrcInfo | None = None,
):
    """
    Call `type->instantiate`.
    Prepare the generic instantiation table with the given a generic parameter.
    Example: when instantiating list[T].foo, generics=list[int].foo will ensure that
    T=int.
    """

    typ: ast.types.Type = (
        get_stdlib_type(ctx, root)
        if isinstance(root, str)
        else cast(ast.types.Type, Codon.unwrap(root))
    )
    instantiate_ctx = ast.types.Type.InstantiateContext(ctx.cache)

    cls_type: ast.types.Class | None = None
    if generics is not None:
        g = Codon.unwrap(generics) if hasattr(generics, "__val__") else generics
        if isinstance(g, list):
            cls_root = typ.require_cls
            typ = cls_root
            if len(g) != len(cls_root.generics):
                raise TypeError(
                    f"generic mismatch for "
                    f"{get_user_facing_name(ctx, cls_root.name)}: "
                    f"expected {len(cls_root.generics)}, got {len(g)}"
                )
            # dummy generic type
            cls_type = ast.types.Class(cache=ctx.cache, name="")
            for idx, generic_type in enumerate(g):
                generic = cls_root.generics[idx]
                assert generic.type is not None, "generic is null"
                g_type: ast.types.Type = Codon.unwrap(generic_type)
                if generic.is_runtime and g_type.literal:
                    g_type = g_type.literal.runtime_type
                cls_type.generics.append(
                    ast.types.Generic(generic.name, g_type, generic.id, generic.static_kind)
                )
        elif isinstance(g, ast.types.Class):
            cls_type = get_underlying_static_type(ctx, g).require_cls

    if cls_type is not None:

        def bind_generics(scope):
            for generic in scope.generics:
                if generic.type is None:
                    continue
                if not ((link := generic.type.link) and link.kind is ast.types.Link.Kind.Generic):
                    instantiate_ctx.cache[generic.id] = generic.type

        bind_generics(cls_type)
        if fn := typ.func:
            # Methods belong to the defining class. Bind its specialized generics through the MRO.
            parent = fn.func_parent
            while parent and parent.func:
                parent = parent.func.func_parent
            enclosing = parent.cls if parent else None
            if enclosing and enclosing.generics and enclosing.name != cls_type.name:
                if receiver := get_class(ctx, cls_type):
                    for base in receiver.mro:
                        if base.name == enclosing.name:
                            bind_generics(
                                base.instantiate(ctx.typecheck_level, instantiate_ctx).require_cls
                            )
                            break
            # Self binds to the static receiver, including non-polymorphic tuple types.
            for generic in fn.func_generics:
                if get_unmangled_name(ctx, generic.name) == "Self":
                    if self_type := get_self_type(ctx, cls_type):
                        instantiate_ctx.cache[generic.id] = self_type

    instantiated = typ.instantiate(ctx.typecheck_level, instantiate_ctx)
    for value in instantiate_ctx.cache.values():
        if isinstance(value, ast.types.Link):
            value.info = info or ctx.info
            if value.default_type and ctx.base:
                ctx.base.pending_defaults.setdefault(0, set()).add(value)
    if isinstance(root, str):
        return cast(ast.types.Class, instantiated)
    return cast(type(Codon.unwrap(root)), instantiated)


def find_method(
    ctx: TypeContext, typ: ast.types.Class | None, method: str
) -> list[ast.types.Function]:
    """Returns the list of generic methods that correspond to typeName.method."""
    result: list[ast.types.Function] = []

    def populate(class_data: cache.ClassData):
        root = class_data.methods.get(method)
        if root is None:
            return
        methods = get_overloads(ctx, root)
        for exact_method in reversed(methods):
            fn_data = get_function(ctx, exact_method)
            if is_dispatch(exact_method) or fn_data is None or fn_data.type is None:
                continue
            result.append(fn_data.type)

    if typ and typ == ast.types.Stdlib.Tuple and method == "__new__" and typ.generics:
        generate_tuple(ctx, len(typ.generics))
        tuple_class = get_class(ctx, ast.types.Stdlib.Tuple)
        if tuple_class:
            populate(tuple_class)
        for fn_type in result:
            if len(fn_type) == len(typ.generics):
                return [fn_type]
        return []

    if cls_data := None if typ is None else get_class(ctx, typ):
        for parent in cls_data.mro:
            parent_name = ast.types.Stdlib.Tuple if parent.name == Stdlib.NTuple else parent.name
            if method_class := get_class(ctx, parent_name):
                populate(method_class)
    return result


def find_member(
    ctx: TypeContext, typ: ast.types.Class, member: str
) -> cache.ClassData.Field | None:
    """
    Returns the generic type of typeName.member, if it exists (nullptr otherwise).
    Special cases: __elemsize__ and __atomic__.
    """

    class_data = get_class(ctx, typ)
    if class_data is None:
        return None
    for parent_class in class_data.mro:
        method_class = get_class(ctx, parent_class)
        if method_class is None:
            continue
        for idx, class_field in enumerate(method_class.fields):
            if parent_class == ast.types.Stdlib.Tuple and idx >= len(typ.generics):
                break
            if class_field.name == member:
                return class_field
    return None


def get_base_classes(ctx: TypeContext, typ: ast.types.Class) -> list[ast.types.Type]:
    """Return list of instantiated base classes for a given type."""
    class_data = get_class(ctx, typ)
    assert class_data
    bases: list[ast.types.Type] = []
    for base in class_data.mro:
        bases.append(instantiate(ctx, base, typ))
    return bases


def is_canonical_name(name: str):
    return "." in name


def extract_function(typ: ast.types.Type) -> ast.types.Function | None:
    if fn := typ.func:
        return fn
    if partial := typ.partial:
        return partial.partial_func
    return None


def find_typecheck_errors(ctx: TypeContext, node: ast.Stmt) -> ParserErrors:
    @dataclass
    class UnfinishedVisitor(ast.NodeVisitor):
        unfinished: list[ast.Node]

        def __init__(self):
            self.unfinished = []

        def visit(self, node):
            if node is None:
                return
            if isinstance(node, ast.Expr) and not node.done:
                self.unfinished.append(node)
            elif not (isinstance(node, ast.Stmt) and node.done):
                node.accept(self)

    v = UnfinishedVisitor()
    v.visit(node)
    errors = []
    for unfinished_node in v.unfinished:
        content = ctx.cache.get_content(unfinished_node.info)
        message = f"cannot typecheck '{content}'" if content else "cannot typecheck the expression"
        errors.append(ErrorMessage(message, unfinished_node.info))
    return ParserErrors(errors)


@contextmanager
def with_class_generics(
    ctx: TypeContext,
    typ: ast.types.Class,
    func: bool = False,
    only_mangled: bool = False,
    instantiate: bool = False,
):
    # do not remove stuff that was added in the meantime, potentially by AssignExpr
    ctx.add_block()
    added = add_class_generics(ctx, typ, func, only_mangled, instantiate)
    yield
    add_later = [(name, ctx[name]) for name in ctx.get_block() if name not in added]
    ctx.pop_block()
    for name, item in add_later:
        ctx.add(name, item)


def instantiate_static(ctx: TypeContext, value) -> ast.types.Literal:
    if isinstance(value, bool):
        return ast.types.BoolLiteral(cache=ctx.cache, value=value)
    if isinstance(value, int):
        return ast.types.IntLiteral(cache=ctx.cache, value=value)
    if isinstance(value, str):
        return ast.types.StrLiteral(cache=ctx.cache, value=value)
    raise TypeError("unsupported static value")


def warning(message: str, info: ast.Node.SrcInfo):
    print(f"{info.file}:{info.line}: warning: {message}", file=sys.stderr)


def get_mro(ctx: TypeContext, class_type: ast.types.Class | None) -> list[ast.types.Type]:
    """
    Get the list that describes the inheritance hierarchy of a given type.
    The first type in the list is the most recently inherited type.
    """

    result: list[ast.types.Type] = []
    if not class_type:
        return result
    cls_data = get_class(ctx, class_type)
    assert cls_data
    for uninstantiated in cls_data.mro:
        instantiated = instantiate(ctx, uninstantiated, class_type)
        # ensure that parent types are realized
        infer.realize(ctx, instantiated)
        result.append(instantiated)
    return result
