# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


import copy
from typing import TYPE_CHECKING, cast

from ... import ast, cache
from ...ast.types import Stdlib
from ...bridge import Codon, Tuple
from ...error import TypecheckError
from ..scope import Bindings
from . import infer, ops, utils
from .ctx import Item

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_assignexpr(self: TypeVisitor, node: ast.AssignExpr) -> ast.Expr:
    """
    Transform walrus (assignment) expression.
        @example
        `(expr := var)` -> `var = expr; var`
    """
    assignment = ast.AssignStmt(node.var.clone(), rhs=node.expr)
    assignment.attributes = copy.deepcopy(node.attributes)
    transformed = self.visit_expr(ast.StmtExpr(assignment, expr=node.var))
    return transformed


def typecheck_assign(self: TypeVisitor, node: ast.AssignStmt) -> ast.Stmt:
    """
    Transform assignments. Handle dominated assignments, forward declarations, static
    assignments and type/function aliases.
    See @c transformAssignment and @c unpackAssignments for more details.
    See @c wrapExpr for more examples.
    """

    if isinstance(node.lhs, (ast.TupleExpr, ast.ListExpr)):
        assert node.rhs is not None
        unpacked = unpack_assignment(self, node.lhs, Codon.unwrap(node.rhs))
        return self.visit_stmt(unpacked)

    must_update = node.is_update() or node.is_atomic_update()
    must_update = must_update or node.lhs.has(ast.Attr.ExprDominated)
    must_update = must_update or node.lhs.has(ast.Attr.ExprDominatedUsed)
    if (
        node.rhs is not None
        and isinstance(Codon.unwrap(node.rhs), ast.BinaryExpr)
        and cast(ast.BinaryExpr, Codon.unwrap(node.rhs)).in_place
    ):
        # Update case: a += b
        assert node.type_expr is None, f"invalid AssignStmt {node}"
        must_update = True

    result = transform_assignment(self, node, must_update)
    if node.lhs.has(ast.Attr.ExprDominatedUsed):
        # If this is dominated, set __used__ if needed
        node.lhs.erase(ast.Attr.ExprDominatedUsed)
        assert isinstance(node.lhs, ast.IdExpr), "dominated bad assignment"
        # A type declaration alone must not mark a binding initialized!
        if node.rhs:
            used_assign = ast.AssignStmt(
                ast.IdExpr(
                    f"{utils.get_unmangled_name(self.ctx, cast(ast.IdExpr, node.lhs).value)}{cache.VAR_USED_SUFFIX}"
                ),
                rhs=ast.BoolExpr(True),
                update=ast.AssignStmt.Mode.Update,
            )
            result = self.visit_stmt(ast.SuiteStmt(result, used_assign))
    return result


def typecheck_del(self: TypeVisitor, node: ast.DelStmt) -> ast.Stmt:
    """
    Transform deletions.
    @example
    `del a`    -> `a = type(a)()` and remove `a` from the context
    `del a[x]` -> `a.__delitem__(x)`
    """

    match node.expr:
        case ast.IndexExpr(expr=expr, index=index):
            call = ast.CallExpr(ast.DotExpr(expr, member="__delitem__"), items=[index])
            return ast.ExprStmt(self.visit_expr(call))
        case ast.IdExpr(value=name):
            # Assign `a` to `type(a)()` to mark it for deletion
            type_call = ast.CallExpr(
                ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Type), items=[node.expr.clone()])
            )
            assignment = ast.AssignStmt(node.expr, rhs=type_call, update=ast.AssignStmt.Mode.Update)
            result = self.visit_stmt(assignment)

            # Allow deletion *only* if the binding is dominated
            if not self.ctx.find_at(name):
                raise TypecheckError(node.expr, f"name '{name}' is not defined")
            # TODO: check if variable can be deleted (e.g., can you delete a variable in
            # outside scope?!)
            self.ctx.remove(name)
            self.ctx.remove(utils.get_unmangled_name(self.ctx, name))
            return result
        case _:
            raise TypecheckError(node, "cannot delete given expression")


