# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING

from ... import ast
from ...ast.types import Stdlib
from ...bridge import Codon
from ...error import TypecheckError
from . import coerce, infer, narrowing, utils

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_range(_: TypeVisitor, node: ast.RangeExpr) -> ast.Expr:
    """
    Only allowed in @c MatchStmt
    """
    raise TypecheckError(node, "unexpected range expression")


def typecheck_ifexpr(self: TypeVisitor, node: ast.IfExpr) -> ast.Expr:
    """
    Typecheck if expressions. Evaluate static if blocks if possible.
        Also wrap conditional expressions to match each other. See @c wrapExpr for more
        details.

    Call `ready` and `notReady` depending whether the provided static expression can be
    evaluated or not.
    """
    node.cond.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
    node.cond = self.visit_expr(node.cond)
    assert node.cond.type and node.type

    # Static if evaluation
    if not node.cond.type.is_runtime:
        truth = utils.eval_static_true(node.cond.type)
        if truth is not None:
            selected: ast.Expr = node.ifexpr if truth else node.elsexpr
            if utils.has_side_effect(node.cond):
                selected = ast.StmtExpr([ast.ExprStmt(node.cond)], expr=selected)
            result = self.visit_expr(selected)
            assert result.type
            node.type |= result.type
            return result
        elif unbound := node.type.unbound:
            # determine later!
            unbound._static_kind = ast.types.Type.Behaviour.Int
        return node

    cf = narrowing.extract_condition_facts(self.ctx, node.cond)
    with narrowing.NarrowingScope(self.ctx) as scope:
        scope.enter(cf.on_true)
        node.ifexpr = self.visit_expr(node.ifexpr)
        after_if = scope.leave()

        scope.enter(cf.on_false)
        node.elsexpr = self.visit_expr(node.elsexpr)
        after_else = scope.leave()

        scope.commit(
            narrowing.merge_branch_narrowings(scope.base, after_if, False, after_else, False)
        )

    _, node.cond = coerce.wrap_expr(
        self.ctx, node.cond, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
    )
    for branch in (node.ifexpr, node.elsexpr):
        if branch.type and (literal := branch.type.literal):
            # Add wrappers and unify both sides
            branch.type = literal.runtime_type
    # Select the same nullable target as explicit returns, then coerce each branch once.
    assert node.ifexpr.type and node.elsexpr.type
    nullable = infer.join_nullable_types(self.ctx, node.ifexpr.type, node.elsexpr.type)
    _, node.elsexpr = coerce.wrap_expr(
        self.ctx,
        node.elsexpr,
        nullable if nullable is not None else node.ifexpr.type,
        allow_unwrap=False,
    )
    assert node.elsexpr.type
    _, node.ifexpr = coerce.wrap_expr(
        self.ctx,
        node.ifexpr,
        nullable if nullable is not None else node.elsexpr.type,
        allow_unwrap=False,
    )

    assert node.elsexpr.type and node.ifexpr.type
    # Types not compatible! Check if an union can be made
    if (
        node.ifexpr.type.unify(node.elsexpr.type, None) < 0
        and node.expected_type == ast.types.Stdlib.Union
    ):
        if not node.ifexpr.type.can_realize() or not node.elsexpr.type.can_realize():
            return node
        union_type = ast.InstantiateExpr(ast.IdExpr(ast.types.Stdlib.Union))
        union_type.items.append(ast.IdExpr(node.ifexpr.type.realized_name()))
        union_type.items.append(ast.IdExpr(node.elsexpr.type.realized_name()))
        node.ifexpr = self.visit_expr(ast.CallExpr(union_type, items=[node.ifexpr]))
        node.elsexpr = self.visit_expr(ast.CallExpr(union_type.clone(), items=[node.elsexpr]))
    assert node.ifexpr.type and node.elsexpr.type
    node.type |= node.ifexpr.type
    node.type |= node.elsexpr.type
    if node.cond.done and node.ifexpr.done and node.elsexpr.done:
        node.done = True
    return node


