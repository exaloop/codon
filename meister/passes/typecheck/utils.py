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
from .ctx import (
    ConditionFacts,
    NarrowingFact,
    NarrowingPath,
    StmtNarrowingEffect,
    TypeContext,
)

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


@dataclass(init=False)
class PartialCallData:
    """Holds partial call information for a CallExpr."""

    # Unpacking side effects.
    empty_expansions: list[tuple[int, ast.Expr]]
    # true if the call is partial
    is_partial: bool = False
    # set if calling a partial type itself
    var: str = ""
    # mask of known arguments
    known: list[ast.types.Class.Flag]
    # partial *args/**kwargs expressions
    args: ast.Expr | None = None
    kw_args: ast.Expr | None = None

    def __init__(self):
        self.empty_expansions = []
        self.is_partial = False
        self.var = ""
        self.known = []
        self.args = None
        self.kw_args = None


def best_method(
    ctx: TypeContext, typ: ast.types.Class, member: str, args
) -> ast.types.Function | None:
    """
    Select the best method indicated of an object that matches the given argument
    types. See @c findMatchingMethods for details.
    """
    call_args: list[ast.CallExpr.Arg] = []
    for arg in args:
        if arg is None:
            call_args.append(ast.CallExpr.Arg(value=ast.NoneExpr()))
        else:
            a = Codon.unwrap(arg)
            if isinstance(a, ast.types.Type):
                # dummy expression
                call_args.append(ast.CallExpr.Arg(value=ast.NoneExpr(type=a)))
            elif isinstance(a, ast.Expr):
                call_args.append(ast.CallExpr.Arg(value=a))
            elif isinstance(a, tuple):
                # dummy expression
                call_args.append(ast.CallExpr.Arg(name=a[0], value=ast.NoneExpr(type=a[1])))
    methods = find_method(ctx, typ, member)
    if matches := matching_methods(ctx, typ, methods, call_args):
        return matches[0]
    return None


def matching_methods(
    ctx: TypeContext,
    typ: ast.types.Class | None,
    methods: list[ast.types.Function],
    args: list[ast.CallExpr.Arg],
    partial: ast.types.Class | None = None,
) -> list[ast.types.Function]:
    """
    Select the best method among the provided methods given the list of arguments.
    See @c reorderNamedArgs for details.
    """

    # Pick the last method that accepts the given arguments.
    results: list[ast.types.Function] = []
    pending_literals = any(isinstance(arg.value, ast.DictExpr) for arg in args)
    fixed = [True] * len(args) if pending_literals else []
    for method in methods:
        if not method:
            continue  # avoid overloads that have not been seen yet
        # Captured/partial arguments need the full reorder path. Other calls can
        # reject impossible shapes before allocating a type
        if not partial and not (typ and typ.partial) and not accepts_call_shape(ctx, method, args):
            continue
        fn = instantiate(ctx, method, typ).func
        candidate_fixed: list[bool] | None = [] if pending_literals else None
        if (
            fn is not None
            and match_callable(
                ctx,
                fn,
                args,
                captured=partial,
                instantiated=True,
                fixed_literals=candidate_fixed,
            )
            >= 0
        ):
            results.append(method)
            if candidate_fixed is not None:
                for index in range(len(fixed)):
                    fixed[index] = fixed[index] and index < len(candidate_fixed) and candidate_fixed[index]
    # Ordinary dict interpretation wins if any viable overload accepts it.
    # Keep only the representation hint; parameter binding does the expansion.
    for index, arg in enumerate(args):
        if isinstance(arg.value, ast.DictExpr) and (len(results) != 1 or fixed[index]):
            arg.value.expected_type = get_stdlib_type(
                ctx,
                ast.types.Stdlib.FixedDict if results and fixed[index] else ast.types.Stdlib.Dict,
            )
    return results


def get_partial_arg_types(
    fn: ast.types.Function, partial: ast.types.Class | None
) -> list[ast.types.Type | None]:
    """
    Types captured by a partial, indexed by AST parameter (including generics).
    The trailing *args tuple is separate from the fixed captured arguments.
    """
    result: list[ast.types.Type | None] = [None for _ in range(len(fn.ast.items))]
    if partial:
        captured = iter(partial[1].require_cls)
        for idx, flag in enumerate(partial.partial_mask):
            if fn.ast.items[idx].is_value() and flag in {
                ast.types.Class.Flag.Included,
                ast.types.Class.Flag.Default,
            }:
                result[idx] = next(captured)
    return result


def get_call_default(ctx, param):
    """An unannotated None default participates in optional inference at calls."""
    from . import TypeVisitor

    assert param.default is not None
    node: ast.Expr = (
        ast.CallExpr(
            ast.InstantiateExpr(
                ast.IdExpr(ast.types.Stdlib.Optional),
                [cast(ast.Expr, ast.IdExpr(ast.types.Stdlib.NoneType))],
            )
        )
        if isinstance(param.default, ast.NoneExpr) and not param.type
        else param.default.clone(clean=True)
    )
    return TypeVisitor(ctx).visit_expr(node)


def get_call_arg_type(ctx, fn, param_idx, value_idx, actual):
    expected = fn[value_idx]
    # Calls and callable constraints must select the same concrete union member.
    if (union := expected.union) and union.can_realize():
        signature = get_function(ctx, fn.func_name).type
        from ..scope import Bindings

        # Check if there is a binding for this name to safeguard against cases
        # where specialized arg is being reassigned to another type within union
        bindings = fn.ast.get(ast.Attr.Bindings, Bindings)
        binding = (
            bindings.bindings.get(
                get_unmangled_name(ctx, fn.ast.items[param_idx].get_name_with_stars()[1])
            )
            if bindings
            else None
        )
        # Handle union specialization
        if (
            actual.can_realize()
            and signature[value_idx].union
            and (not binding or (binding.count == 1 and not binding.is_nonlocal))
            and not fn.ast.has(ast.Attr.LLVM)
            and not fn.ast.has(ast.Attr.C)
        ):
            for member in union.get_realization_types():
                if member.unify(actual, None) >= 0:
                    return actual
    return expected


_callable_probes: list[ast.types.Type.UnifyContext] = []


