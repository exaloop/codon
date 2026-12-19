# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


import copy
from dataclasses import dataclass
from typing import TYPE_CHECKING

from ... import ast
from ...ast.types import Stdlib
from .ctx import (
    ConditionFacts,
    NarrowingFact,
    NarrowingPath,
    StmtNarrowingEffect,
    TypeContext,
)

if TYPE_CHECKING:
    from . import TypeVisitor


from . import utils

# Flow-sensitive type narrowing helpers (mirroring narrowing.cpp).

def _copy_narrowings(
    src: dict[NarrowingPath, NarrowingFact],
) -> dict[NarrowingPath, NarrowingFact]:
    return {p: copy.copy(f) for p, f in src.items()}


@dataclass(init=False)
class NarrowingScope:
    """RAII-style guard for branching narrowing state (mirrors TypecheckVisitor::NarrowingScope)."""

    ctx: TypeContext
    base: dict[NarrowingPath, NarrowingFact]
    outer_effect: StmtNarrowingEffect | None
    committed: bool

    def __init__(self, ctx: TypeContext):
        self.ctx = ctx
        self.base = _copy_narrowings(ctx.narrowings)
        self.outer_effect = ctx.active_stmt_effect
        self.committed = False
        ctx.active_stmt_effect = None

    def __enter__(self) -> NarrowingScope:
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        if not self.committed:
            self.ctx.narrowings = self.base
            self.ctx.active_stmt_effect = self.outer_effect
        return False

    def enter(
        self,
        facts: dict[NarrowingPath, NarrowingFact] | None = None,
        from_map: dict[NarrowingPath, NarrowingFact] | None = None,
    ):
        self.ctx.narrowings = _copy_narrowings(self.base if from_map is None else from_map)
        if facts is not None:
            apply_narrowing_facts(self.ctx, facts)

    def leave(self) -> dict[NarrowingPath, NarrowingFact]:
        return _copy_narrowings(self.ctx.narrowings)

    def commit(
        self,
        result: dict[NarrowingPath, NarrowingFact],
        stmt_for_effect: ast.Stmt | None = None,
    ):
        self.committed = True
        self.ctx.active_stmt_effect = self.outer_effect
        eff = diff_narrowings(self.base, result, track_added=stmt_for_effect is not None)
        self.ctx.narrowings = result
        if not eff.empty():
            if self.outer_effect is not None:
                self.outer_effect.merge_from(eff)
            elif stmt_for_effect is not None:
                sid = id(stmt_for_effect)
                if existing := self.ctx.stmt_effects.get(sid):
                    existing.merge_from(eff)
                else:
                    self.ctx.stmt_effects[sid] = eff


def set_condition_facts(
    ctx: TypeContext,
    cond: ast.Expr | None,
    subject: ast.Expr | None,
    on_true: ast.types.Type | None,
    on_false: ast.types.Type | None = None,
):
    if cond is None or subject is None:
        return
    path, imm = extract_narrowing_path(ctx, subject)
    if path is None:
        return
    cf = ConditionFacts()
    if on_true is not None and on_true.can_realize():
        cf.on_true[path] = NarrowingFact(on_true, False, imm)
    if on_false is not None and on_false.can_realize():
        cf.on_false[path] = NarrowingFact(on_false, False, imm)
    if not cf.empty():
        ctx.cond_facts[id(cond)] = cf


def intersect_narrowings(
    acc: dict[NarrowingPath, NarrowingFact],
    branch: dict[NarrowingPath, NarrowingFact],
):
    to_remove: list[NarrowingPath] = []
    for path, fact in acc.items():
        if bfact := branch.get(path):
            if bfact.stale:
                fact.stale = True
        else:
            to_remove.append(path)
    for path in to_remove:
        del acc[path]


def merge_branch_narrowings(
    base: dict[NarrowingPath, NarrowingFact],
    branch_a: dict[NarrowingPath, NarrowingFact],
    exits_a: bool,
    branch_b: dict[NarrowingPath, NarrowingFact],
    exits_b: bool,
) -> dict[NarrowingPath, NarrowingFact]:
    if exits_a and not exits_b:
        return branch_b
    if exits_b and not exits_a:
        return branch_a
    merged = _copy_narrowings(base)
    intersect_narrowings(merged, branch_a)
    intersect_narrowings(merged, branch_b)
    return merged


