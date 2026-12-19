# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING, cast

from ... import ast, cache
from ...ast.types import Stdlib
from ...error import TypecheckError
from . import (
    classes,
    coerce,
    collections,
    infer,
    narrowing,
    ops,
    special,
    static,
    utils,
    vtable,
)
from . import overload as tc_overload

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_print(self: TypeVisitor, node: ast.PrintStmt) -> ast.Stmt:
    """
    Transform print statement.
        @example
        `print a, b` -> `print(a, b)`
        `print a, b,` -> `print(a, b, end=' ')`
    """

    args = [ast.CallExpr.Arg(e) for e in node.items]
    if not node.has_newline():
        args.append(ast.CallExpr.Arg(name="end", value=ast.StringExpr(" ")))
    result = ast.ExprStmt(ast.CallExpr(ast.IdExpr("print"), items=args))
    return self.visit_stmt(result)


def typecheck_star(_: TypeVisitor, node: ast.StarExpr) -> ast.Node:
    """Just ensure that this expression is not independent of CallExpr where it is handled."""
    raise TypecheckError(node, "unexpected star expression")


def typecheck_keywordstar(_: TypeVisitor, node: ast.KeywordStarExpr) -> ast.Node:
    """Just ensure that this expression is not independent of CallExpr where it is handled."""
    raise TypecheckError(node, "unexpected keyword-star expression")


def typecheck_ellipsis(self: TypeVisitor, node: ast.EllipsisExpr) -> ast.Expr:
    """
    Typechecks an ellipsis. Ellipses are typically replaced during the typechecking; the
    only remaining ellipses are those that belong to PipeExprs.
    """

    if node.is_pipe() and infer.realize(self.ctx, node.type):
        node.done = True
    elif node.is_standalone():
        result = self.visit_expr(ast.CallExpr(ast.IdExpr(Stdlib.Ellipsis)))
        assert node.type and result.type
        node.type |= result.type
        return result
    return node