def can_call(
    ctx: TypeContext,
    fn: ast.types.Type,
    args: list[ast.CallExpr.Arg],
    partial: ast.types.Class | None = None,
    preserve_unions: list[bool] | None = None,
    undo: ast.types.Type.UnifyContext | None = None,
    probing: bool = False,
    fixed_dict_args: list[bool] | None = None,
) -> int:
    """
    Match the same slots, coercions and defaults as a real call.

    Match the same parameter slots as callReorderArguments(), applying the same
    argument coercions as typecheckCallArgs().
    Probes avoid transformations/instantiations.
    preserveUnions is indexed by supplied arguments, not reordered parameters.
    """
    from . import TypeVisitor

    if undo is None:
        return match_callable(
            ctx,
            fn,
            args,
            captured=partial,
            preserve_unions=preserve_unions,
            fixed_literals=fixed_dict_args,
        )
    if fixed_dict_args is not None:
        fixed_dict_args[:] = [False] * len(args)

    fn_u = fn.require_func

    def argument_type(index, expected):
        value = args[index].value
        if isinstance(value, ast.DictExpr):
            literal_type = value.expected_type or expected
            fixed = literal_type == ast.types.Stdlib.FixedDict
            if fixed_dict_args is not None:
                fixed_dict_args[index] = fixed
            return instantiate(
                ctx,
                get_stdlib_type(
                    ctx, ast.types.Stdlib.FixedDict if fixed else ast.types.Stdlib.Dict
                ),
            )
        return value.type

    if preserve_unions is not None:
        preserve_unions[:] = [False] * len(args)
    captured = get_partial_arg_types(fn_u, partial)
    known = partial.partial_mask if partial else []
    non_inferrable = fn_u.ast.get_non_inferrable_generics()
    try:
        score, (star, kwstar, slots, is_partial) = reorder_named_args(ctx, fn_u, args, known)
    except ReorderError:
        return -1
    except TypecheckError:
        return -1

    visitor = TypeVisitor(ctx)
    with with_class_generics(ctx, fn_u, func=True):
        provided = vi = gi = 0
        replacements: list[ast.types.Type | None] = [None for _ in range(len(fn_u))]

        def wrap(actual, expected):
            _, wrapped, _, has_wrapper = can_wrap_expr(ctx, actual, expected, fn_u)
            if not has_wrapper and expected.is_runtime:
                # special case: @no_argument_wrap prevents needed static wrapping
                wrapped = get_underlying_static_type(ctx, actual)
            wrapped = wrapped or actual
            if wrapped.unify(expected, undo) < 0:
                return None
            return expected if expected.cls else wrapped

        for si, slot in enumerate(slots):
            param = fn_u.ast.items[si]
            if param.is_generic():
                expected = extract_func_generic(fn_u, gi)
                gi += 1
                if slot:
                    value = args[slot[0]].value
                    if (expected.is_runtime and not is_type_expr(value)) or (
                        not expected.is_runtime and value.type.is_runtime
                    ):
                        return -1
                    if extract_type(ctx, value).unify(expected, undo) < 0:
                        return -1
                    provided += 1
                elif (
                    not is_partial
                    and expected.unbound
                    and param.name in non_inferrable
                    and not param.default
                ):
                    return -1
                continue
            expected = fn_u[vi]
            vi += 1
            actual: ast.types.Type | None = None
            if si in {star, kwstar}:
                values: list[ast.types.Type] = []
                names: list[str] = []
                supplied = {args[index].name for index in slot}
                if partial and si == star:
                    values.extend(partial[1].require_cls.generics[-1].type.require_cls)
                elif partial and si == kwstar:
                    kwargs = partial[2].require_cls
                    keys = ctx.cache.generated_tuple_names[kwargs[0].require_int]
                    for key, value in zip(keys, kwargs[1].require_cls):
                        if key not in supplied:
                            names.append(key)
                            values.append(value)
                literal_tuple = si == star and is_literal_tuple_param(ctx, param)
                annotation = (
                    extract_type(ctx, visitor.visit_expr(param.type.clone()))
                    if param.type and not literal_tuple
                    else None
                )
                for index in slot:
                    arg_t = argument_type(index, annotation)
                    assert arg_t is not None
                    values.append(arg_t)
                    if si == kwstar:
                        names.append(args[index].name)
                if annotation is not None:
                    # Typed variadics coerce each element before building their tuple.
                    for index, value in enumerate(values):
                        converted = wrap(value, annotation)
                        if converted is None:
                            return -1
                        values[index] = converted
                actual = (
                    make_literal_tuple_type(ctx, values)
                    if literal_tuple
                    else instantiate(ctx, generate_tuple(ctx, len(values)), values)
                )
                if si == kwstar:
                    from .classes import generate_kw_id

                    identifier = ast.types.IntLiteral(
                        generate_kw_id(visitor, names), cache=ctx.cache
                    )
                    actual = instantiate(
                        ctx,
                        get_stdlib_type(ctx, ast.types.Stdlib.FixedDict),
                        [identifier, actual],
                    )
            elif slot:
                index = slot[0]
                actual = argument_type(index, expected)
                if (
                    preserve_unions is not None
                    and actual is not None
                    and actual.union
                    and expected.union
                    and actual.unify(expected, None) >= 0
                ):
                    preserve_unions[index] = True
            elif captured[si]:
                actual = captured[si]
            elif not probing and param.default:
                actual = get_call_default(ctx, param).type
            elif not probing and param.name.startswith("$"):
                actual = visitor.visit_expr(
                    ast.IdExpr(get_unmangled_name(ctx, param.name)[1:])
                ).type
            if actual is None:
                continue
            selected = get_call_arg_type(
                ctx, fn_u, si, vi - 1, get_underlying_static_type(ctx, actual)
            )
            if not wrap(actual, selected):
                return -1
            if not probing and selected is not expected:
                # The signature is private; preserve the call's union specialization.
                replacements[vi - 1] = selected
                if not fn_u.ast.ret and fn_u.ret_type.can_realize():
                    fn_u.generics[1].type = instantiate(
                        ctx, get_function(ctx, fn_u.func_name).type.ret_type
                    )
        if any(replacements):
            fn_u.replace_arg_types(replacements)
        # Defaults are applied after argument inference, just as at real calls.
        if not probing and not is_partial:
            gi = 0
            for si, slot in enumerate(slots):
                param = fn_u.ast.items[si]
                if param.is_generic():
                    expected = extract_func_generic(fn_u, gi)
                    gi += 1
                    if expected.unbound and param.default:
                        default = visitor.visit_expr(param.default.clone(clean=True))
                        if extract_type(ctx, default).unify(expected, undo) < 0:
                            return -1
        return score + int(provided == len(fn_u.func_generics))


def match_callable(
    ctx: TypeContext,
    typ: ast.types.Type,
    args: list[ast.CallExpr.Arg],
    return_type: ast.types.Type | None = None,
    undo: ast.types.Type.UnifyContext | None = None,
    captured: ast.types.Class | None = None,
    preserve_unions: list[bool] | None = None,
    instantiated: bool = False,
    fixed_literals: list[bool] | None = None,
) -> int:
    """
    Shared entry for CallableTrait, Callable adapters, and static call probes.
    """
    changes = undo if undo is not None else ast.types.Type.UnifyContext()
    if undo is None:
        _callable_probes.append(changes)
    # Nested CallableTrait::unify calls carry the journal, but no matching options.
    # Keep their probe mode here, without adding state to Unification or the context.
    probing = undo is None or any(journal is changes for journal in _callable_probes)
    # Overload candidates are already private instantiations with receiver
    # generics bound. The probe journal still undoes any argument bindings.
    try:
        cls = typ.cls
        if not cls or (
            cls != ast.types.Stdlib.Function
            and not cls.partial
            and cls != ast.types.Stdlib.TypeWrap
        ):
            return -1
        part = captured or cls.partial
        fn = None
        if cls.partial:
            fn = instantiate(ctx, cls.partial_func.generalize(0)).func
        elif cls == ast.types.Stdlib.TypeWrap:
            methods = find_method(ctx, cls, "__call_no_self__")
            if not methods:
                return -1
            fn = instantiate(ctx, methods[0], cls).func
        elif cls.func:
            fn = cls.func if instantiated else instantiate(ctx, cls).func
        if fn is not None:
            score = can_call(
                ctx, fn, args, part, preserve_unions, changes, probing, fixed_literals
            )
            if score < 0:
                return -1
            if not probing and return_type and fn.can_realize():
                realized = infer.realize(ctx, fn)
                if not realized or fn.ret_type.unify(realized.require_func.ret_type, changes) < 0:
                    return -1
            return score if not return_type or return_type.unify(fn.ret_type, changes) >= 0 else -1
        parameters = cls[0].require_cls
        # Function pointers have a fixed ABI and no AST parameters/defaults to reorder.
        if len(parameters) != len(args):
            return -1
        for arg, expected in zip(args, parameters):
            if arg.name or arg.value.type.unify(expected, changes) < 0:
                return -1
        return 1 if not return_type or return_type.unify(cls[1], changes) >= 0 else -1
    finally:
        if undo is None:
            _callable_probes.pop()
            changes.undo()


def wrap_expr(
    ctx: TypeContext,
    expr: ast.Expr,
    expected_type: ast.types.Type | None,
    callee: ast.types.Function | None = None,
    allow_unwrap: bool = True,
) -> tuple[bool, ast.Expr]:
    """
    Wrap an expression to coerce it to the expected type if the type of the expression
    does not match it. Also unify types.
    @example
    expected `Generator`                -> `expr.__iter__()`
    expected `float`, got `int`         -> `float(expr)`
    expected `Optional[T]`, got `T`     -> `Optional(expr)`
    expected `T`, got `Optional[T]`     -> `unwrap(expr)`
    expected `Function`, got a function -> partialize function
    expected `T`, got `Union[T...]`     -> `Union._get(expr, T)`
    expected `Union[T...]`, got `T`     -> `Union._new(expr, Union[T...])`
    expected base class, got derived    -> downcast to base class
    @param allowUnwrap allow optional unwrapping.
    """

    from . import TypeVisitor

    assert expr.type
    if expected_type and not expected_type.unbound:
        if orig := peel_narrowing_read(expr):
            # Already narrowed?
            if expr.type.unify(expected_type, None) < 0 and orig.type.unify(expected_type, None) >= 0:
                # basically avoid Optional[T]->T->Optional[T]
                return True, orig
    orig_type = expr.type

    # TODO: get rid of this line one day!
    if not expr.type.is_runtime and (not expected_type or expected_type.is_runtime):
        expr.type = get_underlying_static_type(ctx, expr.type)
    can_wrap, _, wrapped_expr, has_wrapper = can_wrap_expr(
        ctx,
        orig_type,
        expected_type,
        callee,
        allow_unwrap,
        isinstance(expr, ast.EllipsisExpr),
        expr=expr,
    )
    if can_wrap and has_wrapper and wrapped_expr is not None:
        expr = TypeVisitor(ctx).visit_expr(wrapped_expr)
    return can_wrap, expr


