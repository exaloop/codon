# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


import copy
from dataclasses import dataclass
from typing import TYPE_CHECKING, cast

from ... import ast, cache, error
from ...ast.types import Stdlib
from ...bridge import CODON, Codon, Dict, List, Set, Tuple
from ...error import TypecheckError
from . import utils
from .ctx import Item, TypeContext

if TYPE_CHECKING:
    from . import TypeVisitor


@dataclass(init=False)
class InitializedFields:
    """Initialization facts for the tracked receiver on a modeled control-flow path."""

    fields: Set[str]
    aliases: Set[str]
    reachable: bool

    def __init__(
        self,
        fields: Set[str] | None = None,
        aliases: Set[str] | None = None,
        reachable: bool = True,
    ):
        # Fields assigned on every reachable path merged into this state.
        self.fields = set() if fields is None else Codon.unwrap(fields).copy()
        # Local names known to refer to the receiver, including supported wrappers.
        self.aliases = set() if aliases is None else Codon.unwrap(aliases).copy()
        # Whether execution can continue along the current path.
        self.reachable = reachable

    def clone(self):
        return InitializedFields(self.fields, self.aliases, self.reachable)

    def intersect(self, other):
        """
        Keep only facts shared by continuing paths; terminated paths impose no facts.
        """
        if not other.reachable:
            return
        if not self.reachable:
            self.fields, self.aliases, self.reachable = set(other.fields), set(other.aliases), True
        else:
            self.fields.intersection_update(other.fields)
            self.aliases.intersection_update(other.aliases)


@dataclass(init=False)
class ReboundLocalsVisitor(ast.NodeVisitor):
    names: Set[str]

    def __init__(self):
        self.names = set()

    def visit_FunctionStmt(self, node):
        pass

    def visit_ClassStmt(self, node):
        pass

    def visit_AssignStmt(self, node):
        if isinstance(node.lhs, ast.IdExpr):
            self.names.add(cast(ast.IdExpr, node.lhs).value)
        self.generic_visit(node)

    def visit_ForStmt(self, node):
        if isinstance(node.var, ast.IdExpr):
            self.names.add(cast(ast.IdExpr, node.var).value)
        self.generic_visit(node)

    def visit_Except(self, node):
        self.names.add(node.var)
        self.generic_visit(node)


@dataclass(init=False)
class FieldInitializationVisitor(ast.NodeVisitor):
    """
    Conservatively track field writes in a realized AST, following known helpers.

    Conservatively track constructor field writes in a realized, typed AST.
    Follow known helper bodies so delegated initialization is not spuriously rejected;
    this analysis emits diagnostics only and does not insert runtime field guards.
    """

    ctx: TypeContext
    receiver: cache.ClassData.Realization
    active: Set[Tuple[int, int]]
    summaries: Dict[Tuple[int, int], InitializedFields]
    state: InitializedFields
    exits: List[Tuple[str, InitializedFields]]
    exceptions: List[InitializedFields]

    def __init__(
        self,
        ctx: TypeContext,
        receiver: cache.ClassData.Realization,
        active: Set[Tuple[int, int]],
        summaries: Dict[Tuple[int, int], InitializedFields],
    ):
        # Provides specialized helper bodies after call resolution.
        # Concrete receiver realization used to resolve cooperative super() dispatch.
        self.ctx = ctx
        self.receiver = receiver
        # Shared recursion guard keyed by helper body and tracked parameter position.
        # Reuse completed summaries across shared helper paths. A recursion guard alone
        # does not prevent exponential work when both branches call the same next helper.
        # The parameter index distinguishes writes to different receivers in one helper.
        self.active = active
        self.summaries = summaries
        # Facts at the current point in the body being analyzed.
        self.state = InitializedFields()
        # Pending abrupt exits, intercepted by enclosing loops and finally blocks.
        # Facts shared by potential exceptions in each enclosing protected region.
        self.exits = []
        self.exceptions = []

    def visit(self, node):
        """
        Ignore expression effects on paths that have already terminated.

        Stop traversing statements after an abrupt control-flow transfer.
        """
        if node and self.state.reachable:
            n = Codon.unwrap(node)
            return n.accept(self)

    def record_exception(self):
        if self.state.reachable and self.exceptions:
            self.exceptions[-1].intersect(self.state)

    def forget_rebound_aliases(self, node):
        rebound = ReboundLocalsVisitor()
        rebound.visit(node)
        self.state.aliases.difference_update(rebound.names)

    def analyze_loop_body(self, body):
        incoming = self.state.clone()
        previous = len(self.exits)
        self.visit(body)
        pending = self.exits[previous:]
        self.exits = self.exits[:previous]
        self.state = incoming
        for kind, state in pending:
            if kind == "break":
                self.state.intersect(state)
            elif kind == "return":
                self.exits.append((kind, state))

    def is_instance(self, expr: ast.Expr) -> bool:
        """
        Recognize receiver aliases through known casts and lowered super() wrappers.
        Super.__getattr__ captures the receiver in a Partial's first bound argument;
        its dispatcher extracts Super._obj before calling the base implementation.
        """
        match expr:
            case ast.IdExpr(value=value):
                return value in self.state.aliases
            case ast.DotExpr(expr=source, member="_obj") if (
                source.type is not None and source.type == Stdlib.SuperType
            ):
                return self.is_instance(source)
            case ast.DotExpr(expr=ast.DotExpr(expr=source, member="args"), member="item1") if (
                source.type is not None and source.type == Stdlib.Partial
            ):
                return self.is_instance(source)
            case ast.CallExpr(expr=callee, items=items) if items:
                fn = callee.type.func if callee.type else None
                if not fn:
                    return False
                if fn.func_name.startswith(
                    (
                        ast.types.mangle("std.internal.types.rtti", func="force_cast"),
                        ast.types.mangle(cls=Stdlib.Type, func="_force_cast"),
                        ast.types.mangle(cls=Stdlib.SuperType, func="__getattr__"),
                    )
                ):
                    return self.is_instance(items[0].value)
                if fn.func_name.startswith(ast.types.mangle(cls=Stdlib.SuperType, func="__new__")):
                    return any(self.is_instance(a.value) for a in items)
        return False

    def analyze(self, fn, argument):
        """
        Summarize normal exits with the receiver bound to an AST parameter index.
        Recursive re-entry contributes no new facts rather than assuming a write.
        Publish a summary only after merging all exits, never from a partial traversal.
        """
        if fn.async_ or fn.has(ast.Attr.IsGenerator):
            return InitializedFields()
        key = (id(fn), argument)
        if key in self.summaries:
            return self.summaries[key].clone()
        if key in self.active:
            return self.state.clone()
        self.active.add(key)
        self.state.aliases.add(fn.items[argument].name)
        self.visit(fn.suite)
        for kind, state in self.exits:
            if kind == "return":
                self.state.intersect(state)
        self.active.remove(key)
        self.summaries[key] = self.state.clone()
        return self.state

    def visit_FunctionStmt(self, node):
        """
        Declaring a nested function does not execute its initialization helpers.
        """
        pass

    def visit_ClassStmt(self, node):
        """
        Nested class bodies do not initialize the tracked receiver.
        """
        pass

    def visit_AssignStmt(self, node):
        """
        Track local receiver aliases, discarding them when reassigned to other values.
        """
        self.visit(node.rhs)
        if isinstance(node.lhs, ast.IdExpr) and node.rhs:
            lhs_id = cast(ast.IdExpr, node.lhs)
            if self.is_instance(Codon.unwrap(node.rhs)):
                self.state.aliases.add(lhs_id.value)
            else:
                self.state.aliases.discard(lhs_id.value)

    def visit_AssignMemberStmt(self, node):
        """
        Credit writes to the receiver only after evaluating their operands.
        """
        self.visit(node.lhs)
        self.visit(node.rhs)
        if self.is_instance(node.lhs):
            self.state.fields.add(node.member)

    def visit_CallExpr(self, node):
        """
        Incorporate guaranteed writes from known helpers receiving the receiver.
        Typed calls omit generic arguments, so match only value parameters in the AST.
        """
        self.generic_visit(node)
        if not self.state.reachable:
            return
        self.record_exception()
        fn = node.expr.type.func if node.expr.type else None
        if not fn:
            return
        from .special import get_virtual_call_id

        if thunk := get_virtual_call_id(self.ctx.cache, node):
            if not node.items or not self.is_instance(node.items[0].value):
                return
            fn = self.receiver.vtable.get(thunk)
            if not fn:
                return
        fn_u = Codon.unwrap(fn)
        cached = self.ctx.cache.functions.get(fn_u.func_name)
        realization = cached.realizations.get(fn_u.realized_name()) if cached else None
        if not realization or not realization.ast:
            return
        real_ast = Codon.unwrap(realization.ast)
        argument = 0
        for idx, param in enumerate(real_ast.items):
            if not param.is_value():
                continue
            if argument >= len(node.items):
                break
            value = node.items[argument].value
            argument += 1
            if self.is_instance(value):
                # Share cached summaries and the recursion guard, but keep helper dataflow local.
                helper = FieldInitializationVisitor(
                    self.ctx, self.receiver, self.active, self.summaries
                )
                initialized = helper.analyze(real_ast, idx)
                self.state.fields.update(initialized.fields)
                self.state.reachable = self.state.reachable and initialized.reachable

    def visit_IfStmt(self, node):
        """
        Merge branch facts without requiring initialization on terminated paths.
        """
        self.visit(node.cond)
        incoming = self.state.clone()
        self.visit(node.if_suite)
        first = self.state.clone()
        self.state = incoming
        self.visit(node.else_suite)
        self.state.intersect(first)

    def visit_IfExpr(self, node):
        """
        Conditional expressions may invoke different initialization helpers.
        """
        self.visit(node.cond)
        incoming = self.state.clone()
        self.visit(node.ifexpr)
        first = self.state.clone()
        self.state = incoming
        self.visit(node.elsexpr)
        self.state.intersect(first)

    def visit_WhileStmt(self, node):
        """
        Collect body returns without assuming that the loop executes an iteration.
        """
        self.forget_rebound_aliases(node)
        self.visit(node.cond)
        self.analyze_loop_body(node.suite)

    def visit_ForStmt(self, node):
        """
        Collect body returns while allowing an empty iterable to skip all writes.
        """
        self.visit(node.iter)
        self.forget_rebound_aliases(node)
        self.record_exception()
        self.analyze_loop_body(node.suite)

    def visit_BreakStmt(self, node):
        """
        Exclude statements after a break from the current loop-body path.
        """
        self.exits.append(("break", self.state.clone()))
        self.state.reachable = False

    def visit_ContinueStmt(self, node):
        """
        Exclude statements after a continue from the current loop-body path.
        """
        self.exits.append(("continue", self.state.clone()))
        self.state.reachable = False

    def visit_ReturnStmt(self, node):
        """
        Save normal-return facts, including writes performed by the return expression.
        """
        self.visit(node.expr)
        if self.state.reachable:
            self.exits.append(("return", self.state.clone()))
        self.state.reachable = False

    def visit_ThrowStmt(self, node):
        """
        Exceptional exits do not require a fully initialized returned instance.
        """
        self.visit(node.expr)
        self.record_exception()
        self.state.reachable = False

    def visit_TryStmt(self, node):
        """
        Merge exception-site facts and apply finally to every pending exit kind.
        """
        previous = len(self.exits)
        self.exceptions.append(InitializedFields(reachable=False))
        self.visit(node.suite)
        thrown = self.exceptions[-1].clone()
        self.exceptions[-1] = InitializedFields(reachable=False)
        self.visit(node.else_suite)
        normal = self.state.clone()
        catches_all = False
        for handler in node.items:
            self.state = thrown.clone()
            self.state.aliases.discard(handler.var)
            self.visit(handler.suite)
            normal.intersect(self.state)
            if (
                handler.exc is None
                or utils.extract_type(self.ctx, Codon.unwrap(handler.exc).type)
                == ast.types.Stdlib.BaseException
            ):
                catches_all = True
        if not catches_all:
            self.exceptions[-1].intersect(thrown)
        unhandled = self.exceptions.pop()
        pending = self.exits[previous:]
        self.exits = self.exits[:previous]
        for kind, state in pending:
            self.state = state.clone()
            self.visit(node.finally_suite)
            if self.state.reachable:
                self.exits.append((kind, self.state.clone()))
        self.state = unhandled
        self.visit(node.finally_suite)
        self.record_exception()
        self.state = normal
        self.visit(node.finally_suite)