def typecheck_call(self: TypeVisitor, node: ast.CallExpr) -> ast.Expr:
    """
    Typecheck a call expression. This is the most complex expression to typecheck.
    @example
    `fn(1, 2, x=3, y=4)` -> `func(a=1, x=3, args=(2,), kwargs={'y': 4}, T=int)`
    `fn(arg1, ...)`      -> `(_v = Partial.N10(arg1); _v)`
    See @c transformCallArgs , @c getCalleeFn , @c callReorderArguments ,
    @c typecheckCallArgs , @c transformSpecialCall and @c wrapExpr for more details.
    """

    if self.ctx.simple_types:
        raise TypecheckError(node, "cannot use calls in type signatures")
    if (
        isinstance(node.expr, ast.IdExpr)
        and node.expr.value == "tuple"
        and len(node.items) == 1
    ):
        node.set(ast.Attr.TupleCall)

    validate_call(node)

    # Check if this call is partial call
    partial = tc_overload.PartialCallData()
    if node.items:
        last = node.items[-1].value
        partial.is_partial = isinstance(last, ast.EllipsisExpr) and last.is_partial()

    # Do not allow realization here (function will be realized later);
    # used to prevent early realization of compile_error
    node.set(ast.Attr.ParentCallExpr)
    node.expr.set(ast.Attr.ExprDoNotRealize)
    utils.get_head_expr(node.expr).set(ast.Attr.ExprDoNotRealize)
    node.expr = self.visit_expr(node.expr)
    node.erase(ast.Attr.ParentCallExpr)
    if utils.is_unbound(node.expr):
        return node  # delay

    callee_fn, new_expr = get_callee_fn(self, node, partial)

    # Transform `tuple(i for i in tup)` into a GeneratorExpr
    # that will be handled during the type checking.
    if callee_fn is None and node.has(ast.Attr.TupleCall):
        first = node.items[0].value
        if isinstance(first, ast.GeneratorExpr):
            if (
                first.kind is not ast.GeneratorExpr.Kind.Generator
                or first.loop_count() != 1
            ):
                raise TypecheckError(
                    node,
                    "tuple constructor does not accept nested or conditioned comprehensions",
                )
            first.kind = ast.GeneratorExpr.Kind.TupleGenerator
            return self.visit_expr(first)
        return special.transform_tuple_fn(self, node)
    elif new_expr is not None:
        return new_expr
    elif callee_fn is None:
        return node

    # Handle before going through the arguments to handle literals/fixed dicts.
    if (
        not partial.is_partial
        and not node.has(ast.Attr.ExprNoSpecial)
        and isinstance(node.expr, ast.IdExpr)
        and node.expr.value == ast.types.mangle("std.functools", func="partial")
    ):
        partial_res = special.transform_functools_partial(self, node)
        return partial_res if partial_res is not None else node

    if not partial.is_partial and node.items and node.items[0].value:
        # Don't narrow stuff for fns that do narrowing
        fn_name = callee_fn.func_name
        head_id = utils.get_head_expr(node.expr)
        is_no_narrow_target = (
            (
                isinstance(head_id, ast.IdExpr)
                and head_id.value
                in (
                    ast.types.mangle(func=Stdlib.IsInstance),
                    ast.types.mangle(func=Stdlib.PtrOf),
                )
            )
            or narrowing.is_narrowing_extractor(fn_name, include_rtti=False)
            or narrowing.is_narrowing_check(fn_name, include_rtti=False)
        )
        if is_no_narrow_target:
            node.items[0].value.set(ast.Attr.ExprNoNarrow)

    with utils.with_class_generics(self.ctx, callee_fn, func=True, only_mangled=True):
        if not transform_call_args(self, node, partial):
            return node

    # Operator lowering calls builtin tuple methods directly before binding Self.
    if (
        node.items
        and callee_fn.func_name.startswith(ast.types.Stdlib.Tuple + ".")
        and callee_fn.ast.items
        and utils.get_unmangled_name(self.ctx, callee_fn.ast.items[0].name) == "self"
    ):
        receiver_expr = node.items[0].value
        receiver_expr_cls = receiver_expr.cls
        if receiver_expr_cls and receiver_expr_cls.literal_tuple:
            storage = utils.get_tuple_storage_type(self.ctx, receiver_expr_cls)
            node.items[0].value = self.visit_expr(
                utils.cast_tuple_representation(self.ctx, receiver_expr, storage)
            )

    # Early dispatch modifier
    if utils.is_dispatch(callee_fn):
        if callee_fn.func_name.startswith(Stdlib.Tuple + ".__new__"):
            classes.generate_tuple(self.ctx, len(node.items))
        matching: list[ast.types.Function] | None = None
        head_expr = utils.get_head_expr(node.expr)
        if isinstance(head_expr, ast.IdExpr) and not partial.var:
            # Case: function overloads (IdExpr)
            # Make sure to ignore partial constructs (they are also StmtExpr(IdExpr, ...))
            methods: list[ast.types.Function] = []
            key = head_expr.value
            if utils.is_dispatch(key):
                key = key.removesuffix(cache.FN_DISPATCH_SUFFIX)
            for overload in utils.get_overloads(self.ctx, key):
                if not utils.is_dispatch(overload):
                    function = utils.get_function(self.ctx, overload)
                    assert function and function.type
                    methods.append(function.type)
            methods.reverse()
            matching = tc_overload.matching_methods(
                self.ctx,
                callee_fn.func_parent.cls if callee_fn.func_parent else None,
                methods,
                node.items,
                node.expr.type.partial if node.expr.type else None,
            )
        # partials have dangling ellipsis that messes up with the unbound check below
        pending_dicts = any(isinstance(arg.value, ast.DictExpr) for arg in node.items)
        do_dispatch = (matching is None or not matching) or (
            partial.is_partial and (len(matching) != 1 or not pending_dicts)
        )
        if not do_dispatch and matching is not None and len(matching) > 1:
            for arg in node.items:
                if not isinstance(arg.value, ast.DictExpr) and utils.is_unbound(arg.value):
                    return node  # typecheck this later once we know the argument
        if not do_dispatch:
            parent_class = callee_fn.func_parent.cls if callee_fn.func_parent else None
            assert matching
            instantiated = utils.instantiate(self.ctx, matching[0], parent_class)
            callee_fn = instantiated.require_func
            if not pending_dicts:
                identifier = ast.IdExpr(callee_fn.func_name, type=callee_fn)
                if isinstance(node.expr, ast.IdExpr):
                    node.expr = identifier
                elif isinstance(node.expr, ast.StmtExpr):
                    stmt_expr = node.expr
                    while isinstance(stmt_expr.expr, ast.StmtExpr):
                        stmt_expr = stmt_expr.expr
                    stmt_expr.expr = identifier
                else:
                    node.expr = ast.StmtExpr(ast.ExprStmt(node.expr), expr=identifier)
                node.expr.type = callee_fn
        elif matching is not None and not matching:
            arg_names = [
                str(arg.value.type.literal.runtime_type)
                if arg.value.type and arg.value.type.literal
                else str(arg.value.type)
                for arg in node.items
            ]
            name = utils.get_unmangled_name(self.ctx, callee_fn.func_name)
            parent_name = callee_fn.ast.get(ast.Attr.ParentClass, str)
            if parent_name:
                name = f"{utils.get_user_facing_name(self.ctx, parent_name)}.{name}"
            raise TypecheckError(
                node,
                f"no function '{name}' with arguments ({', '.join(arg_names)})",
            )

    # Handle named and default arguments
    reordered = call_reorder_arguments(self, callee_fn, node, partial)
    if reordered is not None:
        return reordered

    # Handle special calls
    if not partial.is_partial:
        is_special, special_expr = transform_special_call(self, node)
        if is_special:
            return special_expr if special_expr is not None else node

    # Keep the call-site receiver before coercion to an explicit self type.
    dispatch = node.get(ast.Attr.ExprVirtual, int)
    receiver: ast.types.Class | None = None
    if dispatch == -1 and node.items and node.items[0].value.type:
        receiver = utils.get_underlying_static_type(self.ctx, node.items[0].value.type).cls
    # Typecheck arguments with the function signature
    done = typecheck_call_args(self, callee_fn, node.items, partial)
    if not partial.is_partial and callee_fn.can_realize():
        # Clean up DoNotRealize
        head = node.expr
        while True:
            head.erase(ast.Attr.ExprDoNotRealize)
            head.type = callee_fn
            if not isinstance(head, ast.StmtExpr):
                break
            head = head.expr
        # Fix original fn (without replacements) with the updated one!
        if isinstance(head, ast.IdExpr) and (realized := infer.realize(self.ctx, callee_fn)):
            head.value = realized.realized_name()
            head.done = True
        node.expr = self.visit_expr(node.expr)
    done = done and node.expr.done

    # Final call
    if partial.is_partial:
        # Case: partial call. `calleeFn(args...)` -> `Partial(args..., fn, mask)`
        new_args: list[ast.Expr] = []
        for arg in node.items:
            if not isinstance(arg.value, ast.EllipsisExpr):
                new_args.append(arg.value)
                new_args[-1].set(ast.Attr.ExprSequenceItem)
        assert partial.args
        new_args.append(partial.args)
        mask_str = "".join(str(flag.value) for flag in partial.known)
        if node.has(ast.Attr.ExprVirtual):
            mask_str = "v" + mask_str
        partial_call = generate_partial_call(
            self,
            mask_str,
            callee_fn.require_func,
            ast.TupleExpr(new_args),
            partial.kw_args,
        )
        # Emit the final call
        var_name = utils.get_temporary_var(self.ctx, "part")
        if partial.var:
            # Callee is already a partial call
            assert isinstance(node.expr, ast.StmtExpr)
            stmts: list[ast.Stmt] = [s.clone() for s in node.expr]
            stmts.append(ast.AssignStmt(ast.IdExpr(var_name), rhs=partial_call))
            call = ast.StmtExpr(stmts, expr=ast.IdExpr(var_name))
        else:
            # New partial call: `(part = Partial(stored_args...); part)`
            call = ast.StmtExpr(
                ast.AssignStmt(ast.IdExpr(var_name), rhs=partial_call),
                expr=ast.IdExpr(var_name),
            )
        call.set(ast.Attr.ExprPartial)
        return self.visit_expr(call)
    else:
        assert node.type
        # Case: normal function call
        node.type |= callee_fn.ret_type
        if self.ctx.narrowings and not narrowing.is_pure_narrowing_call(callee_fn):
            narrowing.downgrade_narrowings_on_call(self.ctx)
        if done:
            if dispatch is not None and dispatch != -1:
                self.ctx.cache.super_call_signatures[dispatch] = callee_fn
            elif (
                not node.has(ast.Attr.Internal)
                and utils.get_unmangled_name(self.ctx, callee_fn.func_name) == "__init__"
            ):
                fn_data = utils.get_function(self.ctx, callee_fn)
                assert fn_data
                realization = fn_data.realizations.get(callee_fn.realized_name())
                if realization:
                    realization.check_initialization = True
            if receiver and callee_fn.can_realize():
                if identifier := vtable.register_virtual_call(self.ctx, callee_fn, receiver):
                    node.set(ast.Attr.ExprVirtual, identifier)
            node.done = True
        return node


def validate_call(expr: ast.CallExpr):
    if expr.has(ast.Attr.Validated):
        return
    names_started = False
    found_ellipsis = False
    for arg in expr.items:
        if (
            not arg.name
            and names_started
            and not isinstance(arg.value, (ast.KeywordStarExpr, ast.EllipsisExpr))
        ):
            raise TypecheckError(expr, "positional argument follows keyword argument")
        if arg.name and isinstance(arg.value, (ast.StarExpr, ast.KeywordStarExpr)):
            raise TypecheckError(expr, "cannot use starred expression here")
        if isinstance(arg.value, ast.EllipsisExpr) and found_ellipsis:
            raise TypecheckError(expr, "multiple ellipsis expressions")
        found_ellipsis = found_ellipsis or isinstance(arg.value, ast.EllipsisExpr)
        names_started = names_started or bool(arg.name)
    expr.set(ast.Attr.Validated)


