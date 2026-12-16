# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


import copy
import sys
from contextlib import contextmanager
from dataclasses import dataclass
from typing import TYPE_CHECKING, cast

from ... import ast, cache
from ...ast.types import Stdlib
from ...bridge import Codon, Dict, List, Set, Tuple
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
        undo = ast.types.Type.UnifyContext()
        left.unify(right, undo)
        raise TypecheckError(ctx.info, f"'{left}' does not match expected type '{right}'")
    return left


@dataclass(init=False)
class PartialCallData:
    """Holds partial call information for a CallExpr."""

    # Unpacking side effects.
    empty_expansions: List[Tuple[int, ast.Expr]]
    # true if the call is partial
    is_partial: bool = False
    # set if calling a partial type itself
    var: str = ""
    # mask of known arguments
    known: List[ast.types.Class.Flag]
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
    call_args: List[ast.CallExpr.Arg] = []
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
    methods: List[ast.types.Function],
    args: List[ast.CallExpr.Arg],
    partial: ast.types.Class | None = None,
) -> List[ast.types.Function]:
    """
    Select the best method among the provided methods given the list of arguments.
    See @c reorderNamedArgs for details.
    """

    # Pick the last method that accepts the given arguments.
    results: List[ast.types.Function] = []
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
        candidate_fixed: List[bool] | None = [] if pending_literals else None
        if (
            fn is not None
            and match_callable(
                ctx,
                Codon.unwrap(fn),
                args,
                captured=partial,
                instantiated=True,
                fixed_literals=candidate_fixed,
            )
            >= 0
        ):
            results.append(method)
            if candidate_fixed is not None:
                cf_u = Codon.unwrap(candidate_fixed)
                for index in range(len(fixed)):
                    fixed[index] = fixed[index] and index < len(cf_u) and cf_u[index]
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
) -> List[ast.types.Type | None]:
    """
    Types captured by a partial, indexed by AST parameter (including generics).
    The trailing *args tuple is separate from the fixed captured arguments.
    """
    result: List[ast.types.Type | None] = [None for _ in range(len(fn.ast.items))]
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

    node: ast.Expr = (
        cast(
            ast.Expr,
            ast.CallExpr(
                ast.InstantiateExpr(
                    ast.IdExpr(ast.types.Stdlib.Optional),
                    [cast(ast.Expr, ast.IdExpr(ast.types.Stdlib.NoneType))],
                )
            ),
        )
        if param.default is not None
        and isinstance(Codon.unwrap(param.default), ast.NoneExpr)
        and not param.type
        else Codon.unwrap(param.default).clone(clean=True)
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


_callable_probes: List[ast.types.Type.UnifyContext] = []


def can_call(
    ctx: TypeContext,
    fn: ast.types.Type,
    args: List[ast.CallExpr.Arg],
    partial: ast.types.Class | None = None,
    preserve_unions: List[bool] | None = None,
    undo: ast.types.Type.UnifyContext | None = None,
    probing: bool = False,
    fixed_dict_args: List[bool] | None = None,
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
        replacements: List[ast.types.Type | None] = [None for _ in range(len(fn_u))]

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
                values: List[ast.types.Type] = []
                names: List[str] = []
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
                    values.append(Codon.unwrap(arg_t))
                    if si == kwstar:
                        names.append(args[index].name)
                if annotation is not None:
                    ann_u = Codon.unwrap(annotation)
                    # Typed variadics coerce each element before building their tuple.
                    for index, value in enumerate(values):
                        converted = wrap(value, ann_u)
                        if converted is None:
                            return -1
                        values[index] = Codon.unwrap(converted)
                actual = (
                    cast(ast.types.Type, make_literal_tuple_type(ctx, values))
                    if literal_tuple
                    else cast(
                        ast.types.Type, instantiate(ctx, generate_tuple(ctx, len(values)), values)
                    )
                )
                if si == kwstar:
                    from .classes import generate_kw_id

                    identifier = ast.types.IntLiteral(
                        generate_kw_id(visitor, names), cache=ctx.cache
                    )
                    actual = instantiate(
                        ctx,
                        get_stdlib_type(ctx, ast.types.Stdlib.FixedDict),
                        [cast(ast.types.Type, identifier), Codon.unwrap(actual)],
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
            actual_u = Codon.unwrap(actual)
            selected = get_call_arg_type(
                ctx, fn_u, si, vi - 1, get_underlying_static_type(ctx, actual_u)
            )
            if not wrap(actual_u, selected):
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
    args: List[ast.CallExpr.Arg],
    return_type: ast.types.Type | None = None,
    undo: ast.types.Type.UnifyContext | None = None,
    captured: ast.types.Class | None = None,
    preserve_unions: List[bool] | None = None,
    instantiated: bool = False,
    fixed_literals: List[bool] | None = None,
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
            fn_u = Codon.unwrap(fn)
            score = can_call(
                ctx, fn_u, args, part, preserve_unions, changes, probing, fixed_literals
            )
            if score < 0:
                return -1
            if not probing and return_type and fn_u.can_realize():
                realized = infer.realize(ctx, fn_u)
                if not realized or fn_u.ret_type.unify(realized.require_func.ret_type, changes) < 0:
                    return -1
            return (
                score if not return_type or return_type.unify(fn_u.ret_type, changes) >= 0 else -1
            )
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
) -> Tuple[bool, ast.Expr]:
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
        expr = TypeVisitor(ctx).visit_expr(Codon.unwrap(wrapped_expr))
    return can_wrap, expr


def can_wrap_expr(
    ctx: TypeContext,
    expr_type: ast.types.Type,
    expected_type: ast.types.Type | None,
    callee: ast.types.Function | None = None,
    allow_unwrap: bool = True,
    is_ellipsis: bool = False,
    expr: ast.Expr | None = None,
) -> Tuple[bool, ast.types.Type | None, ast.Expr | None, bool]:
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
        and expected_class.name in (ast.types.Stdlib.Tuple, "__NTuple__")
    ):
        storage = get_tuple_storage_type(ctx, Codon.unwrap(expr_class))
        wrapped_type = storage
        if expr is not None:
            wrapped_expr = cast_tuple_representation(ctx, Codon.unwrap(expr), storage)
        return True, wrapped_type, wrapped_expr, True

    # Case: types are wrapped in TypeWrap when type is not expected
    if callee and expr_type == ast.types.Stdlib.Type:
        expr_cls = extract_class_type(ctx, expr_type)
        if not expr_cls:
            return False, None, None, False
        # Any type with a zero-argument __iter__ can satisfy a Generator parameter through
        # normal method lookup.
        if expected_class == ast.types.Stdlib.Generator and best_method(
            ctx, expr_cls, "__iter__", []
        ):
            iterator = TypeVisitor(ctx).visit_expr(
                ast.CallExpr(ast.DotExpr(ast.IdExpr(expr_cls.realized_name()), "__iter__"))
            )
            wrapped_type = iterator.type
            if expr is not None:
                wrapped_expr = ast.CallExpr(ast.DotExpr(Codon.unwrap(expr), "__iter__"))
            return True, wrapped_type, wrapped_expr, True
        if not expected_class or expected_class != ast.types.Stdlib.Type:
            wrapped_type = instantiate(
                ctx, ast.types.Stdlib.TypeWrap, [cast(ast.types.Type, expr_cls)]
            )
            has_wrapper = True
            if expr is not None:
                wrapped_expr = ast.CallExpr(
                    ast.IdExpr(ast.types.Stdlib.TypeWrap),
                    items=[Codon.unwrap(expr)],
                )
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
        wrapped_type = instantiate(
            ctx, ast.types.Stdlib.Capsule, [cast(ast.types.Type, Codon.unwrap(expr_class))]
        )
        has_wrapper = True
        if expr is not None:
            value = Codon.unwrap(expr)
            match value:
                case ast.CallExpr(expr=c_expr, items=[item]) if (
                    is_function_expr(c_expr, ast.types.mangle(cls=Stdlib.Capsule, func="_get"))
                    and item
                ):
                    # Do not wrap already wrapped vars
                    wrapped_expr = item.value
                case _:
                    wrapped_expr = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Capsule, func="_make")),
                        items=[value],
                    )
    elif (
        expected_class
        and expected_class != ast.types.Stdlib.Any
        and expr_class
        and expr_class == ast.types.Stdlib.Any
    ):
        exp_cls_any = Codon.unwrap(expected_class)
        wrapped_type = exp_cls_any
        has_wrapper = True
        if expr is not None:
            realized = infer.realize(ctx, exp_cls_any)
            assert realized
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.OptionalUnwrap),
                items=[Codon.unwrap(expr), ast.IdExpr(realized.realized_name())],
            )
    elif (
        expected_class
        and expected_class == (ast.types.Stdlib.Any)
        and expr_class
        and expr_class != (ast.types.Stdlib.Any)
    ):
        wrapped_type = Codon.unwrap(expected_class)
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.Any), items=[Codon.unwrap(expr)]
            )
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Generator
        and expr_class
        and expr_class != expected_class.name
        and not is_ellipsis
    ):
        ec_u = Codon.unwrap(expr_class)
        # Select proper overload for type
        method = best_method(ctx, ec_u, "__iter__", [cast(ast.types.Type, ec_u)])
        if not method:
            # Do not wrap already wrapped vars
            return False, None, None, False
        # Note: do not do this in pipelines (TODO: why?)
        wrapped_type = instantiate(ctx, Codon.unwrap(method), ec_u).ret_type
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.DotExpr(Codon.unwrap(expr), member="__iter__"), items=[]
            )
    elif (
        expected_class
        and expected_class == Stdlib.Float
        and expr_class
        and expr_class == Stdlib.Int
    ):
        wrapped_type = instantiate(ctx, Codon.unwrap(expected_class))
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.IdExpr(Stdlib.Float), items=[Codon.unwrap(expr)])
    elif (
        callee is None
        and expected_class
        and expected_class == ast.types.Stdlib.Bool
        and expr_class
        and expr_class != ast.types.Stdlib.Bool
    ):
        # Do not do this in function calls---only use for if-else wrapping
        wrapped_type = instantiate(ctx, Codon.unwrap(expected_class))
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.DotExpr(Codon.unwrap(expr), member="__bool__"), items=[]
            )
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Optional
        and expr_class
        and expr_class != ast.types.Stdlib.Optional
    ):
        exp_opt = Codon.unwrap(expected_class)
        # Converting NoneType to Optional[T] constructs an absent value.
        if expr_class == ast.types.Stdlib.NoneType:
            wrapped_type = exp_opt
            if expr is not None:
                constructor = ast.IdExpr(
                    ast.types.Stdlib.Optional, type=instantiate_type_var(ctx, exp_opt)
                )
                member = ast.IdExpr("T", type=instantiate_type_var(ctx, exp_opt[0]), done=True)
                wrapped_expr = ast.CallExpr(
                    ast.DotExpr(constructor, "_from_none"), [Codon.unwrap(expr), member]
                )
            return True, wrapped_type, wrapped_expr, True
        expected_inner = exp_opt[0]
        _, inner_type, inner_expr, _ = can_wrap_expr(
            ctx,
            Codon.unwrap(expr_class),
            expected_inner,
            callee,
            allow_unwrap,
            is_ellipsis,
            expr=expr,
        )
        inner_t: ast.types.Type = (
            Codon.unwrap(inner_type) if inner_type is not None else Codon.unwrap(expr_class)
        )
        wrapped_type = instantiate(ctx, ast.types.Stdlib.Optional, [inner_t])
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.Optional),
                items=[Codon.unwrap(expr) if inner_expr is None else Codon.unwrap(inner_expr)],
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
        _, inner_type, inner_expr, _ = can_wrap_expr(
            ctx, expression_inner, expected_class, callee, allow_unwrap, is_ellipsis, expr=expr
        )
        wrapped_type = instantiate(
            ctx, Codon.unwrap(inner_type) if inner_type is not None else expression_inner
        )
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.OptionalUnwrap),
                items=[Codon.unwrap(inner_expr) if inner_expr is not None else Codon.unwrap(expr)],
            )
    elif (
        expected_class
        and expected_class == Stdlib.PyObject
        and expr_class
        and expr_class != Stdlib.PyObject
    ):
        # wrap to pyobj
        if not find_method(ctx, expr_class, "__to_py__"):
            return False, None, None, False
        wrapped_type = instantiate(ctx, Codon.unwrap(expected_class))
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(Stdlib.PyObject),
                items=[ast.CallExpr(ast.DotExpr(Codon.unwrap(expr), member="__to_py__"))],
            )
    elif (
        allow_unwrap
        and expected_class
        and expr_class
        and expr_class == Stdlib.PyObject
        and expected_class != Stdlib.PyObject
    ):
        exp_py = Codon.unwrap(expected_class)
        # unwrap pyobj
        if not find_method(ctx, exp_py, "__from_py__"):
            return False, None, None, False
        wrapped_type = instantiate(ctx, exp_py)
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.DotExpr(ast.IdExpr(exp_py.name, type=expected_type), member="__from_py__"),
                items=[ast.DotExpr(Codon.unwrap(expr), member="p")],
            )
    elif (
        expected_class
        and expected_class == ast.types.Stdlib.Callable
        and expr_class
        and (expr_class.partial or expr_type.func or expr_class == ast.types.Stdlib.Function)
    ):
        exp_callable = Codon.unwrap(expected_class)
        expected_args = exp_callable[0].require_cls
        call_args = [ast.CallExpr.Arg(ast.NoneExpr(type=g.type)) for g in expected_args.generics]
        if match_callable(ctx, Codon.unwrap(expr_class), call_args, exp_callable[1]) < 0:
            return False, None, None, False
        wrapped_type = expected_type
        has_wrapper = True
        if expr is not None:
            value = Codon.unwrap(expr)
            value_class = value.type.require_cls
            expected_cls = Codon.unwrap(wrapped_type).require_cls
            changes = ast.types.Type.UnifyContext()
            if match_callable(ctx, value_class, call_args, expected_cls[1], changes) < 0:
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
                value_class = Codon.unwrap(realized_vc).require_cls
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
                value_class = Codon.unwrap(realized_vc).require_cls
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
                proxy = ast.FunctionStmt(
                    fn_name,
                    items=[
                        ast.Param("data", type=data_type),
                        ast.Param("args", type=ast.IdExpr(callable_args.realized_name())),
                    ],
                    suite=ast.SuiteStmt(
                        ast.ReturnStmt(
                            expr=ast.CallExpr(
                                Codon.unwrap(ret_fn), items=[ast.StarExpr(ast.IdExpr("args"))]
                            )
                        )
                    ),
                )
                TypeVisitor(ctx).visit_stmt(proxy)
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.Callable),
                items=[
                    cast(ast.Expr, ast.IdExpr(fn_name)),
                    Codon.unwrap(data_arg) if data_arg is not None else value,
                ],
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
            wrapped_type = instantiate(ctx, Codon.unwrap(expected_class))
        # Create wrapper if needed
        fn_name = expr_type.func.func_name
        has_wrapper = True
        if expr is not None:
            value = Codon.unwrap(expr)
            partial_call = ast.CallExpr(
                ast.IdExpr(fn_name), items=[ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)]
            )
            if isinstance(value, ast.StmtExpr):
                wrapped_expr = ast.StmtExpr(cast(ast.StmtExpr, value).items, expr=partial_call)
            else:
                wrapped_expr = partial_call
    elif (
        expected_class
        and expected_class.name == ast.types.Stdlib.Function
        and expr_class
        and expr_class.partial
        and expr_class.is_partial_empty
    ):
        wrapped_type = instantiate(ctx, Codon.unwrap(expected_class))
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
        expected_r = infer.realize(ctx, Codon.unwrap(expected_class))
        if not expected_r:
            return False, None, None, False
        exp_u = Codon.unwrap(expected_r).require_cls
        expr_r = infer.realize(ctx, Codon.unwrap(expr_class))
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
                    items=[
                        Codon.unwrap(expr),
                        ast.IdExpr(exp_u.realized_name()),
                    ],
                )
    elif expr_class and expected_class and expected_class.union:
        # Make union types via Union._new
        expected_r = infer.realize(ctx, Codon.unwrap(expected_class))
        if not expected_r:
            return False, None, None, False
        exp_union = Codon.unwrap(expected_r).require_cls
        if not (exp_union | Codon.unwrap(expr_class)):
            wrapped_type = exp_union
            has_wrapper = True
            if expr is not None:
                wrapped_expr = ast.CallExpr(
                    ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), member="_new"),
                    items=[Codon.unwrap(expr), ast.IdExpr(exp_union.realized_name())],
                )
    elif (
        expr_class
        and expr_class == ast.types.Stdlib.Type
        and expected_class
        and expected_class == ast.types.Stdlib.TypeWrap
    ):
        wrapped_type = instantiate(
            ctx, ast.types.Stdlib.TypeWrap, [cast(ast.types.Type, Codon.unwrap(expr_class))]
        )
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.TypeWrap),
                items=[Codon.unwrap(expr)],
            )
    elif expr_class and expected_class:
        source: ast.types.Class | None = expr_class
        destination: ast.types.Class | None = expected_class
        optional = source == ast.types.Stdlib.Optional and destination == ast.types.Stdlib.Optional
        if optional:
            source = source[0].cls
            destination = destination[0].cls
        if source is not None and destination is not None and source.name != destination.name:
            src_u = Codon.unwrap(source)
            dst_u = Codon.unwrap(destination)
            source_data = get_class(ctx, src_u)
            assert source_data
            # Cast derived classes to base classes
            for mro in source_data.mro[1:]:
                base = instantiate(ctx, mro, src_u)
                if base.unify(dst_u) >= 0:
                    base |= dst_u
                    wrapped_type = Codon.unwrap(expected_class)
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
                        wrapped_expr = TypeVisitor(ctx).visit_expr(
                            ast.CallExpr(
                                ast.IdExpr(
                                    ast.types.mangle("std.internal.types.rtti", func="force_cast")
                                ),
                                items=[Codon.unwrap(expr), type_expr],
                            )
                        )
                    break
    return True, wrapped_type, wrapped_expr, has_wrapper


