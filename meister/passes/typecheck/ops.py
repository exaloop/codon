# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING, cast

from ... import ast
from ...ast.types import Stdlib
from ...bridge import Codon, Dict, List, Tuple
from ...error import TypecheckError
from . import classes, infer, utils

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_unary(self: TypeVisitor, node: ast.UnaryExpr) -> ast.Expr:
    """
    Replace unary operators with the appropriate magic calls.
        Also evaluate static expressions. See @c evaluateStaticUnary for details.
    """

    node.expr = self.visit_expr(node.expr)
    assert node.expr.type
    if isinstance(node.expr, ast.IntExpr) and node.op == "-":
        # Special case: make - INT(val) same as INT(-val) to simplify IR and everything
        return self.visit_expr(ast.IntExpr(-cast(ast.IntExpr, node.expr).get_value()))

    static_type: ast.types.Type | None = None
    static_ops = {
        ast.types.Type.Behaviour.Int: {"-", "+", "!", "~"},
        ast.types.Type.Behaviour.String: {"!"},
        ast.types.Type.Behaviour.Bool: {"!"},
    }
    # Handle static expressions
    op_kind = node.expr.type.static_kind
    if op_kind is not ast.types.Type.Behaviour.Runtime:
        # TODO: use static_ops.get(op_kind, set())
        if op_kind in static_ops and node.op in static_ops[op_kind]:
            if expr := evaluate_static_unary(self, node):
                assert expr.type
                static_type = expr.type.literal
            else:
                return node
    elif utils.is_unbound(node.expr.type):
        return node

    result: ast.Expr
    if node.op == "!":
        # `not expr` -> `expr.__bool__().__invert__()`
        result = ast.CallExpr(
            ast.DotExpr(
                ast.CallExpr(ast.DotExpr(node.expr, member="__bool__")), member="__invert__"
            )
        )
    else:
        magics = {"~": "invert", "+": "pos", "-": "neg"}
        assert not (node.op not in magics), f"invalid unary operator '{node.op}'"
        result = ast.CallExpr(ast.DotExpr(node.expr, member=f"__{magics[node.op]}__"))

    result = self.visit_expr(result)
    if static_type:
        result.type = Codon.unwrap(static_type)
    return result


def typecheck_binary(self: TypeVisitor, node: ast.BinaryExpr) -> ast.Expr:
    """
    Replace binary operators with the appropriate magic calls.
    See @c transformBinarySimple , @c transformBinaryIs , @c transformBinaryMagic and
    @c transformBinaryInplaceMagic for details.
    Also evaluate static expressions. See @c evaluateStaticBinary for details.
    """

    expects_bool = bool(node.expected_type and node.expected_type == ast.types.Stdlib.Bool)
    if expects_bool and node.op in {"&&", "||"}:
        node.lexpr.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
        node.rexpr.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)

    node.lexpr = self.visit_expr(node.lexpr)
    assert node.type and node.lexpr.type

    # Static short-circuit
    left_kind = node.lexpr.type.static_kind
    if not node.lexpr.type.is_runtime and node.op in {"&&", "||"}:
        truth = False
        if (b := node.lexpr.type.bool) is not None:
            truth = b
        elif (s := node.lexpr.type.str) is not None:
            truth = bool(s)
        elif (i := node.lexpr.type.int) is not None:
            truth = bool(i)
        else:
            assert node.type.unbound
            node.type.unbound._static_kind = ast.types.Type.Behaviour.Bool
            return node

        ignore_right = (node.op == "&&" and not truth) or (node.op == "||" and truth)
        short_result: ast.Expr
        if ignore_right:
            short_result = cast(ast.Expr, ast.BoolExpr(truth)) if expects_bool else node.lexpr
        else:
            short_result = ast.StmtExpr([cast(ast.Stmt, ast.ExprStmt(node.lexpr))], expr=node.rexpr)
        return self.visit_expr(short_result)

    node.rexpr = self.visit_expr(node.rexpr)
    assert node.rexpr.type

    static_type: ast.types.Type | None = None
    # fmt: off
    static_ops = {
        ast.types.Type.Behaviour.Int: {
            "<", "<=", ">", ">=", "==", "!=", "&&", "||",
            "+", "-", "*", "//", "%", "&", "|", "^", ">>", "<<",
        },
        ast.types.Type.Behaviour.String: {"==", "!=", "+"},
        ast.types.Type.Behaviour.Bool: {"<", "<=", ">", ">=", "==", "!=", "&&", "||"},
    }
    # fmt: on
    if not (node.lexpr.type.is_runtime or node.rexpr.type.is_runtime):
        left_kind = node.lexpr.type.static_kind
        right_kind = node.rexpr.type.static_kind
        is_static = (
            left_kind is right_kind and left_kind in static_ops and node.op in static_ops[left_kind]
        )
        if (
            not is_static
            and {left_kind, right_kind}
            == {ast.types.Type.Behaviour.Int, ast.types.Type.Behaviour.Bool}
            and node.op in static_ops[ast.types.Type.Behaviour.Int]
        ):
            is_static = True
        if is_static:
            if expr := evaluate_static_binary(self, node):
                assert expr.type
                static_type = expr.type.literal
            else:
                return node

    result: ast.Expr | None = None
    if (
        node.op == "|"
        and (utils.is_type_expr(node.lexpr) or isinstance(node.lexpr, ast.NoneExpr))
        and (utils.is_type_expr(node.rexpr) or isinstance(node.rexpr, ast.NoneExpr))
    ):
        # Case: unions
        union_expr = ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            items=[node.lexpr, node.rexpr],
        )
        result = self.visit_expr(union_expr)
    elif result := transform_binary_simple(self, node):
        # Case: simple binary expressions
        pass
    elif node.lexpr.type.unbound or (node.op != "is" and node.rexpr.type.unbound):
        # Case: types are unknown, so continue later
        return node
    elif node.op == "is":
        # Case: is operator
        result = transform_binary_is(self, node)
    elif result := transform_binary_inplace_magic(self, node, False):
        # Case: in-place magic methods
        pass
    elif result := transform_binary_magic(self, node):
        # Case: normal magic methods
        pass
    elif node.lexpr.type == ast.types.Stdlib.Optional:
        # Special case: handle optionals if everything else fails.
        # Assumes that optionals have no relevant magics (except for __eq__)
        result = self.visit_expr(
            ast.BinaryExpr(
                ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), items=[node.lexpr]),
                op=node.op,
                rexpr=node.rexpr,
                in_place=node.in_place,
            )
        )
    else:
        # Nothing found: report an error
        raise TypecheckError(
            node,
            f"unsupported operand type(s) for {node.op}: '{node.lexpr.type}' and '{node.rexpr.type}'",
        )

    if result is None:
        return node
    result_expr = Codon.unwrap(result)
    if static_type:
        result_expr.type = Codon.unwrap(static_type)
    return result_expr