def transform_call_args(self: TypeVisitor, expr: ast.CallExpr, part: tc_overload.PartialCallData):
    """
    Transform call arguments. Expand *args and **kwargs to the list of @c CallArg
    objects.
    @return false if expansion could not be completed; true otherwise
    """

    arg_idx = 0
    while arg_idx < len(expr.items):
        arg = expr.items[arg_idx]
        if isinstance(arg.value, ast.StarExpr):
            # Case: *args expansion
            star = arg.value
            star.expr = extract_call_arg(self, star.expr)

            tuple_type = star.expr.cls
            while tuple_type and tuple_type == ast.types.Stdlib.Optional:
                star.expr = self.visit_expr(
                    ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), items=[star.expr])
                )
                tuple_type = star.expr.cls

            # Process later
            if not tuple_type:
                return False
            if tuple_type == ast.types.Stdlib.FixedDict:
                star.expr = self.visit_expr(ast.CallExpr(ast.DotExpr(star.expr, "keys")))
                tuple_type = star.expr.cls
                if not tuple_type:
                    return False
            if not tuple_type.is_tuple:
                raise TypecheckError(star, f"argument after * must be a tuple, not '{tuple_type}'")
            fields = utils.get_class_fields(self.ctx, tuple_type)
            head: ast.Expr = star.expr
            lead: ast.Expr | None = None
            if utils.has_side_effect(head):
                # Preserve evaluation even when there are no runtime fields to read.
                if not fields or (tuple_type.literal_tuple and all(t.literal for t in tuple_type)):
                    part.empty_expansions.append((arg_idx, head))
                else:
                    var = utils.get_temporary_var(self.ctx, "star")
                    lead = ast.AssignExpr(ast.IdExpr(var), expr=head)
                    head = ast.IdExpr(var)
            inserted: list[ast.CallExpr.Arg] = []
            for field_idx, field in enumerate(fields):
                literal = tuple_type[field_idx].literal if tuple_type.literal_tuple else None
                value: ast.Expr
                if literal:
                    value = literal.get_static_expr()
                else:
                    src = lead if lead is not None else head
                    value = ast.DotExpr(src.clone(), member=field.name)
                    lead = None
                inserted.append(ast.CallExpr.Arg(self.visit_expr(value)))
            expr.items = expr.items[:arg_idx] + inserted + expr.items[arg_idx + 1 :]
            arg_idx += len(inserted)
        elif isinstance(arg.value, ast.KeywordStarExpr):
            # Case: **kwargs expansion
            kwstar = arg.value
            kwstar.expr = extract_call_arg(self, kwstar.expr)

            named_type = kwstar.expr.cls
            while named_type and named_type == ast.types.Stdlib.Optional:
                kwstar.expr = self.visit_expr(
                    ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), items=[kwstar.expr])
                )
                named_type = kwstar.expr.cls
            if not named_type:
                return False
            head_kw: ast.Expr = kwstar.expr
            lead_kw: ast.Expr | None = None
            if utils.has_side_effect(head_kw):
                var = utils.get_temporary_var(self.ctx, "star")
                lead_kw = ast.AssignExpr(ast.IdExpr(var), expr=head_kw)
                head_kw = ast.IdExpr(var)
            inserted_kw: list[ast.CallExpr.Arg] = []
            fixed = named_type == ast.types.Stdlib.FixedDict
            if named_type.is_tuple:
                rec_fields = utils.get_record_fields(self.ctx, named_type)
                if not rec_fields and lead_kw:
                    part.empty_expansions.append((arg_idx, kwstar.expr))
                for field in rec_fields:
                    if fixed and not field.name:
                        raise TypecheckError(
                            kwstar,
                            "empty fixed dictionary keys cannot be expanded as keyword arguments",
                        )
                    src_kw = lead_kw if lead_kw is not None else head_kw
                    field_expr = self.visit_expr(utils.get_record_field(src_kw.clone(), field))
                    inserted_kw.append(ast.CallExpr.Arg(field_expr, name=field.name))
                    lead_kw = None
            else:
                raise TypecheckError(
                    kwstar, f"argument after ** must be a named tuple, not '{named_type}'"
                )
            expr.items = expr.items[:arg_idx] + inserted_kw + expr.items[arg_idx + 1 :]
            arg_idx += len(inserted_kw)
        else:
            # Case: normal argument (no expansion)
            if isinstance(arg.value, ast.DictExpr):
                # Defer nested literals.
                collections.prepare_dict_literal(self, arg.value)
            else:
                arg.value = extract_call_arg(self, arg.value)
            arg_idx += 1

    # Check if some argument names are reused after the expansion
    seen = set()
    for arg in expr.items:
        if arg.name:
            if arg.name in seen:
                raise TypecheckError(expr, f"keyword argument repeated: {arg.name}")
            seen.add(arg.name)
    return True


def extract_call_arg(self: TypeVisitor, expr: ast.Expr) -> ast.Expr:
    """Save an argument and preserve static annotations."""
    name = expr.get(ast.Attr.ExprCapture, str, "")
    if name:
        expr.erase(ast.Attr.ExprCapture)
    expr = self.visit_expr(expr)
    if not name:
        return expr
    assert expr.type
    return self.visit_expr(
        ast.StmtExpr(
            ast.AssignStmt(ast.IdExpr(name), expr, utils.get_param_type(expr.type)),
            expr=ast.IdExpr(name),
        )
    )


def transform_optional_call(
    self: TypeVisitor, expr: ast.CallExpr, typ: ast.types.Class
) -> ast.Expr | None:
    """Normalize Optional construction without introducing redundant value layers.
    Empty constructors must keep their arguments for deferred inference
    (optional_canonicalization); other calls use ordinary constructor matching.
    """
    if not expr.items:
        return self.visit_expr(ast.NoneExpr(type=typ))
    if len(expr.items) != 1 or expr.items[0].name not in {"", "what"}:
        return None
    arg = expr.items[0]
    arg.value = self.visit_expr(arg.value)
    actual = arg.value.type
    if actual and actual == ast.types.Stdlib.Optional and typ.unify(actual, None) >= 0:
        return arg.value
    if actual != ast.types.Stdlib.NoneType:
        return None
    if typ[0].unbound:
        return arg.value
    member = ast.IdExpr("T", type=utils.instantiate_type_var(self.ctx, typ[0]), done=True)
    return self.visit_expr(ast.CallExpr(ast.DotExpr(expr.expr, "_from_none"), [arg.value, member]))