def check_field_initialization(ctx: TypeContext, typ: ast.types.Function, fn: ast.FunctionStmt):
    """
    Reject fields not proven initialized at a realized __init__'s normal exits.
    Tuple classes & internal classes are exempt.

    Diagnose fields not initialized on every modeled normal constructor exit.
    """
    if (
        not typ.func_parent
        or utils.get_unmangled_name(ctx, typ.func_name) != "__init__"
        or not fn.items
    ):
        return
    parent = typ.func_parent.require_cls
    cls = utils.get_class(ctx, parent)
    if parent.is_tuple or not cls or not cls.ast or cls.ast.has(ast.Attr.Internal):
        return
    first_cls = typ[0].cls
    receiver = utils.get_class_realization(
        ctx, Codon.unwrap(first_cls) if first_cls is not None else parent
    )
    active: Set[Tuple[int, int]] = set()
    summaries: Dict[Tuple[int, int], InitializedFields] = {}
    initialized = FieldInitializationVisitor(ctx, receiver, active, summaries).analyze(fn, 0)
    if initialized.reachable:
        for field in utils.get_class_fields(ctx, parent):
            if field.name not in initialized.fields:
                raise TypecheckError(
                    fn,
                    f"field '{utils.get_unmangled_name(ctx, parent.name)}.{field.name}' may be uninitialized when __init__ returns",
                )


def preregister_classes(ctx: TypeContext, node: ast.Stmt):
    """Register class headers and generic slots before checking their bodies."""
    from . import TypeVisitor

    names: Set[str] = set()
    visitor = TypeVisitor(ctx)

    def scan(stmt: ast.Stmt | None, prefix: str = "", parent: str = ""):
        if stmt is None:
            return
        if isinstance(stmt, ast.SuiteStmt):
            for child in cast(ast.SuiteStmt, stmt).items:
                scan(child, prefix, parent)
            return
        if not isinstance(stmt, ast.ClassStmt) or stmt.has(ast.Attr.Extend):
            return
        cls_stmt = cast(ast.ClassStmt, stmt)
        name = prefix + cls_stmt.name
        location = (cls_stmt.info.file, cls_stmt.info.line, cls_stmt.info.col, name)
        if location in ctx.class_headers:
            return
        internal = cls_stmt.has(ast.Attr.Internal)
        if parent:
            canonical = f"{parent}.{cls_stmt.name}"
            ctx.cache.reverse_identifier_lookup[canonical] = name
        else:
            canonical = ctx.generate_canonical_name(name, not internal, internal)
        typ: ast.types.Class = (
            cast(ast.types.Class, ast.types.Union(cache=ctx.cache))
            if canonical == ast.types.Stdlib.Union
            else ast.types.Class(cache=ctx.cache, name=canonical)
        )
        typ.info = cls_stmt.info
        typ.is_tuple = cls_stmt.is_record()
        cls = ctx.cache.classes.setdefault(canonical, cache.ClassData())
        if cls_stmt.has(ast.Attr.ClassDeduce) and not auto_deduce_members(visitor, cls_stmt, cls):
            cls_stmt.erase(ast.Attr.ClassDeduce)
        for param in cls_stmt.items:
            if param.is_generic():
                var = ctx.generate_canonical_name(param.name)
                generic = utils.instantiate_unbound(ctx)
                generic.generic_name = var
                generic._static_kind = ast.get_static_generic(param.type)
                typ.generics.append(ast.types.Generic(
                    var, generic.generalize(ctx.typecheck_level), generic.id, generic.static_kind,
                ))
        item = Item(
            canonical,
            "",
            ctx.module_name,
            utils.instantiate_type_var(ctx, typ),
            block_level=ctx.block_level,
            info=cls_stmt.info,
        )
        ctx.class_headers[location] = item
        ctx.cache.incomplete_classes.add(canonical)
        ctx.add_always_visible(item)
        if name not in names and not ctx.get(name):
            ctx.add(name, item)
        names.add(name)
        scan(cls_stmt.suite, name + ".", canonical)

    scan(node)


