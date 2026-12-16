# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING, cast

from ... import ast
from ...ast.types import Stdlib
from ...bridge import Codon, List
from ...error import TypecheckError
from . import infer, utils

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_none(self: TypeVisitor, node: ast.NoneExpr) -> ast.Expr:
    """
    Set type to `Optional[?]`
    """
    assert node.type

    node.type |= utils.instantiate(self.ctx, ast.types.Stdlib.Optional)
    if infer.realize(self.ctx, node.type):
        # Keep None provisional until inference resolves or defaults its payload.
        name = ast.types.Stdlib.Optional if node.type == ast.types.Stdlib.Optional else ast.types.Stdlib.NoneType
        infer.realize(
            self.ctx,
            utils.instantiate(
                self.ctx,
                ast.types.mangle(cls=name, func="__new__"),
                utils.extract_class_type(self.ctx, node),
            ),
        )
        node.done = True
    return node


def typecheck_bool(self: TypeVisitor, node: ast.BoolExpr) -> ast.Expr:
    """Set type to `bool`"""
    assert node.type

    node.type |= utils.instantiate_static(self.ctx, node.value)
    node.done = True
    return node


def typecheck_int(self: TypeVisitor, node: ast.IntExpr) -> ast.Expr:
    """
    Parse various integer representations depending on the integer suffix.
        @example
        `123u`   -> `UInt[64](123)`
        `123i56` -> `Int[56](123)`
        `123pf`  -> `int.__suffix_pf__(123)`

    Set type to `int`
    """
    assert node.type

    value, suffix = node.get_raw_data()
    holder: ast.Expr
    if not node.has_value:
        holder = ast.StringExpr(value)
        if not suffix:
            raise TypecheckError(node, f"integer '{value}' cannot fit into 64-bit integer")
    else:
        holder = ast.IntExpr(node.get_value())

    width: int | None = None
    # Handle fixed-width integers: suffixValue is a pointer to NN if the suffix
    # is `uNNN` or `iNNN`.
    if len(suffix) > 1 and suffix[0] in ("u", "i") and suffix[1:].isdigit():
        try:
            w = int(suffix[1:])
            if w <= 10000:
                width = w
        except ValueError:
            pass

    if not suffix and node.has_value:
        # A normal integer (int64_t)
        node.type |= utils.instantiate_static(self.ctx, node.get_value())
        node.done = True
        return node
    elif suffix == "u":
        # Unsigned integer: call `UInt[64](value)`
        call = ast.CallExpr(
            ast.IndexExpr(ast.IdExpr(ast.types.Stdlib.UInt), ast.IntExpr(64)),
            items=[holder],
        )
        return self.visit_expr(call)
    elif width is not None:
        # Fixed-width numbers (with `uNNN` and `iNNN` suffixes):
        # call `UInt[NNN](value)` or `Int[NNN](value)`
        type_name = ast.types.Stdlib.UInt if suffix[0] == "u" else ast.types.Stdlib.Int
        call = ast.CallExpr(
            ast.IndexExpr(ast.IdExpr(type_name), ast.IntExpr(Codon.unwrap(width))),
            items=[holder],
        )
        return self.visit_expr(call)
    else:
        # Custom suffix: call `int.__suffix_[suffix]__(value)`
        call = ast.CallExpr(
            ast.DotExpr(ast.IdExpr(Stdlib.Int), f"__suffix_{suffix}__"), items=[holder]
        )
        return self.visit_expr(call)


def typecheck_float(self: TypeVisitor, node: ast.FloatExpr) -> ast.Expr:
    """
    Parse various float representations depending on the suffix.
        @example
          `123.4pf` -> `float.__suffix_pf__(123.4)`

    Set type to `float`
    """
    assert node.type

    value, suffix = node.get_raw_data()
    holder: ast.Expr = (
        cast(ast.Expr, ast.StringExpr(value))
        if not node.has_value
        else cast(ast.Expr, ast.FloatExpr(node.get_value()))
    )
    if not suffix and node.has_value:
        # A normal float (double)
        node.type |= utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Float)
        node.done = True
        return node
    elif not suffix:
        call = ast.CallExpr(ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Float), "__new__"), [holder])
        return self.visit_expr(call)
    else:
        # Custom suffix: call `float.__suffix_[suffix]__(value)`
        member = f"__suffix_{suffix}__"
        call = ast.CallExpr(ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Float), member), [holder])
        return self.visit_expr(call)


def typecheck_str(self: TypeVisitor, node: ast.StringExpr) -> ast.Expr:
    """
    Set type to `str`. Concatinate strings in list and apply appropriate transformations
    (e.g., `str` wrap).
    """
    assert node.type

    if node.is_simple:
        node.type |= (
            cast(ast.types.Type, utils.get_stdlib_type(self.ctx, Stdlib.Bytes))
            if node.strings[0].prefix == "b"
            else cast(ast.types.Type, utils.instantiate_static(self.ctx, node.get_value()))
        )
        node.done = True
        return node

    items: List[ast.Expr] = []
    for part in node.strings:
        if part.expr is not None:
            expr: ast.Expr = Codon.unwrap(part.expr)
            format = "{"
            if part.format.conversion:
                format += "!" + part.format.conversion
            if part.format.spec:
                format += ":" + part.format.spec
            format += "}"
            expr = ast.CallExpr(ast.DotExpr(ast.StringExpr(format), "format"), [expr])
            expr = ast.CallExpr(ast.IdExpr(Stdlib.String), [expr])
            if part.value:
                expr = ast.CallExpr(
                    ast.DotExpr(ast.IdExpr(ast.types.Stdlib.String), "cat"),
                    [cast(ast.Expr, ast.StringExpr(part.value)), expr],
                )
            part.expr = expr
            items.append(expr)
        elif part.prefix.lower() == "b":
            items.append(ast.StringExpr(part.value, "b"))
        elif part.prefix:
            # Custom prefix strings:
            # call `str.__prefsix_[prefix]__(str, [static length of str])`
            items.append(
                ast.CallExpr(
                    ast.DotExpr(ast.IdExpr(ast.types.Stdlib.String), f"__prefix_{part.prefix}__"),
                    [
                        cast(ast.Expr, ast.StringExpr(part.value)),
                        cast(ast.Expr, ast.IntExpr(len(part.value))),
                    ],
                )
            )
        else:
            items.append(ast.StringExpr(part.value))
    if len(items) == 1:
        return self.visit_expr(items[0])
    else:
        return self.visit_expr(
            ast.CallExpr(ast.DotExpr(ast.IdExpr(ast.types.Stdlib.String), "cat"), items)
        )