def unpack_assignment(
    self: TypeVisitor, lhs: ast.Expr, rhs: ast.Expr, is_loop_target: bool = False
) -> ast.Stmt:
    """
    Unpack an assignment expression `lhs = rhs` into a list of simple assignment
    expressions (e.g., `a = b`, `a.x = b`, or `a[x] = b`).
    Handle Python unpacking rules.
    @example
    `(a, b) = c`     -> `a = c[0]; b = c[1]`
    `a, b = c`       -> `a = c[0]; b = c[1]`
    `[a, *x, b] = c` -> `a = c[0]; x = c[1:-1]; b = c[-1]`.
    Non-trivial right-hand expressions are first stored in a temporary variable.
    @example
    `a, b = c, d + foo()` -> `assign = (c, d + foo); a = assign[0]; b = assign[1]`.
    Each assignment is unpacked recursively to allow cases like `a, (b, c) = d`.
    Compiler-owned loop tuples can be read directly when their arity is known,
    preserving the field-read pattern used by loop optimizations.
    """
    if isinstance(lhs, ast.TupleExpr):
        left = list(cast(ast.TupleExpr, lhs).items)
    elif isinstance(lhs, ast.ListExpr):
        left = list(cast(ast.ListExpr, lhs).items)
    else:
        return ast.AssignStmt(lhs, rhs)

    # Prepare the right-side expression
    with self.ctx.substitute("node_stack", self.ctx.node_stack + [cast(ast.Node, rhs)]):
        block, assignments = ast.SuiteStmt(), ast.SuiteStmt()
        # Consume each nested unpacking source once, including generators
        has_star = any(isinstance(item, ast.StarExpr) for item in left)
        tmp = ast.IdExpr(utils.get_temporary_var(self.ctx, "assign"))
        known_shape = False
        if Codon.is_exact_type(rhs, ast.TupleExpr):
            rhs_items = cast(ast.TupleExpr, rhs).items
            known_shape = not any(isinstance(item, ast.StarExpr) for item in rhs_items) and (
                len(rhs_items) >= len(left) - 1 if has_star else len(rhs_items) == len(left)
            )
        direct = False
        if is_loop_target and rhs.type and rhs.type == ast.types.Stdlib.Tuple:
            count = len(utils.get_class_fields(self.ctx, rhs.type.require_cls))
            direct = count >= len(left) - 1 if has_star else count == len(left)
        if not direct:
            src: ast.Expr = rhs.clone()
            if not known_shape:
                src = ast.CallExpr(
                    ast.IdExpr(
                        ast.types.mangle(
                            "std.internal.types.collections.list", cls="List", func="_unpack"
                        )
                    ),
                    [
                        src,
                        cast(ast.Expr, ast.IntExpr(len(left) - int(has_star))),
                        cast(ast.Expr, ast.BoolExpr(has_star)),
                    ],
                )
            block.add(ast.AssignStmt(tmp, src))
            rhs = tmp
        starred_snapshot: ast.Stmt | None = None

        def add_assignment(target: ast.Expr, value: ast.Expr, starred: bool = False):
            nonlocal starred_snapshot
            if has_star:
                snapshot = ast.IdExpr(utils.get_temporary_var(self.ctx, "unpack"))
                extract = ast.AssignStmt(snapshot, value)
                if starred:
                    starred_snapshot = extract
                else:
                    block.add(extract)
                assignments.add(unpack_assignment(self, target, snapshot))
            else:
                block.add(unpack_assignment(self, target, value))

        # Process assignments until the fist StarExpr (if any)
        idx = 0
        while idx < len(left) and not isinstance(left[idx], ast.StarExpr):
            # Transformation: `leftSide_st = rhs[st]` where `st` is static integer
            # Recursively process the assignment because of cases like `(a, (b, c)) = d)`
            add_assignment(left[idx], ast.IndexExpr(rhs.clone(), ast.IntExpr(idx)))
            idx += 1
        # Process StarExpr (if any) and the assignments that follow it
        if idx < len(left):
            # StarExpr becomes SliceExpr (e.g., `b` in `(a, *b, c) = d` becomes
            # `list(d[1:-2])`)
            # this slice is either [st:] or [st:-lhs_len + st + 1]
            stop = None if idx + 1 == len(left) else ast.IntExpr(-len(left) + idx + 1)
            value = ast.CallExpr(
                ast.IdExpr(
                    ast.types.mangle(
                        "std.internal.types.collections.list", cls="List", func="_as_list"
                    )
                ),
                [ast.IndexExpr(rhs.clone(), ast.SliceExpr(ast.IntExpr(idx), stop))],
            )
            add_assignment(cast(ast.StarExpr, left[idx]).expr, value, True)
            idx += 1
            # Process remaining assignments. They will use negative indices (-1, -2 etc.)
            # because we do not know how big is StarExpr
            while idx < len(left):
                if isinstance(left[idx], ast.StarExpr):
                    raise TypecheckError(left[idx], "multiple starred expressions in assignment")
                add_assignment(
                    left[idx], ast.IndexExpr(rhs.clone(), ast.IntExpr(-(len(left) - idx)))
                )
                idx += 1
        if has_star:
            block.add(starred_snapshot)
            block.add(assignments)
        return block