def typecheck_class(self: TypeVisitor, node: ast.ClassStmt) -> ast.Stmt:
    """Parse a class (type) declaration and add a (generic) type to the context."""

    name = node.name
    canonical = ""
    args_to_parse = node.items

    # item will be added later when the scope is different
    item = Item(
        "",
        "",
        module=self.ctx.module_name,
        typ=ast.types.Type(self.ctx.cache),  # dummy
        block_level=self.ctx.block_level,
        info=node.info,
    )
    timed_item: Item | None = None
    class_type_opt: ast.types.Class | None = None
    header: Item | None = None
    location = (node.info.file, node.info.line, node.info.col, name)
    if not node.has(ast.Attr.Extend):
        if (self.ctx.is_global or self.ctx.in_class) and not self.ctx.is_conditional:
            header = self.ctx.class_headers.get(location)
        if header is not None:
            item = Codon.unwrap(header)
            canonical = item.canonical
            class_type_opt = utils.extract_class_type(self.ctx, item.type)
        else:
            canonical = self.ctx.generate_canonical_name(
                name, not node.has(ast.Attr.Internal), no_suffix=node.has(ast.Attr.Internal),
            )
            item.canonical = canonical
            item.type = (
                cast(ast.types.Type, ast.types.Union(cache=self.ctx.cache))
                if canonical == ast.types.Stdlib.Union
                else cast(ast.types.Type, ast.types.Class(cache=self.ctx.cache, name=canonical))
            )
            class_type_opt = item.type.require_cls
            if node.is_record():
                Codon.unwrap(class_type_opt).is_tuple = True
            item.type.info = node.info
            if canonical != ast.types.Stdlib.Type:
                item.type = utils.instantiate_type_var(self.ctx, item.type)
        timed_item = Codon.shallow_copy(item)
        # Reference types are added to the context here.
        # Tuple types are added after class contents are parsed to prevent
        # recursive record types (note: these are allowed for reference types)
        # timedItem->time = getTime();
        if header is not None or not node.has(ast.Attr.Tuple):
            self.ctx.add(name, Codon.unwrap(timed_item))
            if header is None:
                self.ctx.add_always_visible(item)
    else:
        # Find the canonical name and AST of the class that is to be extended
        if not self.ctx.is_global or self.ctx.is_conditional:
            raise TypecheckError(node, "class extension must be a top-level statement")
        value_opt = self.ctx.find_at(name, self.ctx.time)
        if value_opt is None or not Codon.unwrap(value_opt).is_type:
            raise TypecheckError(node, f"class name '{name}' is not defined")
        value = Codon.unwrap(value_opt)
        class_type_opt = (
            value.type.require_cls
            if value.canonical == ast.types.Stdlib.Type
            else utils.extract_class_type(self.ctx, value.type)
        )
        ext_cls_data = utils.get_class(self.ctx, Codon.unwrap(class_type_opt))
        assert ext_cls_data and ext_cls_data.ast
        if ext_cls_data.ast.has(ast.Attr.NoExtend):
            if not self.ctx.is_stdlib_loading and not node.has(ast.Attr.AutoGenerated):
                raise TypecheckError(node, f"'{name}' cannot be extended")
        canonical = Codon.unwrap(class_type_opt).name
        args_to_parse = ext_cls_data.ast.items

    assert class_type_opt is not None
    class_type = Codon.unwrap(class_type_opt)
    cls_data = self.ctx.cache.classes.setdefault(canonical, cache.ClassData())
    # Will all be filled later!
    class_stmts: List[ast.Stmt] = []
    nested_init: List[ast.Stmt] = []
    var_stmts: List[ast.Stmt] = []
    fn_stmts: List[ast.Stmt] = []
    add_later: List[Item] = []
    enum_init: List[ast.Stmt] = []
    try:
        with self.ctx.within_base(canonical):
            # Add the class base
            current_base = self.ctx.base
            current_base.type = class_type

            # Parse and add class generics
            args: List[ast.Param] = []
            if node.has(ast.Attr.Extend):
                for arg in args_to_parse:
                    if not arg.is_generic():
                        continue
                    generic_item = self.ctx[arg.name]
                    utils.extract_type(self.ctx, generic_item.type).require_link.kind = (
                        ast.types.Link.Kind.Unbound
                    )
                    self.ctx.add(
                        utils.get_unmangled_name(self.ctx, generic_item.canonical),
                        generic_item,
                    )
                    args.append(ast.Param(generic_item.canonical, status=arg.status))
            else:
                if header is None and node.has(ast.Attr.ClassDeduce):
                    if not auto_deduce_members(self, node, cls_data):
                        node.erase(ast.Attr.ClassDeduce)
                # Add all generics before parent classes, fields and methods
                header_generics: List[ast.types.Generic] = (
                    class_type.generics.copy() if header is not None else []
                )
                class_type.generics.clear()
                for arg in args_to_parse:
                    if not arg.is_generic():
                        continue
                    if len(args) < len(header_generics):
                        generic = header_generics[len(args)]
                        var_name = generic.name
                        generic_type = copy.copy(generic.type.require_link)
                        generic_type.kind = ast.types.Link.Kind.Unbound
                        generic_type.level = self.ctx.typecheck_level
                    else:
                        var_name = self.ctx.generate_canonical_name(arg.name)
                        generic_type = utils.instantiate_unbound(self.ctx)
                    type_id = generic_type.id
                    generic_type.generic_name = var_name
                    default_expr: ast.Expr | None = (
                        self.visit_expr(Codon.unwrap(arg.default).clone(), enforce_type=True)
                        if arg.default
                        else None
                    )
                    if default_expr is not None:
                        generic_type.default_type = utils.extract_type(
                            self.ctx, Codon.unwrap(default_expr)
                        )

                    if (
                        static_kind := ast.get_static_generic(arg.type)
                    ) is not ast.types.Type.Behaviour.Runtime:
                        generic_type._static_kind = static_kind
                    else:
                        if arg.type is not None and isinstance(
                            Codon.unwrap(arg.type), ast.IndexExpr
                        ):
                            # Parse TraitVar
                            arg_t = self.visit_expr(Codon.unwrap(arg.type))
                            arg.type = arg_t
                            assert isinstance(arg_t, ast.InstantiateExpr), "invalid type trait"
                            inst_t = cast(ast.InstantiateExpr, arg_t)
                            assert (
                                isinstance(inst_t.expr, ast.IdExpr)
                                and cast(ast.IdExpr, inst_t.expr).value
                                == ast.types.Stdlib.TypeTrait
                                and inst_t.items
                            ), "invalid type trait"
                            trait_type = utils.extract_type(self.ctx, inst_t.items[0])
                            trait_link = trait_type.link
                            generic_type.trait = (
                                Codon.unwrap(Codon.unwrap(trait_link).trait)
                                if trait_link and Codon.unwrap(trait_link).trait
                                else ast.types.TypeTrait(trait_type, cache=self.ctx.cache)
                            )
                    class_type.generics.append(
                        ast.types.Generic(
                            var_name,
                            generic_type.generalize(self.ctx.typecheck_level),
                            type_id,
                            generic_type.static_kind,
                        )
                    )
                    binding_type: ast.types.Type
                    if generic_type.is_runtime:
                        if canonical == Stdlib.Type:
                            # Bootstrap type[T] from its own header.
                            binding_type = utils.instantiate(self.ctx, class_type, [generic_type])
                        else:
                            binding_type = utils.instantiate_type_var(self.ctx, generic_type)
                    else:
                        binding_type = generic_type
                    self.ctx.add_item(arg.name, var_name, binding_type).generic = True
                    args.append(
                        ast.Param(var_name, type=arg.type, default=default_expr, status=arg.status)
                    )

            enum_init = prepare_enum(self, node, class_type, var_stmts)

            # Form class type node (e.g. `Foo`, or `Foo[T, U]` for generic classes)
            type_expr: ast.Expr | None = None
            if not node.has(ast.Attr.Extend):
                te: ast.Expr = ast.IdExpr(canonical)
                for arg in args:
                    if arg.is_generic():
                        if not isinstance(te, ast.InstantiateExpr):
                            te = ast.InstantiateExpr(ast.IdExpr(canonical))
                        cast(ast.InstantiateExpr, te).items.append(
                            self.visit_expr(ast.IdExpr(arg.name), type_allowed=True)
                        )
                type_expr = te

            # A ClassStmt will be separated into class variable assignments, method-free
            # ClassStmts (that include nested classes) and method FunctionStmts
            transform_nested_classes(self, node, class_stmts, nested_init, fn_stmts)

            # Collect class fields
            for arg in args_to_parse:
                if arg.is_value() and ast.ClassStmt.is_class_var(arg):
                    # Handle class variables. Transform them later to allow self-references
                    var_name = f"{canonical}.{arg.name}"
                    declaration = self.visit_stmt(ast.AssignStmt(ast.IdExpr(var_name)))
                    self.ctx.preamble.add(declaration)
                    cls_var = self.ctx[var_name]
                    cls_var.base = ""
                    cls_var.block_level = 0
                    utils.register_global(self.ctx, cls_var.canonical)
                    if arg.default:
                        default = self.visit_expr(Codon.unwrap(arg.default))
                        annotated_type: ast.Expr | None = (
                            None
                            if not arg.type
                            else cast(ast.IndexExpr, Codon.unwrap(arg.type)).index
                        )
                        var_stmts.append(
                            ast.AssignStmt(
                                ast.IdExpr(var_name),
                                rhs=default,
                                type_expr=annotated_type,
                                update=ast.AssignStmt.Mode.Update,
                            )
                        )
                    cls_data.class_vars[arg.name] = var_name
                    self.ctx.add(arg.name, cls_var)
                elif arg.is_value() and not node.has(ast.Attr.Extend):
                    var_name = arg.name
                    typ: ast.Expr | None = (
                        self.visit_expr(
                            Codon.unwrap(arg.type).clone(clean=True),
                            enforce_type=True,
                            simple_types=True,
                        )
                        if arg.type
                        else None
                    )
                    default_val: ast.Expr | None = (
                        self.visit_expr(Codon.unwrap(arg.default).clone(), type_allowed=True)
                        if arg.default
                        else None
                    )
                    args.append(ast.Param(var_name, type=typ, default=default_val))
                    cls_data.fields.append(
                        cache.ClassData.Field(
                            name=var_name,
                            base_class=canonical,
                            type=None,
                            auto_deduced=node.has(ast.Attr.ClassDeduce) and typ is None,
                        )
                    )

            # Handle RTTI inheritance. Must come after other arguments are handled
            if not node.has(ast.Attr.Extend):
                parse_base_classes(self, node.base_classes, args, node, canonical, class_type)

            # ASTs for member arguments to be used for populating magic methods
            member_args: List[ast.Param] = []
            arg_bases = {field.name: field.base_class for field in cls_data.fields}
            for arg in args:
                if arg.is_value() and arg_bases.get(arg.name, "") == canonical:
                    member_args.append(arg.clone())

            # Handle class members
            if not node.has(ast.Attr.Extend):
                # increase typecheck level to avoid unifying generics early
                with self.ctx.substitute("typecheck_level", self.ctx.typecheck_level + 1):
                    if canonical == ast.types.Stdlib.Tuple:
                        # Special tuple handling!
                        for field_idx in range(cache.MAX_TUPLE):
                            generic_name = f"T{field_idx + 1}"
                            generic_canonical_name = self.ctx.generate_canonical_name(generic_name)
                            tuple_generic = utils.instantiate_unbound(self.ctx)
                            tuple_generic.generic_name = generic_name
                            cls_data.fields.append(
                                cache.ClassData.Field(
                                    name=f"item{field_idx + 1}",
                                    type=tuple_generic.generalize(self.ctx.typecheck_level),
                                    type_expr=ast.IdExpr(generic_canonical_name),
                                )
                            )
                    else:
                        field_idx = 0
                        for arg in args:
                            if arg.is_value() and not ast.ClassStmt.is_class_var(arg):
                                if arg.type:
                                    arg_t_u = Codon.unwrap(arg.type)
                                    cls_data.fields[field_idx].type_expr = arg_t_u.clone(True)
                                    field_type = utils.extract_type(self.ctx, arg_t_u).generalize(
                                        self.ctx.typecheck_level - 1
                                    )
                                    field_type.info = arg_t_u.info
                                    cls_data.fields[field_idx].type = field_type
                                field_idx += 1

            # Parse class members (arguments) and methods
            if not node.has(ast.Attr.Extend):
                # Now that we are done with arguments, add record type to the context
                if header is None and node.has(ast.Attr.Tuple):
                    assert timed_item
                    self.ctx.add(name, Codon.unwrap(timed_item))
                    self.ctx.add_always_visible(item)
                node.set(
                    ast.Attr.Module,
                    cache.STDLIB_IMPORT
                    if self.ctx.module.status is cache.Import.File.Status.StdLibrary
                    else self.ctx.module.path,
                )
                # Create a cached AST
                # The source header is already validated. Deduced fields have no annotation.
                cached_ast = Codon.shallow_copy(node)
                cached_ast.name = canonical
                cached_ast.items = [arg.clone() for arg in args]
                cached_ast.suite = ast.SuiteStmt()
                cached_ast.decorators = []
                cached_ast.attributes = node.attributes.copy()
                cls_data.ast = cached_ast
                cls_data.module = self.ctx.module.path
                cls_data.jit_cell = self.ctx.cache.jit_cell
                if header is not None:
                    self.ctx.class_headers.pop(location, None)
                    self.ctx.cache.incomplete_classes.discard(canonical)

                # Codegen default magic methods
                custom_new = any(
                    isinstance(stmt, ast.FunctionStmt)
                    and cast(ast.FunctionStmt, stmt).name == "__new__"
                    for stmt in get_class_methods(self, node.suite)
                )
                if magics := node.get(ast.Attr.ClassMagic, List[str]):
                    assert type_expr is not None
                    # A custom allocator must not silently fall back
                    # to the generated zero-argument allocator on an invalid call.
                    for magic in Codon.unwrap(magics):
                        if magic == "new" and custom_new and not node.is_record():
                            continue
                        magic_statement = codegen_magic(
                            self,
                            magic,
                            Codon.unwrap(type_expr),
                            member_args,
                            node.has(ast.Attr.Tuple),
                        )
                        fn_stmts.append(self.visit_stmt(magic_statement))

            # Add class methods
            for stmt in get_class_methods(self, node.suite):
                if isinstance(stmt, ast.FunctionStmt):
                    fn_stmt = cast(ast.FunctionStmt, stmt)
                    for idx, decorator in enumerate(fn_stmt.decorators):
                        match decorator:
                            case ast.DotExpr(
                                expr=ast.IdExpr(value=setter_name), member="setter"
                            ) if (
                                setter_name == fn_stmt.name
                                and sum(int(p.is_value()) for p in fn_stmt.items) == 2
                            ):
                                # Handle @setter setters
                                fn_stmt.name = f"{cache.FN_SETTER_SUFFIX}{fn_stmt.name}"
                                fn_stmt.decorators.pop(idx)
                                break
                    # All tuple methods are marked with AutoGenerated for later convenience
                    # (e.g. heterogenous tuple processing).
                    if canonical == ast.types.Stdlib.Tuple:
                        fn_stmt.set(ast.Attr.AutoGenerated)
                    fn_stmts.append(self.visit_stmt(fn_stmt))

            # After popping context block, record types and nested classes will disappear.
            # Store their references and re-add them to the context after popping
            add_later = [self.ctx[cast(ast.ClassStmt, stmt).name] for stmt in class_stmts]
            if node.has(ast.Attr.Tuple):
                add_later.append(self.ctx[name])

            # Mark functions as virtual
            not_virtual = {
                "__init__",
                "__new__",
                "__raw__",
                "__tuplesize__",
                "__repr_default__",
            }
            for method in sorted(cls_data.methods):
                # Current class
                for mro_idx in range(1, len(cls_data.mro)):
                    base_name = cls_data.mro[mro_idx].name
                    base_class = utils.get_class(self.ctx, base_name)
                    assert base_class
                    if method in base_class.methods and method not in not_virtual:
                        cls_data.virtuals.add(method)
                # Parent class
                for virtual_name in sorted(cls_data.virtuals):
                    for mro_idx in range(1, len(cls_data.mro)):
                        base_class = utils.get_class(self.ctx, cls_data.mro[mro_idx].name)
                        assert base_class
                        base_class.virtuals.add(virtual_name)

            # Generalize generics and remove them from the context
            for arg in args:
                if not arg.is_value():
                    generic_type = utils.extract_type(self.ctx, arg.name)
                    if arg.status is ast.Param.Status.Generic:
                        assert generic_type.require_link.kind is not ast.types.Link.Kind.Link
                        generic_type.require_link.kind = ast.types.Link.Kind.Generic
                    self.ctx.remove(arg.name)

            # if not canonical_name.startswith("Tuple"):
            #     self.log(f"[class] {canonical_name} -> {class_type} / {len(cls_data.fields)}")
            #     for class_field in cls_data.fields:
            #         self.log(f"       - member: {class_field.name}: {class_field.type}")
            #     for name, method_root in cls_data.methods.items():
            #         self.log(f"       - method: {name}: {method_root}")
            #     for mro_type in cls_data.mro:
            #         self.log(f"       - mro: {mro_type}")
    except error.ParserError:
        if not node.has(ast.Attr.Tuple):
            self.ctx.remove(name)
        self.ctx.cache.classes.pop(name, None)
        raise
    for item_later in add_later:
        self.ctx.add(utils.get_unmangled_name(self.ctx, item_later.canonical), item_later)

    # Extensions are not needed as the cache is already populated
    if not node.has(ast.Attr.Extend):
        cls_ast = cls_data.ast
        assert cls_ast is not None, f"not a class AST for {canonical}"
        cls_ast_u = Codon.unwrap(cls_ast)
        cls_ast_u.done = True
        class_stmts.append(cls_ast_u)
        if canonical == ast.types.Stdlib.Int:
            from . import infer

            # Auto-realize int64
            realized = utils.instantiate(self.ctx, class_type)
            value = Item(
                Stdlib.Int64,
                "",
                self.ctx.module_name,
                utils.instantiate_type_var(self.ctx, realized),
            )
            self.ctx.add_always_visible(value, True)
            assert self.ctx.cache.type_ctx
            self.ctx.cache.type_ctx.add("int", value)
            realized.generics[0].type |= utils.instantiate_static(self.ctx, 64)
            self.ctx.cache.class_realization_cnt += 1
            cls_data.realizations[Stdlib.Int64] = cache.ClassData.Realization(
                type=realized, id=self.ctx.cache.class_realization_cnt
            )
            if not CODON:
                infer.make_ir_type(self.ctx, realized)
    # Method defaults are evaluated at class definition time and can read nested enum members.
    for stmt in nested_init:
        class_stmts.append(self.visit_stmt(stmt))
    class_stmts.extend(fn_stmts)
    # Transform class variables here to allow self-references
    for assignment in var_stmts:
        class_stmts.append(self.visit_stmt(assignment))
    # Allocate singletons (e.g., enums) only after the class layout and methods exist.
    for stmt in enum_init:
        class_stmts.append(self.visit_stmt(stmt))
    return ast.SuiteStmt(class_stmts)


