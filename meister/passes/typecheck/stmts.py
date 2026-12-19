# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING

from ... import ast, cache
from ...error import TypecheckError
from .. import scope
from . import narrowing, utils
from .ctx import StmtNarrowingEffect

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_stmt(self: TypeVisitor, node: ast.StmtExpr) -> ast.Expr:
    """Typecheck statement expressions."""

    assert node.type

    done = True
    statements: list[ast.Stmt] = []
    for stmt in node.items:
        transformed = self.visit_stmt(stmt)
        statements.append(transformed)
        done = done and transformed.done
    node.items = statements
    node.expr = self.visit_expr(node.expr)
    assert node.expr.type
    node.type |= node.expr.type
    if done and node.expr.done:
        node.done = True
    return node


def typecheck_suite(self: TypeVisitor, node: ast.SuiteStmt) -> ast.Stmt:
    """
    Typecheck a list of statements.
    """

    # for filtering out nullptr statements
    output: list[ast.Stmt] = []
    if bindings := node.get(ast.Attr.Bindings, scope.Bindings):
        prepended: list[ast.Stmt] = []
        for name, binding in sorted(bindings.bindings.items(), key=lambda x: x[0]):
            prepended.append(ast.AssignStmt(ast.IdExpr(name)))
            if binding.count > 0:
                prepended.append(
                    ast.AssignStmt(
                        ast.IdExpr(f"{name}{cache.VAR_USED_SUFFIX}"), rhs=ast.BoolExpr(False)
                    )
                )
        node.erase(ast.Attr.Bindings)
        node.items = prepended + node.items
    done = True
    for statement in node.items:
        if self.ctx.return_early:
            # If returnEarly is set (e.g., in the function) ignore the rest
            break
        if statement.done:
            if eff := self.ctx.stmt_effects.get(id(statement)):
                narrowing.apply_stmt_effect(self.ctx, eff)
            output.append(statement)
            continue
        eff = StmtNarrowingEffect()
        prev_eff = self.ctx.active_stmt_effect
        self.ctx.active_stmt_effect = eff
        try:
            transformed = self.visit_stmt(statement)
        finally:
            self.ctx.active_stmt_effect = prev_eff
        if prev_eff is not None and not eff.empty():
            prev_eff.merge_from(eff)
        effect_target: ast.Stmt | None = None
        if isinstance(transformed, ast.SuiteStmt):
            for nested in transformed.items:
                if nested:
                    done = done and nested.done
                    output.append(nested)
                    effect_target = nested
            if not transformed.done or (effect_target is not None and not effect_target.done):
                effect_target = None
        elif isinstance(transformed, ast.Stmt):
            done = done and transformed.done
            output.append(transformed)
            if transformed.done:
                effect_target = transformed
        if effect_target is not None and not eff.empty():
            target_id = id(effect_target)
            if existing := self.ctx.stmt_effects.get(target_id):
                existing.merge_from(eff)
            else:
                self.ctx.stmt_effects[target_id] = eff
    node.items = output
    if done:
        node.done = True
    return node


def typecheck_expr(self: TypeVisitor, node: ast.ExprStmt) -> ast.Stmt:
    """Typecheck expression statements."""

    node.expr = self.visit_expr(node.expr)
    node.done = node.expr.done
    return node


def typecheck_custom(self: TypeVisitor, node: ast.CustomStmt) -> ast.Stmt:
    if node.suite:
        block_callback = self.ctx.cache.custom_block_stmts.get(node.keyword)
        assert block_callback is not None, f"unknown keyword {node.keyword}"
        result = block_callback[1](self.ctx, node)
    else:
        expression_callback = self.ctx.cache.custom_expr_stmts.get(node.keyword)
        assert expression_callback is not None, f"unknown keyword {node.keyword}"
        result = expression_callback(self.ctx, node.expr)
    return result


def typecheck_comment(_: TypeVisitor, node: ast.CommentStmt) -> ast.Stmt:
    node.done = True
    return node


def typecheck_directive(self: TypeVisitor, node: ast.DirectiveStmt) -> ast.Stmt:
    if node.key == "auto_python":
        self.ctx.auto_python = node.value == "1"
        utils.warning(f"directive '{node.key}' = {str(self.ctx.auto_python).lower()}", node.info)
    else:
        raise TypecheckError(node, f"unknown directive '{node.key}'")
    node.done = True
    return node