def _union_member_matches(
    ctx: TypeContext, src: ast.types.Class, ut: ast.types.Type
) -> bool:
    if can_unify(src, ut):
        return True
    ut_cls = ut.cls
    if not ut_cls:
        return False
    src_data = get_class(ctx, src)
    if ut_cls == ast.types.Stdlib.Optional:
        if src == ast.types.Stdlib.NoneType:
            return True
        inner = ut_cls[0]
        if can_unify(src, inner):
            return True
        if inner_cls := inner.cls:
            inner_data = get_class(ctx, inner_cls)
            if (
                src_data
                and inner_data
                and src_data.has_rtti()
                and inner_data.has_rtti()
                and is_subtype_mro(ctx, src, inner_cls)
            ):
                return True
    ut_data = get_class(ctx, ut_cls)
    return bool(
        src_data
        and ut_data
        and src_data.has_rtti()
        and ut_data.has_rtti()
        and is_subtype_mro(ctx, src, ut_cls)
    )


def can_wrap_expr(
    ctx: TypeContext,
    expr_type: ast.types.Type,
    expected_type: ast.types.Type | None,
    callee: ast.types.Function | None = None,
    allow_unwrap: bool = True,
    is_ellipsis: bool = False,
    expr: ast.Expr | None = None,
) -> tuple[bool, ast.types.Type | None, ast.Expr | None, bool]:
    from . import TypeVisitor

    expected_class = expected_type.cls if expected_type else None
    expr_class = expr_type.cls
    wrapped_type: ast.types.Type | None = None
    wrapped_expr: ast.Expr | None = None
    has_wrapper = False
    if (
        callee
        and callee.ast
        and callee.ast.has_function_attr(
            ast.types.mangle("std.internal.attributes", func="no_argument_wrap")
        )
    ):
        return True, expected_type, None, False  # do not wrap

    # An ordinary tuple parameter may forget the literal values in its argument.
    if (
        expr_class
        and expr_class.literal_tuple
        and expected_class
        and not expected_class.literal_tuple
        and expected_class.name in (Stdlib.Tuple, Stdlib.NTuple)
    ):
        storage = get_tuple_storage_type(ctx, expr_class)
        wrapped_type = storage
        if expr is not None:
            wrapped_expr = cast_tuple_representation(ctx, expr, storage)
        return True, wrapped_type, wrapped_expr, True

    # Case: types are wrapped in TypeWrap when type is not expected
    if callee and expr_type == ast.types.Stdlib.Type:
        expr_cls = extract_class_type(ctx, expr_type)
        if not expr_cls:
            return False, None, None, False
        # Any type with a zero-argument __iter__ can satisfy a Generator parameter through
        # normal method lookup.
        if expected_class is not None and expected_class == Stdlib.Generator and best_method(
            ctx, expr_cls, "__iter__", []
        ):
            iterator = TypeVisitor(ctx).visit_expr(
                ast.CallExpr(ast.DotExpr(ast.IdExpr(expr_cls.realized_name()), "__iter__"))
            )
            wrapped_type = iterator.type
            if expr is not None:
                wrapped_expr = ast.CallExpr(ast.DotExpr(expr, "__iter__"))
            return True, wrapped_type, wrapped_expr, True
        if not expected_class or expected_class != ast.types.Stdlib.Type:
            wrapped_type = instantiate(ctx, ast.types.Stdlib.TypeWrap, [expr_cls])
            has_wrapper = True
            if expr is not None:
                wrapped_expr = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.TypeWrap), items=[expr])
        return True, wrapped_type, wrapped_expr, has_wrapper
    if (expected_type is None or expected_type.is_runtime) and not expr_type.is_runtime:
        expr_type = get_underlying_static_type(ctx, expr_type)
        expr_class = expr_type.cls
        wrapped_type = expr_type

    hints = {Stdlib.Generator, Stdlib.Float, Stdlib.Optional, Stdlib.PyObject}
    # argument type not yet known.
    if expr_class is None and expected_class and expected_class.name in hints:
        return False, None, None, False  # arg type not yet known.

    # Use Capsule ONLY if the type signature explicitly asks for it!
    if (
        allow_unwrap
        and expected_class
        and expected_class == ast.types.Stdlib.Capsule
        and expr_class
        and expr_class != ast.types.Stdlib.Capsule
    ):
        wrapped_type = instantiate(ctx, ast.types.Stdlib.Capsule, [expr_class])
        has_wrapper = True
        if expr is not None:
            match expr:
                case ast.CallExpr(expr=c_expr, items=[item]) if (
                    is_function_expr(c_expr, ast.types.mangle(cls=Stdlib.Capsule, func="_get"))
                    and item
                ):
                    # Do not wrap already wrapped vars
                    wrapped_expr = item.value
                case _:
                    wrapped_expr = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Capsule, func="_make")),
                        items=[expr],
                    )
    elif (
        expected_class
        and expected_class != ast.types.Stdlib.Any
        and not (
            expected_class == ast.types.Stdlib.Optional
            and expected_class[0] == ast.types.Stdlib.Any
        )
        and expr_class
        and expr_class == ast.types.Stdlib.Any
    ):
        wrapped_type = expected_class
        has_wrapper = True
        if expr is not None:
            realized = infer.realize(ctx, expected_class)
            assert realized
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.OptionalUnwrap),
                items=[expr, ast.IdExpr(realized.realized_name())],
            )
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Any
        and expr_class
        and expr_class != ast.types.Stdlib.Any
    ):
        wrapped_type = expected_class
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Any), items=[expr])
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Generator
        and expr_class
        and expr_class != expected_class.name
        and not (allow_unwrap and expr_class == ast.types.Stdlib.Optional)
        and not is_ellipsis
    ):
        # Select proper overload for type
        method = best_method(ctx, expr_class, "__iter__", [expr_class])
        if not method:
            if expr_class.name in ctx.cache.incomplete_classes:
                return False, None, None, False
            return True, None, None, False
        # Note: do not do this in pipelines (TODO: why?)
        wrapped_type = instantiate(ctx, method, expr_class).ret_type
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.DotExpr(expr, member="__iter__"), items=[])
    elif (
        expected_class
        and expected_class == Stdlib.Float
        and expr_class
        and expr_class == Stdlib.Int
    ):
        wrapped_type = instantiate(ctx, expected_class)
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.IdExpr(Stdlib.Float), items=[expr])
    elif (
        callee is None
        and expected_class
        and expected_class == ast.types.Stdlib.Bool
        and expr_class
        and expr_class != ast.types.Stdlib.Bool
    ):
        # Do not do this in function calls---only use for if-else wrapping
        wrapped_type = instantiate(ctx, expected_class)
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.DotExpr(expr, member="__bool__"), items=[])
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Optional
        and expr_class
        and expr_class != ast.types.Stdlib.Optional
    ):
        # Converting NoneType to Optional[T] constructs an absent value.
        if expr_class == ast.types.Stdlib.NoneType:
            wrapped_type = expected_class
            if expr is not None:
                constructor = ast.IdExpr(
                    ast.types.Stdlib.Optional, type=instantiate_type_var(ctx, expected_class)
                )
                member = ast.IdExpr("T", type=instantiate_type_var(ctx, expected_class[0]), done=True)
                wrapped_expr = ast.CallExpr(
                    ast.DotExpr(constructor, "_from_none"), [expr, member]
                )
            return True, wrapped_type, wrapped_expr, True
        expected_inner = expected_class[0]
        ok_inner, inner_type, inner_expr, _ = can_wrap_expr(
            ctx,
            expr_class,
            expected_inner,
            callee,
            allow_unwrap,
            is_ellipsis,
            expr=expr,
        )
        if not ok_inner:
            return False, None, None, False
        inner_t: ast.types.Type = inner_type if inner_type is not None else expr_class
        wrapped_type = instantiate(ctx, ast.types.Stdlib.Optional, [inner_t])
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.Optional),
                items=[expr if inner_expr is None else inner_expr],
            )
    elif (
        allow_unwrap
        and expected_class
        and expr_class
        and expr_class == ast.types.Stdlib.Optional
        and expected_class != ast.types.Stdlib.Optional
        and not (
            expected_class.union
            and expected_class.can_realize()
            and any(
                member == ast.types.Stdlib.Optional
                for member in expected_class.require_union.get_realization_types()
            )
        )
    ):
        # unwrap optional
        expression_inner = expr_class[0]
        unwrapped_expr: ast.Expr | None = (
            ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), items=[expr])
            if expr is not None
            else None
        )
        ok_inner, inner_type, inner_expr, _ = can_wrap_expr(
            ctx,
            expression_inner,
            expected_class,
            callee,
            allow_unwrap,
            is_ellipsis,
            expr=unwrapped_expr,
        )
        if not ok_inner:
            return False, None, None, False
        wrapped_type = instantiate(
            ctx, inner_type if inner_type is not None else expression_inner
        )
        has_wrapper = True
        if expr is not None:
            wrapped_expr = inner_expr if inner_expr is not None else unwrapped_expr
    elif (
        expected_class
        and expected_class == Stdlib.PyObject
        and expr_class
        and expr_class != Stdlib.PyObject
    ):
        # wrap to pyobj
        if not find_method(ctx, expr_class, "__to_py__"):
            return False, None, None, False
        wrapped_type = instantiate(ctx, expected_class)
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(Stdlib.PyObject),
                items=[ast.CallExpr(ast.DotExpr(expr, member="__to_py__"))],
            )
    elif (
        allow_unwrap
        and expected_class
        and expr_class
        and expr_class == Stdlib.PyObject
        and expected_class != Stdlib.PyObject
    ):
        # unwrap pyobj
        if not find_method(ctx, expected_class, "__from_py__"):
            return False, None, None, False
        wrapped_type = instantiate(ctx, expected_class)
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.DotExpr(ast.IdExpr(expected_class.name, type=expected_type), member="__from_py__"),
                items=[ast.DotExpr(expr, member="p")],
            )
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Callable
        and expr_class
        and (expr_class.partial or expr_type.func or expr_class == ast.types.Stdlib.Function)
    ):
        expected_args = expected_class[0].require_cls
        call_args = [ast.CallExpr.Arg(ast.NoneExpr(type=g.type)) for g in expected_args.generics]
        if match_callable(ctx, expr_class, call_args, expected_class[1]) < 0:
            return False, None, None, False
        wrapped_type = expected_type
        has_wrapper = True
        if expr is not None:
            assert wrapped_type is not None
            value = expr
            value_class = value.type.require_cls
            expected_cls = wrapped_type.require_cls
            if ft := value_class.func:
                has_captures = any(p.name.startswith("$") for p in ft.ast.items)
                if has_captures:
                    partial_call: ast.Expr = ast.CallExpr(
                        ast.IdExpr(ft.ast.name),
                        items=[ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)],
                    )
                    if isinstance(value, ast.StmtExpr):
                        partial_call = ast.StmtExpr(value.items, expr=partial_call)
                    value = TypeVisitor(ctx).visit_expr(partial_call)
                    value_class = value.type.require_cls
            changes = ast.types.Type.UnifyContext()
            if match_callable(ctx, value_class, call_args, expected_cls[1], changes) < 0:
                changes.undo()
                raise TypecheckError(
                    value, f"'{value_class}' does not match expected type '{expected_cls}'"
                )
            callable_args = expected_cls[0].require_cls
            value_partial = value_class.partial

            ret_fn: ast.Expr | None = None
            data_arg: ast.Expr | None = None
            data_type = ast.IndexExpr(ast.IdExpr(Stdlib.Ptr), ast.IdExpr(Stdlib.UInt8))
            if value_partial:
                realized_vc = infer.realize(ctx, value_class, force=True)
                assert realized_vc
                value_class = realized_vc.require_cls
                fn_name = value_class.realized_name()
                ret_fn = ast.IndexExpr(
                    ast.CallExpr(
                        ast.IndexExpr(
                            ast.IdExpr(ast.types.Stdlib.Ptr),
                            index=ast.IdExpr(value_class.realized_name()),
                        ),
                        items=[ast.IdExpr("data")],
                    ),
                    index=ast.IntExpr(0),
                )
            elif value.type.func:
                fn_name = value.type.require_func.func_name
                ret_fn = ast.IdExpr(fn_name)
                data_arg = ast.CallExpr(data_type.clone())
            elif value_class.name == ast.types.Stdlib.Function:
                realized_vc = infer.realize(ctx, value_class, force=True)
                assert realized_vc
                value_class = realized_vc.require_cls
                fn_name = value_class.realized_name()
                ret_fn = ast.CallExpr(
                    ast.IdExpr(value_class.realized_name()),
                    items=[ast.IdExpr("data")],
                )
            else:
                assert False, f"bad type: {value_class!r}"

            # One stored template can adapt to several input/return signatures.
            fn_name = f".proxy.{fn_name}.{expected_cls.realized_name()}"
            if not ctx.find_at(fn_name):
                assert ret_fn is not None
                proxy = ast.FunctionStmt(
                    fn_name,
                    items=[
                        ast.Param("data", type=data_type),
                        ast.Param("args", type=ast.IdExpr(callable_args.realized_name())),
                    ],
                    suite=ast.SuiteStmt(
                        ast.ReturnStmt(
                            expr=ast.CallExpr(ret_fn, items=[ast.StarExpr(ast.IdExpr("args"))])
                        )
                    ),
                )
                TypeVisitor(ctx).visit_stmt(proxy)
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.Callable),
                items=[ast.IdExpr(fn_name), data_arg if data_arg is not None else value],
            )
    elif (
        callee
        and expr_class
        and expr_type.func
        and not (expected_class and expected_class.name == ast.types.Stdlib.Function)
    ):
        # Wrap raw Codon functions into Partial(...) call for easy realization.
        # Special case: Codon functions are embedded (via lambda!)
        if expected_class:
            wrapped_type = instantiate(ctx, expected_class)
        # Create wrapper if needed
        fn_name = expr_type.func.func_name
        has_wrapper = True
        if expr is not None:
            partial_call = ast.CallExpr(
                ast.IdExpr(fn_name), items=[ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)]
            )
            if isinstance(expr, ast.StmtExpr):
                wrapped_expr = ast.StmtExpr(expr.items, expr=partial_call)
            else:
                wrapped_expr = partial_call
    elif (
        expected_class
        and expected_class.name == ast.types.Stdlib.Function
        and expr_class
        and expr_class.partial
        and expr_class.is_partial_empty
    ):
        wrapped_type = instantiate(ctx, expected_class)
        empty_fn_name = expr_class.partial_func.ast.name
        empty_fn_type = instantiate(ctx, ctx[empty_fn_name].type)
        if wrapped_type.unify(empty_fn_type) >= 0:
            has_wrapper = True
            if expr is not None:
                wrapped_expr = ast.IdExpr(empty_fn_name)
        else:
            wrapped_type = None
    elif (
        allow_unwrap
        and expr_class
        and expr_class.union
        and expected_class
        and not expected_class.union
    ):
        # Extract union types via Union._get
        expected_r = infer.realize(ctx, expected_class)
        if not expected_r:
            return False, None, None, False
        exp_u = expected_r.require_cls
        expr_r = infer.realize(ctx, expr_class)
        if not expr_r or not expr_r.union:
            return False, None, None, False
        union_types = expr_r.union.get_realization_types()
        if any(
            item.unify(exp_u) >= 0
            or (
                item == ast.types.Stdlib.Optional
                and (
                    exp_u == ast.types.Stdlib.NoneType
                    or item.require_cls[0].unify(exp_u, None) >= 0
                )
            )
            for item in union_types
        ):
            wrapped_type = exp_u
            has_wrapper = True
            if expr is not None:
                wrapped_expr = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get")),
                    items=[expr, ast.IdExpr(exp_u.realized_name())],
                )
    elif expr_class and expected_class and expected_class.union:
        # Make union types via Union._new
        expected_r = infer.realize(ctx, expected_class)
        if not expected_r:
            return False, None, None, False
        exp_union = expected_r.require_cls
        if expected_class.unify(expr_class, None) == -1:
            compatible = True
            if not allow_unwrap:
                dst_union = exp_union.require_union
                dst_members = dst_union.get_realization_types()

                if src_union := expr_class.union:
                    if not src_union.can_realize():
                        return False, None, None, False
                    src_members = src_union.get_realization_types()
                    compatible = bool(src_members) and all(
                        m.cls is not None
                        and any(_union_member_matches(ctx, m.cls, ut) for ut in dst_members)
                        for m in src_members
                    )
                else:
                    compatible = any(
                        _union_member_matches(ctx, expr_class, ut) for ut in dst_members
                    )
            if compatible:
                wrapped_type = exp_union
                has_wrapper = True
                if expr is not None:
                    wrapped_expr = ast.CallExpr(
                        ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), member="_new"),
                        items=[expr, ast.IdExpr(exp_union.realized_name())],
                    )
    elif (
        expr_class
        and expr_class == ast.types.Stdlib.Type
        and expected_class
        and expected_class == ast.types.Stdlib.TypeWrap
    ):
        wrapped_type = instantiate(ctx, ast.types.Stdlib.TypeWrap, [expr_class])
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.TypeWrap), items=[expr])
    elif expr_class and expected_class:
        source: ast.types.Class | None = expr_class
        destination: ast.types.Class | None = expected_class
        optional = source == ast.types.Stdlib.Optional and destination == ast.types.Stdlib.Optional
        if optional:
            source = source[0].cls
            destination = destination[0].cls
        if source is not None and destination is not None and source.name != destination.name:
            source_data = get_class(ctx, source)
            assert source_data
            # Cast derived classes to base classes
            for mro in source_data.mro[1:]:
                base = instantiate(ctx, mro, source)
                if base.unify(destination) >= 0:
                    base |= destination
                    wrapped_type = expected_class
                    has_wrapper = True
                    if expr is not None:
                        base_class = base.require_cls
                        type_expr: ast.Expr = ast.IdExpr(
                            base_class.name, type=instantiate_type_var(ctx, base_class)
                        )
                        if optional:
                            type_expr = ast.InstantiateExpr(
                                ast.IdExpr(ast.types.Stdlib.Optional), items=[type_expr]
                            )
                        wrapped_expr = ast.CallExpr(
                            ast.IdExpr(
                                ast.types.mangle("std.internal.types.rtti", func="force_cast")
                            ),
                            items=[expr, type_expr],
                        )
                    break

    if (
        not has_wrapper
        and expr_class
        and expected_class
        and expr_class == ast.types.Stdlib.Optional
        and expected_class == ast.types.Stdlib.Optional
        and expr_class.unify(expected_class, None) < 0
    ):
        cov_type, cov_expr, cov_ok = can_wrap_optional_covariance(
            ctx, expr_class, expected_class, callee, expr
        )
        if cov_ok:
            wrapped_type = cov_type
            wrapped_expr = cov_expr
            has_wrapper = True

    if (
        not has_wrapper
        and expr_class
        and expected_class
        and expr_class == ast.types.Stdlib.Tuple
        and expected_class == ast.types.Stdlib.Tuple
        and expr_class.generics
        and len(expr_class.generics) == len(expected_class.generics)
        and expr_class.unify(expected_class, None) < 0
    ):
        cov_type, cov_expr, cov_ok = can_wrap_tuple_covariance(
            ctx, expr_class, expected_class, callee, expr
        )
        if cov_ok:
            wrapped_type = cov_type
            wrapped_expr = cov_expr
            has_wrapper = True

    return True, wrapped_type, wrapped_expr, has_wrapper