def is_enum(ctx: TypeContext, typ: ast.types.Class) -> bool:
    return any(
        base == ast.types.mangle("std.enum", cls="Enum") for base in utils.get_class(ctx, typ).mro
    )


def prepare_enum(
    self: TypeVisitor, node: ast.ClassStmt, typ: ast.types.Class, values: List[ast.Stmt]
) -> List[ast.Stmt]:
    """
    Lower Enum declarations to ordinary reference classes and singleton globals.
    """
    if node.has(ast.Attr.Extend):
        return []
    enumeration = False
    for base in node.base_classes:
        cls = utils.extract_class_type(
            self.ctx, self.visit_expr(base.clone(), enforce_type=True, simple_types=True)
        )
        if not cls or not is_enum(self.ctx, cls):
            continue
        # enum_extend_err: members already have ordinary classVars bindings;
        # enum_test: memberless bases may also have ordinary typed ClassVars;
        # only bindings holding instances of the enum are enumeration members.
        for name, var in utils.get_class(self.ctx, cls).class_vars.items():
            if not name.startswith("__") and self.ctx[var].type == cls.name:
                raise TypecheckError(node, "cannot extend an enumeration with members")
        enumeration = True
    if not enumeration:
        return []
    if len(node.base_classes) != 1 or node.has(ast.Attr.Tuple):
        raise TypecheckError(node, "Enum requires a single enumeration base class")
    for stmt in get_class_methods(self, node.suite):
        if isinstance(stmt, ast.FunctionStmt) and cast(ast.FunctionStmt, stmt).name in {
            "__init__",
            "__new__",
        }:
            raise TypecheckError(stmt, "custom enumeration constructors are not supported")
    names: List[str] = []
    raw_values: List[ast.IdExpr] = []
    members: List[ast.IdExpr] = []
    init: List[ast.Stmt] = []
    member_buffer = utils.get_temporary_var(self.ctx, "enum_members")
    auto_maximum = ""

    def self_type() -> ast.IdExpr:
        return ast.IdExpr(typ.name)

    def helper(name: str) -> ast.IdExpr:
        return ast.IdExpr(ast.types.mangle("std.enum", func=name))

    for param in node.items:
        # enum_test: class-body references use raw values (B = A + 1), and each
        # initializer runs once. Bindings are replaced by members later in visit(ClassStmt).
        if (
            not param.is_value()
            or not ast.ClassStmt.is_class_var(param)
            or not param.default
            or param.name.startswith("__")
        ):
            continue
        if param.name in {"_name_", "_value_", "name", "value"}:
            raise TypecheckError(param, f"reserved enumeration member name '{param.name}'")
        raw_expr = Codon.unwrap(param.default).clone()
        value: ast.Expr = raw_expr
        if isinstance(raw_expr, ast.CallExpr):
            val_call = cast(ast.CallExpr, raw_expr)
            head = self.visit_expr(val_call.expr.clone())
            if utils.is_type_expr(head) and utils.extract_class_type(
                self.ctx, head
            ) == ast.types.mangle("std.enum", cls="auto"):
                if val_call.items:
                    raise TypecheckError(val_call, "auto() does not accept arguments")
                value = (
                    cast(ast.Expr, ast.IntExpr(1))
                    if not raw_values
                    else cast(
                        ast.Expr,
                        ast.CallExpr(
                            helper("_next_value"),
                            [
                                cast(ast.Expr, ast.IdExpr(auto_maximum)),
                                cast(ast.Expr, raw_values[0].clone()),
                            ],
                        ),
                    )
                )
        raw = utils.get_temporary_var(self.ctx, "enum_value")
        values.append(self.visit_stmt(ast.AssignStmt(ast.IdExpr(raw), value)))
        binding = self.ctx[raw]
        binding.base, binding.block_level = "", 0
        utils.register_global(self.ctx, binding.canonical)
        self.ctx.add(param.name, binding)
        raw_values.append(ast.IdExpr(binding.canonical))
        if not auto_maximum:
            auto_maximum = utils.get_temporary_var(self.ctx, "enum_maximum")
            values.append(
                self.visit_stmt(
                    ast.AssignStmt(
                        ast.IdExpr(auto_maximum),
                        ast.CallExpr(
                            helper("_auto_maximum"),
                            [
                                cast(ast.Expr, raw_values[-1].clone()),
                                cast(ast.Expr, ast.IntExpr(0)),
                                cast(ast.Expr, ast.BoolExpr(True)),
                            ],
                        ),
                    )
                )
            )
            maximum = self.ctx[auto_maximum]
            maximum.base, maximum.block_level = "", 0
            utils.register_global(self.ctx, maximum.canonical)
            auto_maximum = maximum.canonical
        else:
            values.append(
                self.visit_stmt(
                    ast.AssignStmt(
                        ast.IdExpr(auto_maximum),
                        ast.CallExpr(
                            helper("_auto_maximum"),
                            [
                                cast(ast.Expr, raw_values[-1].clone()),
                                cast(ast.Expr, ast.IdExpr(auto_maximum)),
                                cast(ast.Expr, ast.BoolExpr(False)),
                            ],
                        ),
                        update=ast.AssignStmt.Mode.Update,
                    )
                )
            )
        member = ast.IdExpr(f"{typ.name}.{param.name}")
        init.append(
            ast.AssignStmt(
                member.clone(),
                ast.CallExpr(
                    helper("_make_member"),
                    [
                        cast(ast.Expr, self_type()),
                        cast(ast.Expr, ast.StringExpr(param.name)),
                        cast(ast.Expr, raw_values[-1].clone()),
                        cast(ast.Expr, ast.IdExpr(member_buffer)),
                        cast(ast.Expr, ast.IntExpr(len(members))),
                    ],
                ),
                type_expr=self_type(),
                update=ast.AssignStmt.Mode.Update,
            )
        )
        names.append(param.name)
        members.append(member)
        param.type = ast.IndexExpr(ast.IdExpr(Stdlib.ClassVar), self_type())
        param.default = None
    if raw_values:
        from . import infer

        value_type = self.ctx[raw_values[0].value].type
        for rv in raw_values:
            actual = self.ctx[rv.value].type
            if (
                utils.get_underlying_static_type(self.ctx, value_type).unify(
                    utils.get_underlying_static_type(self.ctx, actual), None
                )
                < 0
            ):
                raise TypecheckError(node, "enumeration values must have the same type")
        realized_opt = infer.realize(
            self.ctx, utils.get_underlying_static_type(self.ctx, value_type)
        )
        if not realized_opt:
            raise TypecheckError(node, "cannot infer enumeration value type")
        realized = Codon.unwrap(realized_opt)
        node.items.append(ast.Param("_value_", ast.IdExpr(realized.realized_name())))
        index_type = ast.IndexExpr(
            ast.IdExpr(ast.types.mangle("std.enum", cls="_ValueIndex")),
            ast.TupleExpr(
                [cast(ast.Expr, ast.IdExpr(realized.realized_name())), cast(ast.Expr, self_type())]
            ),
        )
        node.items.append(
            ast.Param("__value_index__", ast.IndexExpr(ast.IdExpr(Stdlib.ClassVar), index_type))
        )
        init.insert(
            0,
            ast.AssignStmt(
                ast.IdExpr(member_buffer),
                ast.CallExpr(
                    ast.IndexExpr(ast.IdExpr(Stdlib.Ptr), self_type()),
                    [cast(ast.Expr, ast.IntExpr(len(members)))],
                ),
            ),
        )
    mapping_type = ast.IndexExpr(
        ast.IdExpr(ast.types.mangle("std.internal.types.collections.dict", cls="OrderedDict")),
        ast.TupleExpr(
            [cast(ast.Expr, ast.IdExpr(ast.types.Stdlib.String)), cast(ast.Expr, self_type())]
        ),
    )
    node.items.append(
        ast.Param("__members__", ast.IndexExpr(ast.IdExpr(Stdlib.ClassVar), mapping_type.clone()))
    )
    entries: List[ast.Expr] = [
        cast(
            ast.Expr,
            ast.TupleExpr([cast(ast.Expr, ast.StringExpr(name)), cast(ast.Expr, member.clone())]),
        )
        for name, member in zip(names, members)
    ]
    mapping = (
        ast.CallExpr(
            mapping_type, [ast.CallExpr(ast.DotExpr(ast.ListExpr(items=entries), "__iter__"))]
        )
        if names
        else ast.CallExpr(mapping_type)
    )
    init.append(
        ast.AssignStmt(
            ast.IdExpr(f"{typ.name}.__members__"), mapping, update=ast.AssignStmt.Mode.Update
        )
    )
    if raw_values:
        init.append(
            ast.AssignStmt(
                ast.IdExpr(f"{typ.name}.__value_index__"),
                ast.CallExpr(
                    helper("_make_value_index"),
                    [cast(ast.Expr, self_type()), cast(ast.Expr, raw_values[0].clone())],
                ),
                update=ast.AssignStmt.Mode.Update,
            )
        )
    node.erase(ast.Attr.ClassDeduce)
    if magic := node.get(ast.Attr.ClassMagic, List[str]):
        magic_u = Codon.unwrap(magic)
        filtered = [name for name in magic_u if name not in {"init", "new"}]
        # why not magic[:] = ...?
        magic_u.clear()
        magic_u.extend(filtered)
    return init


