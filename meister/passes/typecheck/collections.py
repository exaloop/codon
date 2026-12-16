# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING, cast

from ... import ast
from ...ast.types import Stdlib
from ...bridge import Codon, Dict, List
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
        res = Codon.unwrap(result)
        res.set(ast.Attr.ExprList)
        return res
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
        res = Codon.unwrap(result)
        res.set(ast.Attr.ExprSet)
        return res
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
        return Codon.unwrap(fixed_res) if fixed_res is not None else node
    result = transform_comprehension(
        self,
        ast.types.Stdlib.Dict,
        node.items,
        method="__setitem__",
        expected_type=node.expected_type,
    )
    if result is not None:
        res = Codon.unwrap(result)
        res.set(ast.Attr.ExprDict)
        return res
    return node


def prepare_dict_literal(self: TypeVisitor, expr: ast.Expr, fixed: bool = False) -> ast.Expr:
    """Preserve literal containers until their dictionary context is known.

    Visit other expressions now for source-order bindings (fixed_dict_nested_call_context).
    """
    if isinstance(expr, ast.TupleExpr):
        tup = cast(ast.TupleExpr, expr)
        if fixed and isinstance(tup, ast.DictExpr):
            tup.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.FixedDict)
        for index, item in enumerate(tup.items):
            tup.items[index] = prepare_dict_literal(self, item, fixed)
        tup.type = utils.instantiate_unbound(self.ctx)
        return tup
    if isinstance(expr, ast.StarExpr):
        star = cast(ast.StarExpr, expr)
        star.expr = prepare_dict_literal(self, star.expr, fixed)
        return star
    if isinstance(expr, ast.KeywordStarExpr):
        kwstar = cast(ast.KeywordStarExpr, expr)
        kwstar.expr = prepare_dict_literal(self, kwstar.expr, fixed)
        return kwstar
    return self.visit_expr(expr)


def transform_fixed_dict(self: TypeVisitor, items: List[ast.Expr]) -> ast.Expr | None:
    names: List[str] = []
    values: List[ast.Expr] = []
    statements: List[ast.Stmt] = []
    positions: Dict[str, int] = {}

    def append(name: str, value: ast.Expr):
        if name not in positions:
            positions[name] = len(names)
            names.append(name)
            values.append(value)
        else:
            values[positions[name]] = value

    for item in items:
        if isinstance(item, ast.KeywordStarExpr):
            kw_item = cast(ast.KeywordStarExpr, item)
            value = self.visit_expr(kw_item.expr.clone())
            typ_opt = value.cls
            if not typ_opt:
                return None
            typ = Codon.unwrap(typ_opt)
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

        # TODO: merge these 2 if stmts into one
        pair_opt: ast.Expr | None = item if isinstance(item, ast.TupleExpr) else item.orig
        if pair_opt is None or not isinstance(Codon.unwrap(pair_opt), ast.TupleExpr):
            raise TypecheckError(item, "fixed dictionary literals require string-keyed entries")
        pair = cast(ast.TupleExpr, Codon.unwrap(pair_opt))
        if len(pair.items) != 2:
            raise TypecheckError(item, "fixed dictionary literals require string-keyed entries")
        key = self.visit_expr(pair.items[0].clone())
        if not key.type:
            return None
        literal = isinstance(key, ast.StringExpr) and cast(ast.StringExpr, key).is_simple
        constant = key.type.str
        if not literal and constant is None:
            raise TypecheckError(key, "fixed dictionary keys must be compile-time strings")
        name = (
            Codon.unwrap(constant)
            if constant is not None
            else cast(ast.StringExpr, key).get_value()
        )
        temporary = utils.get_temporary_var(self.ctx, "fixed.entry")
        statements.append(ast.AssignStmt(ast.IdExpr(temporary), rhs=item.clone()))
        append(name, ast.IndexExpr(ast.IdExpr(temporary), index=ast.IntExpr(1)))

    call = ast.CallExpr(
        ast.IdExpr(ast.types.Stdlib.FixedDict),
        [
            cast(ast.Expr, ast.TupleExpr(values)),
            cast(ast.Expr, ast.IntExpr(classes.generate_kw_id(self, names))),
        ],
    )
    return self.visit_expr(ast.StmtExpr(statements, expr=call))


