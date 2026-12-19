# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import cast

from ... import ast
from ...ast.types import Stdlib
from ...error import TypecheckError
from . import TypeContext, access, infer, utils, vtable
from . import overload as tc_overload


def generate_function_call_internal_ast(function: ast.types.Function):
    # Special case: Function.__call_internal__
    # TODO: move to IR one day
    llvm_lines, llvm_args = [], []
    arg_tuple = function[1].require_cls
    assert arg_tuple == ast.types.Stdlib.Tuple, f"bad function base: {function[1]!r}"
    arg_count = len(arg_tuple.generics)
    _, arg_name = function.ast.items[1].get_name_with_stars()
    items = []
    for idx in range(arg_count):
        llvm_lines.append(f"%{idx} = extractvalue {{}} %args, {idx}")
        items.append(ast.ExprStmt(ast.IdExpr(arg_name)))
    items.append(ast.ExprStmt(ast.IdExpr("TR")))
    for idx in range(arg_count):
        items.append(ast.ExprStmt(ast.IndexExpr(ast.IdExpr(arg_name), index=ast.IntExpr(idx))))
        llvm_args.append(f"{{}} %{idx}")
    items.append(ast.ExprStmt(ast.IdExpr("TR")))
    llvm_lines.append(f"%{arg_count} = call {{}} %self({','.join(llvm_args)})")
    llvm_lines.append(f"ret {{}} %{arg_count}")
    items.insert(0, ast.ExprStmt(ast.StringExpr("\n".join(llvm_lines))))
    return ast.SuiteStmt(items)


def generate_union_new_ast(function: ast.types.Function):
    parent = function.func_parent
    union = None if parent is None else parent.union
    assert union, f"expected union, got {parent}"
    return ast.SuiteStmt(
        ast.ReturnStmt(
            expr=ast.CallExpr(
                ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), "_new"),
                items=[ast.IdExpr(function.ast.items[0].name), ast.IdExpr(union.realized_name())],
            )
        )
    )


def generate_union_tag_ast(ctx: TypeContext, function: ast.types.Function):
    # return Union._get_data(union, T0)
    tag = utils.extract_func_generic(function).require_int
    union = function[0].require_union
    union_types = union.get_realization_types()
    if tag < 0 or tag >= len(union_types):
        raise TypecheckError(ctx.node_stack[-1], "bad union tag")
    self_var = function.ast.items[0].name
    return ast.SuiteStmt(
        ast.ReturnStmt(
            expr=ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                items=[ast.IdExpr(self_var), ast.IdExpr(union_types[tag].realized_name())],
            )
        )
    )


def generate_union_iterator_ast(ctx, fn):
    """
    Acquire the active iterator eagerly and join its element types.

    Generate eager iterator acquisition for the active union alternative.
    Join yielded element types rather than returning a union of generator objects,
    so ordinary loops can consume heterogeneous iterable alternatives.
    This dispatcher must not itself yield: iter(value) must run the active __iter__
    immediately, including its side effects and exceptions, rather than at next().
    """
    from . import TypeVisitor

    visitor = TypeVisitor(ctx)
    alternatives = fn[0].require_union.get_realization_types()
    elements, iterable = {}, [False] * len(alternatives)
    for tag, alternative in enumerate(alternatives):
        ctx.add_block()
        try:
            name = utils.get_temporary_var(ctx, "iterable")
            ctx.add_item(name, name, alternative)
            value = ast.IdExpr(name, type=alternative)
            if not access.access_attribute(visitor, value, "__iter__")[1]:
                continue
            iterator = visitor.visit_expr(ast.CallExpr(ast.DotExpr(ast.IdExpr(name), "__iter__")))
            if iterator.type != ast.types.Stdlib.Generator:
                raise TypecheckError(ctx.info, "expected iterable expression")
            element = iterator.type.require_cls[0]
            # Distinct containers with the same element type need no per-element union box.
            elements[element.realized_name()] = element
            iterable[tag] = True
        finally:
            # Union[list[int], int] remains iterable when its list alternative is active.
            # A missing method leaves this tag to the runtime TypeError fallback below.
            ctx.pop_block()
    element_type = (
        ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            [cast(ast.Expr, ast.IdExpr(name)) for name in sorted(elements)],
        )
        if len(elements) > 1
        else None
    )
    suite = ast.SuiteStmt()
    for tag, alternative in enumerate(alternatives):
        if not iterable[tag]:
            continue
        value = ast.CallExpr(
            ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
            [ast.IdExpr("union"), ast.IdExpr(alternative.realized_name())],
        )
        iterator = ast.CallExpr(ast.DotExpr(value, "__iter__"))
        if element_type is not None:
            iterator = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_iter_union")),
                [iterator, element_type.clone()],
            )
        condition = ast.BinaryExpr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")), [ast.IdExpr("union")]
            ),
            "==",
            ast.IntExpr(tag),
        )
        suite.add(ast.IfStmt(condition, ast.ReturnStmt(expr=iterator)))
    suite.add(fn.ast.suite.clone())
    return suite