def diff_narrowings(
    before: dict[NarrowingPath, NarrowingFact],
    after: dict[NarrowingPath, NarrowingFact],
    track_added: bool = False,
) -> StmtNarrowingEffect:
    eff = StmtNarrowingEffect()
    for path, old_fact in before.items():
        new_fact = after.get(path)
        if new_fact is None:
            eff.killed.append(path)
        elif new_fact.stale and not old_fact.stale:
            eff.calls_occurred = True
    if track_added:
        for path, new_fact in after.items():
            old_fact = before.get(path)
            if old_fact is None or (
                old_fact.target_type.can_realize()
                and new_fact.target_type.can_realize()
                and old_fact.target_type.realized_name() != new_fact.target_type.realized_name()
            ):
                eff.added[path] = copy.copy(new_fact)
    return eff


def combine_logical_condition_facts(
    is_and: bool,
    lf: ConditionFacts,
    rf: ConditionFacts,
    after_rhs: dict[NarrowingPath, NarrowingFact],
) -> ConditionFacts:
    def intersect_facts(
        a: dict[NarrowingPath, NarrowingFact], b: dict[NarrowingPath, NarrowingFact]
    ) -> dict[NarrowingPath, NarrowingFact]:
        out: dict[NarrowingPath, NarrowingFact] = {}
        for path, fa in a.items():
            if fb := b.get(path):
                if (
                    fa.target_type.can_realize()
                    and fb.target_type.can_realize()
                    and fa.target_type.realized_name() == fb.target_type.realized_name()
                ):
                    merged = copy.copy(fa)
                    merged.stale = fa.stale or fb.stale
                    out[path] = merged
        return out

    def union_surviving(
        lhs: dict[NarrowingPath, NarrowingFact], rhs: dict[NarrowingPath, NarrowingFact]
    ) -> dict[NarrowingPath, NarrowingFact]:
        out: dict[NarrowingPath, NarrowingFact] = {}
        for path in lhs:
            if aft := after_rhs.get(path):
                out[path] = copy.copy(aft)
        for path, f in rhs.items():
            out[path] = copy.copy(f)
        return out

    combined = ConditionFacts()
    if is_and:
        combined.on_true = union_surviving(lf.on_true, rf.on_true)
        combined.on_false = intersect_facts(lf.on_false, rf.on_false)
    else:
        combined.on_true = intersect_facts(lf.on_true, rf.on_true)
        combined.on_false = union_surviving(lf.on_false, rf.on_false)
    return combined


def extract_narrowing_path(
    ctx: TypeContext, e: ast.Expr | None
) -> tuple[NarrowingPath | None, bool]:
    if e is None:
        return None, False

    def unwrap_expr(cur: ast.Expr | None) -> ast.Expr | None:
        while cur is not None:
            if isinstance(cur, ast.StmtExpr):
                cur = cur.expr
                continue
            if isinstance(cur, ast.CallExpr) and cur.items:
                if (
                    isinstance(cur.expr, ast.IdExpr)
                    and cur.expr.type
                    and cur.expr.type.func
                ):
                    fn = cur.expr.type.func.func_name
                    if is_narrowing_extractor(fn) or fn.startswith(
                        ast.types.mangle(cls=Stdlib.Capsule, func="_get")
                    ):
                        cur = cur.items[0].value
                        continue
            break
        return cur

    fields: list[str] = []
    receivers: list[ast.Expr] = []
    cur = unwrap_expr(e)
    while isinstance(cur, ast.DotExpr):
        fields.append(cur.member)
        receivers.append(cur.expr)
        cur = unwrap_expr(cur.expr)
    if not isinstance(cur, ast.IdExpr):
        return None, False
    val = ctx.find_at(cur.value, ctx.time) or ctx.find_at(cur.value)
    if not val or not val.is_var():
        return None, False

    fields.reverse()
    imm = not val.is_global() and val.type != Stdlib.Capsule
    for recv in receivers:
        if not imm:
            break
        cls = recv.cls
        if not cls or not cls.is_tuple:
            imm = False
    return NarrowingPath(val.canonical, fields), imm