def typecheck_chainbinary(self: TypeVisitor, node: ast.ChainBinaryExpr) -> ast.Expr:
    """
    Transform chain binary expression.
    @example
    `a <= b <= c` -> `(a <= (chain := b)) and (chain <= c)`
    The assignment above ensures that all expressions are executed only once.
    """

    assert len(node.exprs) >= 2
    is_bool = node.expected_type is not None and node.expected_type == ast.types.Stdlib.Bool
    expected_type: ast.types.Type | None = None
    if is_bool:
        expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
    items: List[ast.BinaryExpr] = []
    prev = ""
    for idx in range(1, len(node.exprs)):
        left: ast.Expr
        if prev:
            left = ast.IdExpr(prev)
        else:
            left = node.exprs[idx - 1][1].clone()
        prev = self.ctx.generate_canonical_name("chain")
        right: ast.Expr
        if idx + 1 == len(node.exprs):
            right = node.exprs[idx][1].clone()
        else:
            assignment = ast.AssignStmt(ast.IdExpr(prev), rhs=node.exprs[idx][1].clone())
            # Chain temporaries must retain a static operand's literal type.
            assignment.set(ast.Attr.MaybeLiteral)
            right = ast.StmtExpr([cast(ast.Stmt, assignment)], expr=ast.IdExpr(prev))
        items.append(
            ast.BinaryExpr(
                left,
                op=node.exprs[idx][0],
                rexpr=right,
                expected_type=expected_type,
            )
        )
    final = items[-1]
    for idx in range(len(items) - 2, -1, -1):
        final = ast.BinaryExpr(
            items[idx],
            op="&&",
            rexpr=final,
            expected_type=expected_type,
        )
    return self.visit_expr(final)


def find_ellipsis(self: TypeVisitor, expr: ast.Expr) -> List[Tuple[int, ast.CallExpr]]:
    """
    Helper function that locates the pipe ellipsis within a collection of (possibly
    nested) CallExprs.
    @return  List of CallExprs and their locations within the parent CallExpr
    needed to access the ellipsis.
    @example
    `foo(bar(1, baz(...)))` returns `[{0, baz}, {1, bar}, {0, foo}]`
    """

    if not isinstance(expr, ast.CallExpr):
        return []
    call_expr = cast(ast.CallExpr, expr)
    for arg_idx, arg in enumerate(call_expr.items):
        arg_expr = arg.value
        if isinstance(arg_expr, ast.EllipsisExpr):
            if cast(ast.EllipsisExpr, arg_expr).is_pipe():
                return [(arg_idx, call_expr)]
        elif isinstance(arg_expr, ast.CallExpr):
            if layers := find_ellipsis(self, arg_expr):
                layers.append((arg_idx, call_expr))
                return layers
    return []


def typecheck_pipe(self: TypeVisitor, node: ast.PipeExpr) -> ast.Expr:
    """
    Typecheck pipe expressions.
    Each stage call `foo(x)` without an ellipsis will be transformed to `foo(..., x)`.
    Stages that are not in the form of CallExpr will be transformed to it (e.g., `foo`
    -> `foo(...)`).
    Special care is taken of stages that can expand to multiple stages (e.g., `a |> foo`
    might become `a |> unwrap |> foo` to satisfy type constraints).
    """

    has_generator = False

    # List of output types
    # (e.g., for `a|>b|>c` it is `[type(a), type(a|>b), type(a|>b|>c)]`).
    # Note: the generator types are completely preserved (i.e., not extracted)
    node.in_types.clear()

    # Process the pipeline head
    node.items[0].expr = head = self.visit_expr(node.items[0].expr)
    input_type: ast.types.Type | None = head.type  # input type to the next stage
    assert input_type

    input_u = Codon.unwrap(input_type)
    node.in_types.append(input_u)
    if input_u == Stdlib.Generator:
        has_generator = True
        input_type = input_u.require_cls[0]
    done = head.done
    pipe_idx = 1
    while pipe_idx < len(node.items):
        pipe_expr = node.items[pipe_idx].expr
        enclosing_stmtexpr: List[
            ast.StmtExpr
        ] = []  # enclosing list so that we can replace pipe_expr
        core: ast.Expr = pipe_expr
        while isinstance(core, ast.StmtExpr):
            # handle StmtExpr (e.g., in partial calls)
            stmt_core = cast(ast.StmtExpr, core)
            enclosing_stmtexpr.append(stmt_core)
            core = stmt_core.expr

        core_call: ast.CallExpr
        if isinstance(core, ast.CallExpr):
            # Case: a call. Find the position of the pipe ellipsis within it
            core_call = cast(ast.CallExpr, core)
            ellipsis_pos = -1
            for arg_idx, arg in enumerate(core_call.items):
                if isinstance(arg.value, ast.EllipsisExpr):
                    ellipsis_pos = arg_idx
                    break
            # No ellipses found? Prepend it as the first argument
            if ellipsis_pos == -1:
                core_call.items.insert(
                    0, ast.CallExpr.Arg(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial))
                )
                ellipsis_pos = 0
        else:
            # Case: not a call. Convert it to a call with a single ellipsis
            core_call = ast.CallExpr(core, items=[ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)])
            if enclosing_stmtexpr:
                enclosing_stmtexpr[-1].expr = core_call
            else:
                node.items[pipe_idx].expr = core_call
            ellipsis_pos = 0

        # Set the ellipsis type
        ellipsis = cast(ast.EllipsisExpr, core_call.items[ellipsis_pos].value)
        ellipsis.mode = ast.EllipsisExpr.Kind.Pipe

        # Don't unify unbound inType yet (it might become a generator that needs to be extracted)
        if not ellipsis.type:
            ellipsis.type = utils.instantiate_unbound(self.ctx)
        assert input_type
        input_u = Codon.unwrap(input_type)
        if not input_u.unbound:
            ellipsis.type |= input_u

        # Transform the call. Because a transformation might wrap the ellipsis in layers,
        # make sure to extract these layers and move them to the pipeline.
        # Example: `foo(...)` that is transformed to `foo(unwrap(...))` will become
        # `unwrap(...) |> foo(...)`
        core = self.visit_expr(core_call)
        # input type to the next stage
        if enclosing_stmtexpr:
            enclosing_stmtexpr[-1].expr = core
        layers = find_ellipsis(self, core)
        assert layers, "can't find the ellipsis"
        if len(layers) > 1:
            # Prepend layers
            insert_idx = pipe_idx
            for pos, prepend in layers:
                prepend.items[pos].value = ast.EllipsisExpr(ast.EllipsisExpr.Kind.Pipe)
                node.items.insert(insert_idx, ast.PipeExpr.Pipe("|>", expr=prepend))
                insert_idx += 1
                pipe_idx += 1
            # Rewind the loop (yes, the current expression will get transformed again)
            # TODO: avoid reevaluation
            node.items.pop(pipe_idx)
            pipe_idx = pipe_idx - len(layers) - 1
            pipe_idx += 1
            continue

        if core.type:
            item_type = node.items[pipe_idx].expr.type
            assert item_type
            item_type |= Codon.unwrap(core.type)
        node.items[pipe_idx].expr = core
        input_type = core.type
        if infer.realize(self.ctx, input_type) is None:
            done = False
        assert input_type
        input_u = Codon.unwrap(input_type)
        node.in_types.append(input_u)

        # Do not extract the generator in the last stage of a pipeline
        if pipe_idx + 1 < len(node.items) and input_u == Stdlib.Generator:
            has_generator = True
            input_type = input_u.require_cls[0]
        pipe_idx += 1

    assert node.type and input_type
    node.type |= (
        cast(ast.types.Type, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.NoneType))
        if has_generator
        else Codon.unwrap(input_type)
    )
    if done:
        node.done = True
    return node


