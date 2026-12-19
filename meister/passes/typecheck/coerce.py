# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>



from ... import ast
from ...ast.types import Stdlib
from ...error import TypecheckError
from . import infer, narrowing, utils
from . import overload as tc_overload
from .ctx import TypeContext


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
        if orig := narrowing.peel_narrowing_read(expr):
            # Already narrowed?
            if expr.type.unify(expected_type, None) < 0 and orig.type.unify(expected_type, None) >= 0:
                # basically avoid Optional[T]->T->Optional[T]
                return True, orig
    orig_type = expr.type

    # TODO: get rid of this line one day!
    if not expr.type.is_runtime and (not expected_type or expected_type.is_runtime):
        expr.type = utils.get_underlying_static_type(ctx, expr.type)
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
    if utils.can_unify(src, ut):
        return True
    ut_cls = ut.cls
    if not ut_cls:
        return False
    src_data = utils.get_class(ctx, src)
    if ut_cls == ast.types.Stdlib.Optional:
        if src == ast.types.Stdlib.NoneType:
            return True
        inner = ut_cls[0]
        if utils.can_unify(src, inner):
            return True
        if inner_cls := inner.cls:
            inner_data = utils.get_class(ctx, inner_cls)
            if (
                src_data
                and inner_data
                and src_data.has_rtti()
                and inner_data.has_rtti()
                and utils.is_subtype_mro(ctx, src, inner_cls)
            ):
                return True
    ut_data = utils.get_class(ctx, ut_cls)
    return bool(
        src_data
        and ut_data
        and src_data.has_rtti()
        and ut_data.has_rtti()
        and utils.is_subtype_mro(ctx, src, ut_cls)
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
        storage = utils.get_tuple_storage_type(ctx, expr_class)
        wrapped_type = storage
        if expr is not None:
            wrapped_expr = utils.cast_tuple_representation(ctx, expr, storage)
        return True, wrapped_type, wrapped_expr, True

    # Case: types are wrapped in TypeWrap when type is not expected
    if callee and expr_type == ast.types.Stdlib.Type:
        expr_cls = utils.extract_class_type(ctx, expr_type)
        if not expr_cls:
            return False, None, None, False
        # Any type with a zero-argument __iter__ can satisfy a Generator parameter through
        # normal method lookup.
        if expected_class is not None and expected_class == Stdlib.Generator and tc_overload.best_method(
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
            wrapped_type = utils.instantiate(ctx, ast.types.Stdlib.TypeWrap, [expr_cls])
            has_wrapper = True
            if expr is not None:
                wrapped_expr = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.TypeWrap), items=[expr])
        return True, wrapped_type, wrapped_expr, has_wrapper
    if (expected_type is None or expected_type.is_runtime) and not expr_type.is_runtime:
        expr_type = utils.get_underlying_static_type(ctx, expr_type)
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
        wrapped_type = utils.instantiate(ctx, ast.types.Stdlib.Capsule, [expr_class])
        has_wrapper = True
        if expr is not None:
            match expr:
                case ast.CallExpr(expr=c_expr, items=[item]) if (
                    utils.is_function_expr(c_expr, ast.types.mangle(cls=Stdlib.Capsule, func="_get"))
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
        method = tc_overload.best_method(ctx, expr_class, "__iter__", [expr_class])
        if not method:
            if expr_class.name in ctx.cache.incomplete_classes:
                return False, None, None, False
            return True, None, None, False
        # Note: do not do this in pipelines (TODO: why?)
        wrapped_type = utils.instantiate(ctx, method, expr_class).ret_type
        has_wrapper = True
        if expr is not None:
            wrapped_expr = ast.CallExpr(ast.DotExpr(expr, member="__iter__"), items=[])
    elif (
        expected_class
        and expected_class == Stdlib.Float
        and expr_class
        and expr_class == Stdlib.Int
    ):
        wrapped_type = utils.instantiate(ctx, expected_class)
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
        wrapped_type = utils.instantiate(ctx, expected_class)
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
                    ast.types.Stdlib.Optional, type=utils.instantiate_type_var(ctx, expected_class)
                )
                member = ast.IdExpr("T", type=utils.instantiate_type_var(ctx, expected_class[0]), done=True)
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
        wrapped_type = utils.instantiate(ctx, ast.types.Stdlib.Optional, [inner_t])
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
        wrapped_type = utils.instantiate(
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
        if not utils.find_method(ctx, expr_class, "__to_py__"):
            return False, None, None, False
        wrapped_type = utils.instantiate(ctx, expected_class)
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
        if not utils.find_method(ctx, expected_class, "__from_py__"):
            return False, None, None, False
        wrapped_type = utils.instantiate(ctx, expected_class)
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
        if tc_overload.match_callable(ctx, expr_class, call_args, expected_class[1]) < 0:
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
            if tc_overload.match_callable(ctx, value_class, call_args, expected_cls[1], changes) < 0:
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
            wrapped_type = utils.instantiate(ctx, expected_class)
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
        wrapped_type = utils.instantiate(ctx, expected_class)
        empty_fn_name = expr_class.partial_func.ast.name
        empty_fn_type = utils.instantiate(ctx, ctx[empty_fn_name].type)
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
        wrapped_type = utils.instantiate(ctx, ast.types.Stdlib.TypeWrap, [expr_class])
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
            source_data = utils.get_class(ctx, source)
            assert source_data
            # Cast derived classes to base classes
            for mro in source_data.mro[1:]:
                base = utils.instantiate(ctx, mro, source)
                if base.unify(destination) >= 0:
                    base |= destination
                    wrapped_type = expected_class
                    has_wrapper = True
                    if expr is not None:
                        base_class = base.require_cls
                        type_expr: ast.Expr = ast.IdExpr(
                            base_class.name, type=utils.instantiate_type_var(ctx, base_class)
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
    src_data = utils.get_class(ctx, src)
    dst_data = utils.get_class(ctx, dst)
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
    if utils.has_side_effect(expr):
        tmp = utils.get_temporary_var(ctx, "opt")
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
        ast.types.Stdlib.Optional, type=utils.instantiate_type_var(ctx, expected_class)
    )
    member = ast.IdExpr("T", type=utils.instantiate_type_var(ctx, dst_inner), done=True)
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
        if orig := narrowing.peel_narrowing_read(el):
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
        if fname.startswith(Stdlib.Tuple + ".") and utils.get_unmangled_name(ctx, fname) == "__new__":
            items: list[ast.Expr] = [wrap_elem(expr.items[i].value, i) for i in range(n)]
            return expected_class, ast.TupleExpr(items), True

    bind: ast.Stmt | None = None
    base: ast.Expr = expr
    if utils.has_side_effect(expr):
        tmp = utils.get_temporary_var(ctx, "tup")
        bind = ast.AssignStmt(ast.IdExpr(tmp), rhs=expr)
        base = ast.IdExpr(tmp)
    items = [wrap_elem(ast.IndexExpr(base.clone(), ast.IntExpr(i)), i) for i in range(n)]
    res: ast.Expr = ast.TupleExpr(items)
    if bind is not None:
        res = ast.StmtExpr([bind], expr=res)
    return expected_class, res, True


