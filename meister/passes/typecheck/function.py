# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


import copy
from typing import TYPE_CHECKING

from ... import ast, cache
from ...ast.types import Stdlib
from ...error import TypecheckError
from ..scope import Bindings
from . import classes, coerce, infer, utils
from .ctx import TypeContext

if TYPE_CHECKING:
    from . import TypeVisitor


def prepare_call_layout(ctx: TypeContext, node: ast.FunctionStmt):
    """
    Finalize the argument structure after captures, names, and defaults are normalized.
    """
    assert node.call_layout is None, "function call layout was already initialized"
    layout = ast.FunctionStmt.CallLayout()
    layout.positional_limit = len(node.items)
    for idx, param in enumerate(node.items):
        if param.kind is ast.Param.Kind.KeywordOnly or param.name.startswith("*"):
            layout.positional_limit = min(layout.positional_limit, idx)
        if param.name.startswith("**"):
            layout.kwstar = idx
            layout.variadic_penalty -= 2
        elif param.name.startswith("*"):
            layout.star = idx
            layout.variadic_penalty -= 2
        optional = (param.is_value() and param.default is not None) or param.name.startswith("$")
        layout.optional.append(optional)
        if param.is_value() and not optional and not param.name.startswith("*"):
            layout.required_values.append(idx)
        if param.kind is not ast.Param.Kind.PositionalOnly:
            layout.keywords.append(
                (utils.get_unmangled_name(ctx, param.get_name_with_stars()[1]), idx)
            )
    node.call_layout = layout


def typecheck_lambda(self: TypeVisitor, node: ast.LambdaExpr) -> ast.Expr:
    """
    Unify the function return type with `Generator[?]`.
    The unbound type will be deduced from return/yield statements.
    """

    name = utils.get_temporary_var(self.ctx, "lambda")
    bindings = node.get(ast.Attr.Bindings, Bindings)
    if bindings is not None and self.ctx.in_function:
        has_local_fn_capture = any(
            mode is not Bindings.Scope.Global
            and (item := self.ctx.find_at(capture, self.ctx.time)) is not None
            and item.func is not None
            and not item.is_global()
            for capture, mode in bindings.captures.items()
        )
        if has_local_fn_capture:
            # Use the enclosing base so lookup skips intermediate realizations.
            name = f"{self.ctx.base_name}.{name}"
    fn: ast.Stmt = ast.FunctionStmt(
        name,
        items=[param.clone() for param in node.items],
        suite=ast.ReturnStmt(expr=node.expr),
    )
    self.ctx.cache.scope(ast.SuiteStmt(fn))
    if bindings is not None:
        b_copy = Bindings(
            captures=bindings.captures.copy(),
            bindings={
                k: Bindings.Binding(v.name, v.count, v.is_nonlocal)
                for k, v in bindings.bindings.items()
            },
            local_renames=bindings.local_renames.copy(),
        )
        fn.set(ast.Attr.Bindings, b_copy)
    fn.set(ast.Attr.ExprTime, self.ctx.time)  # to handle captures properly
    fn = self.visit_stmt(fn)
    self.ctx.prepend_stmts[-1].append(fn)
    return self.visit_expr(ast.IdExpr(name))


def typecheck_yieldexpr(self: TypeVisitor, node: ast.YieldExpr) -> ast.Expr:
    """
    Unify the function return type with `Generator[?]`.
    The unbound type will be deduced from return/yield statements.
    """
    if not self.ctx.in_function:
        raise TypecheckError(node, "'yield' outside function")

    base = self.ctx.base
    assert node.type and base.return_type
    base.return_type |= utils.instantiate(
        self.ctx, utils.get_stdlib_type(self.ctx, Stdlib.Generator), [node.type]
    )
    if infer.realize(self.ctx, node.type):
        node.done = True
    return node


def typecheck_await(self: TypeVisitor, node: ast.AwaitExpr) -> ast.Expr:
    """Typecheck await statements."""
    if not self.ctx.in_function:
        raise TypecheckError(node, "'await' outside function")
    base = self.ctx.base
    assert base.func
    if not base.func.async_:
        raise TypecheckError(node, "'await' outside function")

    node.expr = self.visit_expr(node.expr)
    if not node.transformed and (expr_type := node.expr.cls):
        is_coroutine = (
            expr_type == ast.types.Stdlib.Coroutine
            or expr_type == ast.types.mangle("std.asyncio", cls="Future")
            or expr_type == ast.types.mangle("std.asyncio", cls="Task")
        )
        if not is_coroutine:
            if utils.find_method(self.ctx, expr_type, "__await__"):
                awaited = self.visit_expr(ast.CallExpr(ast.DotExpr(node.expr, member="__await__")))
                is_coroutine = (
                    awaited.type == ast.types.Stdlib.Coroutine
                    or awaited.type == ast.types.mangle("std.asyncio", cls="Future")
                    or awaited.type == ast.types.mangle("std.asyncio", cls="Task")
                    or awaited.type == ast.types.Stdlib.Generator
                )
                if not is_coroutine:
                    raise TypecheckError(node, "expected awaitable expression")
                node.expr = awaited
                node.transformed = True
            else:
                raise TypecheckError(node, "expected awaitable expression")

    assert node.expr.type and node.type
    if typ := node.expr.type.cls:
        node.type |= typ[0]
    if node.expr.done:
        node.done = True
    return node