def typecheck_index(self: TypeVisitor, node: ast.IndexExpr) -> ast.Expr:
    """
    Transform index expressions.
    @example
    `foo[T]`   -> Instantiate(foo, [T]) if `foo` is a type
    `tup[1]`   -> `tup.item1` if `tup` is tuple
    `foo[idx]` -> `foo.__getitem__(idx)`
    expr.itemN or a sub-tuple if index is static (see transformStaticTupleIndex()),
    """

    assert node.type
    match node:
        case ast.IndexExpr(
            expr=ast.IdExpr(value="Literal" | "Static"),
            index=ast.IdExpr(value="int" | "Int" | "str" | "bool"),
        ):
            # Special case: static types.
            node.type |= utils.instantiate_unbound(
                self.ctx, static_kind=ast.get_static_generic(node)
            )
            node.done = True
            return node
        case ast.IndexExpr(expr=ast.IdExpr(value="Literal" | "Static")):
            raise TypecheckError(node, "expected 'int', 'bool' or 'str'")
        case ast.IndexExpr(expr=ast.IdExpr(value="tuple")):
            cast(ast.IdExpr, node.expr).value = ast.types.Stdlib.Tuple

    node.expr = self.visit_expr(node.expr)

    # IndexExpr[i1, ..., iN] is internally represented as
    # IndexExpr[TupleExpr[i1, ..., iN]] for N > 1
    # The native tuple cast excludes lists and sets, which inherit TupleExpr here.
    is_tuple = Codon.is_exact_type(node.index, ast.TupleExpr)
    items: List[ast.Expr] = (
        list(cast(ast.TupleExpr, node.index).items) if is_tuple else [node.index]
    )
    orig_index = node.index.clone()
    for idx, item in enumerate(items):
        if utils.is_type_expr(node.expr) and isinstance(item, ast.ListExpr):
            item = ast.InstantiateExpr(
                ast.IdExpr(ast.types.Stdlib.Tuple), items=list(cast(ast.ListExpr, item).items)
            )
        items[idx] = self.visit_expr(item)
    if utils.is_type_expr(node.expr):
        cls = utils.extract_type(self.ctx, node.expr).cls
        if cls is None:
            return node
        methods = utils.find_method(self.ctx, Codon.unwrap(cls), "__getitem__")
        # enum_test / class_static_protocols: static __getitem__ is ordinary class
        # subscription; instance __getitem__ methods still allow generic T[...].
        if any(method.ast.has(ast.Attr.StaticMethod) for method in methods):
            return self.visit_expr(
                ast.CallExpr(ast.DotExpr(node.expr, "__getitem__"), [node.index])
            )
        # Special case: `A[[A, B], C]` -> `A[Tuple[A, B], C]` (e.g., in `Function[...]`)
        return self.visit_expr(ast.InstantiateExpr(node.expr, items=items))

    node.index = (
        items[0] if not is_tuple and len(items) == 1 else cast(ast.Expr, ast.TupleExpr(items))
    )
    expr_type_opt = node.expr.cls
    if expr_type_opt is None:
        return node  # Wait until the type becomes known
    expr_type = Codon.unwrap(expr_type_opt)

    if (
        expr_type == ast.types.Stdlib.FixedDict
        and node.index.type
        and (name := node.index.type.str) is not None
    ):
        if not expr_type[0].can_realize():
            return node
        fields = utils.get_record_fields(self.ctx, expr_type)
        field: utils.RecordField | None = None
        # TODO: again, use next()
        for f in fields:
            if f.name == name:
                field = f
                break
        if field is None:
            raise TypecheckError(node, f"unknown fixed dictionary key: {name}")
        temporary = utils.get_temporary_var(self.ctx, "fixed.lookup")
        return self.visit_expr(
            ast.StmtExpr(
                ast.SuiteStmt(
                    ast.AssignStmt(ast.IdExpr(temporary), rhs=node.expr),
                    ast.ExprStmt(node.index),
                ),
                utils.get_record_field(ast.IdExpr(temporary), Codon.unwrap(field)),
            )
        )

    # Case: static tuple access
    # Note: needs untransformed origIndex to parse statics nicely
    is_static_tuple, tuple_expression = transform_static_tuple_index(
        self, expr_type, node.expr, orig_index
    )
    if is_static_tuple:
        return Codon.unwrap(tuple_expression) if tuple_expression is not None else node

    # Case: normal __getitem__
    getitem_call = ast.CallExpr(ast.DotExpr(node.expr, member="__getitem__"), items=[node.index])
    return self.visit_expr(getitem_call)