def get_callee_fn(
    self: TypeVisitor, expr: ast.CallExpr, part: tc_overload.PartialCallData
) -> tuple[ast.types.Function | None, ast.Expr | None]:
    """
    Extract the @c FuncType that represents the function to be called by the callee.
    Also handle special callees: constructors and partial functions.
    @return a pair with the callee's @c FuncType and the replacement expression
    (when needed; otherwise nullptr).
    """

    callee = expr.expr.cls
    if callee is None:
        # Case: unknown callee, wait until it becomes known
        return None, None

    extracted = utils.extract_type(self.ctx, expr.expr)
    callee_fn = callee.func
    if expr.has(ast.Attr.TupleCall) and (
        extracted == ast.types.Stdlib.Tuple
        or (
            callee_fn
            and callee_fn.ast
            and callee_fn.ast.name.startswith("std.internal.static.tuple.")
        )
    ):
        return None, None

    if utils.is_type_expr(expr.expr):
        class_type = expr.expr.cls
        if not (isinstance(expr.expr, ast.IdExpr) and expr.expr.value == ast.types.Stdlib.Type):
            assert class_type
            class_type = class_type[0].cls
        if class_type is None:
            return None, None

        if class_type == ast.types.Stdlib.Optional:
            if replacement := transform_optional_call(self, expr, class_type):
                return None, replacement
        if class_type == ast.types.mangle("std.internal.types.error", cls="OSError"):
            return None, self.visit_expr(ast.CallExpr(ast.DotExpr(expr.expr, "_construct"), expr.items))

        if class_type.is_tuple:
            if expr.has(ast.Attr.TupleCall):
                expr.erase(ast.Attr.TupleCall)
            # Case: tuple constructor. Transform to: `T.__new__(args)`
            replacement = ast.CallExpr(ast.DotExpr(expr.expr, member="__new__"), items=expr.items)
            return None, self.visit_expr(replacement)

        # Reference classes with a custom __new__ receive constructor arguments.
        # enum_test / class_custom_new: cache arguments so __new__ and __init__
        # see the same values without evaluating side effects twice.
        allocators = utils.find_method(self.ctx, class_type, "__new__")
        # internal reference types such as Any implement
        # their own zero-argument allocator and retain that calling convention.
        custom_new = bool(
            not utils.get_class(self.ctx, class_type).ast.has(ast.Attr.Internal)
            and allocators
            and not allocators[0].ast.has(ast.Attr.AutoGenerated)
        )
        stmts: list[ast.Stmt] = []
        args = [ast.CallExpr.Arg(arg.value, name=arg.name) for arg in expr.items]
        init_args = [ast.CallExpr.Arg(arg.value, name=arg.name) for arg in args]
        if custom_new:
            for arg, saved_arg in zip(args, init_args):
                # Custom __new__ and __init__ share the same evaluated arguments.
                name = utils.get_temporary_var(self.ctx, "ctor_arg")
                star = isinstance(arg.value, ast.StarExpr)
                kwstar = isinstance(arg.value, ast.KeywordStarExpr)
                value: ast.Expr = (
                    arg.value.expr
                    if isinstance(arg.value, ast.StarExpr)
                    else (arg.value.expr if isinstance(arg.value, ast.KeywordStarExpr) else arg.value)
                )
                # Preserve Literal and FixedDict annotations until the argument is bound.
                value.set(ast.Attr.ExprCapture, name)
                saved = ast.IdExpr(name)
                saved_arg.value = (
                    cast(ast.Expr, ast.StarExpr(saved))
                    if star
                    else (cast(ast.Expr, ast.KeywordStarExpr(saved)) if kwstar else saved)
                )
        # The generated allocator still takes no arguments; __init__ receives them.
        var = ast.IdExpr(utils.get_temporary_var(self.ctx, "ctr"))
        empty_args: list[ast.CallExpr.Arg] = []
        stmts.append(
            ast.AssignStmt(
                var.clone(),
                ast.CallExpr(ast.DotExpr(expr.expr, "__new__"), args if custom_new else empty_args),
            )
        )
        inits = utils.find_method(self.ctx, class_type, "__init__")
        # Check if object.__init__ (which is a stub) is being used (no default __init__).
        # A __new__ may return another type, in which case its
        # result must not be initialized as T.
        if not (custom_new and not inits):
            init = ast.ExprStmt(ast.CallExpr(ast.DotExpr(var.clone(), "__init__"), init_args))
            # a factory may return another type, in which case its result must not be initialized as T
            init_stmt: ast.Stmt = (
                cast(
                    ast.Stmt,
                    ast.IfStmt(
                        ast.CallExpr(
                            ast.IdExpr(Stdlib.IsInstance), [var.clone(), expr.expr.clone()]
                        ),
                        init,
                    ),
                )
                if custom_new
                else init
            )
            stmts.append(init_stmt)
        return None, self.visit_expr(ast.StmtExpr(stmts, var.clone()))

    partial = callee.partial
    if partial is not None:
        mask = partial.partial_mask
        if partial.is_partial_virtual:
            expr.set(ast.Attr.ExprVirtual, -1)
        partial_fn = partial.partial_func
        generalized = partial_fn.generalize(0)
        instantiated = utils.instantiate(self.ctx, generalized).require_func
        callee_expr: ast.Expr
        if not partial.is_partial_empty or any(
            flag is not ast.types.Class.Flag.Missing for flag in mask
        ):
            # Case: calling partial object `p`. Transform roughly to
            # `part = callee; partial_fn(*part.args, args...)`
            part.var = utils.get_temporary_var(self.ctx, "partcall")
            identifier = ast.IdExpr(instantiated.func_name, type=instantiated)
            identifier.set(ast.Attr.ExprDoNotRealize)
            callee_expr = ast.StmtExpr(ast.AssignStmt(ast.IdExpr(part.var), rhs=expr.expr), identifier)
            callee_expr.set(ast.Attr.ExprDoNotRealize)
            expr.expr = self.visit_expr(callee_expr)
            part.known = mask
        else:
            identifier = ast.IdExpr(instantiated.func_name)
            identifier.set(ast.Attr.ExprDoNotRealize)
            callee_expr: ast.Expr = identifier
            if utils.has_side_effect(expr.expr):
                # In case this partial is returned from a fn that might have side effects
                callee_expr = ast.StmtExpr(ast.ExprStmt(expr.expr), identifier)
                callee_expr.set(ast.Attr.ExprDoNotRealize)
            expr.expr = self.visit_expr(callee_expr)
        assert expr.expr.type and expr.expr.type.func, f"not a function: {expr.expr.type}"
        expr.expr.type |= instantiated
        # Bind captured values using the same AST/value index mapping as call probes.
        captured = tc_overload.get_partial_arg_types(instantiated, partial)
        value_idx = 0
        for param_idx, flag in enumerate(mask):
            if instantiated.ast.items[param_idx].is_value():
                if flag == ast.types.Class.Flag.Included:
                    instantiated.arg_type.generics[value_idx].type |= captured[param_idx]
                value_idx += 1
        return instantiated, None

    if callee_fn is None:
        # Case: callee is not a function. Try __call__ method instead
        result = ast.CallExpr(ast.DotExpr(expr.expr, member="__call__"), items=expr.items)
        return None, self.visit_expr(result)

    return callee_fn, None