def typecheck_return(self: TypeVisitor, node: ast.ReturnStmt) -> ast.Stmt:
    """
    Typecheck return statements. Empty return is transformed to `return NoneType()`.
    Also partialize functions if they are being returned.
    See @c wrapExpr for more details.
    """

    if node.has(ast.Attr.Internal):
        node.expr = self.visit_expr(
            ast.CallExpr(ast.IdExpr(ast.types.mangle(cls=Stdlib.NoneType, func="__new__")))
        )
        node.done = True
        return node
    if not self.ctx.in_function:
        raise TypecheckError(node, "'return' outside function")

    assert self.ctx.base.func and self.ctx.base.return_type
    base_func = self.ctx.base.func
    base_ret = self.ctx.base.return_type

    is_async = base_func.async_
    bare = node.expr is None
    if node.expr is None and base_func.has(ast.Attr.IsGenerator):
        node.done = True
    else:
        if base_func.has(ast.Attr.IsGenerator):
            raise TypecheckError(node, "returning values from generators not yet supported")
        if node.expr is None:
            node.expr = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.NoneType))
        node.expr = self.visit_expr(node.expr)
        assert node.expr.type
        was_realizable = node.expr.type.can_realize()

        # Wrap expression to match the return type
        if not self.ctx.base.infer_return_type and not base_ret.unbound:
            can_wrap, node.expr = coerce.wrap_expr(self.ctx, node.expr, base_ret)
            if not can_wrap:
                return node

        assert node.expr.type
        fn_type = node.expr.type.func
        ret_type = base_ret.cls
        # Special case: partialize functions if we are returning them
        if fn_type and not (ret_type and base_ret == ast.types.Stdlib.Function):
            partial = ast.CallExpr(
                ast.IdExpr(fn_type.ast.name),
                items=[ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)],
            )
            node.expr = self.visit_expr(partial)

        assert node.expr.type
        if base_ret.is_runtime and node.expr.type.literal:
            node.expr.type = node.expr.type.literal.runtime_type
        if is_async:
            utils.unify(
                self.ctx,
                base_ret,
                utils.instantiate(
                    self.ctx,
                    utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Coroutine),
                    [node.expr.type],
                ),
            )
        elif self.ctx.base.infer_return_type:
            if not any(stmt is node for stmt, _ in self.ctx.base.return_statements):
                self.ctx.base.return_statements.append((node, bare))
        else:
            utils.unify(self.ctx, base_ret, node.expr.type)
        if not was_realizable and node.expr.type.can_realize():
            self.ctx.changed_nodes += 1

    if self.ctx.block_level == 0:
        # If we are not within conditional block, ignore later statements in this function.
        # Useful with static if statements.
        self.ctx.return_early = True

    if not self.ctx.base.infer_return_type and (node.expr is None or node.expr.done):
        node.done = True
    return node


def typecheck_yield(self: TypeVisitor, node: ast.YieldStmt) -> ast.Stmt:
    """Typecheck yield statements. Empty yields assume `NoneType`."""
    if not self.ctx.in_function:
        raise TypecheckError(node, "'yield' outside function")

    assert self.ctx.base.return_type and self.ctx.base.func
    expression: ast.Expr = (
        node.expr
        if node.expr is not None
        else ast.CallExpr(ast.IdExpr(ast.types.Stdlib.NoneType))
    )
    node.expr = self.visit_expr(expression)
    assert node.expr.type
    self.ctx.base.return_type |= utils.instantiate(
        self.ctx,
        utils.get_stdlib_type(
            self.ctx,
            Stdlib.AsyncGenerator if self.ctx.base.func.async_ else Stdlib.Generator,
        ),
        [node.expr.type],
    )
    if node.expr.done:
        node.done = True
    return node


def typecheck_yieldfrom(self: TypeVisitor, node: ast.YieldFromStmt) -> ast.Stmt:
    """
    Transform `yield from` statements.
    @example
    `yield from a` -> `for var in a: yield var`
    """
    var = utils.get_temporary_var(self.ctx, "yield")
    result = ast.ForStmt(ast.IdExpr(var), iter=node.expr, suite=ast.YieldStmt(expr=ast.IdExpr(var)))
    return self.visit_stmt(result)


def typecheck_global(_: TypeVisitor, node: ast.GlobalStmt) -> ast.Stmt:
    """
    Handled in scoping stage. Remove these upon completion.
    """
    return ast.SuiteStmt()