def parse_base_classes(
    self: TypeVisitor,
    bases: List[ast.Expr],
    args: List[ast.Param],
    attr: ast.Stmt,
    canonical_name: str,
    typ: ast.types.Class,
) -> List[ast.types.Class]:
    """
    Parse statically inherited classes.
    Returns a list of their ASTs. Also updates the class fields.
    @param args Class fields that are to be updated with base classes' fields.
    """

    asts: List[ast.types.Class] = []
    mro: List[List[ast.types.Class]] = [[typ]]
    for idx, base_expr in enumerate(bases):
        # Get the base class and generic replacements (e.g., if there is Bar[T],
        # Bar in Foo(Bar[int]) will have `T = int`)
        original = base_expr.clone()
        base_expr = bases[idx] = self.visit_expr(base_expr, enforce_type=True, simple_types=True)
        if not base_expr or not base_expr.cls:
            raise TypecheckError(
                attr,
                f"cannot use '{utils.get_unmangled_name(self.ctx, str(original))}' as a base class",
            )
        base_type = utils.extract_class_type(self.ctx, base_expr)
        base_data = utils.get_class(self.ctx, base_type)
        assert base_data
        if not base_data.ast:
            raise TypecheckError(attr, "nested classes cannot inherit surrounding classes")

        # Sanity checks
        if attr.has(ast.Attr.Tuple):
            raise TypecheckError(attr, "tuple classes cannot inherit other classes")
        if base_data.ast.has(ast.Attr.Tuple):
            raise TypecheckError(attr, "reference classes cannot inherit tuple classes")
        if base_data.ast.has(ast.Attr.Internal):
            raise TypecheckError(attr, "internal classes cannot inherit other classes")

        # Mark parent classes as polymorphic as well.
        if not base_data.has_rtti():
            if self.ctx.cache.options.jit and base_data.jit_cell != self.ctx.cache.jit_cell:
                raise TypecheckError(
                    base_expr,
                    f"cannot inherit from a non-RTTI class defined in previous cell '{utils.get_unmangled_name(self.ctx, base_type.name)}' in JIT mode",
                )
            if base_type.name != ast.types.Stdlib.Object and len(base_data.mro) == 1:
                object_type = utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Object)
                base_data.mro.append(object_type)
                utils.get_class(self.ctx, object_type).descendants.add(base_type.name)
                # Fix IR stuff [TODO: maybe move this to translate?!]
                from . import infer

                infer.realize(self.ctx, object_type)
                if not CODON:
                    from ... import ir

                    ir_type = infer.make_ir_type(self.ctx, object_type)
                for realization in base_data.realizations.values():
                    realization.bases.append(object_type)
                    if not CODON:
                        if reference := ir.cast(ir.RefType, realization.ir):
                            reference.polymorphic = True
                            if info := reference.runtime_info:
                                info.mro.append(ir_type)

        root_mro = [utils.instantiate(self.ctx, t, base_type).require_cls for t in base_data.mro]
        mro.append(root_mro)
        asts.append(base_type.require_cls)

    cls_data = utils.get_class(self.ctx, typ)
    assert cls_data
    if asts or typ.name == ast.types.Stdlib.Object:
        mro.append(asts)
    cls_data.mro = cache.Cache.merge_c3(mro)
    if not cls_data.mro:
        raise TypecheckError(attr, "inconsistent class hierarchy")
    asts = cls_data.mro  # use MRO order
    for mro_type in cls_data.mro:
        mro_class = utils.get_class(self.ctx, mro_type)
        assert mro_class
        mro_class.descendants.add(canonical_name)

    # Add normal fields
    for base in asts:
        if base.name == canonical_name:
            continue
        for var_name, canonical in sorted(
            utils.get_class(self.ctx, base).class_vars.items(), key=lambda x: x[0]
        ):
            if canonical != f"{base.name}.{var_name}" or var_name in cls_data.class_vars:
                continue
            new_name = f"{canonical_name}.{var_name}"
            new_canonical = self.ctx.generate_canonical_name(new_name)
            cls_data.class_vars[var_name] = canonical
            self.ctx.add(new_name, self.ctx[canonical])
            self.ctx.add(new_canonical, self.ctx[canonical])
    for inherited_type in asts:
        if inherited_type.name == typ.name:
            continue
        inherited_data = utils.get_class(self.ctx, inherited_type)
        assert inherited_data
        with utils.with_class_generics(self.ctx, inherited_type):
            arg_idx = 0
            inherited_ast = inherited_data.ast
            assert inherited_ast
            for arg in inherited_ast:
                if arg.is_value() and not ast.ClassStmt.is_class_var(arg):
                    if inherited_data.fields[arg_idx].base_class == inherited_ast.name:
                        field_name = arg.name
                        existing_idx = -1
                        # TODO: replace all with next()... as before
                        for i, a in enumerate(args):
                            if a.name == field_name:
                                existing_idx = i
                                break
                        if existing_idx != -1:
                            existing_arg = args[existing_idx]
                            deduced_idx = -1
                            for i, f in enumerate(cls_data.fields):
                                if f.name == field_name and f.auto_deduced:
                                    deduced_idx = i
                                    break
                            if not existing_arg.is_value() or deduced_idx == -1:
                                raise TypecheckError(
                                    attr,
                                    f"field '{utils.get_unmangled_name(self.ctx, field_name)}' already defined",
                                )
                            # Assigning an inherited field does not declare a new field.
                            args.pop(existing_idx)
                            cls_data.fields.pop(deduced_idx)
                        t_expr: ast.Expr | None = (
                            self.visit_expr(
                                Codon.unwrap(arg.type).clone(clean=True),
                                enforce_type=True,
                                simple_types=True,
                            )
                            if arg.type
                            else None
                        )
                        d_expr: ast.Expr | None = (
                            self.visit_expr(Codon.unwrap(arg.default).clone(clean=True))
                            if arg.default
                            else None
                        )
                        args.append(ast.Param(field_name, type=t_expr, default=d_expr))
                        extracted: ast.types.Type | None = (
                            utils.extract_type(self.ctx, Codon.unwrap(args[-1].type))
                            if args[-1].type
                            else None
                        )
                        cls_data.fields.append(
                            cache.ClassData.Field(
                                field_name, extracted, inherited_data.fields[arg_idx].base_class
                            )
                        )
                    arg_idx += 1
    return asts