def typecheck_instantiate(self: TypeVisitor, node: ast.InstantiateExpr) -> ast.Expr:
    """
    Transform an instantiation to canonical realized name.
    @example
    Instantiate(foo, [bar]) -> Id("foo[bar]")
    """

    node.expr = self.visit_expr(node.expr, enforce_type=True)
    types_count = len(node.items)
    root_type = utils.extract_type(self.ctx, node.expr)
    if root_type == ast.types.Stdlib.Optional and len(node.items) == 1:
        node.items[0] = self.visit_expr(node.items[0], enforce_type=True)
        member = utils.extract_type(self.ctx, node.items[0])
        # Collapse Optional[Optional[...]] to Optional[] (handle NoneType as well).
        if member == ast.types.Stdlib.Optional or member == ast.types.Stdlib.NoneType:
            assert node.type and node.items[0].type
            node.type |= Codon.unwrap(node.items[0].type)
            return node.items[0]
    typ_raw: ast.types.Type
    if root_type == ast.types.Stdlib.Tuple:
        if node.items:
            first = node.items[0] = self.visit_expr(node.items[0])
            if first.type and first.type.static_kind is ast.types.Type.Behaviour.Int:
                tail = ast.InstantiateExpr(
                    ast.IdExpr(ast.types.Stdlib.Tuple), items=list(node.items[1:])
                )
                ntuple = ast.InstantiateExpr(
                    ast.IdExpr(Stdlib.NTuple), items=[first, cast(ast.Expr, tail)]
                )
                return self.visit_expr(ntuple)
        typ_raw = utils.instantiate(self.ctx, classes.generate_tuple(self.ctx, types_count))
    else:
        typ_raw = utils.instantiate(self.ctx, root_type, info=node.expr.info)

    typ_opt = typ_raw.cls
    assert typ_opt, f"unknown type: {node.expr}"
    typ = Codon.unwrap(typ_opt)
    if not typ.union and types_count != len(typ):
        raise TypecheckError(
            node,
            f"{utils.get_user_facing_name(self.ctx, typ.name)} takes "
            f"{len(typ.generics)} generics ({types_count} given)",
        )

    result: ast.Expr | None = None
    assert node.type
    match (node.expr, bool(typ.union)):
        case (ast.IdExpr(value=ast.types.Stdlib.CallableTrait), _):
            # Case: CallableTrait[...] trait instantiation
            # CallableTrait error checking.
            trait_types: List[ast.types.Type] = []
            for idx, param in enumerate(node.items):
                node.items[idx] = self.visit_expr(param, enforce_type=True)
                param_type = utils.extract_type(self.ctx, node.items[idx])
                if not param_type.is_runtime:
                    raise TypecheckError(node, "CallableTrait cannot take static types")
                trait_types.append(param_type)
            unbound = utils.instantiate_unbound(
                self.ctx, trait=ast.types.CallableTrait(cache=self.ctx.cache, args=trait_types)
            )
            node.type |= utils.instantiate_type_var(self.ctx, unbound)
        case (ast.IdExpr(value=ast.types.Stdlib.TypeTrait), _):
            assert node.items
            # Case: TypeTrait[...] trait instantiation
            node.items[0] = self.visit_expr(node.items[0], enforce_type=True)
            node.type |= utils.instantiate_unbound(
                self.ctx,
                trait=ast.types.TypeTrait(
                    utils.extract_type(self.ctx, node.items[0]), cache=self.ctx.cache
                ),
            )
        case (_, True):  # union
            optional = False
            union_types: List[ast.types.Type] = []
            solo_type_expr: ast.Expr | None = None
            for idx, param in enumerate(node.items):
                node.items[idx] = self.visit_expr(param, enforce_type=True)
                param_type = utils.extract_type(self.ctx, node.items[idx])
                optional = optional or param_type == ast.types.Stdlib.Optional
                optional = optional or param_type == ast.types.Stdlib.NoneType
                if union := param_type.union:
                    for generic in Codon.unwrap(union)[0].require_cls:
                        union_types.append(generic)
                        optional = optional or generic == ast.types.Stdlib.Optional
                elif param_type != ast.types.Stdlib.NoneType:
                    union_types.append(param_type)
                    solo_type_expr = node.items[idx]
            if optional:
                # A | B | ... | None -> Optional[A] | Optional[B] | ...
                for idx, union_type in enumerate(union_types):
                    if union_type != ast.types.Stdlib.Optional:
                        union_types[idx] = utils.instantiate(
                            self.ctx, ast.types.Stdlib.Optional, [union_type]
                        )
                if solo_type_expr is not None:
                    solo_type_expr = self.visit_expr(
                        ast.InstantiateExpr(
                            ast.IdExpr(ast.types.Stdlib.Optional),
                            items=[Codon.unwrap(solo_type_expr)],
                        )
                    )

            union_dict: Dict[str, ast.types.Type] = {}
            for union_type in union_types:
                union_dict.setdefault(union_type.realized_name(), union_type)
            if not union_dict:
                # All nones: None | None ...
                res_expr = self.visit_expr(ast.IdExpr(ast.types.Stdlib.NoneType))
                assert res_expr.type
                node.type |= Codon.unwrap(res_expr.type)
                result = res_expr
            elif len(union_dict) == 1:
                # Union[T] = T. Note that we do not check for the same types here...
                assert solo_type_expr is not None, f"type not detected: {node}"
                res_expr = Codon.unwrap(solo_type_expr)
                assert res_expr.type
                node.type |= Codon.unwrap(res_expr.type)
                result = res_expr
            else:
                tuple_type = utils.instantiate(
                    self.ctx,
                    classes.generate_tuple(self.ctx, len(union_dict)),
                    [v for _, v in sorted(union_dict.items(), key=lambda x: x[0])],
                )
                union_tuple = typ[0]
                union_tuple |= tuple_type
                node.type |= utils.instantiate_type_var(self.ctx, typ)
            if (realized := infer.realize_expr_type(self.ctx, node.type)) and result is None:
                realized_u = Codon.unwrap(realized)
                result = ast.IdExpr(
                    utils.extract_type(self.ctx, realized_u).realized_name(),
                    type=realized_u,
                    done=True,
                )
        case _:
            for idx, param in enumerate(node.items):
                node.items[idx] = self.visit_expr(param, enforce_type=True)
                param_type = utils.instantiate(
                    self.ctx,
                    utils.extract_type(self.ctx, node.items[idx]),
                    info=node.items[idx].info,
                )
                kind = typ[idx].static_kind
                assert node.items[idx].type
                if node.items[idx].type.static_kind is not kind:
                    # `None` -> `NoneType`
                    if isinstance(node.items[idx], ast.NoneExpr):
                        node.items[idx] = self.visit_expr(node.items[idx], enforce_type=True)
                    if kind is not ast.types.Type.Behaviour.Runtime or not utils.is_type_expr(
                        node.items[idx]
                    ):
                        raise TypecheckError(node.items[idx], "expected type expression")
                param_type |= typ[idx]
            node.type |= utils.instantiate_type_var(self.ctx, typ)
            # Replace realizable subscriptions, but keep trait instantiations provisional.
            # If the type is realizable, use the realized name instead of instantiation
            # (e.g. use Id("Ptr[u8]") instead of Instantiate(Ptr, {u8}))
            if (realized := infer.realize_expr_type(self.ctx, node.type)) and result is None:
                realized_u = Codon.unwrap(realized)
                result = ast.IdExpr(
                    utils.extract_type(self.ctx, realized_u).realized_name(),
                    type=realized_u,
                    done=True,
                )

    # Handle side effects
    if not self.ctx.simple_types:
        prepends: List[ast.Stmt] = []
        for idx, param in enumerate(node.items):
            if utils.has_side_effect(param):
                name = utils.get_temporary_var(self.ctx, "call")
                assignment = ast.AssignStmt(
                    ast.IdExpr(name),
                    rhs=param,
                    type_expr=(
                        None if not param.type else utils.get_param_type(Codon.unwrap(param.type))
                    ),
                )
                front = self.visit_stmt(assignment)
                node.items[idx] = self.visit_expr(ast.IdExpr(name), enforce_type=True)
                prepends.append(front)
        if prepends:
            if result is None:
                return self.visit_expr(ast.StmtExpr(prepends, expr=node, type=node.type))
            result = self.visit_expr(ast.StmtExpr(prepends, expr=Codon.unwrap(result)))
    return node if result is None else Codon.unwrap(result)