def typecheck_function(self: TypeVisitor, node: ast.FunctionStmt) -> ast.Stmt:
    """
    Parse a function stub and create a corresponding generic function type.
    Also realize built-ins and extern C functions.
    """
    from . import TypeVisitor

    if node.has(ast.Attr.Python):
        # Handle Python block
        first = node.suite.first_in_block()
        assert first is not None
        return transform_python_definition(self, node.name, node.items, node.ret, first)

    original_statement = node.clone(clean=True)
    assert isinstance(original_statement, ast.FunctionStmt)

    # Parse attributes
    has_decorators = False
    decorators: list[ast.Expr | None] = []
    for idx in range(len(node.decorators) - 1, -1, -1):
        decorator = node.decorators[idx]
        decorators.append(decorator)
        is_attr, attr_name, attr_realized_name = get_decorator(self, decorator)
        if attr_name:
            if attr_name == ast.types.mangle("std.internal.attributes", func="test"):
                node.set(ast.Attr.Test)
            elif attr_name == ast.types.mangle("std.internal.attributes", func="export"):
                node.set(ast.Attr.Export)
            elif attr_name == ast.types.mangle(func=Stdlib.Overload):
                # TODO: handle static inherits and auto-generated cases
                node.set(ast.Attr.Overload)
            empty_fn_attrs: dict[str, str] = {}
            fn_attrs = node.get(ast.Attr.FunctionAttributes, dict[str, str], empty_fn_attrs)
            if fn_attrs is None:
                fn_attrs = empty_fn_attrs
            if not fn_attrs:
                node.set(ast.Attr.FunctionAttributes, fn_attrs)
            fn_attrs[attr_name] = attr_realized_name
            attr_fn = utils.get_function(self.ctx, attr_name)
            if attr_fn and attr_fn.ast:
                if attr_fn.ast.has(ast.Attr.Export):
                    node.set(ast.Attr.Export)
                if attr_fn.ast.has(ast.Attr.ForceRealize):
                    node.set(ast.Attr.ForceRealize)
                if inherited_attrs := attr_fn.ast.get(ast.Attr.FunctionAttributes, dict[str, str]):
                    fn_attrs.update(inherited_attrs)
            # remove it from further consideration
            if is_attr:
                decorators[-1] = None  # ignore it later on
        if not is_attr:
            has_decorators = True

    is_class_member = self.ctx.in_class
    decorated_method = is_class_member and has_decorators
    deduced_class: cache.ClassData | None = None
    if is_class_member and node.name == "__init__":
        candidate = utils.get_class(self.ctx, self.ctx.base.name)
        if candidate and candidate.ast and candidate.ast.has(ast.Attr.ClassDeduce):
            root = candidate.methods.get("__init__")
            if root and utils.get_overloads(self.ctx, root):
                raise TypecheckError(
                    node,
                    f"class '{utils.get_user_facing_name(self.ctx, self.ctx.base.name)}' "
                    "with deduced fields must have a single __init__",
                )
            deduced_class = candidate

    def deduced_capture_type(name: str) -> ast.types.Type | None:
        if deduced_class is not None and name.startswith("$"):
            if capture := self.ctx.find_at(name[1:], self.ctx.time):
                return capture.type
        return None

    if node.has(ast.Attr.ForceRealize) and (not self.ctx.is_global or is_class_member):
        raise TypecheckError(node, "builtin function must be a top-level statement")

    # All overloads share the same canonical name except for the number at the
    # end (e.g., `foo.1:0`, `foo.1:1` etc.)
    root_name = ""
    current_base = self.ctx.base
    if is_class_member:
        # Case 1: method overload
        current_class = utils.get_class(self.ctx, current_base.name)
        assert current_class
        root_name = current_class.methods.get(node.name, "")
        # TODO: handle static inherits and auto-generated cases
        if not root_name and node.has(ast.Attr.Overload):
            utils.warning(
                f"function '{node.name}' marked with unnecessary @overload",
                self.ctx.node_stack[-1].info,
            )
    elif node.has(ast.Attr.Overload):
        # Case 2: function overload
        existing = self.ctx.find_at(node.name, self.ctx.time)
        if (
            existing
            and existing.func
            and existing.module == self.ctx.module_name
            and existing.base == self.ctx.base_name
        ):
            root_name = existing.canonical
    if not root_name:
        root_name = self.ctx.generate_canonical_name(node.name, True, is_class_member)
    # Append overload number to the name
    canonical = root_name
    self.ctx.cache.overloads.setdefault(root_name, [])
    canonical += f":{len(utils.get_overloads(self.ctx, root_name))}"
    # The original gets a private name so only the wrapper participates in dispatch.
    if decorated_method:
        canonical += ".decorated"
    self.ctx.cache.reverse_identifier_lookup[canonical] = node.name

    if is_class_member:
        # Set the enclosing class name
        node.set(ast.Attr.ParentClass, current_base.name)
        # Add the method to the class' method list
        cls_data = utils.get_class(self.ctx, current_base.name)
        assert cls_data
        cls_data.methods[node.name] = root_name

    # Handle captures. Add additional argument to the function for every capture.
    # Make sure to account for **kwargs if present
    if bindings := node.get(ast.Attr.Bindings, Bindings):
        # Captured functions stay lexical aliases. Forward the hidden arguments
        # their calls need, including those of functions they capture in turn.
        pending = sorted(bindings.captures)
        while pending:
            name = pending.pop()
            if bindings.captures[name] is Bindings.Scope.Global:
                continue
            item = self.ctx.find_at(name, self.ctx.time)
            fn_c = item.type.func if item and not item.is_global() else None
            if not fn_c or not fn_c.ast:
                continue
            fn_bindings = fn_c.ast.get(ast.Attr.Bindings, Bindings)
            for param in fn_c.ast.items:
                capture = utils.get_unmangled_name(self.ctx, param.get_name_with_stars()[1])
                if not capture.startswith("$"):
                    continue
                capture = capture[1:]
                mode = bindings.captures.get(capture)
                if mode is not None and mode is Bindings.Scope.Global:
                    continue
                if (
                    capture == node.name
                    and self.ctx.in_function
                    and not has_decorators
                    and item is not None
                    and item.base == self.ctx.base_name
                    and all(p.get_name_with_stars()[1] != capture for p in node.items)
                ):
                    # The current function can supply its own name to a nested call.
                    bindings.local_renames[capture] = root_name
                    continue
                if capture in bindings.bindings and mode is None:
                    continue
                inherited = fn_bindings.captures.get(capture) if fn_bindings is not None else None
                if mode is None:
                    bindings.captures[capture] = (
                        inherited if inherited is not None else Bindings.Scope.Read
                    )
                    pending.append(capture)
                elif mode is Bindings.Scope.Read and inherited is Bindings.Scope.Nonlocal:
                    bindings.captures[capture] = inherited

        insert_idx = len(node.items)
        if node.items and node.items[-1].name.startswith("**"):
            insert_idx -= 1
        for captured_name, capture_type in sorted(bindings.captures.items(), key=lambda x: x[0]):
            if captured_name in bindings.local_renames:
                continue
            capture_arg = f"${captured_name}"
            captured_item = self.ctx.find_at(captured_name, self.ctx.time)
            if (
                captured_item is not None
                and capture_type is not Bindings.Scope.Global
                and not captured_item.is_global()
            ):
                parent_class_generic = (
                    self.ctx.bases[-1].is_type and self.ctx.bases[-1].name == captured_item.base
                )
                if captured_item.generic and parent_class_generic:
                    node.set(ast.Attr.Method)
                if not captured_item.generic or (
                    not captured_item.type.is_runtime and not parent_class_generic
                ):
                    if not captured_item.func:
                        if captured_item.is_type:
                            node.items.insert(
                                insert_idx,
                                ast.Param(capture_arg, type=ast.IdExpr(ast.types.Stdlib.Type)),
                            )
                        elif not captured_item.type.is_runtime:
                            type_name = captured_item.type.static_kind.literal_name()
                            node.items.insert(
                                insert_idx,
                                ast.Param(capture_arg, type=ast.IdExpr(type_name)),
                            )
                        elif capture_type is Bindings.Scope.Nonlocal:
                            node.items.insert(
                                insert_idx,
                                ast.Param(capture_arg, type=ast.IdExpr(ast.types.Stdlib.Capsule)),
                            )
                        else:
                            node.items.insert(insert_idx, ast.Param(capture_arg))
                        insert_idx += 1
                    else:
                        # Local function is captured. Just note its canonical name and add it to
                        # the context during realization.
                        bindings.local_renames[captured_name] = captured_item.canonical
                continue
            if (
                captured_name == node.name and has_decorators  # decorated recursive fns
            ) or captured_name in self.ctx.global_shadows:
                node.items.insert(insert_idx, ast.Param(capture_arg))
                insert_idx += 1

    original_params: list[ast.Param] = (
        [param.clone() for param in node.items] if decorated_method else []
    )
    original_return: ast.Expr | None = (
        node.ret.clone() if decorated_method and node.ret is not None else None
    )
    can_reuse_nested = (
        self.ctx.in_function
        and not has_decorators
        and not node.has(ast.Attr.Overload)
        and not node.has(ast.Attr.LLVM)
        and not node.name.startswith("%_lambda")
        and "." not in node.name
        and bool(node.info.file)
    )
    args: list[ast.Param] = []
    suite: ast.Stmt | None = None
    ret: ast.Expr | None = None
    explicits: list[ast.types.Generic] = []
    is_global = self.ctx.is_global

    with self.ctx.within_base(canonical):
        # Set up the base
        fn_base = self.ctx.base
        fn_base.func = node

        # Parse arguments and add them to the context
        for param in node.items:
            stars, var_name = param.get_name_with_stars()
            param_name = self.ctx.generate_canonical_name(var_name)

            # Mark as method if the first argument is self
            if is_class_member and node.has(ast.Attr.HasSelf) and param.name == "self":
                node.set(ast.Attr.Method)

            # Handle default values
            default: ast.Expr | None = param.default
            # Special case: all simple types and Nones are handled at call site
            # (as they are not mutable).
            match (default, param.type):
                case (None, _):
                    pass
                case (
                    ast.NoneExpr(),
                    ast.IdExpr(value="type" | "TypeTrait" | Stdlib.Type | Stdlib.TypeTrait),
                ):
                    # Special case: `arg: type = None` -> `arg: type = NoneType
                    default = ast.IdExpr(ast.types.Stdlib.NoneType)
                case (ast.NoneExpr(), _):
                    # Do nothing. NoneExpr will be handled later (we don't want it
                    # to be converted to Optional call yet.)
                    pass
                case (
                    (
                        ast.IntExpr()
                        | ast.BoolExpr()
                        | ast.FloatExpr()
                        | ast.IdExpr()
                        | ast.StringExpr()
                        | ast.UnaryExpr(expr=ast.IntExpr())
                    ),
                    _,
                ):
                    default = self.visit_expr(default)
                case _ if not param.is_value():
                    # Special case: generic defaults are evaluated as-is!
                    default = self.visit_expr(default) if default is not None else None
                case _:
                    assert default is not None
                    default_name = f".default.{canonical}.{param.name}"

                    # TODO: fix this, do not copy whole context, use substitute
                    new_context = copy.copy(self.ctx)
                    # The temporary C++ visitor owns a separate preamble.
                    new_context.preamble = ast.SuiteStmt()
                    new_context.bases.pop()
                    if is_class_member:
                        new_context.bases = new_context.bases[:1]
                    visitor = TypeVisitor(ctx=new_context)
                    if isinstance(default, ast.DictExpr) and isinstance(param.type, ast.IdExpr):
                        item = self.ctx.find_at(param.type.value, self.ctx.time)
                        if (
                            item
                            and utils.extract_type(self.ctx, item.type)
                            == ast.types.Stdlib.FixedDict
                        ):
                            default.expected_type = utils.get_stdlib_type(
                                self.ctx, ast.types.Stdlib.FixedDict
                            )
                    assignment = ast.AssignStmt(
                        ast.IdExpr(default_name),
                        rhs=default,
                        type_expr=None if param.is_value() else param.type,
                    )
                    if is_class_member:
                        # class variable; go to the global context
                        declaration = visitor.visit_stmt(ast.AssignStmt(ast.IdExpr(default_name)))
                        self.ctx.preamble.add(declaration)
                        utils.register_global(self.ctx, default_name)
                        assignment.set_update()
                    elif is_global:
                        utils.register_global(self.ctx, default_name)
                    self.ctx.prepend_stmts[-1].append(visitor.visit_stmt(assignment))
                    default_item = self.ctx[default_name]
                    # Default unbounds must be allowed to pass through
                    # to support cases such as `a = []`
                    for unbound in default_item.type.get_unbounds(False):
                        unbound.pass_through = True
                        node.set(ast.Attr.AllowPassThrough)
                    default = visitor.visit_expr(ast.IdExpr(default_name))
            args.append(
                ast.Param(
                    f"{'*' * stars}{param_name}",
                    type=param.type,
                    default=default,
                    status=param.status,
                    kind=param.kind,
                )
            )

            # Add generics & static types to the context
            if not param.is_value():
                promoted = (
                    deduced_class.deduced_init_generics.get(var_name)
                    if deduced_class is not None
                    else None
                )
                if promoted is not None:
                    generic_type = utils.extract_type(self.ctx, promoted).require_link
                    val_t: ast.types.Type = (
                        generic_type
                        if not generic_type.is_runtime
                        else utils.instantiate_type_var(self.ctx, generic_type)
                    )
                    self.ctx.add_item(var_name, param_name, val_t).generic = True
                    generalized = generic_type.generalize(self.ctx.typecheck_level)
                    explicits.append(
                        ast.types.Generic(
                            param_name, generalized, generic_type.id, generalized.static_kind
                        )
                    )
                    continue
                generic_type = utils.instantiate_unbound(self.ctx)
                type_id = generic_type.id
                generic_type.generic_name = var_name
                default_g: ast.Expr | None = (
                    self.visit_expr(param.default.clone()) if param.default else None
                )
                default_type: ast.types.Type | None = (
                    utils.extract_type(self.ctx, default_g) if default_g is not None else None
                )
                static_kind = ast.get_static_generic(param.type)
                if static_kind is not ast.types.Type.Behaviour.Runtime:
                    generic_item = self.ctx.add_item(var_name, param_name, generic_type)
                    generic_item.generic = True
                    generic_type._static_kind = static_kind
                    if default_type:
                        generic_type.default_type = default_type
                else:
                    match param.type:
                        case ast.InstantiateExpr(
                            expr=ast.IdExpr(value=ast.types.Stdlib.TypeTrait),
                            items=[type_expr, *_],
                        ):
                            # Parse TraitVar
                            trait_expr = self.visit_expr(
                                type_expr, enforce_type=True, simple_types=True
                            )
                            trait_type = utils.extract_type(self.ctx, trait_expr)
                            t_link = trait_type.link
                            generic_type.trait = (
                                t_link.trait
                                if t_link and t_link.trait
                                else ast.types.TypeTrait(trait_type, cache=self.ctx.cache)
                            )
                    generic_item = self.ctx.add_item(
                        var_name, param_name, utils.instantiate_type_var(self.ctx, generic_type)
                    )
                    generic_item.generic = True
                    if default_type:
                        generic_type.default_type = default_type
                if capture_type := deduced_capture_type(var_name):
                    generic_type |= utils.extract_type(self.ctx, capture_type)
                generalized = generic_type.generalize(self.ctx.typecheck_level)
                var_name = var_name.removeprefix("$")
                explicits.append(
                    ast.types.Generic(param_name, generalized, type_id, generalized.static_kind)
                )

        # Prepare list of all generic types
        parent_class: ast.types.Class | None = None
        if is_class_member and node.has(ast.Attr.Method):
            # Get class generics (e.g., T for `class Cls[T]: def foo:`)
            parent_cls_name = node.get(ast.Attr.ParentClass, str)
            assert parent_cls_name
            parent_item = self.ctx[parent_cls_name]
            parent_class = utils.extract_class_type(self.ctx, parent_item.type)
        # Add function generics
        generic_types: list[ast.types.Type] = []
        for explicit in explicits:
            generic_types.append(utils.extract_type(self.ctx, explicit.name))

        # Handle function arguments
        # Base type: `Function[[args,...], ret]`
        base_type = get_func_type_base(self, len(node.items) - len(explicits))
        with self.ctx.substitute("typecheck_level", self.ctx.typecheck_level + 1):
            # Parse arguments to the context. Needs to be done after adding generics
            # to support cases like `foo(a: T, T: type)`
            for arg in args:
                arg.type = (
                    self.visit_expr(arg.type, enforce_type=True, simple_types=True)
                    if arg.type
                    else None
                )

            # Unify base type generics with argument types. Add non-generic arguments to the
            # context. Delayed to prevent cases like `def foo(a, b=a)`
            arg_tuple = base_type[0].require_cls
            arg_idx = 0
            for param_idx, param in enumerate(node.items):
                if not param.is_value():
                    continue
                arg_generic = arg_tuple[arg_idx]
                name = param.get_name_with_stars()[1]
                promoted_v = (
                    deduced_class.deduced_init_generics.get(name)
                    if deduced_class is not None
                    else None
                )
                if promoted_v is not None:
                    arg_generic |= utils.extract_type(self.ctx, promoted_v)
                elif capture_type := deduced_capture_type(name):
                    arg_generic |= utils.get_underlying_static_type(self.ctx, capture_type)
                elif param.type is None:
                    generic_types.append(arg_generic)
                elif param.name.startswith("*"):
                    # Special case: `*args: type` and `**kwargs: type`. Do not add this type to the
                    # signature (as the real type is `tuple[type, ...]`); it will be used during
                    # call typechecking
                    generic_types.append(arg_generic)
                else:
                    assert args[param_idx].type is not None
                    arg_generic |= utils.extract_type(self.ctx, args[param_idx].type)
                arg_idx += 1

            # Parse the return type
            ret = self.visit_expr(node.ret, enforce_type=True, simple_types=True) if node.ret else None
            ret_type = base_type[1]
            if ret is not None:
                # Fix for functions returning Literal types
                return_static_kind = ast.get_static_generic(ret)
                if return_static_kind is not ast.types.Type.Behaviour.Runtime:
                    base_type.generics[1].static_kind = return_static_kind
                ret_type |= utils.extract_type(self.ctx, ret)
            else:
                ret_type |= utils.instantiate_unbound(self.ctx)
                generic_types.append(ret_type)

        # Generalize generics and remove them from the context
        # Callable factory constraints can link a method generic to a class generic
        # (defaultdict.__new__). Generalizing the method must not mutate that outer slot.
        parent_generics: set[int] = (
            {u.id for u in parent_class.get_unbounds(True)} if parent_class is not None else set()
        )
        for generic_type in generic_types:
            for unbound in generic_type.get_unbounds(False):
                if (link := unbound.unbound) and link.id not in parent_generics:
                    link.kind = ast.types.Link.Kind.Generic

        # Parse function body
        if not node.has(ast.Attr.Internal) and not node.has(ast.Attr.C):
            if node.has(ast.Attr.LLVM):
                code = node.suite.first_in_block()
                assert code
                suite = transform_llvm_definition(self, code)
            elif not can_reuse_nested:
                suite = node.suite.clone()
    node.set(ast.Attr.Module, self.ctx.module.path)

    nested_reuse_key = ""
    if can_reuse_nested:
        nested_reuse_key = unique_function_signature(
            self.ctx, node, root_name, args, explicits, base_type
        )
        can_reuse_nested = bool(nested_reuse_key)
        if can_reuse_nested:
            if existing_canonical := self.ctx.cache.nested_functions.get(nested_reuse_key):
                existing_fn = self.ctx.cache.functions[existing_canonical]
                assert existing_fn.type and existing_fn.ast
                self.ctx.add_item(node.name, existing_fn.root_name, existing_fn.type)
                self.ctx.add_item(existing_canonical, existing_canonical, existing_fn.type)
                return existing_fn.ast
        if suite is None and not node.has(ast.Attr.Internal) and not node.has(ast.Attr.C):
            suite = node.suite.clone()

    # Make function AST and cache it for later realization
    fn_ast = ast.FunctionStmt(
        canonical, ret=ret, items=args, suite=suite, async_=node.async_, done=True
    )
    fn_ast.attributes = node.attributes.copy()
    prepare_call_layout(self.ctx, fn_ast)
    fn_data = cache.FunctionData(
        module=self.ctx.module_path,
        root_name=root_name,
        ast=fn_ast,
        orig_ast=original_statement,
        is_toplevel=not self.ctx.module_name and self.ctx.is_global,
    )
    self.ctx.cache.functions[canonical] = fn_data
    parent_class = None
    if parent_name := node.get(ast.Attr.ParentClass, str):
        parent_class = utils.extract_class_type(self.ctx, parent_name)

    # Construct the type
    fn_type = ast.types.Function(
        base=base_type, ast=fn_ast, func_generics=explicits, info=self.ctx.node_stack[-1].info
    )
    if is_class_member and node.has(ast.Attr.Method):
        fn_type.func_parent = parent_class
    fn_type = fn_type.generalize(self.ctx.typecheck_level).require_func
    fn_data.type = fn_type
    overloads = self.ctx.cache.overloads[root_name]
    if root_name == Stdlib.Tuple + ".__new__":
        insert_idx = len(overloads)
        for idx, overload_name in enumerate(overloads):
            overload = utils.get_function(self.ctx, overload_name)
            if (
                overload
                and overload.type
                and len(fn_type.func_generics) < len(overload.type.func_generics)
            ):
                insert_idx = idx
                break
        overloads.insert(insert_idx, canonical)
    elif not decorated_method:
        overloads.append(canonical)
    if not decorated_method:
        self.ctx.add_item(node.name, root_name, fn_type)
    self.ctx.add_item(canonical, canonical, fn_type)
    if not decorated_method and (node.has(ast.Attr.Overload) or is_class_member):
        self.ctx.remove(node.name)  # first overload will handle it!

    if can_reuse_nested:
        self.ctx.cache.nested_functions[nested_reuse_key] = canonical

    # Ensure that functions with @C, @force_realize, and @export attributes can be realized
    if (
        node.has(ast.Attr.ForceRealize)
        or node.has(ast.Attr.Export)
        or (node.has(ast.Attr.C) and not node.has(ast.Attr.CVarArg))
    ) and not fn_type.can_realize():
        raise TypecheckError(node, "builtin, exported and external functions cannot be generic")

    # Expression to be used if function binding is modified by captures or decorators
    final: ast.Expr | None = None
    # Parse remaining decorators
    for decorator in decorators:
        if decorator is not None:
            # Replace each decorator with `decorator(finalExpr)` in the reverse order
            if final is not None:
                final = ast.CallExpr(decorator, items=[final])
            else:
                e = ast.IdExpr(canonical)
                e.set(ast.Attr.ExprDoNotRealize)
                final = ast.CallExpr(decorator, items=[e])
    if final is not None:
        assign_lhs = ast.IdExpr(node.name)
        assign = ast.AssignStmt(assign_lhs, rhs=final)
        if is_class_member:  # class method decorator
            # TODO: fix this, do not copy whole context, use substitute
            new_context = copy.copy(self.ctx)
            new_context.bases.pop()
            new_context.bases = new_context.bases[:1]  # go to global context
            visitor = TypeVisitor(ctx=new_context)
            decorated_name = self.ctx.generate_canonical_name(node.name)
            declaration = visitor.visit_stmt(ast.AssignStmt(ast.IdExpr(decorated_name)))
            self.ctx.preamble.add(declaration)
            utils.register_global(self.ctx, decorated_name)
            assign.set_update()
            assign_lhs.value = decorated_name
            has_self = bool(
                not node.has(ast.Attr.StaticMethod)
                and original_params
                and original_params[0].name == "self"
                and isinstance((self_type := original_params[0].type), ast.IdExpr)
                and self_type.value == "Self"
            )
            call_args: list[ast.CallExpr.Arg] = []
            for arg in original_params:
                stars, name = arg.get_name_with_stars()
                # A decorated method must infer Self.
                if has_self and arg.is_generic() and name == "Self":
                    continue
                value = ast.IdExpr(name)
                if stars == 2:
                    call_args.append(ast.CallExpr.Arg(ast.KeywordStarExpr(expr=value)))
                elif stars == 1:
                    call_args.append(ast.CallExpr.Arg(ast.StarExpr(value)))
                elif arg.kind is ast.Param.Kind.KeywordOnly:
                    call_args.append(ast.CallExpr.Arg(value, name=name))
                else:
                    call_args.append(ast.CallExpr.Arg(value))
            wrapper_fn: ast.Stmt = ast.FunctionStmt(
                node.name,
                ret=original_return,
                items=original_params,
                suite=ast.ReturnStmt(expr=ast.CallExpr(ast.IdExpr(decorated_name), call_args)),
                async_=node.async_,
            )
            for attr in (
                ast.Attr.HasSelf,
                ast.Attr.Method,
                ast.Attr.StaticMethod,
                ast.Attr.Property,
            ):
                if node.has(attr):
                    wrapper_fn.set(attr)
            wrapper_fn = self.visit_stmt(wrapper_fn)
            assign_stmt = self.visit_stmt(assign)
            return ast.SuiteStmt(fn_ast, ast.SuiteStmt(assign_stmt, wrapper_fn))
        assign_stmt = self.visit_stmt(assign)
        return ast.SuiteStmt(fn_ast, assign_stmt)
    return fn_ast