def transform_assignment(
    self: TypeVisitor, stmt: ast.AssignStmt, must_exist: bool = False
) -> ast.Stmt:
    """
    Transform simple assignments.
    @example
    `a[x] = b`    -> `a.__setitem__(x, b)`
    `a.x = b`     -> @c AssignMemberStmt
    `a: type` = b -> @c AssignStmt
    `a = b`       -> @c AssignStmt or @c UpdateStmt (see below)
    """

    var: ast.IdExpr | None = None
    match stmt.lhs:
        case ast.IndexExpr(expr=expr, index=index):  # a[x] = b
            assert stmt.type_expr is None, "unexpected type annotation"
            result_stmt: ast.Stmt
            if (
                stmt.rhs is not None
                and isinstance(Codon.unwrap(stmt.rhs), ast.BinaryExpr)
                and must_exist
                and cast(ast.BinaryExpr, Codon.unwrap(stmt.rhs)).in_place
                and not isinstance(cast(ast.BinaryExpr, Codon.unwrap(stmt.rhs)).rexpr, ast.IdExpr)
            ):
                rhs_bin = cast(ast.BinaryExpr, Codon.unwrap(stmt.rhs))
                # Case: a[x] += b (inplace operator)
                name = utils.get_temporary_var(self.ctx, "assign")
                result_stmt = ast.SuiteStmt(
                    ast.AssignStmt(ast.IdExpr(name), rhs=index),
                    ast.ExprStmt(
                        ast.CallExpr(
                            ast.DotExpr(expr, member="__setitem__"),
                            items=[
                                cast(ast.Expr, ast.IdExpr(name)),
                                cast(
                                    ast.Expr,
                                    ast.BinaryExpr(
                                        ast.IndexExpr(expr.clone(), index=ast.IdExpr(name)),
                                        op=rhs_bin.op,
                                        rexpr=rhs_bin.rexpr,
                                        in_place=True,
                                    ),
                                ),
                            ],
                        )
                    ),
                )
            else:
                result_stmt = ast.ExprStmt(
                    ast.CallExpr(
                        ast.DotExpr(expr, member="__setitem__"),
                        items=[index, Codon.unwrap(stmt.rhs)],
                    )
                )
            return self.visit_stmt(result_stmt)
        case ast.DotExpr(expr=expr, member=member):  # a.x = b
            expr = self.visit_expr(expr, type_allowed=True)
            assert stmt.rhs
            rhs = self.visit_expr(Codon.unwrap(stmt.rhs))
            transformed = ast.AssignMemberStmt(
                expr, member=member, rhs=rhs, type_expr=stmt.type_expr
            )
            return self.visit_stmt(transformed)
        case ast.IdExpr():  # a (: T) = b
            var = cast(ast.IdExpr, stmt.lhs)
            # Never do undef checks on assignments!
            var.set(ast.Attr.ExprNoUndefCheck)
            # continues below...
        case _:
            raise TypecheckError(stmt, "cannot assign to given expression")

    assert var is not None
    var_u = Codon.unwrap(var)
    # Ensure that captured values are in a Capsule
    if self.ctx.in_function and stmt.rhs and not must_exist:
        base = self.ctx.base
        if base.func and (bindings := base.func.get(ast.Attr.Bindings, Bindings)):
            # TODO: C++ compat, do not do setdefault later
            binding = bindings.bindings.setdefault(var_u.value, Bindings.Binding())
            if binding.is_nonlocal:
                stmt.type_expr = (
                    cast(
                        ast.Expr,
                        ast.IndexExpr(
                            ast.IdExpr(ast.types.Stdlib.Capsule), index=Codon.unwrap(stmt.type_expr)
                        ),
                    )
                    if stmt.type_expr is not None
                    else cast(ast.Expr, ast.IdExpr(ast.types.Stdlib.Capsule))
                )

    is_thread_local = False
    type_expr = (
        self.visit_expr(Codon.unwrap(stmt.type_expr), enforce_type=True)
        if stmt.type_expr is not None
        else None
    )
    if type_expr and utils.extract_type(self.ctx, type_expr) == ast.types.Stdlib.ThreadLocal:
        is_thread_local = True
        if stmt.type_expr is not None and isinstance(Codon.unwrap(stmt.type_expr), ast.IndexExpr):
            type_expr = self.visit_expr(
                cast(ast.IndexExpr, Codon.unwrap(stmt.type_expr)).index, enforce_type=True
            )
        else:
            type_expr = None

    # Make sure that existing values that cannot be shadowed are only updated
    if must_exist:
        value = self.ctx.find_at(var_u.value, self.ctx.time)
        if not value:
            raise TypecheckError(
                var_u,
                f"local variable '{var_u.value}' referenced before assignment at {var_u.info}",
            )
        update = ast.AssignStmt(stmt.lhs, rhs=stmt.rhs, type_expr=type_expr)
        base = self.ctx.base
        if not base.is_type and base.func and base.func.has(ast.Attr.Atomic):
            update.set_atomic_update()
        else:
            update.set_update()
        return transform_update(self, update) or update  # delay on fail

    # Generate new canonical variable name for this assignment and add it to the context
    # Construct collection literals with their declared union storage (union_*_layout).
    if (
        type_expr
        and stmt.rhs is not None
        and isinstance(Codon.unwrap(stmt.rhs), (ast.ListExpr, ast.SetExpr, ast.DictExpr))
    ):
        stmt.rhs.expected_type = utils.extract_type(self.ctx, type_expr)
    stmt.rhs = (
        self.visit_expr(Codon.unwrap(stmt.rhs), type_allowed=True) if stmt.rhs is not None else None
    )
    stmt.type_expr = type_expr
    if var_u.value.endswith(cache.VAR_USED_SUFFIX):
        found = self.ctx[var_u.value.removesuffix(cache.VAR_USED_SUFFIX)]
        canonical = f"{found.canonical}{cache.VAR_USED_SUFFIX}"
    else:
        canonical = self.ctx.generate_canonical_name(var_u.value)
    lhs = ast.IdExpr(canonical)
    lhs.attributes.update(var_u.attributes)
    assignment = ast.AssignStmt(lhs, rhs=stmt.rhs, type_expr=stmt.type_expr)
    lhs.type = var_u.type or utils.instantiate_unbound(self.ctx, lhs.info)
    if is_thread_local:
        assignment.set_thread_local()

    base = self.ctx.base
    if (
        assignment.rhs is None
        and assignment.type_expr is None
        and self.ctx.find_at(ast.types.Stdlib.NoneType)
    ):
        # All declarations that are not handled are to be marked with NoneType later on
        # (useful for dangling declarations that are not initialized afterwards due to static check)
        link = lhs.type.link
        assert link
        link.default_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.NoneType)
        base.pending_defaults.setdefault(1, set()).add(lhs.type)
    if assignment.type_expr:
        ann_type = utils.extract_type(self.ctx, assignment.type_expr)
        utils.unify(
            self.ctx,
            lhs.type,
            utils.instantiate(self.ctx, ann_type, info=assignment.type_expr.info),
        )
    value = Item(
        canonical=canonical,
        base=self.ctx.base_name,
        module=self.ctx.module_name,
        typ=lhs.type,
        block_level=self.ctx.block_level,
        time=self.ctx.time,
        info=self.ctx.node_stack[-1].info,
    )
    self.ctx.add(var_u.value, value)
    self.ctx.add_always_visible(value)

    if assignment.rhs is not None:  # not a declaration
        # Inferred chain temporaries preserve compile-time comparison operands
        if stmt.has(ast.Attr.MaybeLiteral):
            if unbound := assignment.lhs.type.unbound:
                unbound._static_kind = assignment.rhs.type.static_kind
            assignment.set(ast.Attr.MaybeLiteral)
        # Check if we can wrap the expression (e.g., `a: float = 3` -> `a = float(3)`)
        can_wrap, wrapped_rhs = utils.wrap_expr(self.ctx, Codon.unwrap(assignment.rhs), lhs.type)
        assignment.rhs = wrapped_rhs
        if can_wrap and wrapped_rhs.type:
            utils.unify(self.ctx, lhs.type, wrapped_rhs.type)

        # Generalize non-variable types. That way we can support cases like:
        # `a = foo(x, ...); a(1); a('s')`
        if not value.is_var():
            value.type = value.type.generalize(self.ctx.typecheck_level - 1)
            # See capture_function_partial_proper_realize test
            lhs.type = value.type
            assignment.rhs.type = value.type

    # Mark declarations or generalized type/functions as done
    if (assignment.rhs is None or assignment.rhs.done) and lhs.type.can_realize():
        realized = infer.realize(self.ctx, lhs.type)
        if realized:
            # overwrite types to remove dangling unbounds with some partials...
            lhs.type = Codon.unwrap(realized)
            if assignment.rhs:
                assignment.rhs.type = Codon.unwrap(realized)
            assignment.done = True
    elif assignment.rhs and not value.is_var() and not value.type.has_unbounds(False):
        assignment.done = True

    # Register all toplevel variables as global in JIT mode
    # or if they are in imported module (not toplevel)
    is_global = (
        self.ctx.cache.options.jit
        and value.is_global()
        and (not value.generic)
        or canonical in {ast.types.Stdlib.Argv, ast.types.Stdlib.Argc}
        or (value.is_global() and value.module)
    )
    if is_global and value.is_var():
        utils.register_global(self.ctx, canonical)
        if self.ctx.cache.options.jit:
            imported_stdlib = utils.get_import_module(self.ctx, cache.STDLIB_IMPORT)
            imported_stdlib.ctx.add_toplevel(
                utils.get_unmangled_name(self.ctx, value.canonical), value
            )
    return assignment