def typecheck_if(self: TypeVisitor, node: ast.IfStmt) -> ast.Stmt:
    """
    Typecheck if statements. Evaluate static if blocks if possible.
    See @c wrapExpr for more details.
    """

    node.cond.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
    node.cond = self.visit_expr(node.cond)

    # Static if evaluation
    assert node.cond.type
    if not node.cond.type.is_runtime:
        truth = utils.eval_static_true(node.cond.type)
        if truth is None:
            return node
        selected: ast.Stmt | None = (
            node.if_suite if truth else node.else_suite
        )
        if utils.has_side_effect(node.cond):
            selected = ast.SuiteStmt(ast.ExprStmt(node.cond), selected)
        # C++ transforms the selected null branch into a generated empty
        # suite after evaluating the condition.
        return self.visit_stmt(selected if selected is not None else ast.SuiteStmt())

    cf = narrowing.extract_condition_facts(self.ctx, node.cond)
    _, node.cond = coerce.wrap_expr(
        self.ctx, node.cond, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
    )
    with (
        narrowing.NarrowingScope(self.ctx) as scope,
        self.ctx.substitute("block_level", self.ctx.block_level + 1),
    ):
        scope.enter(cf.on_true)
        if isinstance(node.cond, ast.IdExpr) and node.cond.value == "std.typing.TYPE_CHECKING":
            with (
                self.ctx.substitute("type_only_imports", True),
                self.ctx.substitute("return_early", False),
            ):
                node.if_suite = (
                    ast.SuiteStmt.wrap(self.visit_stmt(node.if_suite)) if node.if_suite else None
                )
        else:
            node.if_suite = (
                ast.SuiteStmt.wrap(self.visit_stmt(node.if_suite)) if node.if_suite else None
            )
        after_if = scope.leave()

        scope.enter(cf.on_false)
        node.else_suite = (
            ast.SuiteStmt.wrap(self.visit_stmt(node.else_suite)) if node.else_suite else None
        )
        after_else = scope.leave()

        scope.commit(
            narrowing.merge_branch_narrowings(
                scope.base,
                after_if,
                narrowing.stmt_always_exits(node.if_suite),
                after_else,
                narrowing.stmt_always_exits(node.else_suite),
            ),
            node,
        )
    if (
        node.cond.done
        and (not node.if_suite or node.if_suite.done)
        and (not node.else_suite or node.else_suite.done)
    ):
        node.done = True
    return node


def typecheck_match(self: TypeVisitor, node: ast.MatchStmt) -> ast.Stmt:
    """
    Simplify match statement by transforming it into a series of conditional statements.
    @example
    ```match e:
    case pattern1: ...
    case pattern2 if guard: ...
    ...``` ->
    ```_match = e
    while True:  # used to simulate goto statement with break
    [pattern1 transformation]: (...; break)
    [pattern2 transformation]: if guard: (...; break)
    ...
    break  # exit the loop no matter what```
    The first pattern that matches the given expression will be used; other patterns
    will not be used (i.e., there is no fall-through). See @c transformPattern for
    pattern transformations
    """

    var = utils.get_temporary_var(self.ctx, "match")
    assignment = ast.AssignStmt(ast.IdExpr(var), rhs=node.expr.clone())
    assignment = self.visit_stmt(assignment)
    result = ast.SuiteStmt(assignment)
    for case in node.items:
        case_suite: ast.Stmt = ast.SuiteStmt(case.suite, ast.BreakStmt())
        if case.guard:
            case_suite = ast.IfStmt(case.guard, if_suite=ast.SuiteStmt(case_suite))
        result.add(typecheck_pattern(self, ast.IdExpr(var), case.pattern, case_suite))
    # Make sure to break even if there is no case _ to prevent infinite loop
    result.add(ast.BreakStmt())
    loop = ast.WhileStmt(ast.BoolExpr(True), suite=result)
    return self.visit_stmt(loop)