def is_safe_covariant_widening(
    ctx: TypeContext, src: ast.types.Class | None, dst: ast.types.Class | None
) -> bool:
    if not src or not dst:
        return False
    # T -> Any or Optional[T]
    if dst == ast.types.Stdlib.Optional or dst == ast.types.Stdlib.Any:
        return True
    # T -> Union[..., T, ...]
    if dst_union := dst.union:
        if not dst_union.can_realize():
            return False

        def accepts_one(s: ast.types.Class) -> bool:
            for m in dst_union.get_realization_types():
                mc = m.cls
                if not mc:
                    continue
                if s.unify(mc, None) >= 0:
                    return True
                if mc == ast.types.Stdlib.Optional and (
                    s == ast.types.Stdlib.NoneType or s.unify(mc[0], None) >= 0
                ):
                    return True
            return False

        if src_union := src.union:
            if not src_union.can_realize():
                return False
            for sm in src_union.get_realization_types():
                if not sm.cls or not accepts_one(sm.cls):
                    return False
            return True
        return accepts_one(src)
    # Depth checking will do further checks
    if src == ast.types.Stdlib.Tuple and dst == ast.types.Stdlib.Tuple:
        return True
    src_data = get_class(ctx, src)
    dst_data = get_class(ctx, dst)
    if src_data and dst_data and src_data.has_rtti() and dst_data.has_rtti():
        return True
    return False