def typecheck_slice(self: TypeVisitor, node: ast.SliceExpr) -> ast.Expr:
    """
    Transform a slice expression.
    @example
    `start::step` -> `Slice(start, Optional.__new__(), step)`
    """

    def none_call() -> ast.Expr:
        return ast.CallExpr(ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__new__")))

    start: ast.Expr = none_call() if node.start is None else Codon.unwrap(node.start)
    stop: ast.Expr = none_call() if node.stop is None else Codon.unwrap(node.stop)
    step: ast.Expr = none_call() if node.step is None else Codon.unwrap(node.step)
    call = ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Slice), items=[start, stop, step])
    return self.visit_expr(call)


def evaluate_static_unary(self: TypeVisitor, node: ast.UnaryExpr) -> ast.Expr | None:
    """
    Evaluate a static unary expression and return the resulting static expression.
    If the expression cannot be evaluated yet, return nullptr.
    Supported operators: (strings) not (ints) not, -, +
    """

    op_type = node.expr.type
    assert node.type and op_type

    if op_type.static_kind is ast.types.Type.Behaviour.String:
        # Case: static strings
        if node.op == "!":
            if op_type.can_realize():
                return self.visit_expr(ast.IntExpr(int(op_type.require_str == "")))
            if unbound := node.type.unbound:
                # Cannot be evaluated yet: just set the type
                unbound._static_kind = ast.types.Type.Behaviour.Int
        return None
    elif op_type.static_kind is ast.types.Type.Behaviour.Bool:
        # Case: static bools
        if node.op == "!":
            if op_type.can_realize():
                return self.visit_expr(ast.BoolExpr(value=not op_type.require_bool))
            if unbound := node.type.unbound:
                # Cannot be evaluated yet: just set the type
                unbound._static_kind = ast.types.Type.Behaviour.Bool
        return None
    elif node.op in {"-", "+", "!", "~"}:
        # Case: static integers
        if op_type.can_realize():
            value = op_type.require_int
            if node.op == "-":
                value = -value
            elif node.op == "~":
                value = ~value
            elif node.op == "!":
                value = int(not bool(value))
            return self.visit_expr(
                cast(ast.Expr, ast.BoolExpr(bool(value)))
                if node.op == "!"
                else cast(ast.Expr, ast.IntExpr(value))
            )
        if unbound := node.type.unbound:
            # Cannot be evaluated yet: just set the type
            unbound._static_kind = (
                ast.types.Type.Behaviour.Bool if node.op == "!" else ast.types.Type.Behaviour.Int
            )
    return None


def div_mod(self: TypeVisitor, left: int, right: int):
    """Division and modulus implementations."""

    if right == 0:
        raise ZeroDivisionError("static integer division or modulo by zero")
    division = abs(left) // abs(right)
    if (left < 0) != (right < 0):
        division = -division
    modulus = left - division * right
    # Use Python implementation.
    if self.ctx.cache.options.pynum and modulus and ((right ^ modulus) < 0):
        modulus += right
        division -= 1
    # Use C implementation.
    return division, modulus


def evaluate_static_binary(self: TypeVisitor, node: ast.BinaryExpr) -> ast.Expr | None:
    """
    Evaluate a static binary expression and return the resulting static expression.
    If the expression cannot be evaluated yet, return nullptr.
    Supported operators: (strings) +, ==, !=
    (ints) <, <=, >, >=, ==, !=, and, or, +, -, *, //, %, ^, |, &
    """

    left_type = node.lexpr.type
    right_type = node.rexpr.type
    assert node.type and left_type and right_type

    if right_type.static_kind is ast.types.Type.Behaviour.String:
        # Case: static strings
        if node.op == "+":
            # `"a" + "b"` -> `"ab"`
            lv, rv = left_type.str, right_type.str
            if lv is not None and rv is not None:
                return self.visit_expr(ast.StringExpr(Codon.unwrap(lv) + Codon.unwrap(rv)))
            if unbound := node.type.unbound:
                # Cannot be evaluated yet: just set the type
                unbound._static_kind = ast.types.Type.Behaviour.String
        else:
            # `"a" == "b"` -> `False` (also handles `!=`)
            lv, rv = left_type.str, right_type.str
            if lv is not None and rv is not None:
                eq = Codon.unwrap(lv) == Codon.unwrap(rv)
                transformed = self.visit_expr(ast.BoolExpr(eq if node.op == "==" else not eq))
                return transformed
            if unbound := node.type.unbound:
                # Cannot be evaluated yet: just set the type
                unbound._static_kind = ast.types.Type.Behaviour.Bool
        return None

    if left_type.literal and right_type.literal:
        # Case: static integers

        value = (
            int(Codon.unwrap(left_type.bool))
            if left_type.bool is not None
            else left_type.require_int
        )
        right = (
            int(Codon.unwrap(right_type.bool))
            if right_type.bool is not None
            else right_type.require_int
        )
        if node.op == "<":
            value = int(value < right)
        elif node.op == "<=":
            value = int(value <= right)
        elif node.op == ">":
            value = int(value > right)
        elif node.op == ">=":
            value = int(value >= right)
        elif node.op == "==":
            value = int(value == right)
        elif node.op == "!=":
            value = int(value != right)
        elif node.op == "&&":
            value = right if value else value
        elif node.op == "||":
            value = value if value else right
        elif node.op == "+":
            value += right
        elif node.op == "-":
            value -= right
        elif node.op == "*":
            value *= right
        elif node.op == "^":
            value ^= right
        elif node.op == "&":
            value &= right
        elif node.op == "|":
            value |= right
        elif node.op == ">>":
            value >>= right
        elif node.op == "<<":
            value <<= right
        elif node.op == "//":
            value = div_mod(self, value, right)[0]
        elif node.op == "%":
            value = div_mod(self, value, right)[1]
        else:
            assert False, f"unknown static operator {node.op}"
        comparisons = {"==", "!=", "<", "<=", ">", ">="}
        both_bools = left_type.bool is not None and right_type.bool is not None
        literal: ast.Expr = (
            cast(ast.Expr, ast.BoolExpr(bool(value)))
            if node.op in comparisons or (node.op in {"&&", "||"} and both_bools)
            else cast(ast.Expr, ast.IntExpr(value))
        )
        return self.visit_expr(literal)

    if unbound := node.type.unbound:
        comparisons = {"==", "!=", "<", "<=", ">", ">="}
        both_bools = left_type.bool is not None and right_type.bool is not None
        unbound._static_kind = (
            ast.types.Type.Behaviour.Bool
            if node.op in comparisons or (node.op in {"&&", "||"} and both_bools)
            else ast.types.Type.Behaviour.Int
        )
    return None