def auto_deduce_members(self: TypeVisitor, node: ast.ClassStmt, cls: cache.ClassData) -> bool:
    """Collect deduced fields and promote constructor generics to the class."""
    members: Set[str] = set()
    inits: List[ast.FunctionStmt] = []
    for stmt in get_class_methods(self, node.suite):
        if isinstance(stmt, ast.FunctionStmt) and cast(ast.FunctionStmt, stmt).name == "__init__":
            fn_s = cast(ast.FunctionStmt, stmt)
            inits.append(fn_s)
            if fn_s.items and fn_s.items[0].name == "self" and not fn_s.has(ast.Attr.StaticMethod):
                empty_s: List[str] = []
                deduced_attrs = fn_s.get(ast.Attr.ClassDeduce, List[str], empty_s)
                if deduced_attrs is not None:
                    members.update(Codon.unwrap(deduced_attrs))
    if not members:
        return False
    if len(inits) != 1:
        raise TypecheckError(
            inits[1], f"class '{node.name}' with deduced fields must have a single __init__"
        )
    if magics := node.get(ast.Attr.ClassMagic, List[str]):
        magics_u = Codon.unwrap(magics)
        filtered = [m for m in magics_u if m != "init"]
        # TODO: wtf, use [:]
        magics_u.clear()
        magics_u.extend(filtered)

    # Rename only promoted copies that shadow existing class generics.
    renames: Dict[str, str] = {}

    @dataclass(init=False)
    class RenameGenerics(ast.NodeVisitor):
        renames: Dict[str, str]

        def __init__(self, renames: Dict[str, str]):
            self.renames = renames

        def visit_IdExpr(self, expr):
            expr.value = self.renames.get(expr.value, expr.value)

    rename = RenameGenerics(renames)
    for param in inits[0].items[1:]:
        stars, name = param.get_name_with_stars()
        if param.is_generic() and name != "Self":
            arg = param.clone()
            if renames:
                if arg.type:
                    rename.visit(arg.type)
                if arg.default:
                    rename.visit(arg.default)
            if any(p.name == name for p in node.items):
                arg.name = utils.get_temporary_var(self.ctx, "init_type")
                renames[name] = arg.name
            cls.deduced_init_generics[name] = arg.name
            node.items.append(arg)
        elif param.is_value() and (not param.type or stars):
            name_of_generic = utils.get_temporary_var(self.ctx, "init_type")
            cls.deduced_init_generics[name] = name_of_generic
            node.items.append(
                ast.Param(
                    name_of_generic,
                    type=ast.IdExpr(ast.types.Stdlib.Type),
                    status=ast.Param.Status.Generic,
                )
            )
    # Infer the actual field types for each class specialization.
    node.items.extend(ast.Param(member) for member in sorted(members))
    return True