def call_reorder_arguments(
    self: TypeVisitor,
    callee_fn: ast.types.Function,
    expr: ast.CallExpr,
    part: tc_overload.PartialCallData,
) -> ast.Expr | None:
    """
    Reorder the call arguments to match the signature order. Ensure that every @c
    CallArg has a set name. Form *args/**kwargs tuples if needed, and use partial
    and default values where needed.
    @example
    `foo(1, 2, baz=3, baf=4)` -> `foo(a=1, baz=2, args=(3, ), kwargs={'baf': 4})`
    """

    pending_dicts = any(isinstance(arg.value, ast.DictExpr) for arg in expr.items)
    expanded_dicts = False

    def expand_dict(argument: ast.CallExpr.Arg) -> bool:
        if isinstance(argument.value, ast.DictExpr):
            argument.value = extract_call_arg(self, argument.value)
            return True
        return False

    retry_dispatch = utils.is_dispatch(expr.expr.type) and not utils.is_dispatch(callee_fn)

    in_order = True
    ordered: list[int] = []
    args: list[ast.CallExpr.Arg] = []  # stores ordered and processed arguments
    type_args: list[ast.Expr | None] = []  # stores type and static arguments (e.g., `T: type`)
    star_idx = -1  # for *args
    literal_tuple = False
    star_args: list[ast.Expr] = []
    kwstar_idx = -1  # for **kwargs
    kwstar_names: list[str] = []
    kwstar_args: list[ast.Expr] = []
    new_mask = [ast.types.Class.Flag.Included] * len(callee_fn.ast.items)
    partial = False

    def get_partial_argument(partial_idx: int) -> ast.Expr:
        """Extract pi-th partial argument from a partial object"""
        args_expr = self.visit_expr(ast.DotExpr(ast.IdExpr(part.var), member="args"))
        assert args_expr.cls
        # Manually call @c transformStaticTupleIndex to avoid spurious InstantiateExpr
        found, idx_expr = ops.transform_static_tuple_index(
            self, args_expr.cls, args_expr, ast.IntExpr(partial_idx)
        )
        assert found and idx_expr is not None, f"partial indexing failed: {args_expr.type}"
        return idx_expr

    def add_reordered(arg_idx: int) -> tuple[bool, bool]:
        if utils.has_side_effect(expr.items[arg_idx].value):
            out_of_order = bool(ordered and arg_idx < ordered[-1])
            ordered.append(arg_idx)
            return True, out_of_order
        return False, False

    # done_score = on_done(star_idx, keyword_star_idx, slots, partial)
    # return score + done_score if done_score != -1 else -1

    part.args = None
    # Reorder arguments if needed
    # Stores partial *args/**kwargs expression
    part.kw_args = None
    if expr.has(ast.Attr.ExprOrderedCall):
        args = expr.items
    else:
        # Handle reordered arguments
        _, (star_pos, kwstar_pos, slots, partial) = tc_overload.reorder_named_args(
            self.ctx, callee_fn, expr.items, part.known
        )
        with utils.with_class_generics(self.ctx, callee_fn, func=True):
            if pending_dicts:
                value_index = 0
                for slot_index, slot in enumerate(slots):
                    parameter = callee_fn.ast.items[slot_index]
                    if parameter.is_generic():
                        continue
                    expected = callee_fn[value_index]
                    value_index += 1
                    if slot_index in {star_pos, kwstar_pos} and parameter.type:
                        expected = utils.extract_type(
                            self.ctx, self.visit_expr(parameter.type.clone())
                        )
                    for index in slot:
                        literal = expr.items[index].value
                        if isinstance(literal, ast.DictExpr) and not literal.expected_type:
                            literal.expected_type = expected
                for argument in expr.items:
                    if expand_dict(argument):
                        expanded_dicts = True
        if retry_dispatch and expanded_dicts:
            slots = []
        partial_idx, generic_idx = 0, 0
        for slot_idx, slot in enumerate(slots):
            # Get the argument name to be used later
            param = callee_fn.ast.items[slot_idx]
            _, raw_name = param.get_name_with_stars()
            real_name = utils.get_unmangled_name(self.ctx, raw_name)
            if param.is_generic():
                # Case: generic arguments. Populate typeArgs
                if real_name.startswith("$"):
                    if not slot:
                        if part.known and part.known[slot_idx] == ast.types.Class.Flag.Included:
                            type_args.append(
                                ast.IdExpr(
                                    real_name, type=callee_fn.func_generics[generic_idx].type
                                )
                            )
                        else:
                            type_args.append(self.visit_expr(ast.IdExpr(real_name[1:])))
                    else:
                        type_args.append(expr.items[slot[0]].value)
                        has_se, ooo = add_reordered(slot[0])
                        if ooo:
                            in_order = False
                        if has_se:
                            # type arguments always need preprocessing
                            in_order = False
                    new_mask[slot_idx] = ast.types.Class.Flag.Included
                elif not slot:
                    type_args.append(None)
                    new_mask[slot_idx] = ast.types.Class.Flag.Missing
                else:
                    type_args.append(expr.items[slot[0]].value)
                    new_mask[slot_idx] = ast.types.Class.Flag.Included
                    has_se, ooo = add_reordered(slot[0])
                    if ooo:
                        in_order = False
                    if has_se:
                        # type arguments always need preprocessing
                        in_order = False
                generic_idx += 1
            elif slot_idx == star_pos and not (
                len(slot) == 1
                and expr.items[slot[0]].value
                and expr.items[slot[0]].value.has(ast.Attr.ExprStarArgument)
            ):
                # Case: *args. Build the tuple that holds them all
                literal_tuple = utils.is_literal_tuple_param(self.ctx, param)
                if part.known:
                    star_args.append(ast.StarExpr(get_partial_argument(-1)))
                for source_idx in slot:
                    source = expr.items[source_idx].value
                    star_args.append(source)
                    _, ooo = add_reordered(source_idx)
                    if ooo:
                        in_order = False
                star_idx = len(args)
                # add dummy value, will be fixed later
                args.append(ast.CallExpr.Arg(ast.NoneExpr(), name=real_name))
                if partial:
                    new_mask[slot_idx] = ast.types.Class.Flag.Missing
            elif slot_idx == kwstar_pos and not (
                len(slot) == 1
                and expr.items[slot[0]].value
                and expr.items[slot[0]].value.has(ast.Attr.ExprKwStarArgument)
            ):
                # Case: **kwargs. Build the named tuple that holds them all
                new_keywords = {expr.items[idx].name: idx for idx in slot}
                if part.known:
                    kwargs_expr = self.visit_expr(
                        ast.DotExpr(ast.IdExpr(part.var), member="kwargs")
                    )
                    for name, named_expr in utils.extract_record(self.ctx, kwargs_expr):
                        kwstar_names.append(name)
                        if name in new_keywords:
                            source_idx = new_keywords.pop(name)
                            kwstar_args.append(expr.items[source_idx].value)
                            _, ooo = add_reordered(source_idx)
                            if ooo:
                                in_order = False
                        else:
                            kwstar_args.append(self.visit_expr(named_expr))
                for source_idx in slot:
                    if expr.items[source_idx].name not in new_keywords:
                        continue
                    source = expr.items[source_idx].value
                    kwstar_names.append(expr.items[source_idx].name)
                    kwstar_args.append(source)
                    _, ooo = add_reordered(source_idx)
                    if ooo:
                        in_order = False
                kwstar_idx = len(args)
                # add dummy value, will be fixed later
                args.append(ast.CallExpr.Arg(ast.NoneExpr(), name=real_name))
                if partial:
                    new_mask[slot_idx] = ast.types.Class.Flag.Missing
            elif not slot:
                # Case: no arguments provided.
                if part.known and part.known[slot_idx] == ast.types.Class.Flag.Included:
                    # Case 1: Argument captured by partial
                    args.append(ast.CallExpr.Arg(get_partial_argument(partial_idx), name=real_name))
                    partial_idx += 1
                elif real_name.startswith("$"):
                    # Case 3: Local name capture
                    added = False
                    if partial:
                        value = self.ctx.find_at(real_name[1:])
                        if value and value.func and value.func.func_name == callee_fn.ast.name:
                            # Special case: fn(fn=fn)
                            # Delay this one.
                            ellipsis = self.visit_expr(
                                ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)
                            )
                            args.append(ast.CallExpr.Arg(ellipsis, name=real_name))
                            new_mask[slot_idx] = ast.types.Class.Flag.Missing
                            added = True
                    if not added:
                        arg = self.visit_expr(ast.IdExpr(real_name[1:]))
                        args.append(ast.CallExpr.Arg(arg, name=real_name))
                elif param.default:
                    default = param.default
                    # Case 4: default is present
                    if isinstance(default, ast.IdExpr):
                        # Non-values (Ids / .default names)
                        slot_item = self.ctx.find_at(default.value)
                        # Compiler-owned module slots keep definition-time values
                        # without storing another copy.
                        # Local/method defaults and user globals still need capturing.
                        global_default = bool(
                            slot_item
                            and slot_item.is_global()
                            and default.value.startswith(".default.")
                            and not callee_fn.ast.has(ast.Attr.ParentClass)
                        )
                        if partial:
                            new_mask[slot_idx] = ast.types.Class.Flag.Default
                        if part.known and part.known[slot_idx] == ast.types.Class.Flag.Default:
                            # Case 4a/1: Default already captured by partial.
                            args.append(
                                ast.CallExpr.Arg(get_partial_argument(partial_idx), name=real_name)
                            )
                            partial_idx += 1
                        elif partial and global_default:
                            args.append(
                                ast.CallExpr.Arg(
                                    self.visit_expr(
                                        ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)
                                    ),
                                    name=real_name,
                                )
                            )
                            new_mask[slot_idx] = ast.types.Class.Flag.Missing
                        else:
                            transformed = self.visit_expr(ast.IdExpr(default.value))
                            assert transformed.type and transformed.type.link, "not a link type"
                            args.append(ast.CallExpr.Arg(transformed, name=real_name))
                    elif not partial:
                        # Case 4b: Values / non-Id defaults (None, etc.)
                        args.append(
                            ast.CallExpr.Arg(
                                tc_overload.get_call_default(self.ctx, param), name=real_name
                            )
                        )
                    else:
                        ellipsis = self.visit_expr(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial))
                        args.append(ast.CallExpr.Arg(ellipsis, name=real_name))
                        new_mask[slot_idx] = ast.types.Class.Flag.Missing
                elif partial:
                    # Case 5: this is partial call. Just add ... for missing arguments
                    ellipsis = self.visit_expr(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial))
                    args.append(ast.CallExpr.Arg(ellipsis, name=real_name))
                    new_mask[slot_idx] = ast.types.Class.Flag.Missing
                else:
                    # Case: argument provided
                    assert False, "call transformation failed"
            else:
                assert len(slot) == 1
                source = expr.items[slot[0]].value
                args.append(ast.CallExpr.Arg(source, name=real_name))
                _, ooo = add_reordered(slot[0])
                if ooo:
                    in_order = False

    if part.empty_expansions:
        call = expr.clone()
        assert isinstance(call, ast.CallExpr)
        statements: list[ast.Stmt] = []
        while isinstance(call.expr, ast.StmtExpr):
            statements.extend(call.expr.items)
            call.expr = call.expr.expr
        # Preserve the saved partial's captures when retrying argument expansion.
        if part.var:
            call.expr = ast.IdExpr(part.var)
        if utils.has_side_effect(call.expr):
            temporary = utils.get_temporary_var(self.ctx, "fixed.callee")
            statements.append(ast.AssignStmt(ast.IdExpr(temporary), call.expr))
            call.expr = ast.IdExpr(temporary)
        previous = 0
        for position, value in part.empty_expansions:
            for index in range(previous, position):
                temporary = utils.get_temporary_var(self.ctx, "fixed.argument")
                argument = call.items[index].value
                assert argument.type
                # Preserve Literal annotations.
                statements.append(
                    ast.AssignStmt(
                        ast.IdExpr(temporary),
                        argument,
                        utils.get_param_type(argument.type),
                    )
                )
                call.items[index].value = ast.IdExpr(temporary)
            previous = position
            statements.append(ast.ExprStmt(value))
        return self.visit_expr(ast.StmtExpr(statements, expr=call))
    if retry_dispatch and expanded_dicts:
        if any(isinstance(arg.value, ast.DictExpr) for arg in expr.items):
            return expr  # still need inference
        return self.visit_expr(expr)

    # Do reordering
    if not in_order:
        prepends: list[ast.Stmt] = []
        for source_idx in sorted(ordered):
            old = expr.items[source_idx].value
            name = utils.get_temporary_var(self.ctx, "call")
            assert old.type
            front = self.visit_stmt(
                ast.AssignStmt(
                    ast.IdExpr(name),
                    rhs=old,
                    type_expr=utils.get_param_type(old.type),
                )
            )
            swap = self.visit_expr(ast.IdExpr(name))
            expr.items[source_idx].value = swap
            for arg in args:
                if arg.value is old:
                    arg.value = swap
            type_args = [swap if item is old else item for item in type_args]
            star_args = [swap if item is old else item for item in star_args]
            kwstar_args = [swap if item is old else item for item in kwstar_args]
            prepends.append(front)
        # getCalleeFn has already replaced the partial with its underlying function.
        # Restore the saved partial args and run its setup before new arguments,
        # without retaining the trailing, potentially unresolved function expression from
        # the StmtExpr.
        if part.var:
            assert isinstance(expr.expr, ast.StmtExpr)
            prepends = expr.expr.items + prepends
            expr.expr = ast.IdExpr(part.var)
        return self.visit_expr(ast.StmtExpr(prepends, expr=expr))

    # Handle *args
    if star_idx != -1:
        star_expr: ast.Expr
        if literal_tuple:
            # Expand a saved partial pack before a tuple constructor erases static types.
            expansion = tc_overload.PartialCallData()
            pack = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Tuple), star_args)
            if not transform_call_args(self, pack, expansion):
                return expr
            values = [arg.value for arg in pack.items]
            element_types: list[ast.types.Type] = []
            for value in values:  # rewrite as any!
                t = value.type
                if not t or (not t.is_runtime and not t.literal):
                    return expr
                element_types.append(t)
            storage_expr = self.visit_expr(ast.TupleExpr(values))
            if not storage_expr.cls:
                return expr
            target = utils.make_literal_tuple_type(self.ctx, element_types, storage_expr.cls)
            star_expr = utils.cast_tuple_representation(self.ctx, storage_expr, target)
            if expansion.empty_expansions:
                star_expr = ast.StmtExpr(
                    [ast.ExprStmt(value) for _, value in expansion.empty_expansions],
                    star_expr,
                )
            star_expr = self.visit_expr(star_expr)
            star_expr.set(ast.Attr.ExprStarArgument)
        else:
            star_expr = ast.TupleExpr(star_args)
            star_expr.set(ast.Attr.ExprStarArgument)
            star_expr = self.visit_expr(star_expr)
        if partial:
            part.args = star_expr
            args[star_idx].value = self.visit_expr(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial))
        else:
            args[star_idx].value = star_expr

    # Handle **kwargs
    if kwstar_idx != -1:
        keyword_id = classes.generate_kw_id(self, kwstar_names)
        kwstar_expr = self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.Stdlib.FixedDict),
                items=[ast.TupleExpr(kwstar_args), ast.IntExpr(keyword_id)],
            )
        )
        kwstar_expr.set(ast.Attr.ExprKwStarArgument)
        if partial:
            part.kw_args = kwstar_expr
            args[kwstar_idx] = ast.CallExpr.Arg(
                self.visit_expr(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial))
            )
        else:
            args[kwstar_idx] = ast.CallExpr.Arg(kwstar_expr)

    # Populate partial data
    if part.args:
        part.args.set(ast.Attr.ExprSequenceItem)
    if part.kw_args:
        part.kw_args.set(ast.Attr.ExprSequenceItem)
    if part.is_partial:
        expr.items.pop()
        if part.args is None:
            # use ()
            part.args = self.visit_expr(ast.TupleExpr())
        if part.kw_args is None:
            part.kw_args = self.visit_expr(ast.CallExpr(ast.IdExpr(ast.types.Stdlib.FixedDict)))

    # Unify function type generics with the provided generics
    assert (expr.has(ast.Attr.ExprOrderedCall) and not type_args) or (
        not expr.has(ast.Attr.ExprOrderedCall) and len(type_args) == len(callee_fn.func_generics)
    )
    if callee_fn.func_generics:
        non_inferrable = callee_fn.ast.get_non_inferrable_generics()
        for generic_idx, generic in enumerate(callee_fn.func_generics):
            if expr.has(ast.Attr.ExprOrderedCall):
                break
            type_arg = type_args[generic_idx]
            if type_arg is not None:
                arg_type = utils.extract_type(self.ctx, type_arg)
                if (
                    generic.static_kind is not ast.types.Type.Behaviour.Runtime
                    and arg_type.is_runtime
                ):
                    raise TypecheckError(expr, "expected static expression")
                arg_type |= generic.type
            elif utils.is_unbound(generic.type) and not partial and generic.name in non_inferrable:
                raise TypecheckError(
                    expr,
                    f"generic '{utils.get_unmangled_name(self.ctx, generic.name)}' not provided",
                )

    expr.items = args
    expr.set(ast.Attr.ExprOrderedCall)
    part.known = new_mask
    return None