def transform_binary_simple(self: TypeVisitor, expr: ast.BinaryExpr) -> ast.Expr | None:
    """
    Transform a simple binary expression.
    @example
    `a and b`    -> `b if a else False`
    `a or b`     -> `True if a else b`
    `a in b`     -> `a.__contains__(b)`
    `a not in b` -> `not (a in b)`
    `a is not b` -> `not (a is b)`
    """

    # Case: simple transformations
    result: ast.Expr
    if expr.op == "&&":
        if expr.expected_type and expr.expected_type == ast.types.Stdlib.Bool:
            result = ast.IfExpr(
                expr.lexpr,
                ast.CallExpr(ast.DotExpr(expr.rexpr, member="__bool__")),
                ast.BoolExpr(False),
            )
        else:
            name = utils.get_temporary_var(self.ctx, "cond")
            if_expr = ast.IfExpr(
                ast.AssignExpr(ast.IdExpr(name), expr=expr.lexpr), expr.rexpr, ast.IdExpr(name)
            )
            if_expr.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Union)
            result = if_expr
    elif expr.op == "||":
        if expr.expected_type and expr.expected_type == ast.types.Stdlib.Bool:
            result = ast.IfExpr(
                expr.lexpr,
                ast.BoolExpr(True),
                ast.CallExpr(ast.DotExpr(expr.rexpr, member="__bool__")),
            )
        else:
            name = utils.get_temporary_var(self.ctx, "cond")
            if_expr = ast.IfExpr(
                ast.AssignExpr(ast.IdExpr(name), expr=expr.lexpr), ast.IdExpr(name), expr.rexpr
            )
            if_expr.expected_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Union)
            result = if_expr
    elif expr.op == "not in":
        result = ast.CallExpr(
            ast.DotExpr(
                ast.CallExpr(ast.DotExpr(expr.rexpr, member="__contains__"), items=[expr.lexpr]),
                member="__invert__",
            )
        )
    elif expr.op == "in":
        result = ast.CallExpr(ast.DotExpr(expr.rexpr, member="__contains__"), items=[expr.lexpr])
    elif (
        expr.op == "is"
        and isinstance(expr.lexpr, ast.NoneExpr)
        and isinstance(expr.rexpr, ast.NoneExpr)
    ):
        result = ast.BoolExpr(True)
    elif expr.op == "is" and isinstance(expr.lexpr, ast.NoneExpr):
        result = ast.BinaryExpr(expr.rexpr, op="is", rexpr=expr.lexpr)
    elif expr.op == "is not":
        result = ast.UnaryExpr("!", expr=ast.BinaryExpr(expr.lexpr, op="is", rexpr=expr.rexpr))
    else:
        return None
    return self.visit_expr(result)


def transform_binary_is(self: TypeVisitor, expr: ast.BinaryExpr) -> ast.Expr | None:
    """
    Transform a binary `is` expression by checking for type equality. Handle special `is
    None` cаses as well. See inside for details.
    """

    assert expr.type
    assert expr.op == "is", "not an is binary expression"
    has_side_left = utils.has_side_effect(expr.lexpr)
    has_side_right = utils.has_side_effect(expr.rexpr)

    def wrap_side(value: ast.Expr) -> ast.Expr:
        statements: List[ast.Stmt] = []
        if has_side_left:
            statements.append(ast.ExprStmt(expr.lexpr))
        if has_side_right:
            statements.append(ast.ExprStmt(expr.rexpr))
        wrapped: ast.Expr = (
            cast(ast.Expr, ast.StmtExpr(statements, expr=value)) if statements else value
        )
        # C++ revisits the wrapped expression after lowering the comparison.
        return self.visit_expr(self.visit_expr(wrapped))

    # Case: `is None` expressions
    if isinstance(expr.rexpr, ast.NoneExpr):
        left_cls = utils.extract_class_type(self.ctx, expr.lexpr)
        if left_cls.union and not utils.is_type_expr(expr.lexpr):
            return self.visit_expr(
                ast.CallExpr(
                    ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), "_isinstance"),
                    [expr.lexpr, cast(ast.Expr, ast.IdExpr(ast.types.Stdlib.NoneType))],
                )
            )
        if left_cls == ast.types.Stdlib.NoneType:
            return wrap_side(ast.BoolExpr(True))
        if left_cls != ast.types.Stdlib.Optional:
            # lhs is not optional: `return False`
            return wrap_side(ast.BoolExpr(False))

        # Special case: Optional[Optional[... Optional[NoneType]]...] == NoneType
        final_type: ast.types.Class | None = left_cls
        while final_type and Codon.unwrap(final_type)[0] == ast.types.Stdlib.Optional:
            final_type = Codon.unwrap(final_type)[0].cls
        assert final_type
        final_type = Codon.unwrap(final_type)[0].cls
        if not final_type:
            expr.type |= utils.instantiate_unbound(
                self.ctx, static_kind=ast.types.Type.Behaviour.Bool
            )
            return None
        if Codon.unwrap(final_type) == ast.types.Stdlib.NoneType:
            return wrap_side(ast.BoolExpr(True))

        # lhs is optional: `return lhs.__has__().__invert__()`
        link = expr.type.unbound
        if link and not expr.type.is_runtime:
            link._static_kind = ast.types.Type.Behaviour.Runtime
        return self.visit_expr(
            ast.CallExpr(
                ast.DotExpr(ast.CallExpr(ast.DotExpr(expr.lexpr, "__has__")), "__invert__")
            )
        )

    # Check the type equality (operand types and __raw__ pointers must match).
    if utils.is_type_expr(expr.lexpr) and utils.is_type_expr(expr.rexpr):
        lt_cls = utils.extract_type(self.ctx, expr.lexpr).cls
        rt_cls = utils.extract_type(self.ctx, expr.rexpr).cls
        if lt_cls is None or rt_cls is None:
            return None
        lt_u, rt_u = Codon.unwrap(lt_cls), Codon.unwrap(rt_cls)
        return wrap_side(ast.BoolExpr(lt_u.name == rt_u.name and lt_u.unify(rt_u, None) >= 0))

    lt_real = infer.realize(self.ctx, expr.lexpr.type)
    rt_real = infer.realize(self.ctx, expr.rexpr.type)
    if lt_real is None or rt_real is None:
        # Types not known: return early
        expr.type |= utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Bool)
        return None

    left_type, right_type = Codon.unwrap(lt_real).require_cls, Codon.unwrap(rt_real).require_cls

    def storage_name(typ: ast.types.Class) -> str:
        return (
            utils.get_tuple_storage_type(self.ctx, typ).realized_name()
            if typ.literal_tuple
            else typ.realized_name()
        )

    result: ast.Expr
    if not left_type.is_tuple and not right_type.is_tuple:
        # Both reference types: `return type._is(lhs, rhs)`
        result = ast.CallExpr(
            ast.IdExpr(ast.types.mangle(cls=Stdlib.Type, func="_is")), items=[expr.lexpr, expr.rexpr]
        )
    elif left_type == ast.types.Stdlib.Optional:
        # lhs is optional: `return lhs.__is_optional__(rhs)`
        result = ast.CallExpr(ast.DotExpr(expr.lexpr, member="__is_optional__"), items=[expr.rexpr])
    elif right_type == ast.types.Stdlib.Optional:
        # rhs is optional: `return rhs.__is_optional__(lhs)`
        result = ast.CallExpr(ast.DotExpr(expr.rexpr, member="__is_optional__"), items=[expr.lexpr])
    elif storage_name(left_type) != storage_name(right_type):
        # tuple names do not match: `return False`
        return wrap_side(ast.BoolExpr(value=False))
    else:
        # Same tuple types: `return lhs == rhs`
        result = ast.BinaryExpr(expr.lexpr, op="==", rexpr=expr.rexpr)
    return self.visit_expr(result)