def transform_python_definition(
    self: TypeVisitor,
    name: str,
    args: list[ast.Param],
    ret: ast.Expr | None,
    code_stmt: ast.Stmt,
) -> ast.Stmt:
    """
    Transform Python code blocks.
    @example
    ```@python
    def foo(x: int, y) -> int:
    [code]
    ``` -> ```
    pyobj._exec("def foo(x, y): [code]")
    from python import __main__.foo(int, _) -> int
    ```
    """

    assert isinstance(code_stmt, ast.ExprStmt) and isinstance(code_stmt.expr, ast.StringExpr), (
        "invalid Python definition"
    )

    code = code_stmt.expr.value
    python_args = [arg.name for arg in args]
    code = f"def {name}({', '.join(python_args)}):\n{code}\n"
    imported_args = [arg.clone() for arg in args]
    transformed = ast.SuiteStmt(
        ast.ExprStmt(
            ast.CallExpr(
                ast.DotExpr(ast.IdExpr(Stdlib.PyObject), member="_exec"),
                items=[ast.StringExpr(code)],
            )
        ),
        ast.ImportStmt(
            ast.IdExpr("python"),
            ast.DotExpr(ast.IdExpr("__main__"), member=name),
            args=imported_args,
            ret=ret.clone() if ret is not None else ast.IdExpr(Stdlib.PyObject),
        ),
    )
    return self.visit_stmt(transformed)