def unpack_tuple_types(
    visitor: TypeVisitor, expr: ast.Expr
) -> List[Tuple[str, ast.types.Type]] | None:
    """
    Unpack a Tuple or KwTuple expression into (name, type) vector.
    Name is empty when handling Tuple; otherwise it matches names of KwTuple.
    """
    result: List[Tuple[str, ast.types.Type]] = []
    match expr.orig or expr:
        case ast.TupleExpr(items=items):
            for idx, arg in enumerate(items):
                arg = visitor.visit_expr(arg)
                if not arg.cls:
                    return None
                items[idx] = arg
                assert arg.type
                result.append(("", Codon.unwrap(arg.type)))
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
    path: List[str]


def get_record_fields(ctx: TypeContext, cls: ast.types.Class) -> List[RecordField]:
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


def extract_record(ctx: TypeContext, expr: ast.Expr) -> List[Tuple[str, ast.Expr]]:
    assert expr.cls
    return [
        (field.name, get_record_field(expr, field)) for field in get_record_fields(ctx, expr.cls)
    ]


def get_class_fields(ctx: TypeContext, cls: ast.types.Class) -> List[cache.ClassData.Field]:
    cls_data = get_class(ctx, cls.name)
    fields = [] if not cls_data else list(cls_data.fields)
    # Tuple has MAX_TUPLE fields; copy only the requested prefix, not the whole table.
    if cls.name == ast.types.Stdlib.Tuple:
        fields = fields[: len(cls.generics)]
    return fields