def typecheck_call_args(
    self: TypeVisitor,
    callee_fn: ast.types.Function,
    args: list[ast.CallExpr.Arg],
    partial: tc_overload.PartialCallData,
) -> bool:
    """
    Unify the call arguments' types with the function declaration signatures.
    Also apply argument transformations to ensure the type compatibility and handle
    default generics.
    @example
    `foo(1, 2)` -> `foo(1, Optional(2), T=int)`
    """

    wrapping_done = True  # tracks whether all arguments are wrapped
    replacements: list[ast.types.Type] = []  # list of replacement arguments
    # Unify Self with the argument so that generics (e.g. N in Int[N].__lshift__) propagate
    parent = callee_fn.func_parent.cls if callee_fn.func_parent else None
    if (
        parent
        and not parent.can_realize()
        and args
        and callee_fn.ast.items
        and not callee_fn.ast.has(ast.Attr.StaticMethod)
        and utils.get_unmangled_name(self.ctx, callee_fn.ast.items[0].name) == "self"
        and args[0].value.type
    ):
        receiver = utils.get_underlying_static_type(self.ctx, args[0].value.type).cls
        if receiver:
            for base in utils.get_class(self.ctx, receiver).mro:
                if base.name == parent.name:
                    utils.unify(self.ctx, parent, utils.instantiate(self.ctx, base, receiver))
                    break
    with utils.with_class_generics(self.ctx, callee_fn, func=True):
        signature_idx = 0
        for param_idx, param in enumerate(callee_fn.ast.items):
            if param.is_generic():
                continue
            arg = args[signature_idx]
            if param.name.startswith("*") and param.type:
                # Special case: `*args: type` and `**kwargs: type`
                if isinstance(arg.value, ast.CallExpr) and not utils.is_literal_tuple_param(
                    self.ctx, param
                ):
                    call_expr = arg.value
                    type_expression = self.visit_expr(param.type.clone())
                    expected_type = utils.extract_type(self.ctx, type_expression)
                    if param.name.startswith("**"):
                        inner_call = call_expr[0].value
                        assert isinstance(inner_call, ast.CallExpr)
                        call_expr = inner_call
                    for call_arg in call_expr:
                        can_wrap, call_arg.value = coerce.wrap_expr(
                            self.ctx, call_arg.value, expected_type, callee_fn
                        )
                        if can_wrap:
                            assert call_arg.value.type
                            utils.unify(self.ctx, call_arg.value.type, expected_type)
                        else:
                            wrapping_done = False
                    call_type = call_expr.cls
                    assert call_type
                    tuple_expr = self.visit_expr(
                        ast.CallExpr(ast.IdExpr(call_type.name), items=call_expr.items)
                    )
                    if param.name.startswith("**"):
                        assert arg.value.type
                        tuple_id = arg.value.type.require_cls[0].require_int
                        arg.value = self.visit_expr(
                            ast.CallExpr(
                                ast.IdExpr(ast.types.mangle(cls=Stdlib.FixedDict, func="__new__")),
                                items=[tuple_expr, ast.IntExpr(tuple_id)],
                            )
                        )
                    else:
                        arg.value = tuple_expr
                assert arg.value.type
                replacements.append(arg.value.type)
                # else this is empty and is a partial call; leave it for later
            elif (
                partial.is_partial
                and partial.known
                and partial.known[param_idx] == ast.types.Class.Flag.Default
            ):
                # Defaults should not be unified (yet)!
                replacements.append(callee_fn[signature_idx])
            else:
                original = callee_fn[signature_idx]
                assert arg.value.type
                expected_type = tc_overload.get_call_arg_type(
                    self.ctx,
                    callee_fn,
                    param_idx,
                    signature_idx,
                    utils.get_underlying_static_type(self.ctx, arg.value.type),
                )
                if (
                    expected_type is not original
                    and not callee_fn.ast.ret
                    and callee_fn.ret_type.can_realize()
                ):
                    fn_data = utils.get_function(self.ctx, callee_fn.func_name)
                    assert fn_data and fn_data.type
                    callee_fn.generics[1].type = utils.instantiate(self.ctx, fn_data.type.ret_type)
                can_wrap, arg.value = coerce.wrap_expr(
                    self.ctx, arg.value, expected_type, callee_fn
                )
                if can_wrap:
                    assert arg.value.type
                    utils.unify(self.ctx, arg.value.type, expected_type)
                else:
                    wrapping_done = False
                assert arg.value.type
                replacements.append(arg.value.type if not expected_type.cls else expected_type)
            signature_idx += 1

    # Realize arguments
    done = True
    for arg in args:
        if arg.value.type and arg.value.type == ast.types.Stdlib.Optional:
            if payload := arg.value.type.require_cls[0].unbound:
                self.ctx.base.pending_defaults.setdefault(-1, set()).add(payload)
                self.ctx.base.pending_defaults.setdefault(0, set()).discard(payload)
        # Previous unifications can qualify existing identifiers.
        # Transform again to get the full identifier
        if infer.realize(self.ctx, arg.value.type):
            arg.value = self.visit_expr(arg.value)
        done = done and arg.value.done

    # Handle default generics
    if not partial.is_partial:
        generic_idx = 0
        for param in callee_fn.ast.items:
            if not wrapping_done:
                break
            if param.is_generic():
                generic = utils.extract_func_generic(callee_fn, generic_idx)
                if param.default and utils.is_unbound(generic):
                    with utils.with_class_generics(self.ctx, callee_fn, True):
                        default = self.visit_expr(param.default.clone(clean=True))
                    utils.unify(self.ctx, generic, utils.extract_type(self.ctx, default))
                generic_idx += 1

    # Replace the arguments
    callee_fn.replace_arg_types(replacements)
    return done and wrapping_done