def extract_condition_facts(ctx: TypeContext, e: ast.Expr | None) -> ConditionFacts:
    if e is None:
        return ConditionFacts()
    if found := ctx.cond_facts.get(id(e)):
        return found
    head = utils.get_head_expr(e)
    if head is not e:
        if found := ctx.cond_facts.get(id(head)):
            return found

    # Optional truthiness: `if x:` / `if (x := expr):` guarantees `x is not None`.
    cls = head.cls
    if cls and cls == Stdlib.Optional and cls.can_realize():
        inner = cls[0].cls
        if inner and inner != Stdlib.NoneType and inner.can_realize():
            path, imm = extract_narrowing_path(ctx, e)
            if path is not None:
                facts = ConditionFacts()
                facts.on_true[path] = NarrowingFact(inner, False, imm)
                if not utils.find_method(ctx, inner, "__bool__"):
                    facts.on_false[path] = NarrowingFact(
                        utils.get_stdlib_type(ctx, Stdlib.NoneType), False, imm
                    )
                return facts

    # Direct bound calls to Any._isinstance / Optional._isinstance / RTTIType._isinstance
    if isinstance(head, ast.CallExpr) and head.items:
        if head.expr.type and (fn := head.expr.type.func):
            fn_name = fn.func_name
            any_is = ast.types.mangle(cls=Stdlib.Any, func="_isinstance")
            opt_is = ast.types.mangle(cls=Stdlib.Optional, func="_isinstance")
            rtti_is = ast.types.mangle(cls=Stdlib.RTTIType, func="_isinstance")
            if (
                fn_name.startswith(any_is)
                or fn_name.startswith(opt_is)
                or fn_name.startswith(rtti_is)
            ):
                obj_expr = head.items[0].value
                obj_cls = utils.extract_class_type(ctx, obj_expr) if obj_expr.type and obj_expr.type.cls else None
                target_type: ast.types.Type | None = None
                if len(head.items) >= 2 and utils.is_type_expr(head.items[1].value):
                    target_type = utils.extract_type(ctx, head.items[1].value)
                else:
                    for g in fn.func_generics:
                        uname = utils.get_unmangled_name(ctx, g.name)
                        if uname in ("T", "U"):
                            target_type = g.type
                            break
                if obj_cls and obj_cls.can_realize() and target_type and target_type.can_realize():
                    path, imm = extract_narrowing_path(ctx, obj_expr)
                    if path is not None:
                        facts = ConditionFacts()
                        facts.on_true[path] = NarrowingFact(target_type, False, imm)
                        if obj_cls == Stdlib.Optional and target_type == Stdlib.NoneType:
                            inner = obj_cls[0].cls
                            if inner and inner != Stdlib.NoneType and inner.can_realize():
                                facts.on_false[path] = NarrowingFact(inner, False, imm)
                        return facts
    return ConditionFacts()