def typecheck_generator(self: TypeVisitor, node: ast.GeneratorExpr) -> ast.Expr:
    """Transform comprehensions and generator expressions."""

    final = node.final_suite()
    # Delegate sizing and unchecked writes for a single unfiltered loop to List.
    optimize = (
        node.kind is ast.GeneratorExpr.Kind.ListGenerator
        and node.loop_count() == 1
        and final is not None
        and isinstance(Codon.unwrap(final), ast.ForStmt)
        and not cast(ast.ForStmt, Codon.unwrap(final)).async_
    )
    if optimize:
        # Turn off this optimization for static items
        match self.visit_expr(final.iter.clone()):
            case ast.CallExpr(expr=ast.IdExpr(value=name)) if name.startswith(
                "std.internal.static"
            ):
                optimize = False
    var = ast.IdExpr(utils.get_temporary_var(self.ctx, "gen"))
    expr_opt = node.final_expr()
    assert expr_opt
    expr = Codon.unwrap(expr_opt)

    def set_final_expr(gen_node: ast.GeneratorExpr, target_expr: ast.Expr):
        stmt: ast.Stmt = ast.ExprStmt(target_expr)
        gen_node.iter_blocks(expr_fn=lambda _: stmt)

    if node.kind is ast.GeneratorExpr.Kind.ListGenerator:
        if optimize:
            source = ast.IdExpr(utils.get_temporary_var(self.ctx, "source"))
            original = final.iter
            final.iter = source.clone()
            set_final_expr(
                node,
                ast.CallExpr(
                    ast.DotExpr(var.clone(), "_comp_append"),
                    [cast(ast.Expr, source.clone()), expr],
                ),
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
        assert node.loop_count() == 1, "invalid tuple generator"
        generator_node = self.visit_expr(final.iter)
        assert generator_node and generator_node.type
        if not generator_node.type.can_realize():
            return node  # Wait until the iterator can be realized

        block = ast.SuiteStmt()
        # `tuple = tuple_generator`
        tuple_name = utils.get_temporary_var(self.ctx, "tuple")
        block.add(ast.AssignStmt(ast.IdExpr(tuple_name), rhs=generator_node))
        for_stmt = cast(ast.ForStmt, final.clone())
        ok, delay, preamble, static_stmts = loops.transform_static_loop_call(
            self,
            for_stmt.var,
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
        static_items: List[ast.Expr] = [
            cast(ast.Expr, ast.StmtExpr(wrap.clone(), expr=expr.clone())) for wrap in static_stmts
        ]
        return self.visit_expr(ast.StmtExpr(block, expr=ast.TupleExpr(static_items)))
    else:
        new_loops = self.visit_stmt(node.loops)  # assume: internal data will be changed
        assert isinstance(new_loops, ast.ForStmt)
        node.loops = cast(ast.ForStmt, new_loops)
        expr_opt2 = node.final_expr()
        if not expr_opt2:
            # Case such as (0 for _ in static.range(2))
            # TODO: make this better.
            raise TypecheckError(
                node,
                "generator cannot be compiled. If using static tuple generator, use "
                "tuple(...) instead.",
            )
        expr2 = Codon.unwrap(expr_opt2)
        assert node.type and expr2.type
        node.type |= utils.instantiate(
            self.ctx,
            utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Generator),
            [Codon.unwrap(expr2.type)],
        )
        if infer.realize(self.ctx, node.type):
            node.done = True
        return node


def transform_comprehension(
    self: TypeVisitor,
    type_name: str,
    items: List[ast.Expr],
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
    `[a, *b, c]`  -> ```cont = List[T]._literal_new(3)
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
        typ: ast.types.Class | None, item_type: ast.types.Class
    ) -> ast.types.Type | None:
        """
        Deduce the lowest common type of the collection--- in other words, the lowest
        common ancestor of all types in the collection. For example, `type([1, 1.2]) ==
        type([1.2, 1]) == float` because float is an "ancestor" of int.
        TODO: use wrapExpr...
        """
        if not typ:
            return item_type
        typ_u = Codon.unwrap(typ)
        if (typ_u == ast.types.Stdlib.NoneType) != (item_type == ast.types.Stdlib.NoneType):
            # NoneType introduces nullability without becoming the element type.
            member = item_type if typ_u == ast.types.Stdlib.NoneType else typ_u
            return (
                member
                if member == ast.types.Stdlib.Optional
                else utils.instantiate(self.ctx, ast.types.Stdlib.Optional, [member])
            )
        # Rule: int derives from float
        elif typ_u == Stdlib.Int and item_type == Stdlib.Float:
            return item_type
        # Rule: T derives from Optional[T]
        elif (
            typ_u.name != ast.types.Stdlib.Optional and item_type.name == ast.types.Stdlib.Optional
        ):
            return utils.instantiate(
                self.ctx, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Optional), [typ_u]
            )
        elif (
            typ_u.name == ast.types.Stdlib.Optional and item_type.name != ast.types.Stdlib.Optional
        ):
            return utils.instantiate(
                self.ctx,
                utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Optional),
                [item_type],
            )
        # Rule: anything derives from pyobj
        elif typ_u != Stdlib.PyObject and item_type == Stdlib.PyObject:
            return item_type
        elif typ_u.name != item_type.name:
            cls_data = utils.get_class(self.ctx, typ_u)
            item_cls_data = utils.get_class(self.ctx, item_type)
            if cls_data and item_cls_data:
                # Rule: subclass derives from its base class
                for collection_mro in cls_data.mro:
                    common = utils.instantiate(self.ctx, collection_mro, typ_u)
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
    element_types: List[ast.types.Type] = []
    declared_unions: List[bool] = []
    for idx in range(2 if is_dict else 1):
        member: ast.types.Type | None = (
            expected_type.require_cls[idx] if expected_type and expected_type == root.name else None
        )
        declared_unions.append(bool(member and member.union))
        element_types.append(
            Codon.unwrap(member) if declared_unions[-1] else utils.instantiate_unbound(self.ctx)
        )
    done = True
    has_star = False
    for idx, item in enumerate(items):
        item_type: ast.types.Type | None = None
        if not is_dict and isinstance(item, ast.StarExpr):
            has_star = True
            star_item = cast(ast.StarExpr, item)
            star_item.expr = self.visit_expr(
                ast.CallExpr(ast.DotExpr(star_item.expr, member="__iter__"))
            )
            if star_item.expr and star_item.expr.type and star_item.expr.type == Stdlib.Generator:
                item_type = star_item.expr.type.require_cls[0]
        elif is_dict and isinstance(item, ast.KeywordStarExpr):
            kw_item = cast(ast.KeywordStarExpr, item)
            kw_item.expr = self.visit_expr(ast.CallExpr(ast.DotExpr(kw_item.expr, member="items")))
            # Empty tuples contribute no key/value constraints.
            if (
                kw_item.expr.cls
                and Codon.unwrap(kw_item.expr.cls) == ast.types.Stdlib.Tuple
                and not len(Codon.unwrap(kw_item.expr.cls))
            ):
                continue
            kw_item.expr = self.visit_expr(
                ast.CallExpr(ast.DotExpr(kw_item.expr, member="__iter__"))
            )
            if kw_item.expr and kw_item.expr.type and kw_item.expr.type == Stdlib.Generator:
                item_type = kw_item.expr.type.require_cls[0]
        else:
            items[idx] = item = self.visit_expr(item)
            item_type = item.cls
        if not item_type:
            done = False
            continue

        item_cls = Codon.unwrap(item_type).require_cls
        if is_dict:
            item_cls |= utils.instantiate(self.ctx, classes.generate_tuple(self.ctx, 2))
        for dict_idx in range(len(element_types)):
            # A declared union fixes storage; only inferred slots participate in lctyp.
            # Keep dict keys/values independent (union_collection_common_type).
            if declared_unions[dict_idx]:
                continue
            slot_member: ast.types.Type = item_cls[dict_idx] if is_dict else item_cls
            if not element_types[dict_idx].cls:
                element_types[dict_idx] |= slot_member
            elif common := lowest_common_type(
                element_types[dict_idx].require_cls, slot_member.require_cls
            ):
                element_types[dict_idx] = Codon.unwrap(common)
    if not done:
        return None

    collection_template = utils.instantiate(self.ctx, root, element_types)
    stmts: List[ast.Stmt] = []
    var = ast.IdExpr(utils.get_temporary_var(self.ctx, "cont"))
    ctr_args: List[ast.CallExpr.Arg] = []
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
                    ast.CallExpr(
                        ast.DotExpr(var.clone(), "_set"),
                        [cast(ast.Expr, ast.IntExpr(index)), item],
                    )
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
            star_it = cast(ast.StarExpr, item)
            loop_var = ast.IdExpr(utils.get_temporary_var(self.ctx, "i"))
            star_it.expr.set(ast.Attr.ExprStarSequenceItem)
            stmts.append(
                ast.ForStmt(
                    loop_var.clone(),
                    iter=star_it.expr,
                    suite=ast.ExprStmt(
                        ast.CallExpr(
                            ast.DotExpr(var.clone(), member=method), items=[loop_var.clone()]
                        )
                    ),
                )
            )
        elif is_dict and isinstance(item, ast.KeywordStarExpr):
            # Expand kwstar-expression by iterating over it: see the example above
            kw_it = cast(ast.KeywordStarExpr, item)
            if (
                kw_it.expr.cls
                and Codon.unwrap(kw_it.expr.cls) == ast.types.Stdlib.Tuple
                and not len(Codon.unwrap(kw_it.expr.cls))
            ):
                stmts.append(ast.ExprStmt(kw_it.expr))
                continue
            loop_var = ast.IdExpr(utils.get_temporary_var(self.ctx, "it"))
            kw_it.expr.set(ast.Attr.ExprStarSequenceItem)
            args: List[ast.Expr] = [
                cast(ast.Expr, ast.IndexExpr(loop_var.clone(), index=ast.IntExpr(0))),
                cast(ast.Expr, ast.IndexExpr(loop_var.clone(), index=ast.IntExpr(1))),
            ]
            stmts.append(
                ast.ForStmt(
                    loop_var.clone(),
                    iter=kw_it.expr,
                    suite=ast.ExprStmt(
                        ast.CallExpr(ast.DotExpr(var.clone(), member=method), items=args)
                    ),
                )
            )
        else:
            item.set(ast.Attr.ExprSequenceItem)
            args_item: List[ast.Expr] = []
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
                args_item = [
                    cast(ast.Expr, ast.IndexExpr(lead, index=ast.IntExpr(0))),
                    cast(ast.Expr, ast.IndexExpr(head, index=ast.IntExpr(1))),
                ]
            else:
                args_item = [item]
            stmts.append(
                ast.ExprStmt(ast.CallExpr(ast.DotExpr(var.clone(), member=method), items=args_item))
            )
    return self.visit_expr(ast.StmtExpr(stmts, expr=var))
