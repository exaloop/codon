# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING

from ... import ast, cache
from ...ast.types import Stdlib
from ...error import TypecheckError
from . import infer, utils
from . import overload as tc_overload

if TYPE_CHECKING:
    from . import TypeVisitor


def transform_static_len(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """
    Transform staticlen method to a static integer expression. This method supports only
    static strings and tuple types.
    """

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Int

    expr.items[0].value = self.visit_expr(expr.items[0].value)
    typ = utils.extract_type(self.ctx, expr.items[0].value)
    if (static_s := typ.str) is not None:
        # Case: staticlen on static strings
        return self.visit_expr(ast.IntExpr(len(static_s)))
    if union := typ.union:
        if infer.realize(self.ctx, typ):
            return self.visit_expr(ast.IntExpr(len(union.get_realization_types())))
        return None
    typ_cls = typ.cls
    if not typ_cls:
        return None
    if not typ_cls.is_tuple:
        raise TypecheckError(expr, "expected tuple type")
    return self.visit_expr(ast.IntExpr(len(utils.get_class_fields(self.ctx, typ_cls))))


def transform_realized_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform static.realized function to a fully realized type identifier."""

    assert expr.items[0].value.type
    fn_type = utils.extract_type(self.ctx, expr.items[0].value.type)
    if (static_s := fn_type.str) is not None:
        # First arg can just be a literal string of function canonical name
        value = self.ctx.find_at(static_s)
        if value and value.func:
            fn_type = utils.instantiate(self.ctx, value.type)
    else:
        if (
            fn_type.func is None
            and expr.items[0].value.type
            and (partial := expr.items[0].value.type.partial)
            and partial.is_partial_empty
        ):
            generalized = partial.partial_func.generalize(0)
            fn_type = utils.instantiate(self.ctx, generalized)

    fn = fn_type.func
    if not fn:
        raise TypecheckError(expr, "static.realized() only takes functions as a first arg")

    assert expr.items[1].value.type
    args_type = expr.items[1].value.type.cls
    if not args_type:
        return None
    assert args_type.name == ast.types.Stdlib.Tuple
    call_args = [
        ast.CallExpr.Arg(
            ast.NoneExpr(type=(arg.require_cls[0] if arg == ast.types.Stdlib.TypeWrap else arg))
        )
        for arg in args_type
    ]
    changes = ast.types.Type.UnifyContext()
    if tc_overload.can_call(self.ctx, fn, call_args, undo=changes) < 0:
        raise TypecheckError(
            expr.items[0].value, "static.realized() only takes functions as a first arg"
        )
    if realized := infer.realize(self.ctx, fn):
        return ast.IdExpr(realized.realized_name(), type=realized, done=True)
    return None


def transform_static_print_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform __static_print__ function to a fully realized type identifier."""

    import sys

    call = expr.items[0].value
    assert isinstance(call, ast.CallExpr)
    for arg in call:
        arg_type: ast.types.Type | None = None if arg.value is None else arg.value.type
        debug_value = "-" if arg_type is None else repr(arg_type)
        realized_name = "-" if arg_type is None else arg_type.realized_name()
        static_suffix = " [static]" if arg_type and arg_type.literal else ""
        print(
            f"[print] {self.ctx.info}: {debug_value} ({realized_name}){static_suffix}",
            file=sys.stderr,
        )
    return None


def transform_has_rtti_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform static.has_rtti to a static boolean that indicates RTTI status of a type."""

    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool
    arg_type = utils.extract_func_generic(expr.expr.type).cls
    if not arg_type:
        return None

    cls_data = utils.get_class(self.ctx, arg_type)
    assert cls_data
    return self.visit_expr(ast.BoolExpr(cls_data.has_rtti()))


def transform_static_fn_can_call(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """Transform internal.static calls"""

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    typ = utils.extract_class_type(self.ctx, expr.items[0].value)
    input_args = utils.unpack_tuple_types(self, expr.items[1].value)
    keyword_args = utils.unpack_tuple_types(self, expr.items[2].value)
    assert input_args is not None and keyword_args is not None, "bad call to fn_can_call"

    call_args: list[ast.CallExpr.Arg] = []
    for name, arg_type in input_args + keyword_args:
        # dummy expression
        call_args.append(ast.CallExpr.Arg(ast.NoneExpr(type=arg_type), name=name))
    if typ == ast.types.Stdlib.Function or typ.partial or typ == ast.types.Stdlib.TypeWrap:
        return self.visit_expr(ast.BoolExpr(tc_overload.match_callable(self.ctx, typ, call_args) >= 0))

    print("cannot use fn_can_call on non-functions")
    return self.visit_expr(ast.BoolExpr(False))


def transform_static_fn_arg_has_type(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    fn_type = utils.extract_function(expr.items[0].value.type)
    if not fn_type:
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    idx = utils.extract_func_generic(expr.expr.type).require_int
    can_realize = bool(0 <= idx < len(fn_type) and fn_type[idx] and fn_type[idx].can_realize())
    return self.visit_expr(ast.BoolExpr(can_realize))


def transform_static_fn_arg_get_type(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    fn_type = utils.extract_function(expr.items[0].value.type)
    if not fn_type:
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    idx = utils.extract_func_generic(expr.expr.type).require_int
    arg_type: ast.types.Type | None = None if idx < 0 or idx >= len(fn_type) else fn_type[idx]
    if arg_type is None or not arg_type.can_realize():
        raise TypecheckError(expr, "arg does not have type")
    return self.visit_expr(ast.IdExpr(arg_type.realized_name()))


def transform_static_fn_args(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    fn_type = utils.extract_function(expr.items[0].value.type)
    if not fn_type or not isinstance(fn_type.ast, ast.FunctionStmt):
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    values: list[ast.Expr] = []
    for arg in fn_type.ast.items:
        if arg.is_generic():
            continue
        _, name = arg.get_name_with_stars()
        values.append(ast.StringExpr(utils.get_unmangled_name(self.ctx, name)))
    return self.visit_expr(ast.TupleExpr(values))


def transform_static_fn_arg_kind(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String

    fn_type = utils.extract_function(expr.items[0].value.type)
    if not fn_type or not isinstance(fn_type.ast, ast.FunctionStmt):
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    index = utils.extract_func_generic(expr.expr.type).require_int
    params = [arg for arg in fn_type.ast.items if not arg.is_generic()]
    if not 0 <= index < len(params):
        raise TypecheckError(expr, "argument out of bounds")
    argument = params[index]
    stars, _ = argument.get_name_with_stars()
    if stars == 2:
        kind = "var_keyword"
    elif stars == 1:
        kind = "var_positional"
    elif argument.kind is ast.Param.Kind.PositionalOnly:
        kind = "positional_only"
    elif argument.kind is ast.Param.Kind.KeywordOnly:
        kind = "keyword_only"
    else:
        kind = "positional_or_keyword"
    return self.visit_expr(ast.StringExpr(kind))


def transform_static_fn_has_default(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    fn_type = utils.extract_function(expr.items[0].value.type)
    if not fn_type or not isinstance(fn_type.ast, ast.FunctionStmt):
        raise TypecheckError(
            expr,
            f"expected a function, got '{expr.items[0].value.type}'",
        )
    idx = utils.extract_func_generic(expr.expr.type).require_int
    params = [p for p in fn_type.ast.items if not p.is_generic()]
    if idx < 0 or idx >= len(params):
        raise TypecheckError(expr, "arg out of bounds")

    return self.visit_expr(ast.BoolExpr(bool(params[idx].default)))


def transform_static_fn_get_default(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    fn_type = utils.extract_function(expr.items[0].value.type)
    if not fn_type or not isinstance(fn_type.ast, ast.FunctionStmt):
        raise TypecheckError(
            expr,
            f"expected a function, got '{expr.items[0].value.type}'",
        )
    idx = utils.extract_func_generic(expr.expr.type).require_int
    params = [p for p in fn_type.ast.items if not p.is_generic()]
    if idx < 0 or idx >= len(params):
        raise TypecheckError(expr, "arg out of bounds")

    if default := params[idx].default:
        return self.visit_expr(default)
    return None


def transform_static_fn_wrap_call_args(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    if not expr.items[0].value.cls:
        return None
    assert expr.items[0].value.type
    fn = utils.extract_function(utils.extract_type(self.ctx, expr.items[0].value.type))
    if not fn:
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    call = self.visit_expr(
        ast.CallExpr(
            expr.items[0].value,
            [ast.StarExpr(expr.items[1].value), ast.KeywordStarExpr(expr.items[2].value)],
        )
    )
    if not call.done:
        return None
    stmts: list[ast.Stmt] = []
    while isinstance(call, ast.StmtExpr):
        stmts.extend(call.items)
        call = call.expr
    assert isinstance(call, ast.CallExpr), f"expected wrapped function call: {call}"
    stmts.append(ast.ExprStmt(call.expr))
    return self.visit_expr(ast.StmtExpr(stmts, ast.TupleExpr([arg.value for arg in call.items])))


def transform_static_vars(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    idx_arg_type = utils.extract_func_generic(expr.expr.type)
    if idx_arg_type.cls is None:
        return None

    with_idx = idx_arg_type.require_bool
    arg = self.visit_expr(expr.items[0].value)
    arg_type = arg.cls
    if not arg_type:
        return None

    tuple_items: list[ast.Expr] = []
    for idx, field in enumerate(utils.get_class_fields(self.ctx, arg_type)):
        key = ast.StringExpr(field.name)
        value = ast.DotExpr(expr.items[0].value, member=field.name)
        if with_idx:
            tuple_items.append(ast.TupleExpr([ast.IntExpr(idx), key, value]))
        else:
            tuple_items.append(ast.TupleExpr([key, value]))
    return self.visit_expr(ast.TupleExpr(tuple_items))


def transform_static_children(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type
    obj_type = utils.extract_func_generic(expr.expr.type).cls
    if not obj_type:
        return None

    tuple_items: list[ast.Expr] = []
    cls_data = utils.get_class(self.ctx, obj_type)
    assert cls_data
    for descendant_name in sorted(cls_data.descendants):
        if descendant_name == obj_type.name:
            continue
        child_data = utils.get_class(self.ctx, descendant_name)
        assert child_data
        for _, realization in sorted(child_data.realizations.items(), key=lambda x: x[0]):
            for base in realization.bases:
                if base.realized_name() == obj_type.realized_name():
                    tuple_items.append(ast.IdExpr(realization.type.realized_name()))
                    break
    return self.visit_expr(ast.TupleExpr(tuple_items))


def transform_static_tuple_type(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type
    fn_type = expr.expr.type.require_func
    tuple_type = utils.extract_func_generic(fn_type).cls
    if tuple_type is None or infer.realize(self.ctx, tuple_type) is None:
        return None

    idx = utils.extract_func_generic(fn_type, 1).require_int
    fields = utils.get_class_fields(self.ctx, tuple_type)
    if idx < 0 or idx >= len(fields):
        raise TypecheckError(expr, "invalid index")
    realized = infer.realize(self.ctx, utils.instantiate(self.ctx, fields[idx].type, tuple_type))
    assert realized
    return self.visit_expr(ast.IdExpr(realized.realized_name()))


def transform_static_format(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform staticlen method to a static integer expression. This method supports only
    static strings and tuple types.
    """

    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String

    fn_type = expr.expr.type.require_func
    format = utils.extract_func_generic(fn_type, 0).require_str
    arg = utils.extract_func_generic(fn_type, 1).require_str
    start = 0
    while True:
        start = format.find("%%", start)
        if start == -1:
            break
        format = format[:start] + "{}" + format[start + 2 :]
        start += 2
    format = format.replace("{}", arg)
    return self.visit_expr(ast.StringExpr(format))


def transform_static_int_to_str(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """Transform int() method to a static string expression."""

    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String
    fn_type = expr.expr.type.require_func
    value = utils.extract_func_generic(fn_type).require_int
    return self.visit_expr(ast.StringExpr(f"{value}"))


def transform_static_platform(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform staticlen method to a static integer expression. This method supports
    only static strings and tuple types.
    """
    import sys

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String
    platform = sys.platform
    if platform not in {"win32", "linux", "darwin"}:
        platform = (
            "unix"
            if any(platform.startswith(p) for p in ("freebsd", "openbsd", "netbsd", "aix"))
            else ""
        )
    if not platform:
        raise TypecheckError(expr, "unsupported platform")
    return self.visit_expr(ast.StringExpr(platform))


def transform_static_contains(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform static.contains method for literal strings.
    """
    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool
    fn = expr.expr.type.require_func
    text = utils.extract_func_generic(fn, 0).require_str
    pattern = utils.extract_func_generic(fn, 1).require_str
    return self.visit_expr(ast.BoolExpr(pattern in text))


def populate_static_tuple_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: list[str]
) -> list[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")

    call = iterator.items[0].value
    assert isinstance(call, ast.CallExpr)
    block: list[ast.Stmt] = []
    for arg in call:
        arg_expr = self.visit_expr(arg.value.clone(clean=True))
        assert arg_expr.type
        static = arg_expr.type.literal
        type_expr: ast.Expr | None = None
        if static:
            type_expr = ast.IdExpr(static.static_kind.literal_name())
        block.append(ast.AssignStmt(ast.IdExpr(vars[0]), rhs=arg_expr, type_expr=type_expr))
    return block


def populate_static_range_loop(iterator: ast.CallExpr, vars: list[str]) -> list[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")
    fn_expr = iterator.expr
    assert fn_expr.type

    start = utils.extract_func_generic(fn_expr.type, 0).require_int
    end = utils.extract_func_generic(fn_expr.type, 1).require_int
    step = utils.extract_func_generic(fn_expr.type, 2).require_int
    iter_count = abs(start - end) // abs(step)
    if iter_count > cache.MAX_STATIC_ITER:
        raise TypecheckError(
            iterator,
            f"static.range too large (expected 0..{cache.MAX_STATIC_ITER}, "
            f"got instead {iter_count})",
        )

    value = start
    block: list[ast.Stmt] = []
    while value < end if step > 0 else value > end:
        block.append(
            ast.AssignStmt(
                ast.IdExpr(vars[0]),
                ast.IntExpr(value),
                type_expr=ast.IdExpr(Stdlib.LiteralInt),
            )
        )
        value += step
    return block


def populate_static_fn_overloads_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: list[str]
) -> list[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")
    fn_expr = iterator.expr
    assert fn_expr.type

    obj_type = utils.extract_func_generic(fn_expr.type, 0).require_cls
    name = utils.extract_func_generic(fn_expr.type, 1).require_str

    overloads: list[str] = []
    if obj_type == ast.types.Stdlib.NoneType:
        assert self.ctx.cache.type_ctx
        if value := self.ctx.cache.type_ctx.get(name):
            assert value.func
            overloads = utils.get_overloads(self.ctx, utils.get_root_name(self.ctx, value.func))
    elif (
        len(fn_expr.type.require_func.func_generics) > 2
        and utils.extract_func_generic(fn_expr.type, 2).require_bool
    ):
        # Look up the most-derived declaration, including inherited methods.
        methods = utils.find_method(self.ctx, obj_type, name)
        chosen: ast.types.Function | None = None
        for candidate in methods:
            if name == "__init__" and (
                candidate.ast.has(ast.Attr.AutoGenerated)
                and len(candidate.ast.items) == 3
                and candidate.ast.items[1].name.startswith("*")
                and candidate.ast.items[2].name.startswith("**")
            ):
                continue
            chosen = candidate
            break
        if chosen is not None:
            overloads = utils.get_overloads(self.ctx, utils.get_root_name(self.ctx, chosen))
    else:
        cls_data = utils.get_class(self.ctx, obj_type)
        assert cls_data
        if method_root := cls_data.methods.get(name):
            overloads = utils.get_overloads(self.ctx, method_root)

    block: list[ast.Stmt] = []
    for method in reversed(overloads):
        fn_data = utils.get_function(self.ctx, method)
        assert fn_data and fn_data.ast
        if utils.is_dispatch(method) or fn_data is None or fn_data.type is None:
            continue
        if utils.is_heterogenous(self.ctx, obj_type):
            if fn_data.ast.has(ast.Attr.AutoGenerated) and (
                fn_data.ast.name.endswith(".__iter__:0")
                or fn_data.ast.name.endswith(".__getitem__:0")
            ):
                # ignore __getitem__ and other heterogenuous methods
                continue
        val_expr: ast.Expr = ast.IdExpr(method)
        if obj_type != ast.types.Stdlib.NoneType and any(
            utils.get_unmangled_name(self.ctx, g.name) == "Self"
            for g in fn_data.type.func_generics
        ):
            self_t = utils.get_self_type(self.ctx, obj_type)
            assert self_t
            val_expr = ast.CallExpr(
                val_expr,
                [
                    ast.CallExpr.Arg(ast.IdExpr(self_t.realized_name()), name="Self"),
                    ast.CallExpr.Arg(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)),
                ],
            )
        block.append(ast.AssignStmt(ast.IdExpr(vars[0]), rhs=val_expr))
    return block


def populate_static_enumerate_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: list[str]
) -> list[ast.Stmt]:
    if len(vars) != 2:
        raise TypecheckError(iterator, "expected two items")
    fn_expr = iterator.expr
    assert fn_expr.type
    tuple_type = fn_expr.type.require_cls[0].cls

    block: list[ast.Stmt] = []
    if tuple_type and tuple_type.is_tuple:
        fields = utils.get_class_fields(self.ctx, tuple_type)
        for idx in range(len(fields)):
            block.append(
                ast.SuiteStmt(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    ),
                    ast.AssignStmt(
                        ast.IdExpr(vars[1]),
                        rhs=ast.IndexExpr(iterator.items[0].value.clone(), ast.IntExpr(idx)),
                    ),
                )
            )
    else:
        raise TypecheckError(iterator, "static.enumerate needs a tuple")
    return block


def populate_static_vars_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: list[str]
) -> list[ast.Stmt]:
    fn_expr = iterator.expr
    assert fn_expr.type

    with_idx = utils.extract_func_generic(fn_expr.type).require_bool
    if not with_idx and len(vars) != 2:
        raise TypecheckError(iterator, "expected two items")
    if with_idx and len(vars) != 3:
        raise TypecheckError(iterator, "expected three items")

    obj_type = fn_expr.type.require_cls[0].require_cls
    idx = 0
    block: list[ast.Stmt] = []
    if obj_type == ast.types.Stdlib.TypeWrap:
        cls_data = utils.get_class(self.ctx, utils.extract_class_type(self.ctx, obj_type[0]))
        assert cls_data
        for field_name, field_var in sorted(cls_data.class_vars.items(), key=lambda x: x[0]):
            stmts: list[ast.Stmt] = []
            if with_idx:
                stmts.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]),
                    rhs=ast.StringExpr(field_name),
                    type_expr=ast.IdExpr(Stdlib.LiteralStr),
                )
            )
            stmts.append(
                ast.AssignStmt(ast.IdExpr(vars[int(with_idx) + 1]), rhs=ast.IdExpr(field_var))
            )
            block.append(ast.SuiteStmt(stmts))
            idx += 1
    else:
        for field in utils.get_class_fields(self.ctx, obj_type):
            stmts2: list[ast.Stmt] = []
            if with_idx:
                stmts2.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts2.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]),
                    rhs=ast.StringExpr(field.name),
                    type_expr=ast.IdExpr(Stdlib.LiteralStr),
                )
            )
            stmts2.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx) + 1]),
                    rhs=ast.DotExpr(iterator.items[0].value.clone(), member=field.name),
                )
            )
            block.append(ast.SuiteStmt(stmts2))
            idx += 1
    return block