def can_wrap_optional_covariance(
    ctx: TypeContext,
    expr_class: ast.types.Class,
    expected_class: ast.types.Class,
    callee: ast.types.Function | None,
    expr: ast.Expr | None,
) -> tuple[ast.types.Type | None, ast.Expr | None, bool]:
    src_inner = expr_class[0].cls
    dst_inner = expected_class[0].cls
    if (
        not src_inner
        or not dst_inner
        or src_inner.unify(dst_inner, None) >= 0
        or not is_safe_covariant_widening(ctx, src_inner, dst_inner)
    ):
        return None, None, False
    cw, nt, _, inner_has = can_wrap_expr(ctx, src_inner, dst_inner, callee, False, False, None)
    if not cw or not nt or not inner_has or nt.unify(dst_inner, None) < 0:
        return None, None, False
    if expr is None:
        return expected_class, None, True
    bind: ast.Stmt | None = None
    base: ast.Expr = expr
    if has_side_effect(expr):
        tmp = get_temporary_var(ctx, "opt")
        bind = ast.AssignStmt(ast.IdExpr(tmp), rhs=expr)
        base = ast.IdExpr(tmp)
    has_call = ast.CallExpr(
        ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__has__")), [base.clone()]
    )
    val_call = ast.CallExpr(
        ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__val__")), [base.clone()]
    )
    _, _, wrapped_val, _ = can_wrap_expr(ctx, src_inner, dst_inner, callee, False, False, val_call)
    present = ast.CallExpr(
        ast.IdExpr(ast.types.Stdlib.Optional),
        [wrapped_val if wrapped_val is not None else val_call],
    )
    constructor = ast.IdExpr(
        ast.types.Stdlib.Optional, type=instantiate_type_var(ctx, expected_class)
    )
    member = ast.IdExpr("T", type=instantiate_type_var(ctx, dst_inner), done=True)
    absent = ast.CallExpr(ast.DotExpr(constructor, "_from_none"), [ast.NoneExpr(), member])
    res: ast.Expr = ast.IfExpr(has_call, present, absent)
    if bind is not None:
        res = ast.StmtExpr([bind], expr=res)
    return expected_class, res, True


def can_wrap_tuple_covariance(
    ctx: TypeContext,
    expr_class: ast.types.Class,
    expected_class: ast.types.Class,
    callee: ast.types.Function | None,
    expr: ast.Expr | None,
) -> tuple[ast.types.Type | None, ast.Expr | None, bool]:
    n = len(expr_class.generics)
    needs_wrap: list[bool] = [False] * n
    src_elems: list[ast.types.Class] = []
    dst_elems: list[ast.types.Class] = []
    any_wrapped = False
    for i in range(n):
        src_elem = expr_class[i].cls
        dst_elem = expected_class[i].cls
        if not src_elem or not dst_elem:
            return None, None, False
        src_elems.append(src_elem)
        dst_elems.append(dst_elem)
        if src_elem.unify(dst_elem, None) >= 0:
            continue
        if not is_safe_covariant_widening(ctx, src_elem, dst_elem):
            return None, None, False
        cw, nt, _, ehas = can_wrap_expr(ctx, src_elem, dst_elem, callee, False, False, None)
        if not cw or not nt or not ehas or nt.unify(dst_elem, None) < 0:
            return None, None, False
        needs_wrap[i] = True
        any_wrapped = True
    if not any_wrapped:
        return None, None, False
    if expr is None:
        return expected_class, None, True

    def wrap_elem(el: ast.Expr, idx: int) -> ast.Expr:
        if not needs_wrap[idx]:
            return el
        if orig := peel_narrowing_read(el):
            if orig.type and orig.type.unify(dst_elems[idx], None) >= 0:
                return orig
        _, _, wrapped_el, _ = can_wrap_expr(
            ctx, src_elems[idx], dst_elems[idx], callee, False, False, el
        )
        return wrapped_el if wrapped_el is not None else el

    if (
        isinstance(expr, ast.CallExpr)
        and len(expr.items) == n
        and expr.expr.type
        and expr.expr.type.func
    ):
        fname = expr.expr.type.func.func_name
        if fname.startswith(Stdlib.Tuple + ".") and get_unmangled_name(ctx, fname) == "__new__":
            items: list[ast.Expr] = [wrap_elem(expr.items[i].value, i) for i in range(n)]
            return expected_class, ast.TupleExpr(items), True

    bind: ast.Stmt | None = None
    base: ast.Expr = expr
    if has_side_effect(expr):
        tmp = get_temporary_var(ctx, "tup")
        bind = ast.AssignStmt(ast.IdExpr(tmp), rhs=expr)
        base = ast.IdExpr(tmp)
    items = [wrap_elem(ast.IndexExpr(base.clone(), ast.IntExpr(i)), i) for i in range(n)]
    res: ast.Expr = ast.TupleExpr(items)
    if bind is not None:
        res = ast.StmtExpr([bind], expr=res)
    return expected_class, res, True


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
                            bind_generics(base.instantiate(ctx.typecheck_level, instantiate_ctx).require_cls)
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


class ReorderError(ast.NodeError):
    pass