def apply_narrowing_read(
    visitor: TypeVisitor, e: ast.Expr | None, path: NarrowingPath
) -> ast.Expr | None:
    ctx = visitor.ctx
    if e is None or ctx.suppress_narrowing or e.has(ast.Attr.ExprNoNarrow):
        return None
    fact = ctx.narrowings.get(path)
    if fact is None:
        return None
    if not fact.target_type.can_realize() or fact.target_type == Stdlib.NoneType:
        return None
    if not e.type or not e.type.cls:
        return None
    cur_cls = utils.extract_class_type(ctx, e)
    if not cur_cls.can_realize():
        return None
    if cur_cls.realized_name() == fact.target_type.realized_name():
        return None

    e.set(ast.Attr.ExprNoNarrow)
    head = utils.get_head_expr(e)
    if head is not e:
        head.set(ast.Attr.ExprNoNarrow)

    target_id = ast.IdExpr(fact.target_type.realized_name())
    wrapped: ast.Expr | None = None
    if cur_cls == Stdlib.Optional:
        inner = cur_cls[0].cls
        same_as_inner = bool(inner and inner.realized_name() == fact.target_type.realized_name())
        if not fact.stale:
            if same_as_inner:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__val__")), [e]
                )
            else:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="_getinstance")),
                    [e, target_id],
                )
        else:
            if same_as_inner:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__unwrap__")), [e]
                )
            else:
                unwrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__unwrap__")), [e]
                )
                if inner and inner == Stdlib.Any:
                    wrapped = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="__cast__")),
                        [unwrapped, target_id],
                    )
                elif inner and inner.union:
                    wrapped = ast.CallExpr(
                        ast.DotExpr(ast.IdExpr(Stdlib.Union), "_get"), [unwrapped, target_id]
                    )
                else:
                    wrapped = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_cast")),
                        [unwrapped, target_id],
                    )
    elif cur_cls == Stdlib.Any:
        if not fact.stale:
            wrapped = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="_getinstance")), [e, target_id]
            )
        else:
            wrapped = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="__cast__")), [e, target_id]
            )
    elif cur_cls.union:
        direct_member = any(
            m.realized_name() == fact.target_type.realized_name()
            for m in cur_cls.require_union.get_realization_types()
        )
        if not fact.stale and direct_member:
            wrapped = ast.CallExpr(
                ast.DotExpr(ast.IdExpr(Stdlib.Union), "_get_data"), [e, target_id]
            )
        else:
            wrapped = ast.CallExpr(
                ast.DotExpr(ast.IdExpr(Stdlib.Union), "_get"), [e, target_id]
            )
    else:
        cur_data = utils.get_class(ctx, cur_cls)
        tgt_cls = fact.target_type.cls
        tgt_data = utils.get_class(ctx, tgt_cls) if tgt_cls else None
        if cur_data and tgt_data and cur_data.has_rtti() and tgt_data.has_rtti():
            if not fact.stale:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_getinstance")),
                    [e, target_id],
                )
            else:
                wrapped = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_cast")),
                    [e, target_id],
                )
        else:
            return None

    wrapped.info = e.info
    res = visitor.visit_expr(wrapped)
    res.set(ast.Attr.AutoGenerated)
    return res


def apply_narrowing_facts(ctx: TypeContext, facts: dict[NarrowingPath, NarrowingFact]):
    for path, fact in facts.items():
        ctx.narrowings[path] = copy.copy(fact)


def kill_narrowing_path(ctx: TypeContext, path: NarrowingPath):
    to_remove = [p for p in ctx.narrowings if path.is_prefix_of(p)]
    for p in to_remove:
        del ctx.narrowings[p]
    if ctx.active_stmt_effect is not None:
        ctx.active_stmt_effect.killed.append(path)


def kill_narrowing_field(ctx: TypeContext, field: str):
    for path, fact in ctx.narrowings.items():
        if not fact.immutable_path and path.has_field(field):
            fact.stale = True
    if ctx.active_stmt_effect is not None:
        ctx.active_stmt_effect.killed_fields.append(field)


def downgrade_narrowings_on_call(ctx: TypeContext):
    for fact in ctx.narrowings.values():
        if not fact.immutable_path:
            fact.stale = True
    if ctx.active_stmt_effect is not None:
        ctx.active_stmt_effect.calls_occurred = True


def apply_stmt_effect(ctx: TypeContext, eff: StmtNarrowingEffect):
    for p in eff.killed:
        kill_narrowing_path(ctx, p)
    for f in eff.killed_fields:
        kill_narrowing_field(ctx, f)
    if eff.calls_occurred:
        downgrade_narrowings_on_call(ctx)
    apply_narrowing_facts(ctx, eff.added)
    if ctx.active_stmt_effect is not None:
        for p, fact in eff.added.items():
            ctx.active_stmt_effect.added[p] = copy.copy(fact)


def peel_narrowing_read(e: ast.Expr | None) -> ast.Expr | None:
    if not isinstance(e, ast.CallExpr) or not e.has(ast.Attr.AutoGenerated) or not e.items:
        return None
    cur: ast.Expr | None = e.items[0].value
    while cur is not None and not cur.has(ast.Attr.ExprNoNarrow):
        if not isinstance(cur, ast.CallExpr) or not cur.items:
            return None
        cur = cur.items[0].value
    return cur if (cur is not None and cur.has(ast.Attr.ExprNoNarrow)) else None