def populate_static_var_types_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: list[str]
) -> list[ast.Stmt]:
    fn_expr = iterator.expr
    assert fn_expr.type

    realized = infer.realize(self.ctx, utils.extract_func_generic(fn_expr.type, 0))
    with_idx = utils.extract_func_generic(fn_expr.type, 1).require_bool
    if not with_idx and len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")
    if with_idx and len(vars) != 2:
        raise TypecheckError(iterator, "expected two items")
    assert realized, (
        "vars_types expects a realizable type, got "
        f"'{utils.extract_func_generic(fn_expr.type, 0)}' instead"
    )

    block: list[ast.Stmt] = []
    if union := realized.union:
        for idx, union_type in enumerate(union.get_realization_types()):
            stmts: list[ast.Stmt] = []
            if with_idx:
                stmts.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]), rhs=ast.IdExpr(union_type.realized_name())
                )
            )
            block.append(ast.SuiteStmt(stmts))
    else:
        realized_cls = realized.require_cls
        for field_idx, field in enumerate(utils.get_class_fields(self.ctx, realized_cls)):
            field_type = infer.realize(
                self.ctx, utils.instantiate(self.ctx, field.type, realized_cls)
            )
            assert field_type is not None, f"cannot realize '{field.type!r}'"
            stmts2: list[ast.Stmt] = []
            if with_idx:
                stmts2.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(field_idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts2.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]), rhs=ast.IdExpr(field_type.realized_name())
                )
            )
            block.append(ast.SuiteStmt(stmts2))
    return block