def reorder_named_args(
    ctx: TypeContext,
    fn: ast.types.Function,
    args: list[ast.CallExpr.Arg],
    known: list[ast.types.Class.Flag],
):
    """
    Reorders a given vector or named args (consisting of names and the
        corresponding types) according to the signature of a given function.
        Returns the reordered vector and an associated reordering score (missing
        default args' score is half of the present args).
        Score is -1 if the given args cannot be reordered.
        @param known Bitmask that indicated if an arg is already provided
        (partial function) or not.

        See https://docs.python.org/3.6/reference/expressions.html#calls for details.
        Final score:
        - +1 for each matched arg
        -  0 for *args/**kwargs/default args
        - -1 for failed match
        0. Find *args and **kwargs
        True if there is a trailing ellipsis (full partial: fn(all_args, ...))
        1. Assign positional args to slots
            Each slot contains a list of arg's indices
            keep the map---we need it sorted!
        2. Assign named args to slots
        3. Fill in *args, if present
        4. Fill in **kwargs, if present
        5. Fill in the default args
    """

    score = 0
    # Preserve argument ordering/scoring for ordinary calls and partials. Probe
    # callers leave onError empty, avoiding diagnostic construction on rejection.
    last_val = args[-1].value if args else None
    partial = bool(
        args
        and (not args[-1].name)
        and isinstance(last_val, ast.EllipsisExpr)
        and last_val.is_partial()
    )

    layout = fn.ast.call_layout
    assert layout, "function call layout was not initialized"
    star_idx, keyword_star_idx = layout.star, layout.kwstar
    score = layout.variadic_penalty

    slots: list[list[int]] = [[] for _ in fn.ast.items]
    extra: list[int] = []
    named_args: dict[str, int] = {}
    extra_named_args: dict[str, int] = {}
    slot_idx = 0
    assert not known or len(fn.ast.items) == len(known), "bad 'known' string"
    positional_args = args[:-1] if partial else args
    for arg_idx, arg in enumerate(positional_args):
        if not arg.name:
            while (
                known and slot_idx < len(slots) and known[slot_idx] == ast.types.Class.Flag.Included
            ):
                slot_idx += 1
            if slot_idx < layout.positional_limit:
                slots[slot_idx] = [arg_idx]
                slot_idx += 1
            else:
                extra.append(arg_idx)
        else:
            # same last-value behavior as the original map
            named_args[arg.name] = arg_idx
    score += 2 * (len(slots) - len(fn.func_generics))
    for variadic_idx in [
        max(star_idx, keyword_star_idx),
        min(star_idx, keyword_star_idx),
    ]:
        if variadic_idx != -1 and slots[variadic_idx]:
            extra.insert(0, variadic_idx)
            slots[variadic_idx].clear()
    if named_args:
        slot_names: dict[str, int] = {}
        for name, idx in layout.keywords:
            if not known or known[idx] != ast.types.Class.Flag.Included:
                slot_names[name] = idx
        for name, arg_idx in named_args.items():
            if name not in slot_names:
                extra_named_args[name] = arg_idx
            elif not slots[slot_names[name]]:
                slots[slot_names[name]].append(arg_idx)
            else:
                value = args[arg_idx].value
                raise ReorderError(
                    value.info if value else ctx.info, f"keyword argument '{name}' repeated"
                )
    if extra and star_idx == -1:
        raise ReorderError(
            ctx.info,
            f"{get_user_facing_name(ctx, fn.func_name)}() takes {layout.positional_limit} arguments "
            f"({len(args) - int(partial)} given)",
        )
    if star_idx != -1:
        slots[star_idx] = extra
    if extra_named_args and keyword_star_idx == -1:
        invalid_name = next(iter(extra_named_args))
        value = args[extra_named_args[invalid_name]].value
        raise ReorderError(
            value.info if value else ctx.info,
            f"'{next(iter(extra_named_args))}' is an invalid keyword argument for {get_user_facing_name(ctx, fn.func_name)}()",
        )
    if keyword_star_idx != -1:
        for name in extra_named_args:
            slots[keyword_star_idx].append(extra_named_args[name])
    for idx, param in enumerate(fn.ast.items):
        if not slots[idx] and idx not in (star_idx, keyword_star_idx):
            if layout.optional[idx] or (
                param.is_value() and known and known[idx] == ast.types.Class.Flag.Included
            ):
                score -= 2
            elif not partial and param.is_value():
                _, missing_name = param.get_name_with_stars()
                raise ReorderError(
                    ctx.info,
                    f"{get_unmangled_name(ctx, fn.func_name)}() missing 1 required "
                    f"{'keyword-only' if param.kind is ast.Param.Kind.KeywordOnly else 'positional'} argument: "
                    f"'{get_unmangled_name(ctx, missing_name)}'",
                )
    return score, (star_idx, keyword_star_idx, slots, partial)
    # done_score = on_done(star_idx, keyword_star_idx, slots, partial)
    # return score + done_score if done_score != -1 else -1


def accepts_call_shape(
    ctx: TypeContext, fn: ast.types.Function, args: list[ast.CallExpr.Arg]
) -> bool:
    """Reject impossible arities before allocating a speculative instantiation."""
    # Ellipsis/captured calls have additional slot rules. Leave them to the
    # existing full matcher, without making a speculative arity decision here.
    if any(isinstance(arg.value, ast.EllipsisExpr) for arg in args):
        return True
    layout = fn.ast.call_layout
    assert layout, "function call layout was not initialized"
    positional = sum(int(not arg.name) for arg in args)
    if positional > layout.positional_limit and layout.star == -1:
        return False
    named_slots: list[int] = []
    for arg in args:
        if not arg.name:
            continue
        slot = -1
        # TODO: replace with next as before
        for name, idx in reversed(layout.keywords):
            if name == arg.name:
                slot = idx
                break
        if slot == -1:
            if layout.kwstar == -1:
                return False
        else:
            if slot < min(positional, layout.positional_limit):
                return False
            named_slots.append(slot)
    return all(slot < positional or slot in named_slots for slot in layout.required_values)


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


# ---------------------------------------------------------------------------
# Flow-sensitive type narrowing helpers (mirroring narrowing.cpp)
# ---------------------------------------------------------------------------


def _copy_narrowings(
    src: dict[NarrowingPath, NarrowingFact],
) -> dict[NarrowingPath, NarrowingFact]:
    return {p: copy.copy(f) for p, f in src.items()}


@dataclass(init=False)
class NarrowingScope:
    """RAII-style guard for branching narrowing state (mirrors TypecheckVisitor::NarrowingScope)."""

    ctx: TypeContext
    base: dict[NarrowingPath, NarrowingFact]
    outer_effect: StmtNarrowingEffect | None
    committed: bool

    def __init__(self, ctx: TypeContext):
        self.ctx = ctx
        self.base = _copy_narrowings(ctx.narrowings)
        self.outer_effect = ctx.active_stmt_effect
        self.committed = False
        ctx.active_stmt_effect = None

    def __enter__(self) -> NarrowingScope:
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        if not self.committed:
            self.ctx.narrowings = self.base
            self.ctx.active_stmt_effect = self.outer_effect
        return False

    def enter(
        self,
        facts: dict[NarrowingPath, NarrowingFact] | None = None,
        from_map: dict[NarrowingPath, NarrowingFact] | None = None,
    ):
        self.ctx.narrowings = _copy_narrowings(self.base if from_map is None else from_map)
        if facts is not None:
            apply_narrowing_facts(self.ctx, facts)

    def leave(self) -> dict[NarrowingPath, NarrowingFact]:
        return _copy_narrowings(self.ctx.narrowings)

    def commit(
        self,
        result: dict[NarrowingPath, NarrowingFact],
        stmt_for_effect: ast.Stmt | None = None,
    ):
        self.committed = True
        self.ctx.active_stmt_effect = self.outer_effect
        eff = diff_narrowings(self.base, result, track_added=stmt_for_effect is not None)
        self.ctx.narrowings = result
        if not eff.empty():
            if self.outer_effect is not None:
                self.outer_effect.merge_from(eff)
            elif stmt_for_effect is not None:
                sid = id(stmt_for_effect)
                if existing := self.ctx.stmt_effects.get(sid):
                    existing.merge_from(eff)
                else:
                    self.ctx.stmt_effects[sid] = eff


def set_condition_facts(
    ctx: TypeContext,
    cond: ast.Expr | None,
    subject: ast.Expr | None,
    on_true: ast.types.Type | None,
    on_false: ast.types.Type | None = None,
):
    if cond is None or subject is None:
        return
    path, imm = extract_narrowing_path(ctx, subject)
    if path is None:
        return
    cf = ConditionFacts()
    if on_true is not None and on_true.can_realize():
        cf.on_true[path] = NarrowingFact(on_true, False, imm)
    if on_false is not None and on_false.can_realize():
        cf.on_false[path] = NarrowingFact(on_false, False, imm)
    if not cf.empty():
        ctx.cond_facts[id(cond)] = cf


