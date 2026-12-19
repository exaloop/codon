# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING

from ... import ast
from ...ast.types import Stdlib
from ...error import TypecheckError
from . import classes, infer, loops, utils

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_tuple(self: TypeVisitor, node: ast.TupleExpr) -> ast.Expr:
    """
    Transform tuples.
        @example
        `(a1, ..., aN)` -> `Tuple.__new__(a1, ..., aN)`
    """

    result = self.visit_expr(
        ast.CallExpr(
            ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Tuple), member="__new__"),
            items=node.items,
        )
    )
    return result


def typecheck_list(self: TypeVisitor, node: ast.ListExpr) -> ast.Expr:
    """
    Transform a list `[a1, ..., aN]` to the corresponding statement expression.
    See @c transformComprehension
    """

    node.type = utils.instantiate_unbound(self.ctx)
    result = transform_comprehension(
        self, ast.types.Stdlib.List, node.items, method="_append", expected_type=node.expected_type
    )
    if result is not None:
        result.set(ast.Attr.ExprList)
        return result
    return node


def typecheck_set(self: TypeVisitor, node: ast.SetExpr) -> ast.Expr:
    """
    Transform a set `{a1, ..., aN}` to the corresponding statement expression.
    See @c transformComprehension
    """

    node.type = utils.instantiate_unbound(self.ctx)
    result = transform_comprehension(
        self, ast.types.Stdlib.Set, node.items, method="add", expected_type=node.expected_type
    )
    if result is not None:
        result.set(ast.Attr.ExprSet)
        return result
    return node


def typecheck_dict(self: TypeVisitor, node: ast.DictExpr) -> ast.Expr:
    """
    Transform a dictionary `{k1: v1, ..., kN: vN}` to a corresponding statement
    expression. See @c transformComprehension
    """

    node.type = utils.instantiate_unbound(self.ctx)
    if node.expected_type == ast.types.Stdlib.FixedDict:
        prepare_dict_literal(self, node, fixed=True)
        fixed_res = transform_fixed_dict(self, node.items)
        return fixed_res if fixed_res is not None else node
    result = transform_comprehension(
        self,
        ast.types.Stdlib.Dict,
        node.items,
        method="__setitem__",
        expected_type=node.expected_type,
    )
    if result is not None:
        result.set(ast.Attr.ExprDict)
        return result
    return node


def prepare_dict_literal(self: TypeVisitor, expr: ast.Expr, fixed: bool = False) -> ast.Expr:
    """Preserve literal containers until their dictionary context is known.

    Visit other expressions now for source-order bindings (fixed_dict_nested_call_context).
    """
    if isinstance(expr, ast.TupleExpr):
        if fixed and isinstance(expr, ast.DictExpr):
            expr.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.FixedDict)
        for index, item in enumerate(expr.items):
            expr.items[index] = prepare_dict_literal(self, item, fixed)
        expr.type = utils.instantiate_unbound(self.ctx)
        return expr
    if isinstance(expr, ast.StarExpr):
        expr.expr = prepare_dict_literal(self, expr.expr, fixed)
        return expr
    if isinstance(expr, ast.KeywordStarExpr):
        expr.expr = prepare_dict_literal(self, expr.expr, fixed)
        return expr
    return self.visit_expr(expr)