def get_magic(op: str):
    """Return a binary magic opcode for the provided operator."""

    # Table of supported binary operations and the corresponding magic methods.
    magics = {
        "+": "add",
        "-": "sub",
        "*": "mul",
        "**": "pow",
        "/": "truediv",
        "//": "floordiv",
        "@": "matmul",
        "%": "mod",
        "<": "lt",
        "<=": "le",
        ">": "gt",
        ">=": "ge",
        "==": "eq",
        "!=": "ne",
        "<<": "lshift",
        ">>": "rshift",
        "&": "and",
        "|": "or",
        "^": "xor",
    }
    assert not (op not in magics), f"invalid binary operator '{op}'"
    right_magics = {
        "<": "gt",
        "<=": "ge",
        ">": "lt",
        ">=": "le",
        "==": "eq",
        "!=": "ne",
    }
    magic = magics[op]
    return magic, right_magics.get(op, f"r{magic}")


def transform_binary_inplace_magic(
    self: TypeVisitor, expr: ast.BinaryExpr, is_atomic: bool
) -> ast.Expr | None:
    """
    Transform an in-place binary expression.
    @example
    `a op= b` -> `a.__iopmagic__(b)`
    @param isAtomic if set, use atomic magics if available.
    """

    magic, _ = get_magic(expr.op)
    left_type = expr.lexpr.cls
    assert left_type is not None, "lhs type not known"
    left_u = Codon.unwrap(left_type)
    rhs_type: ast.types.Type | None = expr.rexpr.type

    method: ast.types.Function | None = None
    # Atomic operations: check if `lhs.__atomic_op__(Ptr[lhs], rhs)` exists
    if is_atomic:
        pointer = utils.instantiate(
            self.ctx, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Ptr), [left_u]
        )
        method = utils.best_method(
            self.ctx,
            left_u,
            f"__atomic_{magic}__",
            [cast(ast.types.Type | None, pointer), rhs_type],
        )
        if method:
            expr.lexpr = ast.CallExpr(ast.IdExpr(Stdlib.PtrOf), items=[expr.lexpr])

    # In-place operations: check if `lhs.__iop__(lhs, rhs)` exists
    if not method and expr.in_place:
        method = utils.best_method(
            self.ctx,
            left_u,
            f"__i{magic}__",
            [cast(ast.types.Type | None, left_u), rhs_type],
        )
    if method:
        result = ast.CallExpr(ast.IdExpr(method.func_name), items=[expr.lexpr, expr.rexpr])
        return self.visit_expr(result)

    return None


def transform_binary_magic(self: TypeVisitor, expr: ast.BinaryExpr) -> ast.Expr | None:
    """
    Transform a magic binary expression.
    @example
    `a op b` -> `a.__opmagic__(b)`
    """

    magic, right_magic = get_magic(expr.op)
    lt, rt = expr.lexpr.type, expr.rexpr.type
    assert lt and rt
    # Resolving only the receiver can leave a union argument inside concrete arithmetic
    # (e.g. an array plus an int-or-complex scalar). Select both active types through
    # a helper that evaluates operands once, in source order, before testing their tags.
    if lt.union or rt.union:
        return self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_binary")),
                [expr.lexpr, expr.rexpr, ast.StringExpr(expr.op)],
            )
        )
    if lt != Stdlib.PyObject and rt == Stdlib.PyObject:
        # Special case: `obj op pyobj` -> `rhs.__rmagic__(lhs)` on lhs
        # Assumes that pyobj implements all left and right magics
        l_var = utils.get_temporary_var(self.ctx, "l")
        r_var = utils.get_temporary_var(self.ctx, "r")
        return self.visit_expr(
            ast.StmtExpr(
                [
                    cast(ast.Stmt, ast.AssignStmt(ast.IdExpr(l_var), rhs=expr.lexpr)),
                    cast(ast.Stmt, ast.AssignStmt(ast.IdExpr(r_var), rhs=expr.rexpr)),
                ],
                expr=ast.CallExpr(
                    ast.DotExpr(ast.IdExpr(r_var), member=f"__{right_magic}__"),
                    items=[ast.IdExpr(l_var)],
                ),
            )
        )
    else:
        lt_cls = lt.cls
        rt_cls = rt.cls
        # Normal operations: check if `lhs.__magic__(lhs, rhs)` exists
        if lt_cls and (
            method := utils.best_method(
                self.ctx, Codon.unwrap(lt_cls), f"__{magic}__", [lt_cls, rt_cls]
            )
        ):
            # Normal case: `__magic__(lhs, rhs)`
            return self.visit_expr(
                ast.CallExpr(ast.IdExpr(method.func_name), items=[expr.lexpr, expr.rexpr])
            )
        elif rt_cls and (
            method := utils.best_method(
                self.ctx, Codon.unwrap(rt_cls), f"__{right_magic}__", [rt_cls, lt_cls]
            )
        ):
            # Right-side magics: check if `rhs.__rmagic__(rhs, lhs)` exists
            l_var = utils.get_temporary_var(self.ctx, "l")
            r_var = utils.get_temporary_var(self.ctx, "r")
            return self.visit_expr(
                ast.StmtExpr(
                    [
                        cast(ast.Stmt, ast.AssignStmt(ast.IdExpr(l_var), rhs=expr.lexpr)),
                        cast(ast.Stmt, ast.AssignStmt(ast.IdExpr(r_var), rhs=expr.rexpr)),
                    ],
                    expr=ast.CallExpr(
                        ast.IdExpr(method.func_name), [ast.IdExpr(r_var), ast.IdExpr(l_var)]
                    ),
                )
            )
        # Union candidate probing calls this helper directly, so Optional unwrapping
        # cannot live only in visit(BinaryExpr): nullable integer alternatives would
        # otherwise lose valid arithmetic. Try declared/reflected methods first to
        # preserve Optional's own operations, including None-aware equality.
        # TODO: refactor visit() not to error on bad call so that it can be reused.
        elif lt_cls == ast.types.Stdlib.Optional:
            unwrapped = ast.BinaryExpr(
                self.visit_expr(
                    ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), [expr.lexpr])
                ),
                expr.op,
                expr.rexpr,
                in_place=expr.in_place,
            )
            return transform_binary_inplace_magic(self, unwrapped, False) or transform_binary_magic(
                self, unwrapped
            )
        else:
            return None