def transform_llvm_definition(self: TypeVisitor, code_stmt: ast.Stmt) -> ast.Stmt:
    """
    Transform LLVM functions.
    @example
    ```@llvm
    def foo(x: int) -> float:
    [code]
    ``` -> ```
    def foo(x: int) -> float:
    StringExpr("[code]")
    SuiteStmt(referenced_types)
    ```
    As LLVM code can reference types and static expressions in `{=expr}` blocks,
    all block expression will be stored in the `referenced_types` suite.
    "[code]" is transformed accordingly: each `{=expr}` block will
    be replaced with `{}` so that @c fmt::format can fill the gaps.
    Note that any brace (`{` or `}`) that is not part of a block is
    escaped (e.g. `{` -> `{{` and `}` -> `}}`) so that @c fmt::format can process them.
    """

    assert isinstance(code_stmt, ast.ExprStmt) and isinstance(code_stmt.expr, ast.StringExpr), (
        "invalid LLVM definition"
    )

    def escape_braces(value: str, start: int, count: int) -> str:
        return value[start : start + count].replace("{", "{{").replace("}", "}}")

    code = code_stmt.expr.value
    # Remove docstring (if any)
    start = 0
    while start < len(code) and code[start].isspace():
        start += 1
    if code[start:].startswith('"""'):
        start += 3
        found = False
        while start < len(code) - 2:
            if code[start : start + 3] == '"""':
                found = True
                start += 3
                break
            start += 1
        if found:
            code = code[start:]

    items: list[ast.Stmt] = []
    final_code = ""

    # Parse LLVM code and look for expression blocks that start with `{=`
    brace_count, brace_start = 0, 0
    idx = 0

    chars = list(code)  # so that we can modify it
    while idx < len(chars):
        if idx < len(chars) - 1 and chars[idx] == "\\" and chars[idx + 1] == "\n":
            chars[idx] = " "
            chars[idx + 1] = " "
        if idx < len(chars) - 1 and chars[idx] == "{" and chars[idx + 1] == "=":
            if brace_start <= idx:
                final_code += escape_braces("".join(chars), brace_start, idx - brace_start) + "{"
            if brace_count == 0:
                brace_start = idx + 2
                brace_count += 1
            else:
                raise TypecheckError(code_stmt, "invalid LLVM code")
        elif brace_count and chars[idx] == "}":
            brace_count -= 1
            expr_code = "".join(chars[brace_start:idx])
            offset = self.ctx.node_stack[-1].info
            offset.col += idx

            parsed = self.ctx.cache.parse_expr(expr_code)
            parsed.info = offset
            items.append(ast.ExprStmt(parsed))
            brace_start = idx + 1
            final_code += "}"
        idx += 1
    if brace_count:
        raise TypecheckError(code_stmt, "invalid LLVM code")
    if brace_start != len(chars):
        final_code += escape_braces("".join(chars), brace_start, len(chars) - brace_start)
    items.insert(0, ast.ExprStmt(ast.StringExpr(final_code)))
    return ast.SuiteStmt(items)