def transform_special_call(self: TypeVisitor, expr: ast.CallExpr) -> tuple[bool, ast.Expr | None]:
    """
    Transform and typecheck the following special call expressions:
    `superf(fn)`
    `super()`
    `__ptr__(var)`
    `__array__[int](sz)`
    `isinstance(obj, type)`
    `static.len(tup)`
    `hasattr(obj, "attr")`
    `getattr(obj, "attr")`
    `type(obj)`
    `compile_err("msg")`
    See below for more details.
    """

    if expr.has(ast.Attr.ExprNoSpecial):
        return False, None

    if not isinstance(expr.expr, ast.IdExpr):
        return False, None
    identifier = expr.expr

    name = identifier.value
    if name == ast.types.mangle(func=Stdlib.SuperF):
        return True, special.transform_super_f(self, expr)
    if name == ast.types.mangle(cls=Stdlib.FixedDict, func="_index"):
        assert identifier.type
        function = identifier.type.require_func
        shape = utils.extract_func_generic(function, 0)
        key = utils.extract_func_generic(function, 1)
        if not shape.can_realize() or not key.can_realize():
            return True, None
        names = self.ctx.cache.generated_tuple_names[shape.require_int]
        key_name = key.require_str
        return True, self.visit_expr(ast.IntExpr(names.index(key_name) if key_name in names else -1))
    if name == ast.types.mangle(func=Stdlib.Super) and not expr.items:
        return True, special.transform_super(self)
    if name == ast.types.mangle(func=Stdlib.PtrOf):
        return True, special.transform_ptr(self, expr)
    if name == ast.types.mangle(cls=Stdlib.InternalArray, func="__new__"):
        return True, special.transform_array(self, expr)
    if name == ast.types.mangle(func=Stdlib.IsInstance):
        return True, special.transform_is_instance(self, expr, allow_dynamic=True)
    if name == ast.types.mangle("std.internal.static", func="isinstance"):
        return True, special.transform_is_instance(self, expr, allow_dynamic=False)
    if name == ast.types.mangle(func=Stdlib.IsSubclass):
        return True, special.transform_is_subclass(self, expr)
    if name == ast.types.mangle("std.internal.static", func="len"):
        return True, static.transform_static_len(self, expr)
    if name == ast.types.mangle(func=Stdlib.HasAttr):
        return True, special.transform_has_attr(self, expr)
    if name == ast.types.mangle(func=Stdlib.HasAttrDynamic):
        return True, special.transform_has_attr(self, expr, True)
    if name == ast.types.mangle(func=Stdlib.GetAttr):
        return True, special.transform_get_attr(self, expr)
    if name == ast.types.mangle(func=Stdlib.SetAttr):
        return True, special.transform_set_attr(self, expr)
    if name == ast.types.mangle(cls=Stdlib.Type, func="__new__"):
        return True, special.transform_type_fn(self, expr)
    if name == ast.types.mangle(func=Stdlib.CompileError):
        return True, special.transform_compile_error(expr)
    if name == ast.types.mangle("std.internal.static", func="print"):
        return False, static.transform_static_print_fn(self, expr)
    if name == ast.types.mangle("std.collections", func="namedtuple"):
        return True, special.transform_named_tuple(self, expr)
    if name == ast.types.mangle("std.internal.static", func="has_rtti"):
        return True, static.transform_has_rtti_fn(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="realized"):
        return True, static.transform_realized_fn(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="can_call"):
        return True, static.transform_static_fn_can_call(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="has_type"):
        return True, static.transform_static_fn_arg_has_type(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="get_type"):
        return True, static.transform_static_fn_arg_get_type(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="args"):
        return True, static.transform_static_fn_args(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="arg_kind"):
        return True, static.transform_static_fn_arg_kind(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="has_default"):
        return True, static.transform_static_fn_has_default(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="get_default"):
        return True, static.transform_static_fn_get_default(self, expr)
    if name == ast.types.mangle("std.internal.static", cls="function", func="wrap_args"):
        return True, static.transform_static_fn_wrap_call_args(self, expr)
    if name == ast.types.mangle("std.internal.static", func="vars"):
        return True, static.transform_static_vars(self, expr)
    if name == ast.types.mangle("std.internal.static", func="children"):
        return True, static.transform_static_children(self, expr)
    if name == ast.types.mangle("std.internal.static", func="tuple_type"):
        return True, static.transform_static_tuple_type(self, expr)
    if name == ast.types.mangle("std.internal.static", func="format"):
        return True, static.transform_static_format(self, expr)
    if name == ast.types.mangle("std.internal.static", func="int_to_string"):
        return True, static.transform_static_int_to_str(self, expr)
    if name == ast.types.mangle("std.internal.static", func="platform"):
        return True, static.transform_static_platform(self, expr)
    if name == ast.types.mangle("std.internal.static", func="contains"):
        return True, static.transform_static_contains(self, expr)
    return False, None