def intersect_narrowings(
    acc: dict[NarrowingPath, NarrowingFact],
    branch: dict[NarrowingPath, NarrowingFact],
):
    to_remove: list[NarrowingPath] = []
    for path, fact in acc.items():
        if bfact := branch.get(path):
            if bfact.stale:
                fact.stale = True
        else:
            to_remove.append(path)
    for path in to_remove:
        del acc[path]


def merge_branch_narrowings(
    base: dict[NarrowingPath, NarrowingFact],
    branch_a: dict[NarrowingPath, NarrowingFact],
    exits_a: bool,
    branch_b: dict[NarrowingPath, NarrowingFact],
    exits_b: bool,
) -> dict[NarrowingPath, NarrowingFact]:
    if exits_a and not exits_b:
        return branch_b
    if exits_b and not exits_a:
        return branch_a
    merged = _copy_narrowings(base)
    intersect_narrowings(merged, branch_a)
    intersect_narrowings(merged, branch_b)
    return merged


def diff_narrowings(
    before: dict[NarrowingPath, NarrowingFact],
    after: dict[NarrowingPath, NarrowingFact],
    track_added: bool = False,
) -> StmtNarrowingEffect:
    eff = StmtNarrowingEffect()
    for path, old_fact in before.items():
        new_fact = after.get(path)
        if new_fact is None:
            eff.killed.append(path)
        elif new_fact.stale and not old_fact.stale:
            eff.calls_occurred = True
    if track_added:
        for path, new_fact in after.items():
            old_fact = before.get(path)
            if old_fact is None or (
                old_fact.target_type.can_realize()
                and new_fact.target_type.can_realize()
                and old_fact.target_type.realized_name() != new_fact.target_type.realized_name()
            ):
                eff.added[path] = copy.copy(new_fact)
    return eff


def combine_logical_condition_facts(
    is_and: bool,
    lf: ConditionFacts,
    rf: ConditionFacts,
    after_rhs: dict[NarrowingPath, NarrowingFact],
) -> ConditionFacts:
    def intersect_facts(
        a: dict[NarrowingPath, NarrowingFact], b: dict[NarrowingPath, NarrowingFact]
    ) -> dict[NarrowingPath, NarrowingFact]:
        out: dict[NarrowingPath, NarrowingFact] = {}
        for path, fa in a.items():
            if fb := b.get(path):
                if (
                    fa.target_type.can_realize()
                    and fb.target_type.can_realize()
                    and fa.target_type.realized_name() == fb.target_type.realized_name()
                ):
                    merged = copy.copy(fa)
                    merged.stale = fa.stale or fb.stale
                    out[path] = merged
        return out

    def union_surviving(
        lhs: dict[NarrowingPath, NarrowingFact], rhs: dict[NarrowingPath, NarrowingFact]
    ) -> dict[NarrowingPath, NarrowingFact]:
        out: dict[NarrowingPath, NarrowingFact] = {}
        for path in lhs:
            if aft := after_rhs.get(path):
                out[path] = copy.copy(aft)
        for path, f in rhs.items():
            out[path] = copy.copy(f)
        return out

    combined = ConditionFacts()
    if is_and:
        combined.on_true = union_surviving(lf.on_true, rf.on_true)
        combined.on_false = intersect_facts(lf.on_false, rf.on_false)
    else:
        combined.on_true = intersect_facts(lf.on_true, rf.on_true)
        combined.on_false = union_surviving(lf.on_false, rf.on_false)
    return combined


def extract_narrowing_path(
    ctx: TypeContext, e: ast.Expr | None
) -> tuple[NarrowingPath | None, bool]:
    if e is None:
        return None, False

    def unwrap_expr(cur: ast.Expr | None) -> ast.Expr | None:
        while cur is not None:
            if isinstance(cur, ast.StmtExpr):
                cur = cur.expr
                continue
            if isinstance(cur, ast.CallExpr) and cur.items:
                if (
                    isinstance(cur.expr, ast.IdExpr)
                    and cur.expr.type
                    and cur.expr.type.func
                ):
                    fn = cur.expr.type.func.func_name
                    if is_narrowing_extractor(fn) or fn.startswith(
                        ast.types.mangle(cls=Stdlib.Capsule, func="_get")
                    ):
                        cur = cur.items[0].value
                        continue
            break
        return cur

    fields: list[str] = []
    receivers: list[ast.Expr] = []
    cur = unwrap_expr(e)
    while isinstance(cur, ast.DotExpr):
        fields.append(cur.member)
        receivers.append(cur.expr)
        cur = unwrap_expr(cur.expr)
    if not isinstance(cur, ast.IdExpr):
        return None, False
    val = ctx.find_at(cur.value, ctx.time) or ctx.find_at(cur.value)
    if not val or not val.is_var():
        return None, False

    fields.reverse()
    imm = not val.is_global() and val.type != Stdlib.Capsule
    for recv in receivers:
        if not imm:
            break
        cls = recv.cls
        if not cls or not cls.is_tuple:
            imm = False
    return NarrowingPath(val.canonical, fields), imm


def extract_condition_facts(ctx: TypeContext, e: ast.Expr | None) -> ConditionFacts:
    if e is None:
        return ConditionFacts()
    if found := ctx.cond_facts.get(id(e)):
        return found
    head = get_head_expr(e)
    if head is not e:
        if found := ctx.cond_facts.get(id(head)):
            return found

    # Optional truthiness: `if x:` / `if (x := expr):` guarantees `x is not None`.
    cls = head.cls
    if cls and cls == Stdlib.Optional and cls.can_realize():
        inner = cls[0].cls
        if inner and inner != Stdlib.NoneType and inner.can_realize():
            path, imm = extract_narrowing_path(ctx, e)
            if path is not None:
                facts = ConditionFacts()
                facts.on_true[path] = NarrowingFact(inner, False, imm)
                if not find_method(ctx, inner, "__bool__"):
                    facts.on_false[path] = NarrowingFact(
                        get_stdlib_type(ctx, Stdlib.NoneType), False, imm
                    )
                return facts

    # Direct bound calls to Any._isinstance / Optional._isinstance / RTTIType._isinstance
    if isinstance(head, ast.CallExpr) and head.items:
        if head.expr.type and (fn := head.expr.type.func):
            fn_name = fn.func_name
            any_is = ast.types.mangle(cls=Stdlib.Any, func="_isinstance")
            opt_is = ast.types.mangle(cls=Stdlib.Optional, func="_isinstance")
            rtti_is = ast.types.mangle(cls=Stdlib.RTTIType, func="_isinstance")
            if (
                fn_name.startswith(any_is)
                or fn_name.startswith(opt_is)
                or fn_name.startswith(rtti_is)
            ):
                obj_expr = head.items[0].value
                obj_cls = extract_class_type(ctx, obj_expr) if obj_expr.type and obj_expr.type.cls else None
                target_type: ast.types.Type | None = None
                if len(head.items) >= 2 and is_type_expr(head.items[1].value):
                    target_type = extract_type(ctx, head.items[1].value)
                else:
                    for g in fn.func_generics:
                        uname = get_unmangled_name(ctx, g.name)
                        if uname in ("T", "U"):
                            target_type = g.type
                            break
                if obj_cls and obj_cls.can_realize() and target_type and target_type.can_realize():
                    path, imm = extract_narrowing_path(ctx, obj_expr)
                    if path is not None:
                        facts = ConditionFacts()
                        facts.on_true[path] = NarrowingFact(target_type, False, imm)
                        if obj_cls == Stdlib.Optional and target_type == Stdlib.NoneType:
                            inner = obj_cls[0].cls
                            if inner and inner != Stdlib.NoneType and inner.can_realize():
                                facts.on_false[path] = NarrowingFact(inner, False, imm)
                        return facts
    return ConditionFacts()