def generate_union_binary_ast(ctx, fn):
    """
    Dispatch native binary operators for each active pair, joining distinct results.

    Generate binary operator dispatch for the active pair of operand types.
    Either operand may be concrete or a union; retain native results such as boolean
    ndarrays, joining result types only when supported pairs return different types.
    """
    from . import TypeVisitor, ops

    operation = utils.extract_func_generic(fn).str
    if operation is None:
        return None
    visitor = TypeVisitor(ctx)
    left, right = fn[0], fn[1]
    left_types: list[ast.types.Type] = (
        [cast(ast.types.Type, t) for t in left.require_union.get_realization_types()]
        if left.union
        else [left]
    )
    right_types: list[ast.types.Type] = (
        [cast(ast.types.Type, t) for t in right.require_union.get_realization_types()]
        if right.union
        else [right]
    )
    candidates: list[tuple[ast.Expr | None, ast.Expr]] = []
    results: dict[str, ast.types.Type] = {}
    for left_tag, lt in enumerate(left_types):
        for right_tag, rt in enumerate(right_types):
            ctx.add_block()
            try:
                ln, rn = utils.get_temporary_var(ctx, "left"), utils.get_temporary_var(ctx, "right")
                ctx.add_item(ln, ln, lt)
                ctx.add_item(rn, rn, rt)
                # Probe magic-method availability without rejecting the whole union when a
                # pair is unsupported. Such pairs use the runtime TypeError fallback below.
                # Ordinary operator resolution also preserves reflected methods such as __rsub__.
                compared = ops.transform_binary_magic(
                    visitor,
                    ast.BinaryExpr(
                        visitor.visit_expr(ast.IdExpr(ln)),
                        operation,
                        visitor.visit_expr(ast.IdExpr(rn)),
                    ),
                )
                if not compared:
                    continue
                result = compared.type
                assert result.can_realize(), f"cannot realize {result!r}"
                results[result.realized_name()] = result
            finally:
                ctx.pop_block()
            values: list[ast.Expr] = []
            condition: ast.Expr | None = None
            for name, original, selected, tag in [
                ("left", left, lt, left_tag),
                ("right", right, rt, right_tag),
            ]:
                value: ast.Expr = ast.IdExpr(name)
                if original.union:
                    value = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                        [value, ast.IdExpr(selected.realized_name())],
                    )
                    matches = ast.BinaryExpr(
                        ast.CallExpr(
                            ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")),
                            [ast.IdExpr(name)],
                        ),
                        "==",
                        ast.IntExpr(tag),
                    )
                    condition = (
                        ast.BinaryExpr(condition, "&&", matches)
                        if condition is not None
                        else matches
                    )
                values.append(value)
            candidates.append((condition, ast.BinaryExpr(values[0], operation, values[1])))
    # Keep a shared native result type, such as ndarray[bool] for array comparisons.
    # Arithmetic can return different dtypes across branches, requiring a result union.
    result_type = (
        ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            [cast(ast.Expr, ast.IdExpr(name)) for name in sorted(results)],
        )
        if len(results) > 1
        else None
    )
    suite = ast.SuiteStmt()
    for condition, value in candidates:
        if result_type is not None:
            value = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_new")),
                [value, result_type.clone()],
            )
        assert condition is not None
        suite.add(ast.IfStmt(condition, ast.ReturnStmt(expr=value)))
    # The original generated-method stub reports unsupported active operand pairs.
    suite.add(fn.ast.suite.clone())
    return suite