def transform_update(self: TypeVisitor, stmt: ast.AssignStmt) -> ast.Stmt:
    """
    Transform binding updates. Special handling is done for atomic or in-place
    statements (e.g., `a += b`).
    See @c transformInplaceUpdate and @c wrapExpr for details.
    """

    stmt.lhs = self.visit_expr(stmt.lhs)

    # Check inplace updates
    in_place, replacement = transform_inplace_update(self, stmt)
    if in_place:
        return replacement or stmt

    stmt.rhs = self.visit_expr(stmt.rhs) if stmt.rhs else None
    stmt.type_expr = self.visit_expr(stmt.type_expr, enforce_type=True) if stmt.type_expr else None
    if stmt.type_expr:
        assert stmt.lhs.type
        utils.unify(
            self.ctx,
            stmt.lhs.type,
            utils.instantiate(
                self.ctx, utils.extract_type(self.ctx, stmt.type_expr), info=stmt.type_expr.info
            ),
        )

    # Annotation-only updates refine the hoisted variable's type, not its value.
    if not stmt.rhs:
        if infer.realize(self.ctx, stmt.lhs.type):
            stmt.done = True
        return stmt
    # Case: wrap expressions if needed (e.g. floats or optionals)
    can_wrap, stmt.rhs = utils.wrap_expr(self.ctx, stmt.rhs, stmt.lhs.type)
    if can_wrap:
        assert stmt.rhs.type and stmt.lhs.type
        utils.unify(self.ctx, stmt.rhs.type, stmt.lhs.type)
    if stmt.rhs.done and infer.realize(self.ctx, stmt.lhs.type):
        stmt.done = True
    return stmt