def generate_partial_call(
    self: TypeVisitor,
    mask: str,
    fn_type: ast.types.Function,
    args: ast.Expr | None = None,
    kwargs: ast.Expr | None = None,
) -> ast.Expr:
    """
    Return a partial type call `Partial(args, kwargs, fn, mask)` for a given function
    and a mask.
    @param mask a 0-1 vector whose size matches the number of function arguments.
    1 indicates that the argument has been provided and is cached within
    the partial object.
    """

    args_expr: ast.Expr = (
        ast.TupleExpr([cast(ast.Expr, ast.TupleExpr())]) if args is None else args
    )
    kwargs_expr: ast.Expr = (
        ast.CallExpr(ast.IdExpr(ast.types.Stdlib.FixedDict)) if kwargs is None else kwargs
    )
    return ast.CallExpr(
        ast.IdExpr(Stdlib.Partial),
        items=[
            ast.CallExpr.Arg(args_expr, name="args"),
            ast.CallExpr.Arg(kwargs_expr, name="kwargs"),
            ast.CallExpr.Arg(ast.StringExpr(mask), name="M"),
            ast.CallExpr.Arg(
                name="F",
                value=ast.IdExpr(
                    fn_type.func_name,
                    type=utils.instantiate(
                        self.ctx,
                        utils.get_stdlib_type(self.ctx, ast.types.Stdlib.UnrealizedType),
                        [fn_type.require_func],
                    ),
                    done=True,
                ),
            ),
        ],
    )