def generate_union_dispatch_ast(ctx, fn):
    """
    Dispatch receiver and argument alternatives, preserving explicitly accepted unions.

    Generate attribute access or calls for a union receiver/callable.
    Method lookup can return a union of bound callables. Selecting that callable alone
    is insufficient for generic methods: their bodies also need the active types of
    union-valued positional and keyword arguments, rather than the unions themselves.
    """
    from . import TypeVisitor

    attr = utils.extract_func_generic(fn).str
    if attr is None:
        return None
    visitor = TypeVisitor(ctx)
    union = fn[0].require_union
    suite = utils.get_function(ctx, fn.func_name).ast.suite.clone()
    assert isinstance(suite, ast.SuiteStmt)
    is_call = fn[1] == ast.types.Stdlib.Tuple and fn[2] == ast.types.Stdlib.FixedDict
    arguments: list[tuple[str, ast.types.Type]] = []
    if is_call:
        arguments.extend(("", typ) for typ in fn[1].require_cls)
        keywords = fn[2].require_cls
        names = ctx.cache.generated_tuple_names[keywords[0].require_int]
        arguments.extend(zip(names, keywords[1].require_cls))

    # Read saved argument packs so dispatch never repeats source argument effects.
    # Null keeps the union intact for tag tests; the original type keeps it intact
    # for union-typed parameters. Only a concrete member denotes a payload extraction.
    def argument_value(
        index: int, selected: ast.types.Type | None, args: str, kwargs: str
    ) -> ast.Expr:
        name, original = arguments[index]
        value: ast.Expr = (
            ast.IndexExpr(ast.IdExpr(kwargs), ast.StringExpr(name))
            if name
            else ast.IndexExpr(ast.IdExpr(args), ast.IntExpr(index))
        )
        if selected is not None and selected is not original and original.union:
            value = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                [value, ast.IdExpr(selected.realized_name())],
            )
        return value

    candidates: list[tuple[ast.Expr, ast.Expr]] = []
    results: dict[str, ast.types.Type] = {}
    for tag, typ in enumerate(union.get_realization_types()):
        condition = ast.BinaryExpr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")), [ast.IdExpr("union")]
            ),
            "==",
            ast.IntExpr(tag),
        )
        receiver = ast.CallExpr(
            ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
            [ast.IdExpr("union"), ast.IdExpr(typ.realized_name())],
        )
        if is_call:
            # Splitting N int|str arguments creates 2^N branches even if their declared
            # parameters already accept int|str. Probe the original argument types first
            # and preserve a union only when every viable signature accepts it intact;
            # otherwise its active member can affect overload selection or specialization.
            # Preserve keyword names and omit unsupplied arguments so ordinary call
            # matching still handles overloads, defaults and bound receiver arguments.
            signature_args = [
                ast.CallExpr.Arg(ast.NoneExpr(type=actual), name=name) for name, actual in arguments
            ]
            preserve = [True] * len(arguments)
            matched = False

            def inspect_signature(function: ast.types.Type, partial: ast.types.Class | None):
                nonlocal matched
                accepted: list[bool] = []
                if tc_overload.can_call(ctx, function, signature_args, partial, accepted) < 0:
                    return
                matched = True
                preserve[:] = [old and new for old, new in zip(preserve, accepted)]

            if typ.partial:
                inspect_signature(
                    utils.instantiate(ctx, typ.partial_func.generalize(0)), typ.partial
                )
            else:
                for method in utils.find_method(ctx, typ.require_cls, "__call__"):
                    if method:
                        inspect_signature(utils.instantiate(ctx, method, typ.require_cls), None)
            if not matched:
                preserve[:] = [False] * len(arguments)
            selected: list[ast.types.Type | None] = [None for _ in range(len(arguments))]

            def dispatch(index, selected_condition):
                if index < len(arguments):
                    original = arguments[index][1]
                    if original.union and not preserve[index]:
                        for arg_tag, member in enumerate(
                            original.require_union.get_realization_types()
                        ):
                            selected[index] = member
                            matches = ast.BinaryExpr(
                                ast.CallExpr(
                                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")),
                                    [argument_value(index, None, "args", "kwargs")],
                                ),
                                "==",
                                ast.IntExpr(arg_tag),
                            )
                            dispatch(
                                index + 1, ast.BinaryExpr(selected_condition.clone(), "&&", matches)
                            )
                    else:
                        selected[index] = original
                        # Expand only arguments that need concrete dispatch. Explicitly accepted union
                        # parameters stay intact; generic and member-specific signatures still select
                        # a concrete call through runtime tag checks.
                        dispatch(index + 1, selected_condition)
                    return
                probe = [
                    ast.CallExpr.Arg(ast.NoneExpr(type=value), name=name)
                    for (name, _), value in zip(arguments, selected)
                ]
                # Skip incompatible signatures before realizing their bodies. An unsupported
                # active combination reaches the original runtime TypeError fallback instead.
                if typ.partial:
                    function = utils.instantiate(ctx, typ.partial_func.generalize(0))
                    if tc_overload.can_call(ctx, function, probe, typ.partial) < 0:
                        return
                elif not tc_overload.matching_methods(
                    ctx, typ.require_cls, utils.find_method(ctx, typ.require_cls, "__call__"), probe
                ):
                    return
                ctx.add_block()
                try:
                    var, var_args, var_kwargs = [
                        utils.get_temporary_var(ctx, name) for name in ("union", "args", "kwargs")
                    ]
                    ctx.add_item(var, var, typ)
                    ctx.add_item(var_args, var_args, fn[1])
                    ctx.add_item(var_kwargs, var_kwargs, fn[2])
                    values = [
                        ast.CallExpr.Arg(
                            argument_value(i, value, var_args, var_kwargs), name=arguments[i][0]
                        )
                        for i, value in enumerate(selected)
                    ]
                    # Realize each viable call before joining branch results: the same generic
                    # method may return int for one argument tag and str for another.
                    result = visitor.visit_expr(ast.CallExpr(ast.IdExpr(var), values)).type
                    assert result.can_realize(), f"cannot realize {result!r}"
                    results[result.realized_name()] = result
                finally:
                    ctx.pop_block()
                values = [
                    ast.CallExpr.Arg(
                        argument_value(i, value, "args", "kwargs"), name=arguments[i][0]
                    )
                    for i, value in enumerate(selected)
                ]
                candidates.append((selected_condition, ast.CallExpr(receiver.clone(), values)))

            dispatch(0, condition)
            continue
        # Do full expression typechecking.
        ctx.add_block()
        try:
            name = utils.get_temporary_var(ctx, "union")
            ctx.add_item(name, name, typ)
            identifier = ast.IdExpr(name, type=typ)
            result = None
            if access.access_attribute(visitor, identifier, attr)[1]:
                result = visitor.visit_expr(ast.DotExpr(identifier, attr)).type
        finally:
            ctx.pop_block()
        if result:
            assert result.can_realize(), f"cannot realize {result!r}"
            results[result.realized_name()] = result
            candidates.append((condition, ast.DotExpr(receiver, attr)))
    wrapper = (
        ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            [cast(ast.Expr, ast.IdExpr(name)) for name in sorted(results)],
        )
        if len(results) > 1
        else None
    )
    for condition, value in candidates:
        if wrapper is not None:
            value = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_new")),
                [value, wrapper],
            )
        suite.add(ast.IfStmt(condition, ast.ReturnStmt(expr=value)))
    # Move the final check to the end
    suite.add(suite.items[0])
    del suite.items[0]
    return suite