def populate_static_methods_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: list[str]
) -> list[ast.Stmt]:
    fn_expr = iterator.expr
    assert fn_expr.type

    realized = infer.realize(self.ctx, utils.extract_func_generic(fn_expr.type, 0))
    assert realized, (
        "methods expects a realizable type, got "
        f"'{utils.extract_func_generic(fn_expr.type, 0)}' instead"
    )
    if realized == ast.types.Stdlib.TypeWrap:
        realized = realized.require_cls[0]
    realized_cls = realized.require_cls
    cls_data = utils.get_class(self.ctx, realized_cls)
    assert cls_data
    block: list[ast.Stmt] = []
    for method_name in sorted(cls_data.methods):
        block.append(
            ast.SuiteStmt(
                ast.AssignStmt(
                    ast.IdExpr(vars[0]),
                    rhs=ast.StringExpr(method_name),
                    type_expr=ast.IdExpr(Stdlib.LiteralStr),
                )
            )
        )
    return block


def populate_static_heterogenous_tuple_loop(
    self: TypeVisitor, iterator: ast.Expr, vars: list[str]
) -> tuple[ast.Stmt | None, list[ast.Stmt]]:
    tuple_var = ""
    preamble: ast.Stmt | None = None
    if not isinstance(iterator, ast.IdExpr):
        tuple_var = utils.get_temporary_var(self.ctx, "tuple")
        preamble = ast.AssignStmt(ast.IdExpr(tuple_var), rhs=iterator)
    else:
        tuple_var = iterator.value

    block: list[ast.Stmt] = []
    assert iterator.cls
    for idx in range(len(iterator.cls)):
        suite = ast.SuiteStmt()
        if len(vars) > 1:
            for var_idx, var in enumerate(vars):
                suite.add(
                    ast.AssignStmt(
                        ast.IdExpr(var),
                        rhs=ast.IndexExpr(
                            ast.IndexExpr(ast.IdExpr(tuple_var), index=ast.IntExpr(idx)),
                            index=ast.IntExpr(var_idx),
                        ),
                    )
                )
        else:
            suite.add(
                ast.AssignStmt(
                    ast.IdExpr(vars[0]),
                    rhs=ast.IndexExpr(ast.IdExpr(tuple_var), index=ast.IntExpr(idx)),
                )
            )
        block.append(suite)
    return preamble, block


def populate_simple_static_range_loop(iterator: ast.CallExpr, vars: list[str]) -> list[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")

    fn_expr = iterator.expr
    assert fn_expr.type
    end = utils.extract_func_generic(fn_expr.type).require_int
    if end > cache.MAX_STATIC_ITER:
        raise TypecheckError(
            iterator,
            f"static.range too large (expected 0..{cache.MAX_STATIC_ITER}, got instead {end})",
        )

    block: list[ast.Stmt] = []
    for value in range(end):
        block.append(
            ast.AssignStmt(
                ast.IdExpr(vars[0]),
                rhs=ast.IntExpr(value),
                type_expr=ast.IdExpr(Stdlib.LiteralInt),
            )
        )
    return block