def get_class_field_types(ctx: TypeContext, cls: ast.types.Class) -> List[ast.types.Type]:
    result: List[ast.types.Type] = []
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
) -> Set[str]:
    added: Set[str] = set()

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
            parent_u = Codon.unwrap(parent)
            if isinstance(parent_u, ast.types.Function):
                fn_parent = cast(ast.types.Function, parent_u)
                # Add parent function generics
                for generic in fn_parent.func_generics:
                    add_generic(generic)
                parent = fn_parent.func_parent
            elif isinstance(parent_u, ast.types.Class):
                cls_parent = cast(ast.types.Class, parent_u)
                # Add parent class generics
                for generic in cls_parent.generics:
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
    ctx: TypeContext, elements: List[ast.types.Type], storage: ast.types.Class | None = None
) -> ast.types.Class:
    from .classes import generate_tuple

    if storage is None:
        storage = instantiate(ctx, generate_tuple(ctx, len(elements)), elements).require_cls
    pack = ast.types.Class(base=Codon.unwrap(storage))
    pack.literal_tuple = True
    pack._cached_name = ""
    for index, element in enumerate(elements):
        if literal := element.literal:
            lit_u = Codon.unwrap(literal)
            pack.generics[index].type = lit_u
            pack.generics[index].static_kind = lit_u.static_kind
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
        result = cast(ast.StmtExpr, result).expr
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
    Example: when instantiating List[T].foo, generics=List[int].foo will ensure that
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
        if isinstance(g, List):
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
        cls_u = Codon.unwrap(cls_type)

        def bind_generics(scope):
            for generic in scope.generics:
                if generic.type is None:
                    continue
                if not ((link := generic.type.link) and link.kind is ast.types.Link.Kind.Generic):
                    instantiate_ctx.cache[generic.id] = generic.type

        bind_generics(cls_u)
        if fn := typ.func:
            # Methods belong to the defining class. Bind its specialized generics through the MRO.
            parent = fn.func_parent
            while parent and parent.func:
                parent = parent.func.func_parent
            enclosing = parent.cls if parent else None
            if enclosing and enclosing.generics and enclosing.name != cls_u.name:
                if receiver := get_class(ctx, cls_u):
                    for base in receiver.mro:
                        if base.name == enclosing.name:
                            bind_generics(base.instantiate(ctx.typecheck_level, instantiate_ctx).require_cls)
                            break
            # Self binds to the static receiver, including non-polymorphic tuple types.
            for generic in fn.func_generics:
                if get_unmangled_name(ctx, generic.name) == "Self":
                    if self_type := get_self_type(ctx, cls_u):
                        instantiate_ctx.cache[generic.id] = Codon.unwrap(self_type)

    instantiated = typ.instantiate(ctx.typecheck_level, instantiate_ctx)
    for value in instantiate_ctx.cache.values():
        if isinstance(value, ast.types.Link):
            link_val = cast(ast.types.Link, value)
            link_val.info = info or ctx.info
            if link_val.default_type and ctx.base:
                ctx.base.pending_defaults.setdefault(0, set()).add(link_val)
    if isinstance(root, str):
        return cast(ast.types.Class, instantiated)
    return cast(type(Codon.unwrap(root)), instantiated)