def generate_named_keys_ast(ctx: TypeContext, function: ast.types.Function):
    idx = utils.extract_func_generic(function).require_int
    if idx < 0 or idx >= len(ctx.cache.generated_tuple_names):
        raise TypecheckError(ctx.node_stack[-1], "bad namedkeys idx")
    values: list[ast.Expr] = [
        cast(ast.Expr, ast.StringExpr(name)) for name in ctx.cache.generated_tuple_names[idx]
    ]
    return ast.SuiteStmt(ast.ReturnStmt(expr=ast.TupleExpr(values)))


def generate_tuple_mul_ast(function: ast.types.Function) -> ast.SuiteStmt | None:
    count = max(0, utils.extract_func_generic(function).require_int)
    tuple_type = function[0].cls
    if not tuple_type or tuple_type != ast.types.Stdlib.Tuple:
        return None
    items: list[ast.Expr] = [
        cast(
            ast.Expr, ast.IndexExpr(ast.IdExpr(function.ast.items[0].name), index=ast.IntExpr(idx))
        )
        for _ in range(count)
        for idx in range(len(tuple_type.generics))
    ]
    return ast.SuiteStmt(ast.ReturnStmt(expr=ast.TupleExpr(items)))


def generate_special_ast(ctx: TypeContext, function: ast.types.Function) -> ast.SuiteStmt | None:
    """Generate ASTs for dynamically generated functions."""

    # Clone the generic AST that is to be realized
    ast_node = function.ast
    if (
        ast_node.has(ast.Attr.AutoGenerated)
        and ast_node.name.endswith(".__iter__:0")
        and utils.is_heterogenous(ctx, function[0].require_cls)
    ):
        # Special case: do not realize auto-generated heterogenous __iter__
        raise TypecheckError(ctx.node_stack[-1], "expected iterable expression")
    if (
        ast_node.has(ast.Attr.AutoGenerated)
        and ast_node.name.endswith(".__getitem__:0")
        and utils.is_heterogenous(ctx, function[0].require_cls)
    ):
        # Special case: do not realize auto-generated heterogenous __getitem__
        raise TypecheckError(ctx.node_stack[-1], "expected iterable expression")
    if ast_node.name.startswith(
        (Stdlib.Function + ".__call_internal__", ast.types.mangle("std.internal.dlopen", func="_call_c"))
    ):
        return generate_function_call_internal_ast(function)
    if ast_node.name.startswith(Stdlib.Union + ".__new__"):
        return generate_union_new_ast(function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="_tag")):
        return generate_union_tag_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="_dispatch")):
        return generate_union_dispatch_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="__iter__")):
        return generate_union_iterator_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="_binary")):
        return generate_union_binary_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.FixedDict, func="_keys")):
        return generate_named_keys_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Magic, func="mul")):
        return generate_tuple_mul_ast(function)
    if ast_node.name.startswith(ast.types.mangle(cls="TypeInfo", func="_init_params")):
        return generate_type_info_init_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls="TypeInfo", func="_value_method_id")):
        return ast.SuiteStmt(
            ast.ReturnStmt(
                expr=ast.IntExpr(
                    vtable.value_method_id(ctx, utils.extract_func_generic(function).require_str)
                )
            )
        )
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.SuperType, func="_dispatch")):
        return generate_super_dispatch_ast(ctx, function)
    return None