def get_class_methods(self: TypeVisitor, node: ast.Stmt | None) -> List[ast.Stmt]:
    """
    Return a list of all statements within a given class suite.
    Checks each suite recursively, and assumes that each statement is either
    a function, a class or a docstring.
    """
    result: List[ast.Stmt] = []
    # TODO: move this within Match as case None!
    if node is None:
        return result
    node_u = Codon.unwrap(node)
    match node_u:
        case ast.SuiteStmt(items=items):
            for i in items:
                result.extend(get_class_methods(self, i))
        case ast.FunctionStmt() | ast.ClassStmt():
            result.append(node_u)
        case ast.ExprStmt(expr=ast.StringExpr()):
            pass
        case _:
            raise TypecheckError(node_u, "unexpected expression in class definition")
    return result


def transform_nested_classes(
    self: TypeVisitor,
    node: ast.ClassStmt,
    cls_stmts: List[ast.Stmt],
    var_stmts: List[ast.Stmt],
    fn_stmts: List[ast.Stmt],
):
    """Extract nested classes and transform them before the main class."""

    # If class B is nested within A, it's name is always A.B, never B itself.
    # Ensure that parent class name is appended
    for stmt in get_class_methods(self, node.suite):
        if isinstance(stmt, ast.ClassStmt):
            cls_stmt = cast(ast.ClassStmt, stmt)
            orig_name = cls_stmt.name
            parent_name = node.name
            cls_stmt.name = f"{parent_name}.{orig_name}"
            transformed = self.visit_stmt(cls_stmt)
            if isinstance(transformed, ast.SuiteStmt):
                name = ""
                for child in cast(ast.SuiteStmt, transformed).items:
                    if isinstance(child, ast.ClassStmt):
                        cls_stmts.append(child)
                        name = cast(ast.ClassStmt, child).name
                    elif isinstance(child, ast.AssignStmt):
                        var_stmts.append(child)
                    else:
                        fn_stmts.append(child)
                self.ctx.add(orig_name, self.ctx[name])