def typecheck_pattern(
    self: TypeVisitor, var: ast.Expr, pattern: ast.Expr, suite: ast.Stmt
) -> ast.Stmt:
    """
    Lower match patterns, evaluating each field or index only once.

    Transform a match pattern into a series of if statements.
    @example
    `case True`          -> `if isinstance(var, bool): if var == True`
    `case 1`             -> `if isinstance(var, "int"): if var == 1`
    `case 1...3`         -> ```if isinstance(var, "int"):
    if var >= 1: if var <= 3```
    `case (1, pat)`      -> ```if isinstance(var, "Tuple"): if static.len(var) == 2:
    if match(var[0], 1): if match(var[1], pat)```
    `case [1, *_, pat]` -> ```if isinstance(var, "List"): if len(var) >= 2:
    if match(var[0], 1): if match(var[-1], pat)```
    `case 1 or pat`      -> `if match(var, 1): if match(var, pat)`
    (note: pattern suite is cloned for each `or`)
    `case (x := pat)`    -> `(x := var; if match(var, pat))`
    `case x`             -> `(x := var)`
    (only when `x` is not '_')
    `case expr`          -> `if hasattr(typeof(var), "__match__"): if
    var.__match__(value)`
    (any expression that does not fit above patterns)
    """
    # Use stable identifiers for nested isinstance narrowing and evaluate each
    # field/index only once.
    if not isinstance(var, ast.IdExpr):
        tmp = utils.get_temporary_var(self.ctx, "match")
        return ast.SuiteStmt(
            ast.AssignStmt(ast.IdExpr(tmp), var),
            typecheck_pattern(self, ast.IdExpr(tmp), pattern, suite),
        )

    def instance(value: ast.Expr, typ: str) -> ast.Expr:
        # Convenience function to generate `isinstance(e, typ)` calls
        return ast.CallExpr(ast.IdExpr(Stdlib.IsInstance), [value.clone(), ast.IdExpr(typ)])

    # See the above examples for transformation details
    match pattern:
        case ast.NoneExpr():
            return ast.IfStmt(ast.BinaryExpr(var, "is", pattern), suite)
        # Bool and int patterns
        case ast.IntExpr() | ast.BoolExpr():
            typ = Stdlib.Bool if isinstance(pattern, ast.BoolExpr) else Stdlib.Int
            return ast.IfStmt(
                instance(var, typ), ast.IfStmt(ast.BinaryExpr(var, "==", pattern), suite)
            )
        # Range pattern
        case ast.RangeExpr(start=start, stop=stop):
            return ast.IfStmt(
                instance(var, Stdlib.Int),
                ast.IfStmt(
                    ast.BinaryExpr(var, ">=", start),
                    ast.IfStmt(ast.BinaryExpr(var.clone(), "<=", stop), suite),
                ),
            )
        case ast.TupleExpr(items=items):
            is_tuple = Codon.is_exact_type(pattern, ast.TupleExpr)
            wildcard, size = len(items), len(items)
            for idx, item in enumerate(items):
                if isinstance(item, ast.StarExpr):
                    if not (isinstance(item.expr, ast.IdExpr) and item.expr.value == "_"):
                        raise TypecheckError(item, "only *_ is supported in sequence patterns")
                # Keep ellipsis gaps and also accept the *_ spelling
                if isinstance(item, (ast.EllipsisExpr, ast.StarExpr)):
                    if wildcard != size:
                        raise TypecheckError(item, "multiple ellipses in a pattern")
                    wildcard = idx
            for idx in range(size - 1, wildcard, -1):
                suite = typecheck_pattern(
                    self, ast.IndexExpr(var.clone(), ast.IntExpr(idx - size)), items[idx], suite
                )
            for idx in range(wildcard - 1, -1, -1):
                suite = typecheck_pattern(
                    self, ast.IndexExpr(var.clone(), ast.IntExpr(idx)), items[idx], suite
                )
            length = ast.CallExpr(
                ast.IdExpr(
                    ast.types.mangle("std.internal.static", func="len") if is_tuple else "len"
                ),
                [var.clone()],
            )
            gap = wildcard != size
            return ast.IfStmt(
                instance(var, ast.types.Stdlib.Tuple if is_tuple else ast.types.Stdlib.List),
                ast.IfStmt(
                    ast.BinaryExpr(length, ">=" if gap else "==", ast.IntExpr(size - int(gap))),
                    suite,
                ),
            )
        case ast.BinaryExpr(op="|" | "||", lexpr=lexpr, rexpr=rexpr):
            return ast.SuiteStmt(
                typecheck_pattern(self, var.clone(), lexpr, suite.clone()),
                typecheck_pattern(self, var, rexpr, suite),
            )
        # Wildcard pattern
        case ast.IdExpr(value="_"):
            return suite
        case ast.IdExpr():
            return ast.SuiteStmt(ast.AssignStmt(pattern, var), suite)
        # Bound pattern
        # Bind aliases after the subpattern succeeds, within its narrowed scope.
        case ast.AssignExpr(var=avar, expr=aexpr):
            assert isinstance(avar, ast.IdExpr), (
                "only simple assignment expressions are supported"
            )
            return typecheck_pattern(
                self,
                var,
                aexpr,
                ast.SuiteStmt(ast.AssignStmt(avar, var.clone()), suite),
            )
        case ast.CallExpr(expr=cexpr, items=citems):
            head = self.visit_expr(cexpr.clone())
            # Never evaluate a function-call pattern.
            if not utils.is_type_expr(head):
                raise TypecheckError(pattern, "called match pattern must be a class")
            if not citems or any(arg.name for arg in citems):
                for arg in reversed(citems):
                    if not arg.name:
                        # Keyword/empty class patterns inspect the existing object. Preserve the
                        # existing value-pattern behavior for positional constructor expressions.
                        raise TypecheckError(arg.value, "expected a keyword class pattern")
                    attribute = utils.get_temporary_var(self.ctx, "match_attr")
                    suite = ast.IfStmt(
                        ast.CallExpr(
                            ast.IdExpr(Stdlib.HasAttr),
                            [var.clone(), ast.StringExpr(arg.name)],
                        ),
                        ast.TryStmt(
                            ast.AssignStmt(
                                ast.IdExpr(attribute), ast.DotExpr(var.clone(), arg.name)
                            ),
                            items=[
                                ast.TryStmt.Except(
                                    ast.IdExpr(
                                        ast.types.mangle(
                                            "std.internal.types.error", cls="AttributeError"
                                        )
                                    ),
                                    suite=ast.SuiteStmt(),
                                )
                            ],
                            else_suite=typecheck_pattern(
                                self, ast.IdExpr(attribute), arg.value, suite
                            ),
                        ),
                    )
                return ast.IfStmt(ast.CallExpr(ast.IdExpr(Stdlib.IsInstance), [var, head]), suite)

    pattern = self.visit_expr(pattern)
    # transform to check for pattern errors
    pattern = ast.CallExpr(ast.IdExpr(Stdlib.Ellipsis)) if isinstance(pattern, ast.EllipsisExpr) else pattern

    # Fallback (`__match__`) pattern
    has_match = ast.CallExpr(
        ast.IdExpr(Stdlib.HasAttr),
        items=[var.clone(), ast.StringExpr("__match__"), pattern.clone()],
    )
    match_call = ast.CallExpr(
        ast.DotExpr(var.clone(), "__match__"), items=[pattern.clone()]
    )
    same_type = ast.CallExpr(
        ast.IdExpr(Stdlib.IsInstance),
        items=[
            var.clone(),
            ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Type), items=[pattern.clone()]),
        ],
    )
    return ast.IfStmt(
        has_match,
        if_suite=ast.IfStmt(match_call, suite),
        else_suite=ast.IfStmt(
            same_type, if_suite=ast.IfStmt(ast.BinaryExpr(var, "==", pattern), suite.clone())
        ),
    )