def generate_type_info_init_ast(
    ctx: TypeContext, function: ast.types.Function
) -> ast.SuiteStmt | None:

    obj_type = utils.extract_func_generic(function).cls
    if obj_type is None or not obj_type.can_realize():
        return None

    suite = ast.SuiteStmt()
    # Add extra initialization here!
    suite.add(
        ast.AssignStmt(
            ast.DotExpr(ast.IdExpr("self"), member="_base_name"), rhs=ast.StringExpr(obj_type.name)
        )
    )
    if obj_type != ast.types.Stdlib.UnrealizedType:
        for generic in obj_type.generics:
            param_type = generic.type
            if static := param_type.literal:
                param_type = static.runtime_type
            if param_type.func:
                realized_pt = infer.realize(ctx, param_type)
                assert realized_pt and realized_pt.cls
                param_type = realized_pt.cls
            suite.add(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls="TypeInfo", func="cache")),
                    items=[
                        ast.CallExpr.Arg(name="vtable", value=ast.IdExpr("vt")),
                        ast.CallExpr.Arg(name="T", value=ast.IdExpr(param_type.realized_name())),
                    ],
                )
            )
            suite.add(
                ast.CallExpr(
                    ast.DotExpr(ast.DotExpr(ast.IdExpr("self"), member="_params"), member="append"),
                    items=[ast.IntExpr(utils.get_class_realization(ctx, param_type).id)],
                )
            )
    for field_idx, (field_name, field_type) in enumerate(
        utils.get_class_realization(ctx, obj_type).fields
    ):
        param_type = field_type
        if static := param_type.literal:
            param_type = static.runtime_type
        suite.add(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls="TypeInfo", func="cache")),
                items=[
                    ast.CallExpr.Arg(name="vtable", value=ast.IdExpr("vt")),
                    ast.CallExpr.Arg(name="T", value=ast.IdExpr(param_type.realized_name())),
                ],
            )
        )
        suite.add(
            ast.CallExpr(
                ast.DotExpr(ast.DotExpr(ast.IdExpr("self"), member="_fields"), member="append"),
                items=[
                    ast.TupleExpr(
                        [
                            ast.StringExpr(field_name),
                            ast.IntExpr(utils.get_class_realization(ctx, param_type).id),
                            ast.CallExpr(
                                ast.IdExpr(
                                    ast.types.mangle(cls=Stdlib.Type, func="_get_class_offset")
                                ),
                                items=[ast.IdExpr(obj_type.realized_name()), ast.IntExpr(field_idx)],
                            ),
                        ]
                    )
                ],
            )
        )
    return suite