def typecheck_assignmember(self: TypeVisitor, node: ast.AssignMemberStmt) -> ast.Stmt:
    """
    Typecheck instance member assignments (e.g., `a.b = c`) and handle optional
    instances. Disallow tuple updates.
    @example
    `opt.foo = bar` -> `unwrap(opt).foo = wrap(bar)`
    See @c wrapExpr for more examples.
    """

    node.lhs = self.visit_expr(node.lhs)
    lhs_type_opt = utils.extract_type(self.ctx, node.lhs).cls
    if lhs_type_opt is None:
        return node  # delay
    lhs_type = Codon.unwrap(lhs_type_opt)

    from .classes import is_enum

    # enum_reassign_err: use the existing member globals, without a second
    # registry of enum names in the class cache.
    if is_enum(self.ctx, lhs_type) and not node.member.startswith("__"):
        var = utils.get_class(self.ctx, lhs_type).class_vars.get(node.member)
        if var and self.ctx[var].type == lhs_type.name:
            raise TypecheckError(node, f"cannot reassign enumeration member '{node.member}'")

    member = utils.find_member(self.ctx, lhs_type, node.member)
    # Case: property setters
    if member is None and (
        setters := utils.find_method(self.ctx, lhs_type, f"{cache.FN_SETTER_SUFFIX}{node.member}")
    ):
        setter_call = ast.CallExpr(ast.IdExpr(setters[0].func_name), items=[node.lhs, node.rhs])
        return self.visit_stmt(ast.ExprStmt(setter_call))

    # Case: class variables
    if member is None and (cls_data := utils.get_class(self.ctx, lhs_type)):
        if cls_var := cls_data.class_vars.get(node.member):
            rhs = self.visit_expr(node.rhs)
            assignment = ast.AssignStmt(
                ast.IdExpr(cls_var), rhs=rhs, update=ast.AssignStmt.Mode.Update
            )
            return self.visit_stmt(assignment)

    # Unwrap optional and look up there
    if member is None and lhs_type == ast.types.Stdlib.Optional:
        unwrapped = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), items=[node.lhs])
        assignment = ast.AssignMemberStmt(unwrapped, member=node.member, rhs=node.rhs)
        return self.visit_stmt(assignment)

    if member is None and lhs_type == Stdlib.PyObject:
        # Case: transform `pyobj.member = value` to `pyobj._setattr("member", value)`.
        # Mirrors the read path in @c getClassMember, deferring the attribute write to
        # CPython at runtime.
        return self.visit_stmt(
            ast.ExprStmt(
                ast.CallExpr(
                    ast.DotExpr(node.lhs, "_setattr"),
                    [cast(ast.Expr, ast.StringExpr(node.member)), node.rhs],
                )
            )
        )
    if member is None:
        # Case: __setattr__ support. Ensure that only Literal[str] arguments are accepted.
        static_name = utils.instantiate_unbound(self.ctx)
        static_name._static_kind = ast.types.Type.Behaviour.String
        value_type = utils.instantiate_unbound(self.ctx)
        setattr_method = utils.best_method(
            self.ctx,
            lhs_type,
            "__setattr__",
            [
                cast(ast.types.Type, lhs_type),
                cast(ast.types.Type, static_name),
                cast(ast.types.Type, value_type),
            ],
        )
        if (
            setattr_method
            and setattr_method.func_generics
            and utils.extract_func_generic(Codon.unwrap(setattr_method)).static_kind
            is ast.types.Type.Behaviour.String
        ):
            setattr_call = ast.CallExpr(
                ast.DotExpr(node.lhs, member="__setattr__"),
                items=[cast(ast.Expr, ast.StringExpr(node.member)), node.rhs],
            )
            return self.visit_stmt(ast.ExprStmt(setattr_call))

    if member is None:
        raise TypecheckError(node, f"'{lhs_type}' object has no attribute '{node.member}'")

    if lhs_type.is_tuple:
        # prevent tuple member assignment
        raise TypecheckError(node, "cannot modify tuple attributes")

    node.rhs = self.visit_expr(node.rhs)
    node.type_expr = (
        self.visit_expr(Codon.unwrap(node.type_expr), enforce_type=True) if node.type_expr else None
    )
    if node.type_expr:
        assert node.rhs.type
        type_expr_u = Codon.unwrap(node.type_expr)
        utils.unify(
            self.ctx,
            node.rhs.type,
            utils.instantiate(
                self.ctx, utils.extract_type(self.ctx, type_expr_u), info=type_expr_u.info
            ),
        )
    field_type = utils.instantiate_class_field(self.ctx, member, lhs_type)
    if not field_type.can_realize() and member.type_expr:
        with utils.with_class_generics(self.ctx, lhs_type):
            member_type = self.visit_expr(Codon.unwrap(member.type_expr).clone(clean=True))
        utils.unify(self.ctx, field_type, utils.extract_type(self.ctx, member_type))

    can_wrap, node.rhs = utils.wrap_expr(self.ctx, node.rhs, field_type)
    if not can_wrap:
        return node
    assert node.rhs.type
    utils.unify(self.ctx, node.rhs.type, field_type)
    if node.rhs.done:
        node.done = True
    return node