def find_method(
    ctx: TypeContext, typ: ast.types.Class | None, method: str
) -> List[ast.types.Function]:
    """Returns the list of generic methods that correspond to typeName.method."""
    result: List[ast.types.Function] = []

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


def get_base_classes(ctx: TypeContext, typ: ast.types.Class) -> List[ast.types.Type]:
    """Return list of instantiated base classes for a given type."""
    class_data = get_class(ctx, typ)
    assert class_data
    bases: List[ast.types.Type] = []
    for base in class_data.mro:
        bases.append(instantiate(ctx, base, typ))
    return bases


class ReorderError(ast.NodeError):
    pass


def reorder_named_args(
    ctx: TypeContext,
    fn: ast.types.Function,
    args: List[ast.CallExpr.Arg],
    known: List[ast.types.Class.Flag],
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
    partial = bool(
        args
        and (not args[-1].name)
        and isinstance(args[-1].value, ast.EllipsisExpr)
        and cast(ast.EllipsisExpr, args[-1].value).is_partial()
    )

    layout = fn.ast.call_layout
    assert layout, "function call layout was not initialized"
    star_idx, keyword_star_idx = layout.star, layout.kwstar
    score = layout.variadic_penalty

    slots: List[List[int]] = [[] for _ in fn.ast.items]
    extra: List[int] = []
    named_args: Dict[str, int] = {}
    extra_named_args: Dict[str, int] = {}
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
        slot_names: Dict[str, int] = {}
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
    ctx: TypeContext, fn: ast.types.Function, args: List[ast.CallExpr.Arg]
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
    named_slots: List[int] = []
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
        return Codon.unwrap(partial).partial_func
    return None


def find_typecheck_errors(ctx: TypeContext, node: ast.Stmt) -> ParserErrors:
    @dataclass
    class UnfinishedVisitor(ast.NodeVisitor):
        unfinished: List[ast.Node]

        def __init__(self):
            self.unfinished = []

        def visit(self, node):
            if node is None:
                return
            n = Codon.unwrap(node)
            if isinstance(n, ast.Expr) and not cast(ast.Expr, n).done:
                self.unfinished.append(cast(ast.Expr, n))
            elif not (isinstance(n, ast.Stmt) and cast(ast.Stmt, n).done):
                n.accept(self)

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


def get_mro(ctx: TypeContext, class_type: ast.types.Class | None) -> List[ast.types.Type]:
    """
    Get the list that describes the inheritance hierarchy of a given type.
    The first type in the list is the most recently inherited type.
    """

    result: List[ast.types.Type] = []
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