def get_decorator(self: TypeVisitor, expression: ast.Expr) -> tuple[bool, str, str]:
    """
    Fetch a decorator canonical name. The first pair member indicates if a decorator is
    actually an attribute (a function with `@__attribute__`).
    """

    decorator = self.visit_expr(expression.clone())
    decorator = utils.get_head_expr(decorator)

    identifier: ast.IdExpr | None = None
    match decorator:
        case ast.CallExpr(expr=expr) if isinstance(expr, ast.IdExpr):
            identifier = expr
        case ast.IdExpr() as expr:
            identifier = expr
        case _:
            identifier = None
    if identifier is not None:
        item = self.ctx.find_at(identifier.value, self.ctx.time)
        if item and item.func:
            fn_name = item.func.func_name
            fn_data = utils.get_function(self.ctx, fn_name)
            if not fn_data:
                if (overloads := self.ctx.cache.overloads.get(fn_name)) and len(overloads) == 1:
                    fn_data = utils.get_function(self.ctx, overloads[0])

            if fn_data and fn_data.ast:
                # Special case: Id to Call
                if fn_data.ast.has(ast.Attr.Attribute) and isinstance(decorator, ast.IdExpr):
                    decorator = self.visit_expr(ast.CallExpr(decorator))
                return (
                    fn_data.ast.has(ast.Attr.Attribute),
                    fn_name,
                    identifier.value if decorator.done else "",
                )
    return False, "", ""