def transform_inplace_update(
    self: TypeVisitor, stmt: ast.AssignStmt
) -> Tuple[bool, ast.Stmt | None]:
    """
    Transform in-place and atomic updates.
    @example
    `a += b` -> `a.__iadd__(a, b)` if `__iadd__` exists
    Capsule operations:
    `a = b` -> a.val[0] = b
    `a += b` -> a.val[0] += b
    Atomic operations (when the needed magics are available):
    `a = b`         -> `type(a).__atomic_xchg__(__ptr__(a), b)`
    `a += b`        -> `type(a).__atomic_add__(__ptr__(a), b)`
    `a = min(a, b)` -> `type(a).__atomic_min__(__ptr__(a), b)` (same for `max`)
    @return a tuple indicating whether (1) the update statement can be replaced with an
    expression, and (2) the replacement expression.
    """

    def ok(res: ast.Stmt | None) -> Tuple[bool, ast.Stmt | None]:
        return True, res

    match (stmt.lhs, stmt.rhs):
        case (ast.CallExpr(expr=expr), _) if utils.is_function_expr(
            expr, ast.types.mangle(cls=Stdlib.Capsule, func="_get")
        ):
            # Case: capsule operations
            transformed = ast.AssignStmt(
                ast.IndexExpr(
                    ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Capsule, func="_ptr")),
                        items=[cast(ast.CallExpr, stmt.lhs).items[0].value],
                    ),
                    index=ast.IntExpr(0),
                ),
                rhs=stmt.rhs,
            )
            return ok(self.visit_stmt(transformed))
        case (_, binary) if (
            binary is not None
            and isinstance(Codon.unwrap(binary), ast.BinaryExpr)
            and cast(ast.BinaryExpr, Codon.unwrap(binary)).in_place
        ):
            bin_u = cast(ast.BinaryExpr, Codon.unwrap(binary))
            # Case: in-place updates (e.g., `a += b`).
            # They are stored as `Update(a, Binary(a + b, inPlace=true))`
            bin_u.lexpr, bin_u.rexpr = (
                self.visit_expr(bin_u.lexpr),
                self.visit_expr(bin_u.rexpr),
            )
            if bin_u.type is None:
                bin_u.type = utils.instantiate_unbound(self.ctx)
            if bin_u.lexpr.cls and bin_u.rexpr.cls:
                if replacement := ops.transform_binary_inplace_magic(
                    self, bin_u, stmt.is_atomic_update()
                ):
                    assert stmt.rhs and stmt.rhs.type and replacement.type
                    utils.unify(self.ctx, stmt.rhs.type, replacement.type)
                    transformed_expr = self.visit_stmt(ast.ExprStmt(replacement))
                    return ok(transformed_expr)
                if not stmt.is_atomic_update():
                    return False, None
                # If atomic, call normal magic and then use __atomic_xchg__ below.
            else:
                assert stmt.rhs and stmt.rhs.type and stmt.lhs.type
                # Delay
                utils.unify(self.ctx, stmt.rhs.type, utils.instantiate_unbound(self.ctx))
                utils.unify(self.ctx, stmt.lhs.type, stmt.rhs.type)
                return True, None
    lhs_type = utils.extract_type(self.ctx, stmt.lhs).cls
    match (stmt.lhs, stmt.rhs):
        case (
            ast.IdExpr(value=name),
            ast.CallExpr(
                expr=ast.IdExpr(value=fn_name),
                items=[first, other],
            ),
        ) if stmt.is_atomic_update() and fn_name in ("min", "max") and lhs_type is not None:
            lhs_u = Codon.unwrap(lhs_type)
            # Case: atomic min/max operations.
            # Note: check only `a = min(a, b)`; does NOT check `a = min(b, a)`
            first.value = self.visit_expr(first.value)
            if isinstance(first.value, ast.IdExpr) and cast(ast.IdExpr, first.value).value == name:
                # `type(a).__atomic_min__(__ptr__(a), b)`
                pointer = utils.instantiate(
                    self.ctx,
                    utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Ptr),
                    [lhs_u],
                    stmt.lhs.info,
                )
                other.value = self.visit_expr(other.value)
                rhs_type = utils.extract_type(self.ctx, other.value).cls
                if method := utils.best_method(
                    self.ctx,
                    lhs_u,
                    f"__atomic_{fn_name}__",
                    [cast(ast.types.Class | None, pointer), rhs_type],
                ):
                    transformed_mm = ast.ExprStmt(
                        ast.CallExpr(
                            ast.IdExpr(method.func_name),
                            items=[
                                ast.CallExpr.Arg(
                                    ast.CallExpr(ast.IdExpr(Stdlib.PtrOf), items=[stmt.lhs])
                                ),
                                other,
                            ],
                        )
                    )
                    return ok(self.visit_stmt(transformed_mm))
    # Case: atomic assignments
    if stmt.is_atomic_update() and lhs_type is not None and stmt.rhs is not None:
        lhs_u = Codon.unwrap(lhs_type)
        stmt.rhs = self.visit_expr(Codon.unwrap(stmt.rhs))
        assert stmt.rhs.type
        if rhs_type := stmt.rhs.type.cls:
            pointer = utils.instantiate(
                self.ctx,
                utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Ptr),
                [lhs_u],
                stmt.lhs.info,
            )
            # `type(a).__atomic_xchg__(__ptr__(a), b)`
            if method := utils.best_method(
                self.ctx,
                lhs_u,
                "__atomic_xchg__",
                [cast(ast.types.Class | None, pointer), rhs_type],
            ):
                transformed_at = ast.ExprStmt(
                    ast.CallExpr(
                        ast.IdExpr(method.func_name),
                        items=[
                            cast(
                                ast.Expr, ast.CallExpr(ast.IdExpr(Stdlib.PtrOf), items=[stmt.lhs])
                            ),
                            Codon.unwrap(stmt.rhs),
                        ],
                    )
                )
                return ok(self.visit_stmt(transformed_at))
    return False, None