def transform_fixed_dict(self: TypeVisitor, items: list[ast.Expr]) -> ast.Expr | None:
    names: list[str] = []
    values: list[ast.Expr] = []
    statements: list[ast.Stmt] = []
    positions: dict[str, int] = {}

    def append(name: str, value: ast.Expr):
        if name not in positions:
            positions[name] = len(names)
            names.append(name)
            values.append(value)
        else:
            values[positions[name]] = value

    for item in items:
        if isinstance(item, ast.KeywordStarExpr):
            value = self.visit_expr(item.expr.clone())
            typ = value.cls
            if not typ:
                return None
            if typ != ast.types.Stdlib.FixedDict:
                raise TypecheckError(
                    item, "fixed dictionary literals can only expand fixed dictionaries"
                )
            if not typ[0].can_realize():
                return None
            fields = utils.get_record_fields(self.ctx, typ)
            temporary = utils.get_temporary_var(self.ctx, "fixed.spread")
            statements.append(ast.AssignStmt(ast.IdExpr(temporary), rhs=value))
            for field in fields:
                append(field.name, utils.get_record_field(ast.IdExpr(temporary), field))
            continue

        pair = item if isinstance(item, ast.TupleExpr) else item.orig
        if not isinstance(pair, ast.TupleExpr) or len(pair.items) != 2:
            raise TypecheckError(item, "fixed dictionary literals require string-keyed entries")
        key = self.visit_expr(pair.items[0].clone())
        if not key.type:
            return None
        constant = key.type.str
        if constant is not None:
            name = constant
        elif isinstance(key, ast.StringExpr) and key.is_simple:
            name = key.get_value()
        else:
            raise TypecheckError(key, "fixed dictionary keys must be compile-time strings")
        temporary = utils.get_temporary_var(self.ctx, "fixed.entry")
        statements.append(ast.AssignStmt(ast.IdExpr(temporary), rhs=item.clone()))
        append(name, ast.IndexExpr(ast.IdExpr(temporary), index=ast.IntExpr(1)))

    call = ast.CallExpr(
        ast.IdExpr(ast.types.Stdlib.FixedDict),
        [ast.TupleExpr(values), ast.IntExpr(classes.generate_kw_id(self, names))],
    )
    return self.visit_expr(ast.StmtExpr(statements, expr=call))


def typecheck_generator(self: TypeVisitor, node: ast.GeneratorExpr) -> ast.Expr:
    """Transform comprehensions and generator expressions."""

    final = node.final_suite()
    # Delegate sizing and unchecked writes for a single unfiltered loop to List.
    optimize = (
        node.kind is ast.GeneratorExpr.Kind.ListGenerator
        and node.loop_count() == 1
        and isinstance(final, ast.ForStmt)
        and not final.async_
    )
    if optimize:
        # Turn off this optimization for static items
        assert isinstance(final, ast.ForStmt)
        match self.visit_expr(final.iter.clone()):
            case ast.CallExpr(expr=ast.IdExpr(value=name)) if name.startswith(
                "std.internal.static"
            ):
                optimize = False
    var = ast.IdExpr(utils.get_temporary_var(self.ctx, "gen"))
    expr = node.final_expr()
    assert expr

    def set_final_expr(gen_node: ast.GeneratorExpr, target_expr: ast.Expr):
        stmt: ast.Stmt = ast.ExprStmt(target_expr)
        gen_node.iter_blocks(expr_fn=lambda _: stmt)

    if node.kind is ast.GeneratorExpr.Kind.ListGenerator:
        if optimize:
            assert isinstance(final, ast.ForStmt)
            source = ast.IdExpr(utils.get_temporary_var(self.ctx, "source"))
            original = final.iter
            final.iter = source.clone()
            set_final_expr(
                node,
                ast.CallExpr(ast.DotExpr(var.clone(), "_comp_append"), [source.clone(), expr]),
            )
            suite = ast.SuiteStmt(
                ast.AssignStmt(source.clone(), rhs=original),
                ast.AssignStmt(
                    var.clone(),
                    rhs=ast.CallExpr(
                        ast.DotExpr(ast.IdExpr(ast.types.Stdlib.List), "_comp_new"),
                        [source.clone()],
                    ),
                ),
                final,
            )
        else:
            set_final_expr(node, ast.CallExpr(ast.DotExpr(var.clone(), "_append"), [expr]))
            suite = ast.SuiteStmt(
                ast.AssignStmt(var.clone(), rhs=ast.CallExpr(ast.IdExpr(ast.types.Stdlib.List))),
                node.final_suite(),
            )
        return self.visit_expr(ast.StmtExpr(suite, expr=var))

    if node.kind is ast.GeneratorExpr.Kind.SetGenerator:
        # Set comprehensions
        head = ast.AssignStmt(var.clone(), rhs=ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Set)))
        set_final_expr(node, ast.CallExpr(ast.DotExpr(var.clone(), member="add"), items=[expr]))
        return self.visit_expr(ast.StmtExpr(ast.SuiteStmt(head, node.loops), expr=var))
    elif node.kind is ast.GeneratorExpr.Kind.DictGenerator:
        # Dictionary comprehensions
        head = ast.AssignStmt(var.clone(), rhs=ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Dict)))
        set_final_expr(
            node,
            ast.CallExpr(
                ast.DotExpr(var.clone(), member="__setitem__"), items=[ast.StarExpr(expr=expr)]
            ),
        )
        return self.visit_expr(ast.StmtExpr(ast.SuiteStmt(head, node.loops), expr=var))
    elif node.kind is ast.GeneratorExpr.Kind.TupleGenerator:
        assert node.loop_count() == 1 and isinstance(final, ast.ForStmt), "invalid tuple generator"
        generator_node = self.visit_expr(final.iter)
        assert generator_node and generator_node.type
        if not generator_node.type.can_realize():
            return node  # Wait until the iterator can be realized

        block = ast.SuiteStmt()
        # `tuple = tuple_generator`
        tuple_name = utils.get_temporary_var(self.ctx, "tuple")
        block.add(ast.AssignStmt(ast.IdExpr(tuple_name), rhs=generator_node))
        ok, delay, preamble, static_stmts = loops.transform_static_loop_call(
            self,
            final.var,
            generator_node,
            allow_non_heterogenous=True,
        )
        if not ok:
            raise TypecheckError(
                generator_node, f"iterable must be a tuple, not '{generator_node.type}'"
            )
        if delay:
            return node
        if preamble:
            block.add(preamble)
        static_items: list[ast.Expr] = []
        for wrap in static_stmts:
            static_items.append(ast.StmtExpr(wrap.clone(), expr=expr.clone()))
        return self.visit_expr(ast.StmtExpr(block, expr=ast.TupleExpr(static_items)))
    else:
        new_loops = self.visit_stmt(node.loops)  # assume: internal data will be changed
        assert isinstance(new_loops, ast.ForStmt)
        node.loops = new_loops
        expr2 = node.final_expr()
        if not expr2:
            # Case such as (0 for _ in static.range(2))
            # TODO: make this better.
            raise TypecheckError(
                node,
                "generator cannot be compiled. If using static tuple generator, use "
                "tuple(...) instead.",
            )
        assert node.type and expr2.type
        node.type |= utils.instantiate(
            self.ctx,
            utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Generator),
            [expr2.type],
        )
        if infer.realize(self.ctx, node.type):
            node.done = True
        return node