def codegen_magic(
    self: TypeVisitor,
    magic: str,
    type_expr: ast.Expr,
    all_args: List[ast.Param],
    is_record: bool,
) -> ast.Stmt:
    """
    Generate a magic method `__op__` for each magic `op`
    described by @param typExpr and its arguments.
    Currently, generate:
    @li Constructors: __new__, __init__
    @li Utilities: __raw__, __hash__, __repr__, __tuplesize__, __add__, __mul__, __len__
    @li Iteration: __iter__, __getitem__, __len__, __contains__
    @li Comparisons: __eq__, __ne__, __lt__, __le__, __gt__, __ge__
    @li Pickling: __pickle__, __unpickle__
    @li Python: __to_py__, __from_py__
    @li GPU: __to_gpu__, __from_gpu__, __from_gpu_new__
    """

    ret: ast.Expr | None = None
    fn_args: List[ast.Param] = []
    stmts: List[ast.Stmt] = []
    attrs = [ast.Attr.AutoGenerated]
    # Tuples: def __new__() -> T (internal)
    args = [arg.clone() for arg in all_args]

    def M(value: str) -> ast.Expr:
        return ast.DotExpr(ast.IdExpr(Stdlib.Magic), member=value)

    if magic == "new":
        ret = type_expr.clone()
        if is_record:
            # Tuples: def __new__() -> T (internal)
            for arg in args:
                fn_args.append(
                    ast.Param(
                        arg.name,
                        type=None if arg.type is None else Codon.unwrap(arg.type).clone(),
                        default=None if arg.default is None else Codon.unwrap(arg.default).clone(),
                    )
                )
            attrs.append(ast.Attr.Internal)
        else:
            # Classes: def __new__() -> T
            stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic), [type_expr.clone()])))
    elif magic == "init":
        # Classes: def __init__(self: T, a1: T1, ..., aN: TN) -> None:
        # self.aI = aI ...
        ret = ast.IdExpr(ast.types.Stdlib.NoneType)
        fn_args.append(ast.Param("self", type=type_expr.clone()))
        stmts.append(
            ast.IfStmt(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle("std.internal.static", func="has_rtti")),
                    items=[type_expr.clone()],
                ),
                if_suite=ast.ExprStmt(
                    ast.CallExpr(
                        ast.DotExpr(ast.CallExpr(ast.IdExpr(Stdlib.Super)), member="__init__"),
                        items=[
                            cast(ast.Expr, ast.StarExpr(ast.IdExpr("_args"))),
                            cast(ast.Expr, ast.KeywordStarExpr(expr=ast.IdExpr("_kwargs"))),
                        ],
                    )
                ),
            )
        )
        for arg in args:
            fn_args.append(
                ast.Param(
                    arg.name,
                    type=None if arg.type is None else Codon.unwrap(arg.type).clone(True),
                    default=None if arg.default is None else Codon.unwrap(arg.default).clone(),
                )
            )
            stmts.append(
                ast.AssignStmt(
                    ast.DotExpr(ast.IdExpr("self"), member=arg.name),
                    rhs=ast.IdExpr(arg.name),
                )
            )
        fn_args.append(ast.Param("*_args"))
        fn_args.append(ast.Param("**_kwargs"))
        attrs.append(ast.Attr.HasSelf)
    elif magic in {"raw", "dict"}:
        # Classes: def __raw__(self: T)
        fn_args.append(ast.Param("self", type=type_expr.clone()))
        stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self")])))
    elif magic == "tuplesize":
        # def __tuplesize__() -> int
        ret = ast.IdExpr(Stdlib.Int64)
        stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic))))
    elif magic == "getitem":
        # Tuples: def __getitem__(self: T, index: int)
        fn_args.extend(
            [
                ast.Param("self", type=type_expr.clone()),
                ast.Param("index", type=ast.IdExpr(Stdlib.Int64)),
            ]
        )
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("index")]))
        )
    elif magic == "iter":
        # Tuples: def __iter__(self: T)
        fn_args.append(ast.Param("self", type=type_expr.clone()))
        stmts.append(ast.YieldFromStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self")])))
    elif magic == "contains":
        # Tuples: def __contains__(self: T, what) -> bool
        fn_args.extend([ast.Param("self", type=type_expr.clone()), ast.Param("what")])
        ret = ast.IdExpr(ast.types.Stdlib.Bool)
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("what")]))
        )
    elif magic in {"eq", "ne", "lt", "le", "gt", "ge"}:
        # def __op__(self: T, obj: T) -> bool
        fn_args.extend(
            [ast.Param("self", type=type_expr.clone()), ast.Param("obj", type=type_expr.clone())]
        )
        ret = ast.IdExpr(ast.types.Stdlib.Bool)
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("obj")]))
        )
    elif magic in {"hash", "len"}:
        # def __hash__(self: T) -> int
        fn_args.append(ast.Param("self", type=type_expr.clone()))
        ret = ast.IdExpr(Stdlib.Int64)
        stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self")])))
    elif magic == "pickle":
        # def __pickle__(self: T, dest: Ptr[u8])
        fn_args.extend(
            [
                ast.Param("self", type=type_expr.clone()),
                ast.Param(
                    "dest",
                    type=ast.IndexExpr(
                        ast.IdExpr(ast.types.Stdlib.Ptr), index=ast.IdExpr(Stdlib.UInt8)
                    ),
                ),
            ]
        )
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("dest")]))
        )
    elif magic in {"unpickle", "from_py"}:
        # def __unpickle__(src: Ptr[u8]) -> T
        fn_args.append(
            ast.Param(
                "src",
                type=ast.IndexExpr(
                    ast.IdExpr(ast.types.Stdlib.Ptr), index=ast.IdExpr(Stdlib.UInt8)
                ),
            )
        )
        ret = type_expr.clone()
        stmts.append(
            ast.ReturnStmt(
                expr=ast.CallExpr(M(magic), [cast(ast.Expr, ast.IdExpr("src")), type_expr.clone()])
            )
        )
    elif magic == "to_py":
        # def __to_py__(self: T) -> Ptr[u8]
        fn_args.append(ast.Param("self", type=type_expr.clone()))
        ret = ast.IndexExpr(ast.IdExpr(ast.types.Stdlib.Ptr), index=ast.IdExpr(Stdlib.UInt8))
        stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self")])))
    elif magic == "to_gpu":
        # def __to_gpu__(self: T, cache) -> T
        fn_args.extend([ast.Param("self", type=type_expr.clone()), ast.Param("cache")])
        ret = type_expr.clone()
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("cache")]))
        )
    elif magic == "from_gpu":
        # def __from_gpu__(self: T, other: T)
        fn_args.extend(
            [ast.Param("self", type=type_expr.clone()), ast.Param("other", type=type_expr.clone())]
        )
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("other")]))
        )
    elif magic == "from_gpu_new":
        # def __from_gpu_new__(other: T) -> T
        fn_args.append(ast.Param("other", type=type_expr.clone()))
        ret = type_expr.clone()
        stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("other")])))
    elif magic in {"repr", "repr_default"}:
        # def __repr__(self: T) -> str
        # def __repr_default__(self: T) -> str
        fn_args.append(ast.Param("self", type=type_expr.clone()))
        ret = ast.IdExpr(ast.types.Stdlib.String)
        stmts.append(ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self")])))
    elif magic == "add":
        # def __add__(self, obj)
        fn_args.extend([ast.Param("self", type=type_expr.clone()), ast.Param("obj")])
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("obj")]))
        )
    elif magic == "mul":
        # def __mul__(self, i: Literal[int])
        fn_args.extend(
            [
                ast.Param("self", type=type_expr.clone()),
                ast.Param("i", type=ast.IdExpr(Stdlib.LiteralInt)),
            ]
        )
        stmts.append(
            ast.ReturnStmt(expr=ast.CallExpr(M(magic), [ast.IdExpr("self"), ast.IdExpr("i")]))
        )
    else:
        assert False, f"invalid magic {magic}"

    fn = ast.FunctionStmt(f"__{magic}__", ret=ret, items=fn_args, suite=ast.SuiteStmt(stmts))
    for attribute in attrs:
        fn.set(attribute)
    return fn


def generate_kw_id(self: TypeVisitor, names: List[str] | None = None) -> int:
    if names:
        names_u = Codon.unwrap(names)
        if CODON:
            key = "".join(f"{len(name)}:{name}" for name in names_u)
        else:
            key = "".join(
                f"{len(name.encode('utf-8', 'surrogateescape'))}:{name}" for name in names_u
            )
        # Each ordered sequence of names gets its own tuple layout. Cache each
        # sequence and use its integer ID in the corresponding FixedDict type.
        if key not in self.ctx.cache.generated_kw_tuples:
            self.ctx.cache.generated_tuple_names.append(names_u)
            self.ctx.cache.generated_kw_tuples[key] = len(self.ctx.cache.generated_kw_tuples) + 1
        return self.ctx.cache.generated_kw_tuples[key]
    return 0


def generate_tuple(ctx: TypeContext, count: int, generate_new: bool = True) -> ast.types.Class:
    if count > cache.MAX_TUPLE:
        raise TypecheckError(ctx.node_stack[-1], f"tuple too large ({count})")
    key = f"{ast.types.Stdlib.Tuple}.{count}"
    stdlib = utils.get_import_module(ctx, cache.STDLIB_IMPORT)
    value = stdlib.ctx.get(key)
    if not value:
        tuple_type = ast.types.Class(cache=ctx.cache, name=ast.types.Stdlib.Tuple)
        tuple_type.is_tuple = True
        cls_data = utils.get_class(ctx, tuple_type)
        assert cls_data is not None and count <= len(cls_data.fields), "tuple too large"
        for idx in range(count):
            field = cls_data.fields[idx]
            assert field.type_expr is not None and isinstance(
                Codon.unwrap(field.type_expr), ast.IdExpr
            )
            assert field.type is not None
            field_type = Codon.unwrap(field.type)
            tuple_type.generics.append(
                ast.types.Generic(
                    cast(ast.IdExpr, Codon.unwrap(field.type_expr)).value,
                    field_type,
                    field_type.require_link.id,
                    ast.types.Type.Behaviour.Runtime,
                )
            )
        value = stdlib.ctx.add_item(key, key, tuple_type)

    result = value.type.require_cls
    if generate_new and count not in ctx.cache.generated_tuples:
        ctx.cache.generated_tuples.add(count)
        new_args: List[ast.Param] = []
        type_args: List[ast.Expr] = []
        for idx in range(count):
            new_args.append(ast.Param(f"item{idx + 1}", type=ast.IdExpr(f"T{idx + 1}")))
            type_args.append(ast.IdExpr(f"T{idx + 1}"))
        for idx in range(count):
            new_args.append(ast.Param(f"T{idx + 1}", type=ast.IdExpr(ast.types.Stdlib.Type)))
        fn = ast.FunctionStmt(
            "__new__",
            ret=ast.IndexExpr(ast.IdExpr(ast.types.Stdlib.Tuple), index=ast.TupleExpr(type_args)),
            items=new_args,
        )
        fn.set(ast.Attr.Internal)

        extension_cls = ast.ClassStmt(ast.types.Stdlib.Tuple, suite=fn)
        extension_cls.set(ast.Attr.Extend)
        extension_cls.set(ast.Attr.AutoGenerated)
        extension: ast.Stmt = ast.SuiteStmt(extension_cls)
        ctx.cache.scope(extension)

        stdlib.ctx.prepare_checkpoint()
        with (
            stdlib.ctx.substitute("bases", [stdlib.ctx.bases[0]]),
            stdlib.ctx.substitute("block_level", 0),
        ):
            from . import typecheck_node

            checked_ext = typecheck_node(stdlib.ctx, extension, sweep_force_realize=False)
            if checked_ext is not None:
                ctx.preamble.add(checked_ext)
    return result