def get_func_type_base(self: TypeVisitor, arg_count: int) -> ast.types.Class:
    """Generate and return `Function[tuple[args...], ret]` type"""

    base = utils.instantiate(
        self.ctx, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Function)
    ).require_cls
    base.generics[0].type |= utils.instantiate(
        self.ctx, classes.generate_tuple(self.ctx, arg_count, False)
    )
    return base


def unique_function_signature(
    ctx: TypeContext,
    stmt: ast.FunctionStmt,
    root_name: str,
    args: list[ast.Param],
    explicits: list[ast.types.Generic],
    base_type: ast.types.Class,
) -> str:
    valid = True
    link_ids: dict[int, int] = {}

    def norm_type(t: ast.types.Type | None, parts: list[str]):
        nonlocal valid
        if t is None:
            parts.append("!")
            return
        t = t.follow()
        if link := t.link:
            if link.kind is ast.types.Link.Kind.Unbound:
                valid = False
                return
            if link.id not in link_ids:
                link_ids[link.id] = len(link_ids)
            parts.append(f"#{link_ids[link.id]},{int(link.static_kind.value)}")
            if link.trait is not None:
                parts.append(":")
                norm_type(link.trait, parts)
            if link.default_type is not None:
                parts.append("=")
                norm_type(link.default_type, parts)
        elif lit := t.literal:
            parts.append(lit.realized_name())
        elif cls := t.cls:
            parts.append(cls.name)
            parts.append("[")
            for g in cls.generics:
                norm_type(g.type, parts)
                parts.append(",")
            if fn := cls.func:
                parts.append(";")
                if fn.ast is not None:
                    parts.append(fn.ast.name)
                parts.append(";")
                for g in fn.func_generics:
                    norm_type(g.type, parts)
                    parts.append(",")
                if fn.func_parent is not None:
                    parts.append("@")
                    norm_type(fn.func_parent, parts)
            parts.append("]")

    si = stmt.info
    parts: list[str] = [
        f"{ctx.module_name}|{ctx.base_name}|{si.file}:{si.line}:{si.col}:{si.end_line}:{si.end_col}"
    ]
    if fa := stmt.get(ast.Attr.FunctionAttributes, dict[str, str]):
        parts.append("|FA:")
        for k, v in sorted(fa.items()):
            parts.append(f"{k}={v};")
    if b := stmt.get(ast.Attr.Bindings, Bindings):
        if b.local_renames:
            parts.append("|LR:")
            for k, v in sorted(b.local_renames.items()):
                parts.append(f"{k}={'<self>' if v == root_name else v};")
    parts.append("|P:")
    for i, a in enumerate(args):
        parts.append(f"{stmt.items[i].name}:{int(a.status.value)}:{int(a.kind.value)}:")
        if dv := a.default:
            parts.append(str(dv))
            if dv.type is not None:
                parts.append(":")
                norm_type(dv.type, parts)
        parts.append(";")
    parts.append("|G:")
    for g in explicits:
        parts.append(f"{int(g.static_kind.value)}:")
        norm_type(g.type, parts)
        parts.append(";")
    parts.append("|T:")
    gen_base = base_type.generalize(ctx.typecheck_level)
    norm_type(gen_base, parts)
    return "".join(parts) if valid else ""