def transform_comprehension(
    self: TypeVisitor,
    type_name: str,
    items: list[ast.Expr],
    method: str,
    expected_type: ast.types.Type | None = None,
) -> ast.Expr | None:
    """
    Transform a collection of type `type` to a statement expression.
    Fixed-size lists write directly into preallocated slots.
    `[a1, ..., aN]` -> `cont = [type](); (cont.[fn](a1); ...); cont`
    Any star-expression within the collection will be expanded:
    `[a, *b]` -> `cont.[fn](a); for i in b: cont.[fn](i)`.
    @example
    `[a, *b, c]`  -> ```cont = list[T]._literal_new(3)
    cont._append(a)
    for i in b: cont._append(i)
    cont._append(c)```
    `{a, *b, c}`  -> ```cont = Set()
    cont.add(a)
    for i in b: cont.add(i)
    cont.add(c)```
    `{a: 1, **d}` -> ```cont = Dict()
    cont.__setitem__((a, 1))
    for i in b.items(): cont.__setitem__((i[0], i[i]))```
    Union parameters in expectedType fix storage; other parameters use common-type
    inference. Dictionary keys and values are inferred independently.
    """

    def lowest_common_type(
        typ: ast.types.Class | None, item_type: ast.types.Class | None
    ) -> ast.types.Type | None:
        """
        Deduce the lowest common type of the collection--- in other words, the lowest
        common ancestor of all types in the collection. For example, `type([1, 1.2]) ==
        type([1.2, 1]) == float` because float is an "ancestor" of int.
        TODO: use wrapExpr...
        """
        if not typ or not item_type:
            return None
        if (typ == ast.types.Stdlib.NoneType) != (item_type == ast.types.Stdlib.NoneType):
            # NoneType introduces nullability without becoming the element type.
            member = item_type if typ == ast.types.Stdlib.NoneType else typ
            return (
                member
                if member == ast.types.Stdlib.Optional
                else utils.instantiate(self.ctx, ast.types.Stdlib.Optional, [member])
            )
        if typ == ast.types.Stdlib.Optional or item_type == ast.types.Stdlib.Optional:
            # Fix lctyp(Optional[A], B) when A and B have lctyp
            a = typ[0].cls if typ == ast.types.Stdlib.Optional else typ
            b = item_type[0].cls if item_type == ast.types.Stdlib.Optional else item_type
            inner: ast.types.Type | None = None
            if not a and not b:
                return None
            elif not a:
                inner = b
            elif not b:
                inner = a
            elif utils.can_unify(a, b):
                inner = a
            elif j := lowest_common_type(a, b):
                inner = j
            elif j := lowest_common_type(b, a):
                inner = j
            else:
                return None
            return (
                inner
                if inner == ast.types.Stdlib.Optional
                else utils.instantiate(
                    self.ctx, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Optional), [inner]
                )
            )
        # Rule: int derives from float
        if typ == Stdlib.Int and item_type == Stdlib.Float:
            return item_type
        # Rule: anything derives from pyobj
        elif typ != Stdlib.PyObject and item_type == Stdlib.PyObject:
            return item_type
        elif typ.name != item_type.name:
            cls_data = utils.get_class(self.ctx, typ)
            item_cls_data = utils.get_class(self.ctx, item_type)
            if cls_data and item_cls_data:
                # Rule: subclass derives from its base class
                for collection_mro in cls_data.mro:
                    common = utils.instantiate(self.ctx, collection_mro, typ)
                    for item_mro in item_cls_data.mro:
                        candidate = utils.instantiate(self.ctx, item_mro, item_type)
                        if common.unify(candidate) >= 0:
                            return common
        return None

    is_dict = type_name == ast.types.Stdlib.Dict
    root = utils.get_stdlib_type(self.ctx, type_name)
    if is_dict:
        # Dict is an alias: compare the resolved class, e.g. OrderedDict.
        root = utils.get_stdlib_type(self.ctx, root.name)
    element_types: list[ast.types.Type] = []
    declared_unions: list[bool] = []
    for idx in range(2 if is_dict else 1):
        member: ast.types.Type | None = (
            expected_type.require_cls[idx] if expected_type and expected_type == root.name else None
        )
        declared_unions.append(bool(member and member.union))
        element_types.append(
            member if declared_unions[-1] and member is not None else utils.instantiate_unbound(self.ctx)
        )
    done = True
    has_star = False
    star_exprs: list[ast.Expr | None] = [None] * len(items)
    for idx, item in enumerate(items):
        item_type: ast.types.Type | None = None
        if not is_dict and isinstance(item, ast.StarExpr):
            has_star = True
            iter_expr = self.visit_expr(
                ast.CallExpr(ast.DotExpr(item.expr.clone(), member="__iter__"))
            )
            star_exprs[idx] = iter_expr
            if iter_expr and iter_expr.type and iter_expr.type == Stdlib.Generator:
                item_type = iter_expr.type.require_cls[0]
        elif is_dict and isinstance(item, ast.KeywordStarExpr):
            it = self.visit_expr(ast.CallExpr(ast.DotExpr(item.expr.clone(), member="items")))
            # Empty tuples contribute no key/value constraints.
            if it.cls and it.cls == ast.types.Stdlib.Tuple and not len(it.cls):
                star_exprs[idx] = it
                continue
            it = self.visit_expr(ast.CallExpr(ast.DotExpr(it, member="__iter__")))
            star_exprs[idx] = it
            if it and it.type and it.type == Stdlib.Generator:
                item_type = it.type.require_cls[0]
        else:
            items[idx] = item = self.visit_expr(item)
            item_type = item.cls
        if not item_type:
            done = False
            continue

        item_cls = item_type.require_cls
        if is_dict:
            item_cls |= utils.instantiate(self.ctx, classes.generate_tuple(self.ctx, 2))
        for dict_idx in range(len(element_types)):
            # A declared union fixes storage; only inferred slots participate in lctyp.
            # Keep dict keys/values independent (union_collection_common_type).
            if declared_unions[dict_idx]:
                continue
            slot_member: ast.types.Type = item_cls[dict_idx] if is_dict else item_cls
            if not slot_member.cls:
                done = False  # not yet known
                continue
            if not element_types[dict_idx].cls:
                element_types[dict_idx] |= slot_member
            elif common := lowest_common_type(element_types[dict_idx].cls, slot_member.cls):
                element_types[dict_idx] = common
    if not done:
        return None
    # Put *star transformations once everything is done to avoid
    # repeated transformation if it is not
    for idx, star_expr in enumerate(star_exprs):
        if star_expr is None:
            continue
        item = items[idx]
        if isinstance(item, ast.StarExpr):
            item.expr = star_expr
        elif isinstance(item, ast.KeywordStarExpr):
            item.expr = star_expr

    collection_template = utils.instantiate(self.ctx, root, element_types)
    stmts: list[ast.Stmt] = []
    var = ast.IdExpr(utils.get_temporary_var(self.ctx, "cont"))
    ctr_args: list[ast.CallExpr.Arg] = []
    ctr: ast.Expr = ast.IdExpr(root.name if is_dict else type_name)
    ctr.type = utils.instantiate_type_var(self.ctx, collection_template)
    is_list = type_name == ast.types.Stdlib.List
    if is_list:
        ctr = ast.DotExpr(ctr, "_literal_new")
        if items:
            ctr_args.append(ast.CallExpr.Arg(ast.IntExpr(len(items))))
    container = ast.CallExpr(ctr, items=ctr_args, type=collection_template)
    stmts.append(ast.AssignStmt(var.clone(), rhs=container))
    if is_list and not has_star:
        for index, item in enumerate(items):
            item.set(ast.Attr.ExprSequenceItem)
            stmts.append(
                ast.ExprStmt(
                    ast.CallExpr(ast.DotExpr(var.clone(), "_set"), [ast.IntExpr(index), item])
                )
            )
        if items:
            stmts.append(
                ast.AssignStmt(ast.DotExpr(var.clone(), "_len"), rhs=ast.IntExpr(len(items)))
            )
        return self.visit_expr(ast.StmtExpr(stmts, expr=var))
    for item in items:
        # Unpack star-expression by iterating over it
        # `*star` -> `for i in star: cont.[fn](i)`
        if not is_dict and isinstance(item, ast.StarExpr):
            # `*star` -> `for i in star: cont.[fn](i)`
            loop_var = ast.IdExpr(utils.get_temporary_var(self.ctx, "i"))
            item.expr.set(ast.Attr.ExprStarSequenceItem)
            stmts.append(
                ast.ForStmt(
                    loop_var.clone(),
                    iter=item.expr,
                    suite=ast.ExprStmt(
                        ast.CallExpr(
                            ast.DotExpr(var.clone(), member=method), items=[loop_var.clone()]
                        )
                    ),
                )
            )
        elif is_dict and isinstance(item, ast.KeywordStarExpr):
            # Expand kwstar-expression by iterating over it: see the example above
            if item.expr.cls and item.expr.cls == ast.types.Stdlib.Tuple and not len(item.expr.cls):
                stmts.append(ast.ExprStmt(item.expr))
                continue
            loop_var = ast.IdExpr(utils.get_temporary_var(self.ctx, "it"))
            item.expr.set(ast.Attr.ExprStarSequenceItem)
            args: list[ast.Expr] = []
            args.append(ast.IndexExpr(loop_var.clone(), index=ast.IntExpr(0)))
            args.append(ast.IndexExpr(loop_var.clone(), index=ast.IntExpr(1)))
            stmts.append(
                ast.ForStmt(
                    loop_var.clone(),
                    iter=item.expr,
                    suite=ast.ExprStmt(
                        ast.CallExpr(ast.DotExpr(var.clone(), member=method), items=args)
                    ),
                )
            )
        else:
            item.set(ast.Attr.ExprSequenceItem)
            args_item: list[ast.Expr] = []
            if is_dict:
                head: ast.Expr = item
                lead: ast.Expr
                if utils.has_side_effect(head):
                    temporary = utils.get_temporary_var(self.ctx, "star")
                    lead = ast.AssignExpr(ast.IdExpr(temporary), expr=head)
                    head = ast.IdExpr(temporary)
                else:
                    lead = head.clone()
                lead.set(ast.Attr.ExprSequenceItem)
                head.set(ast.Attr.ExprSequenceItem)
                args_item.append(ast.IndexExpr(lead, index=ast.IntExpr(0)))
                args_item.append(ast.IndexExpr(head, index=ast.IntExpr(1)))
            else:
                args_item = [item]
            stmts.append(
                ast.ExprStmt(ast.CallExpr(ast.DotExpr(var.clone(), member=method), items=args_item))
            )
    return self.visit_expr(ast.StmtExpr(stmts, expr=var))