def is_narrowing_extractor(fn_name: str, include_rtti: bool = True) -> bool:
    prefixes = (
        ast.types.mangle(cls=Stdlib.Optional, func="__val__"),
        ast.types.mangle(cls=Stdlib.Optional, func="__unwrap__"),
        ast.types.mangle(cls=Stdlib.Optional, func="_getinstance"),
        ast.types.mangle(cls=Stdlib.Any, func="__unwrap__"),
        ast.types.mangle(cls=Stdlib.Any, func="__cast__"),
        ast.types.mangle(cls=Stdlib.Any, func="_getinstance"),
        ast.types.mangle(cls=Stdlib.Union, func="_get_data"),
        ast.types.mangle(cls=Stdlib.Union, func="_get"),
    )
    if any(fn_name.startswith(p) for p in prefixes):
        return True
    if include_rtti:
        rtti_prefixes = (
            ast.types.mangle(cls=Stdlib.RTTIType, func="_getinstance"),
            ast.types.mangle(cls=Stdlib.RTTIType, func="_cast"),
        )
        if any(fn_name.startswith(p) for p in rtti_prefixes):
            return True
    return False


def is_narrowing_check(fn_name: str, include_rtti: bool = True) -> bool:
    prefixes = (
        ast.types.mangle(cls=Stdlib.Optional, func="__has__"),
        ast.types.mangle(cls=Stdlib.Optional, func="_isinstance"),
        ast.types.mangle(cls=Stdlib.Any, func="_isinstance"),
        ast.types.mangle(cls=Stdlib.Union, func="_get_tag"),
        ast.types.mangle(cls=Stdlib.Union, func="_isinstance"),
    )
    if any(fn_name.startswith(p) for p in prefixes):
        return True
    if include_rtti:
        if fn_name.startswith(ast.types.mangle(cls=Stdlib.RTTIType, func="_isinstance")):
            return True
    return False


def is_pure_narrowing_call(fn: ast.types.Function | None) -> bool:
    if not fn or not fn.ast:
        return False
    if fn.ast.has(ast.Attr.Internal):
        return True
    if (
        fn.ast.has_function_attr(ast.types.mangle(func="pure"))
        or fn.ast.has_function_attr(
            ast.types.mangle("std.internal.attributes", func="no_side_effect")
        )
        or fn.ast.has_function_attr(
            ast.types.mangle("std.internal.attributes", func="llvm_memory_none")
        )
    ):
        return True
    name = fn.func_name
    pure_prefixes = (
        ast.types.mangle(cls=Stdlib.Bool, func="__bool__"),
        ast.types.mangle(cls=Stdlib.Bool, func="__invert__"),
        ast.types.mangle(cls=Stdlib.Type, func="_is"),
        ast.types.mangle(cls=Stdlib.Capsule, func="_get"),
        ast.types.mangle(cls=Stdlib.Internal, func="undef"),
    )
    return (
        is_narrowing_extractor(name)
        or is_narrowing_check(name)
        or any(name.startswith(p) for p in pure_prefixes)
    )


def stmt_always_exits(s: ast.Stmt | None) -> bool:
    if s is None:
        return False
    if isinstance(s, (ast.ReturnStmt, ast.ThrowStmt, ast.BreakStmt, ast.ContinueStmt)):
        return True
    if isinstance(s, ast.SuiteStmt):
        return any(stmt_always_exits(item) for item in s.items)
    if isinstance(s, ast.IfStmt):
        return (
            s.if_suite is not None
            and s.else_suite is not None
            and stmt_always_exits(s.if_suite)
            and stmt_always_exits(s.else_suite)
        )
    return False


def kill_loop_mutations(ctx: TypeContext, loop: ast.Stmt | None):
    from .. import scope

    if loop is None or not ctx.narrowings:
        return
    muts = loop.get(ast.Attr.LoopMutations, scope.LoopMutations)
    if muts is None:
        return

    to_remove: list[NarrowingPath] = []
    for path, fact in ctx.narrowings.items():
        root = path.root
        killed = root in muts.vars or utils.get_unmangled_name(ctx, root) in muts.vars
        if not killed and not fact.immutable_path:
            for f in path.fields:
                if f in muts.fields:
                    killed = True
                    break
        if killed:
            to_remove.append(path)
        elif muts.has_calls and not fact.immutable_path:
            fact.stale = True
            if ctx.active_stmt_effect is not None:
                ctx.active_stmt_effect.calls_occurred = True
    for path in to_remove:
        del ctx.narrowings[path]
        if ctx.active_stmt_effect is not None:
            ctx.active_stmt_effect.killed.append(path)