def apply_narrowing_read(
    visitor: TypeVisitor, e: ast.Expr | None, path: NarrowingPath
) -> ast.Expr | None:
    ctx = visitor.ctx
    if e is None or ctx.suppress_narrowing or e.has(ast.Attr.ExprNoNarrow):
        return None
    fact = ctx.narrowings.get(path)
    if fact is None:
        return None
    if not fact.target_type.can_realize() or fact.target_type == Stdlib.NoneType:
        return None
    if not e.type or not e.type.cls:
        return None
    cur_cls = extract_class_type(ctx, e)
    if not cur_cls.can_realize():
        return None
    if cur_cls.realized_name() == fact.target_type.realized_name():
        return None

    e.set(ast.Attr.ExprNoNarrow)
    head = get_head_expr(e)
    if head is not e:
        head.set(ast.Attr.ExprNoNarrow)

    target_id = ast.IdExpr(fact.target_type.realized_name())
    wrapped: ast.Expr | None = None
    if cur_cls == Stdlib.Optional:
        inner = cur_cls[0].cls
        same_as_inner = bool(inner and inner.realized_name() == fact.target_type.realized_name())
        if not fact.stale:
            if same_as_inner:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__val__")), [e]
                )
            else:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="_getinstance")),
                    [e, target_id],
                )
        else:
            if same_as_inner:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__unwrap__")), [e]
                )
            else:
                unwrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__unwrap__")), [e]
                )
                if inner and inner == Stdlib.Any:
                    wrapped = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="__cast__")),
                        [unwrapped, target_id],
                    )
                elif inner and inner.union:
                    wrapped = ast.CallExpr(
                        ast.DotExpr(ast.IdExpr(Stdlib.Union), "_get"), [unwrapped, target_id]
                    )
                else:
                    wrapped = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_cast")),
                        [unwrapped, target_id],
                    )
    elif cur_cls == Stdlib.Any:
        if not fact.stale:
            wrapped = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="_getinstance")), [e, target_id]
            )
        else:
            wrapped = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="__cast__")), [e, target_id]
            )
    elif cur_cls.union:
        direct_member = any(
            m.realized_name() == fact.target_type.realized_name()
            for m in cur_cls.require_union.get_realization_types()
        )
        if not fact.stale and direct_member:
            wrapped = ast.CallExpr(
                ast.DotExpr(ast.IdExpr(Stdlib.Union), "_get_data"), [e, target_id]
            )
        else:
            wrapped = ast.CallExpr(
                ast.DotExpr(ast.IdExpr(Stdlib.Union), "_get"), [e, target_id]
            )
    else:
        cur_data = get_class(ctx, cur_cls)
        tgt_cls = fact.target_type.cls
        tgt_data = get_class(ctx, tgt_cls) if tgt_cls else None
        if cur_data and tgt_data and cur_data.has_rtti() and tgt_data.has_rtti():
            if not fact.stale:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_getinstance")),
                    [e, target_id],
                )
            else:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_cast")),
                    [e, target_id],
                )
        else:
            return None

    wrapped.info = e.info
    res = visitor.visit_expr(wrapped)
    res.set(ast.Attr.AutoGenerated)
    return res


def apply_narrowing_facts(ctx: TypeContext, facts: dict[NarrowingPath, NarrowingFact]):
    for path, fact in facts.items():
        ctx.narrowings[path] = copy.copy(fact)


def kill_narrowing_path(ctx: TypeContext, path: NarrowingPath):
    to_remove = [p for p in ctx.narrowings if path.is_prefix_of(p)]
    for p in to_remove:
        del ctx.narrowings[p]
    if ctx.active_stmt_effect is not None:
        ctx.active_stmt_effect.killed.append(path)


def kill_narrowing_field(ctx: TypeContext, field: str):
    for path, fact in ctx.narrowings.items():
        if not fact.immutable_path and path.has_field(field):
            fact.stale = True
    if ctx.active_stmt_effect is not None:
        ctx.active_stmt_effect.killed_fields.append(field)


def downgrade_narrowings_on_call(ctx: TypeContext):
    for fact in ctx.narrowings.values():
        if not fact.immutable_path:
            fact.stale = True
    if ctx.active_stmt_effect is not None:
        ctx.active_stmt_effect.calls_occurred = True


def apply_stmt_effect(ctx: TypeContext, eff: StmtNarrowingEffect):
    for p in eff.killed:
        kill_narrowing_path(ctx, p)
    for f in eff.killed_fields:
        kill_narrowing_field(ctx, f)
    if eff.calls_occurred:
        downgrade_narrowings_on_call(ctx)
    apply_narrowing_facts(ctx, eff.added)
    if ctx.active_stmt_effect is not None:
        for p, fact in eff.added.items():
            ctx.active_stmt_effect.added[p] = copy.copy(fact)


def peel_narrowing_read(e: ast.Expr | None) -> ast.Expr | None:
    if not isinstance(e, ast.CallExpr) or not e.has(ast.Attr.AutoGenerated) or not e.items:
        return None
    cur: ast.Expr | None = e.items[0].value
    while cur is not None and not cur.has(ast.Attr.ExprNoNarrow):
        if not isinstance(cur, ast.CallExpr) or not cur.items:
            return None
        cur = cur.items[0].value
    return cur if (cur is not None and cur.has(ast.Attr.ExprNoNarrow)) else None


def is_narrowing_extractor(fn_name: str, include_rtti: bool = True) -> bool:
    prefixes = (
        ast.types.mangle(cls=Stdlib.Optional, func="__val__"),
        ast.types.mangle(cls=Stdlib.Optional, func="__unwrap__"),
        ast.types.mangle(cls=Stdlib.Optional, func="_getinstance"),
        ast.types.mangle(cls=Stdlib.Any, func="__unwrap__"),
        ast.types.mangle(cls=Stdlib.Any, func="__cast__"),
        ast.types.mangle(cls=Stdlib.Any, func="_getinstance"),
        ast.types.mangle(cls=Stdlib.Union, func="_get_data"),
        ast.types.mangle(cls=Stdlib.Union, func="_get"),
    )
    if any(fn_name.startswith(p) for p in prefixes):
        return True
    if include_rtti:
        rtti_prefixes = (
            ast.types.mangle(cls=Stdlib.RTTIType, func="_getinstance"),
            ast.types.mangle(cls=Stdlib.RTTIType, func="_cast"),
        )
        if any(fn_name.startswith(p) for p in rtti_prefixes):
            return True
    return False


def is_narrowing_check(fn_name: str, include_rtti: bool = True) -> bool:
    prefixes = (
        ast.types.mangle(cls=Stdlib.Optional, func="__has__"),
        ast.types.mangle(cls=Stdlib.Optional, func="_isinstance"),
        ast.types.mangle(cls=Stdlib.Any, func="_isinstance"),
        ast.types.mangle(cls=Stdlib.Union, func="_get_tag"),
        ast.types.mangle(cls=Stdlib.Union, func="_isinstance"),
    )
    if any(fn_name.startswith(p) for p in prefixes):
        return True
    if include_rtti:
        if fn_name.startswith(ast.types.mangle(cls=Stdlib.RTTIType, func="_isinstance")):
            return True
    return False


def is_pure_narrowing_call(fn: ast.types.Function | None) -> bool:
    if not fn or not fn.ast:
        return False
    if fn.ast.has(ast.Attr.Internal):
        return True
    if (
        fn.ast.has_function_attr(ast.types.mangle(func="pure"))
        or fn.ast.has_function_attr(
            ast.types.mangle("std.internal.attributes", func="no_side_effect")
        )
        or fn.ast.has_function_attr(
            ast.types.mangle("std.internal.attributes", func="llvm_memory_none")
        )
    ):
        return True
    name = fn.func_name
    pure_prefixes = (
        ast.types.mangle(cls=Stdlib.Bool, func="__bool__"),
        ast.types.mangle(cls=Stdlib.Bool, func="__invert__"),
        ast.types.mangle(cls=Stdlib.Type, func="_is"),
        ast.types.mangle(cls=Stdlib.Capsule, func="_get"),
        ast.types.mangle(cls=Stdlib.Internal, func="undef"),
    )
    return (
        is_narrowing_extractor(name)
        or is_narrowing_check(name)
        or any(name.startswith(p) for p in pure_prefixes)
    )


def stmt_always_exits(s: ast.Stmt | None) -> bool:
    if s is None:
        return False
    if isinstance(s, (ast.ReturnStmt, ast.ThrowStmt, ast.BreakStmt, ast.ContinueStmt)):
        return True
    if isinstance(s, ast.SuiteStmt):
        return any(stmt_always_exits(item) for item in s.items)
    if isinstance(s, ast.IfStmt):
        return (
            s.if_suite is not None
            and s.else_suite is not None
            and stmt_always_exits(s.if_suite)
            and stmt_always_exits(s.else_suite)
        )
    return False


def kill_loop_mutations(ctx: TypeContext, loop: ast.Stmt | None):
    from .. import scope

    if loop is None or not ctx.narrowings:
        return
    muts = loop.get(ast.Attr.LoopMutations, scope.LoopMutations)
    if muts is None:
        return

    to_remove: list[NarrowingPath] = []
    for path, fact in ctx.narrowings.items():
        root = path.root
        killed = root in muts.vars or get_unmangled_name(ctx, root) in muts.vars
        if not killed and not fact.immutable_path:
            for f in path.fields:
                if f in muts.fields:
                    killed = True
                    break
        if killed:
            to_remove.append(path)
        elif muts.has_calls and not fact.immutable_path:
            fact.stale = True
            if ctx.active_stmt_effect is not None:
                ctx.active_stmt_effect.calls_occurred = True
    for path in to_remove:
        del ctx.narrowings[path]
        if ctx.active_stmt_effect is not None:
            ctx.active_stmt_effect.killed.append(path)