def generate_super_dispatch_ast(ctx, fn):
    attr = utils.extract_func_generic(fn).str
    if attr is None:
        return None
    assert (
        fn[1] == ast.types.Stdlib.Tuple and fn[2] == ast.types.Stdlib.FixedDict
    ), "invalid arguments"
    lexical = fn[0].require_cls[0].require_cls
    args = [ast.CallExpr.Arg(ast.NoneExpr())]
    args.extend(ast.CallExpr.Arg(ast.NoneExpr(type=typ)) for typ in fn[1].require_cls)
    keywords = fn[2].require_cls
    names = ctx.cache.generated_tuple_names[keywords[0].require_int]
    args.extend(
        ast.CallExpr.Arg(ast.NoneExpr(type=typ), name=name)
        for name, typ in zip(names, keywords[1].require_cls)
    )
    key = f"super.{lexical.realized_name()}.{attr}({fn[1].realized_name()},{fn[2].realized_name()})"
    identifier = ctx.cache.thunk_ids.setdefault(key, len(ctx.cache.thunk_ids) + 1)
    ctx.cache.super_calls[identifier] = fn
    for base in utils.get_mro(ctx, lexical)[1:]:
        infer.realize(ctx, base)
        base_cls = base.require_cls
        own_methods = [
            m
            for m in utils.find_method(ctx, base_cls, attr)
            if m.ast.get(ast.Attr.ParentClass, str) == base_cls.name
        ]
        if not own_methods:
            continue
        args[0].value.type = lexical
        methods = tc_overload.matching_methods(ctx, lexical, own_methods, args)
        callee: ast.Expr = (
            cast(
                ast.Expr,
                ast.IdExpr(methods[0].func_name, type=utils.instantiate(ctx, methods[0], lexical)),
            )
            if methods
            else ast.DotExpr(ast.IdExpr(base.realized_name()), attr)
        )
        call = ast.CallExpr(
            callee,
            [
                ast.DotExpr(ast.IdExpr("self"), "_obj"),
                ast.StarExpr(ast.IdExpr("args")),
                ast.KeywordStarExpr(ast.IdExpr("kwargs")),
            ],
        )
        call.set(ast.Attr.ExprVirtual, identifier)
        return ast.SuiteStmt(ast.ReturnStmt(expr=call))
    raise TypecheckError(ctx.info, f"super has no matching method '{attr}'")