def transform_static_tuple_index(
    self: TypeVisitor,
    tuple_type: ast.types.Class,
    expr: ast.Expr,
    index: ast.Expr,
) -> Tuple[bool, ast.Expr | None]:
    """
    Given a tuple type and the expression `expr[index]`, check if an `index` is static
    (integer or slice). If so, statically extract the specified tuple item or a
    sub-tuple (if the index is a slice).
    Works only on normal tuples and partial functions.
    """

    # TODO: remove
    def ok(val: ast.Expr | None) -> Tuple[bool, ast.Expr | None]:
        return True, val

    def nope() -> Tuple[bool, ast.Expr | None]:
        return False, None

    assert expr.type
    is_static_str = expr.type.static_kind is ast.types.Type.Behaviour.String
    if is_static_str and not expr.type.can_realize():
        return ok(None)
    if not is_static_str:
        if not tuple_type.is_tuple:
            return nope()
        if tuple_type != ast.types.Stdlib.Tuple:
            if tuple_type == ast.types.Stdlib.Optional:
                if new_tuple := tuple_type[0].cls:
                    unwrapped = self.visit_expr(
                        ast.CallExpr(ast.IdExpr(ast.types.Stdlib.OptionalUnwrap), items=[expr])
                    )
                    return transform_static_tuple_index(
                        self, Codon.unwrap(new_tuple), unwrapped, index
                    )
                return ok(None)
            return nope()

    def get_integer(value: ast.Expr | None, default: int) -> Tuple[bool, int]:
        """Extract the static integer value from expression"""
        if value is None:
            return True, default
        result = self.visit_expr(Codon.unwrap(value).clone())
        assert result.type
        if (i := result.type.int) is not None:
            return True, Codon.unwrap(i)
        return False, default

    str_value = expr.type.require_str if is_static_str else ""
    class_fields = utils.get_class_fields(self.ctx, tuple_type) if not is_static_str else []
    size = len(str_value) if is_static_str else len(class_fields)
    start, stop, step = 0, size, 1
    multiple = False
    int_ok, int_val = get_integer(index, start)
    if int_ok:
        # Case: `tuple[int]`
        start = translate_index(self, int_val, stop)
    elif isinstance(index, ast.SliceExpr):
        # Case: `tuple[int:int:int]`
        idx_slice = cast(ast.SliceExpr, index)
        start_ok, start = get_integer(idx_slice.start, start)
        stop_ok, stop = get_integer(idx_slice.stop, stop)
        step_ok, step = get_integer(idx_slice.step, step)
        if not start_ok or not stop_ok or not step_ok:
            return nope()

        # Adjust slice indices (Python slicing rules)
        if idx_slice.step and idx_slice.start is None:
            start = 0 if step > 0 else size - 1
        if idx_slice.step and idx_slice.stop is None:
            stop = size if step > 0 else -(size + 1)
        start_ref = [start]
        stop_ref = [stop]
        slice_adjust_indices(self, size, start_ref, stop_ref, step)
        start, stop = start_ref[0], stop_ref[0]
        multiple = True
    else:
        return nope()

    # Static string slicing
    if is_static_str:
        value = (
            str_value[start]
            if not multiple
            else "".join(str_value[i] for i in range(start, stop, step))
        )
        return ok(self.visit_expr(ast.StringExpr(value)))
    if not multiple:
        literal = tuple_type[start].literal if tuple_type.literal_tuple else None
        if literal:
            val_expr: ast.Expr = Codon.unwrap(literal).get_static_expr()
            if utils.has_side_effect(expr):
                val_expr = ast.StmtExpr(ast.ExprStmt(expr), val_expr)
            return ok(self.visit_expr(val_expr))
        return ok(self.visit_expr(ast.DotExpr(expr, member=class_fields[start].name)))

    # Tuple slicing: generate a sub-tuple
    name = ast.IdExpr(utils.get_temporary_var(self.ctx, "tup"))
    assignment = ast.AssignStmt(name, rhs=expr)
    tuple_items: List[ast.Expr] = []
    for idx in range(start, stop, step):
        if idx < 0 or idx >= size:
            raise TypecheckError(
                self.ctx.node_stack[-1],
                f"tuple index out of range (expected 0..{size - 1}, got instead {idx})",
            )
        tuple_items.append(ast.DotExpr(cast(ast.Expr, name.clone()), member=class_fields[idx].name))
    classes.generate_tuple(self.ctx, len(tuple_items))
    result = ast.StmtExpr(
        [cast(ast.Stmt, assignment)],
        expr=ast.CallExpr(ast.IdExpr(ast.types.Stdlib.Tuple), items=tuple_items),
    )
    return ok(self.visit_expr(result))


def translate_index(self: TypeVisitor, idx: int, length: int, clamp: bool = False):
    """
    Follow Python indexing rules for static tuple indices.
    Taken from https://github.com/python/cpython/blob/main/Objects/sliceobject.c.
    """

    if idx < 0:
        idx += length
    if clamp:
        idx = max(idx, 0)
        idx = min(idx, length)
    elif idx < 0 or idx >= length:
        raise TypecheckError(
            self.ctx.node_stack[-1],
            f"tuple index out of range (expected 0..{length - 1}, got instead {idx})",
        )
    return idx


def slice_adjust_indices(
    self: TypeVisitor, length: int, start: List[int], stop: List[int], step: int
) -> int:
    """
    Follow Python slice indexing rules for static tuple indices.
    Taken from https://github.com/python/cpython/blob/main/Objects/sliceobject.c.
    Quote (sliceobject.c:269): "this is harder to get right than you might think"
    """

    if step == 0:
        raise TypecheckError(self.ctx.node_stack[-1], "slice step cannot be zero")
    if start[0] < 0:
        start[0] += length
        if start[0] < 0:
            start[0] = -1 if step < 0 else 0
    elif start[0] >= length:
        start[0] = length - 1 if step < 0 else length

    if stop[0] < 0:
        stop[0] += length
        if stop[0] < 0:
            stop[0] = -1 if step < 0 else 0
    elif stop[0] >= length:
        stop[0] = length - 1 if step < 0 else length

    if step < 0:
        if stop[0] < start[0]:
            return (start[0] - stop[0] - 1) // (-step) + 1
    elif start[0] < stop[0]:
        return (stop[0] - start[0] - 1) // step + 1
    return 0
