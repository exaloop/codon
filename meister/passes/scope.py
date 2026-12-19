import copy
from contextlib import contextmanager
from dataclasses import dataclass
from enum import Enum

from .. import ast
from ..bridge import CODON, Any, Literal
from ..cache import Cache
from ..error import ScopeError


@dataclass(init=False)
class Bindings(ast.Node.Attribute):
    class Scope(Enum):
        Read = 1
        Global = 2
        Nonlocal = 3

    @dataclass
    class Binding:
        name: str = ""
        count: int = 0
        is_nonlocal: bool = False

    captures: dict[str, Scope]
    bindings: dict[str, Binding]
    local_renames: dict[str, str]

    def __init__(
        self,
        captures: dict[str, Scope] | None = None,
        bindings: dict[str, Binding] | None = None,
        local_renames: dict[str, str] | None = None,
        **kwargs,
    ):
        super().__init__(**kwargs)
        self.captures = {} if captures is None else captures
        self.bindings = {} if bindings is None else bindings
        self.local_renames = {} if local_renames is None else local_renames

    def dump_fields(self) -> list[tuple[str, str]]:
        caps = ", ".join(f"{k!r}: <Scope.{v.name}: {v.value}>" for k, v in self.captures.items())
        binds = ", ".join(
            f"{k!r}: Bindings.Binding(name={v.name!r}, count={v.count}, is_nonlocal={v.is_nonlocal})"
            for k, v in self.bindings.items()
        )
        rens = ", ".join(f"{k!r}: {v!r}" for k, v in self.local_renames.items())
        return [
            ("captures", "{" + caps + "}"),
            ("bindings", "{" + binds + "}"),
            ("local_renames", "{" + rens + "}"),
        ]

    def clone_attr(self) -> Any:
        cloned = Bindings(
            captures=self.captures.copy(),
            bindings={
                k: Bindings.Binding(v.name, v.count, v.is_nonlocal)
                for k, v in self.bindings.items()
            },
            local_renames=self.local_renames.copy(),
        )
        return Any(cloned) if CODON else cloned


@dataclass(init=False)
class LoopMutations(ast.Node.Attribute):
    vars: set[str]
    fields: set[str]
    has_calls: bool

    def __init__(
        self,
        vars: set[str] | None = None,
        fields: set[str] | None = None,
        has_calls: bool = False,
        **kwargs,
    ):
        super().__init__(**kwargs)
        self.vars = set() if vars is None else vars
        self.fields = set() if fields is None else fields
        self.has_calls = has_calls

    def empty(self) -> bool:
        return not self.vars and not self.fields and not self.has_calls

    def merge(self, other: LoopMutations):
        self.vars.update(other.vars)
        self.fields.update(other.fields)
        self.has_calls = self.has_calls or other.has_calls

    def dump_fields(self) -> list[tuple[str, str]]:
        return [
            ("vars", repr(sorted(self.vars))),
            ("fields", repr(sorted(self.fields))),
            ("has_calls", repr(self.has_calls)),
        ]

    def clone_attr(self) -> Any:
        cloned = LoopMutations(
            vars=self.vars.copy(),
            fields=self.fields.copy(),
            has_calls=self.has_calls,
        )
        return Any(cloned) if CODON else cloned


@dataclass(init=False)
class ScopeContext:
    @dataclass
    class Block:
        """
        Holds the information about current scope.
        A scope is defined as a stack of conditional blocks
        (i.e., blocks that might not get executed during the runtime).
        Used mainly to support Python's variable scoping rules.
        """

        id: int
        # Associated SuiteStmt
        suite: ast.Stmt | None = None
        # List of variables "seen" before their assignment within a loop.
        # Used to dominate variables that are updated within a loop.
        seen_names: set[str] | None = None

    @dataclass(init=False)
    class Item:
        binding: ast.Node | None = None
        # Current hierarchy of conditional blocks.
        scope: list[int]
        ignore: bool = False
        # List of scopes where the identifier is accessible without __used__ check
        access_checked: list[list[int]]

        def __init__(
            self,
            binding: ast.Node | None = None,
            scope: list[int] | None = None,
            ignore: bool = False,
            access_checked: list[list[int]] | None = None,
        ):
            self.binding = binding
            self.scope = [] if scope is None else scope
            self.ignore = ignore
            self.access_checked = [] if access_checked is None else access_checked

    cache: Cache
    # Current hierarchy of conditional blocks.
    scope: list[ScopeContext.Block]
    map: dict[str, list[ScopeContext.Item]]
    captures: dict[str, Bindings.Scope]
    # for functions!
    child_captures: dict[str, Bindings.Scope]
    first_seen: dict[str, ast.Node]
    class_deduce: tuple[str, set[str]]
    assignment: ast.Node | None = None
    fn_scope: ast.FunctionStmt | None = None
    in_class: bool = False
    renames: list[dict[str, str]]
    temp_scope: bool = False
    # Time to track positions of assignments and references to them.
    time: int = 0
    loop_mutations: list[LoopMutations]

    def __init__(
        self,
        cache: Cache,
        scope: list[ScopeContext.Block],
        map: dict[str, list[ScopeContext.Item]] | None = None,
        captures: dict[str, Bindings.Scope] | None = None,
        child_captures: dict[str, Bindings.Scope] | None = None,
        first_seen: dict[str, ast.Node] | None = None,
        class_deduce: tuple[str, set[str]] | None = None,
        assignment: ast.Node | None = None,
        fn_scope: ast.FunctionStmt | None = None,
        in_class: bool = False,
        renames: list[dict[str, str]] | None = None,
        temp_scope: bool = False,
        time: int = 0,
    ):
        self.cache = cache
        self.scope = scope
        self.map = {} if map is None else map
        self.captures = {} if captures is None else captures
        self.child_captures = {} if child_captures is None else child_captures
        self.first_seen = {} if first_seen is None else first_seen
        self.class_deduce = ("", set()) if class_deduce is None else class_deduce
        self.assignment = assignment
        self.fn_scope = fn_scope
        self.in_class = in_class
        self.renames = [{}] if renames is None else renames
        self.temp_scope = temp_scope
        self.time = time
        self.loop_mutations = []

    def get_scope(self) -> list[int]:
        return [block.id for block in self.scope]

    @contextmanager
    def substitute(self, name: Literal[str], value):
        old = getattr(self, name)
        setattr(self, name, value)
        try:
            yield
        finally:
            setattr(self, name, old)


def is_inside(inner, outer):
    return len(inner) >= len(outer) and inner[len(outer) - 1] == outer[-1]


@dataclass(init=False)
class ScopingVisitor(ast.NodeVisitor):
    ctx: ScopeContext

    def __init__(self, ctx: ScopeContext):
        self.ctx = ctx

    @contextmanager
    def conditional(self, suite=None, block_id: int = -1):
        # Holds the information about current scope.
        # A scope is defined as a stack of conditional blocks
        # (i.e., blocks that might not get executed during the runtime).
        # Used mainly to support Python's variable scoping rules.

        if block_id == -1:
            block_id = self.ctx.cache.block_count
            self.ctx.cache.block_count += 1
        self.ctx.scope.append(ScopeContext.Block(block_id, suite))
        yield
        assert self.ctx.scope and (self.ctx.scope[-1].id == 0 or len(self.ctx.scope) > 1), (
            "empty scope"
        )
        self.ctx.scope.pop()

    @contextmanager
    def loop_mutation_scope(self, loop: ast.Stmt | None):
        self.ctx.loop_mutations.append(LoopMutations())
        try:
            yield
        finally:
            muts = self.ctx.loop_mutations.pop()
            if not muts.empty():
                if self.ctx.loop_mutations:
                    self.ctx.loop_mutations[-1].merge(muts)
                if loop is not None:
                    loop.set(ast.Attr.LoopMutations, muts)

    def visit(self, node):
        if node:
            if isinstance(node, ast.Stmt):
                self.ctx.time += 1
                node.set(ast.Attr.ExprTime, self.ctx.time)
            return node.accept(self)

    def visit_IdExpr(self, node: ast.IdExpr):
        if self.ctx.assignment and self.ctx.temp_scope:
            self.ctx.renames[-1][node.value] = self.ctx.cache.get_temporary_var(node.value)
        for renames in reversed(self.ctx.renames):
            if node.value in renames:
                node.value = renames[node.value]
                break
        if self.ctx.assignment:
            self.bind_name(node.value, node, source=self.ctx.assignment)
            # Disallow __used__ checks for bindings
            node.set(ast.Attr.ExprNoUndefCheck)
        else:
            self.read_name(node.value, node)

    def visit_DotExpr(self, node: ast.DotExpr):
        assignment = self.ctx.assignment is not None
        # Disable assignment in all cases (to handle a.x, y = b)
        with self.ctx.substitute("assignment", None):
            self.generic_visit(node)
        if assignment and self.ctx.loop_mutations:
            self.ctx.loop_mutations[-1].fields.add(node.member)
        # Only deduce assignments.
        if assignment and self.ctx.class_deduce[0]:
            match node.expr:
                case ast.IdExpr(value=value) if value == self.ctx.class_deduce[0]:
                    self.ctx.class_deduce[1].add(node.member)

    def visit_IndexExpr(self, node: ast.IndexExpr):
        if self.ctx.assignment is not None and self.ctx.loop_mutations:
            self.ctx.loop_mutations[-1].has_calls = True
        # Disable assignment in all cases (to handle a[x], y = b)
        with self.ctx.substitute("assignment", None):
            self.generic_visit(node)

    def visit_CallExpr(self, node: ast.CallExpr):
        if self.ctx.loop_mutations:
            self.ctx.loop_mutations[-1].has_calls = True
        self.generic_visit(node)

    def visit_PipeExpr(self, node: ast.PipeExpr):
        if self.ctx.loop_mutations:
            self.ctx.loop_mutations[-1].has_calls = True
        self.generic_visit(node)

    def visit_GeneratorExpr(self, node: ast.GeneratorExpr):
        with self.ctx.substitute("temp_scope", True):
            self.ctx.renames.append({})
            try:
                self.visit(node.final_suite())
            finally:
                self.ctx.renames.pop()

    def visit_IfExpr(self, node: ast.IfExpr):
        self.visit(node.cond)
        with self.conditional():
            self.visit(node.ifexpr)
        with self.conditional():
            self.visit(node.elsexpr)

    def visit_BinaryExpr(self, node: ast.BinaryExpr):
        self.visit(node.lexpr)
        if node.op in ("&&", "||"):
            with self.conditional():
                self.visit(node.rexpr)
        else:
            self.visit(node.rexpr)

    def visit_AssignExpr(self, node: ast.AssignExpr):
        assert isinstance(node.var, ast.IdExpr), "only simple assignment expressions are supported"
        with self.ctx.substitute("temp_scope", False):
            self.visit(node.expr)
            with self.ctx.substitute("assignment", node):
                self.visit(node.var)

    def visit_LambdaExpr(self, node: ast.LambdaExpr):
        inner = ScopeContext(
            self.ctx.cache,
            scope=[ScopeContext.Block(0)],
            fn_scope=ast.FunctionStmt(name="lambda"),
            renames=copy.deepcopy(self.ctx.renames),
        )
        visitor = ScopingVisitor(ctx=inner)
        for arg in node.items:
            param_name = arg.name.lstrip("*")
            for rm in inner.renames:
                rm.pop(param_name, None)
            visitor.bind_name(param_name, arg, source=node)
            if arg.default:
                self.visit(arg.default)
        inner.scope.pop()

        suite = ast.SuiteStmt()
        inner.scope.append(ScopeContext.Block(0, suite))
        visitor.visit(node.expr)
        visitor.process_child_captures()
        inner.scope.pop()

        attr = Bindings(captures=copy.deepcopy(inner.captures))
        for name, values in inner.map.items():
            attr.bindings[name] = Bindings.Binding(name, len(values))
        for name, capture in inner.captures.items():
            self.ctx.child_captures.setdefault(name, capture)
        node.set(ast.Attr.Bindings, attr)

    def visit_AssignStmt(self, node: ast.AssignStmt):
        self.visit(node.rhs)
        self.visit(node.type_expr)
        with self.ctx.substitute("assignment", node):
            if not node.rhs and node.type_expr and not self.ctx.in_class:
                # Annotation-only bindings remain uninitialized until an assignment
                with self.conditional():
                    # Reuse conditional-binding used flags so annotation-only locals and globals
                    # raise NameError when read before assignment. Class fields are checked later.
                    self.visit(node.lhs)
            else:
                self.visit(node.lhs)

    def visit_IfStmt(self, node: ast.IfStmt):
        self.visit(node.cond)
        with self.conditional(node.if_suite):
            self.visit(node.if_suite)
        with self.conditional(node.else_suite):
            self.visit(node.else_suite)

    def visit_MatchStmt(self, node: ast.MatchStmt):
        self.visit(node.expr)
        for item in node.items:
            # match_capture_scope: captures define names for both the guard and body.
            with self.conditional(item.suite):
                self.transform_pattern(item.pattern)
                self.visit(item.guard)
                self.visit(item.suite)

    def transform_pattern(self, pattern):
        """Scope pattern captures for both their guard and body."""
        match pattern:
            case ast.IdExpr(value="_"):
                return
            case ast.IdExpr():
                with self.ctx.substitute("assignment", pattern):
                    self.visit(pattern)
            case ast.TupleExpr(items=items):
                for item in items:
                    self.transform_pattern(item)
            case ast.BinaryExpr(op="|" | "||", lexpr=left, rexpr=right):
                self.transform_pattern(left)
                self.transform_pattern(right)
            case ast.AssignExpr(expr=value, var=var):
                self.transform_pattern(value)
                self.transform_pattern(var)
            case ast.CallExpr(expr=callee, items=args):
                self.visit(callee)
                for arg in args:
                    if arg.name:
                        self.transform_pattern(arg.value)
                    else:
                        self.visit(arg.value)
            case ast.StarExpr(expr=unpacked):
                self.transform_pattern(unpacked)
            case _:
                self.visit(pattern)

    def visit_AssignMemberStmt(self, node: ast.AssignMemberStmt):
        if self.ctx.loop_mutations:
            self.ctx.loop_mutations[-1].fields.add(node.member)
        self.generic_visit(node)

    def visit_DelStmt(self, node: ast.DelStmt):
        if self.ctx.loop_mutations:
            if isinstance(node.expr, ast.IdExpr):
                self.ctx.loop_mutations[-1].vars.add(node.expr.value)
            else:
                self.ctx.loop_mutations[-1].has_calls = True
        self.generic_visit(node)

    def visit_WhileStmt(self, node: ast.WhileStmt):
        with self.loop_mutation_scope(node):
            seen: set[str] = set()
            with self.conditional(node.suite):
                self.ctx.scope[-1].seen_names = set()
                self.visit(node.cond)
                if self.ctx.scope[-1].seen_names is not None:
                    seen.update(self.ctx.scope[-1].seen_names)
            for var in seen:
                self.dominate(var)
            with self.conditional(node.suite):
                self.ctx.scope[-1].seen_names = set()
                self.visit(node.suite)
                if self.ctx.scope[-1].seen_names is not None:
                    seen.update(self.ctx.scope[-1].seen_names)
            for var in seen:
                self.dominate(var)
        with self.conditional(node.else_suite):
            self.visit(node.else_suite)

    def visit_ForStmt(self, node: ast.ForStmt):
        self.visit(node.iter)
        self.visit(node.decorator)
        for arg in node.omp_args:
            self.visit(arg.value)
        with self.loop_mutation_scope(node):
            seen, seen_def = set(), set()
            with self.conditional(node.suite):
                seen_def = self.ctx.scope[-1].seen_names = set()
                with self.ctx.substitute("assignment", node):
                    self.visit(node.var)
                seen = self.ctx.scope[-1].seen_names = set()
                self.visit(node.suite)
            for var in seen - seen_def:
                self.dominate(var)
        with self.conditional(node.else_suite):
            self.visit(node.else_suite)

    def visit_GlobalStmt(self, node: ast.GlobalStmt):
        """
        Process `global` statements.
        """
        # No shadowing od global/nonlocal allowed
        if self.ctx.fn_scope is None:
            keyword = "nonlocal" if node.non_local else "global"
            raise ScopeError(node, f"'{keyword}' outside function")
        if node.var in self.ctx.map or node.var in self.ctx.captures:
            raise ScopeError(node, f"name '{node.var}' is assigned to before global declaration")
        self.bind_name(node.var, node)
        # Disallow shadowing od global/nonlocal names
        self.dominate(node.var, allow_shadow=False)
        self.ctx.captures[node.var] = (
            Bindings.Scope.Nonlocal if node.non_local else Bindings.Scope.Global
        )

    def visit_ImportStmt(self, node: ast.ImportStmt):
        match node:
            case ast.ImportStmt(what=ast.IdExpr(value="*")) if self.ctx.fn_scope:
                raise ScopeError(node, "import * only allowed at module level")
            # dylib C imports
            case ast.ImportStmt(from_expr=ast.IdExpr(value="C"), what=ast.DotExpr(expr=what, member=member)):
                self.visit(what)
                self.bind_name(node.as_ or member, node)
            case ast.ImportStmt(as_="", what=ast.IdExpr(value="*")):
                pass
            case ast.ImportStmt(as_=""):
                target = node.what or node.from_expr
                while isinstance(target, ast.DotExpr):
                    target = target.expr
                if isinstance(target, ast.IdExpr):
                    self.bind_name(target.value, node)
                else:
                    with self.ctx.substitute("assignment", node):
                        self.visit(target)
            case _:
                self.bind_name(node.as_, node)
        for arg in node.args:
            self.visit(arg.type)
            self.visit(arg.default)
        self.visit(node.ret)

    def visit_TryStmt(self, node: ast.TryStmt):
        with self.conditional(node.suite):
            self.visit(node.suite)
        for catch in node.items:
            self.visit(catch.exc)
            with self.conditional(catch.suite):
                if catch.var:
                    new_name = self.ctx.cache.get_temporary_var(catch.var)
                    self.ctx.renames.append({catch.var: new_name})
                    catch.var = new_name
                    self.bind_name(catch.var, catch)
                self.visit(catch.suite)
                if catch.var:
                    self.ctx.renames.pop()
        with self.conditional(node.else_suite):
            self.visit(node.else_suite)
        self.visit(node.finally_suite)

    def visit_YieldStmt(self, node: ast.YieldStmt):
        if self.ctx.fn_scope:
            self.ctx.fn_scope.set(ast.Attr.IsGenerator)
        self.visit(node.expr)

    def visit_YieldFromStmt(self, node: ast.YieldFromStmt):
        if self.ctx.fn_scope:
            self.ctx.fn_scope.set(ast.Attr.IsGenerator)
        self.visit(node.expr)

    def visit_YieldExpr(self, _: ast.YieldExpr):
        if self.ctx.fn_scope:
            self.ctx.fn_scope.set(ast.Attr.IsGenerator)

    def visit_WithStmt(self, node: ast.WithStmt):
        with self.conditional(node.suite):
            for idx, item in enumerate(node.items):
                self.visit(item)
                if node.vars[idx]:
                    self.bind_name(node.vars[idx], node)
            self.visit(node.suite)

    def visit_ClassStmt(self, node: ast.ClassStmt):
        if node.has(ast.Attr.Extend):
            self.read_name(node.name, node)
        else:
            self.bind_name(node.name, node)

        visitor = ScopingVisitor(
            ctx=ScopeContext(
                self.ctx.cache,
                scope=[ScopeContext.Block(0)],
                in_class=True,
                renames=copy.deepcopy(self.ctx.renames),
            )
        )
        for arg in node.items:
            visitor.visit(arg.type)
            visitor.visit(arg.default)
        visitor.visit(node.suite)
        for base_class in node.base_classes:
            self.visit(base_class)

    def visit_FunctionStmt(self, node: ast.FunctionStmt):
        if (
            self.ctx.in_class
            and not node.has(ast.Attr.StaticMethod)
            and node.items
            and node.items[0].name == "self"
        ):
            if not node.items[0].type:
                # Append default generic Self
                node.items[0].type = ast.IdExpr("Self")
            if node.items[0].type is not None:
                first = node.items[0].type
                if (
                    isinstance(first, ast.IdExpr)
                    and first.value == "Self"
                    and not any(p.name == "Self" for p in node.items)
                ):
                    node.add_param(ast.Param("Self", ast.IdExpr(ast.types.Stdlib.Type)))
        if not any(
            isinstance(d, ast.IdExpr) and d.value == "overload"
            for d in node.decorators
        ):
            self.bind_name(node.name, node)
        inner = ScopeContext(
            self.ctx.cache,
            scope=[ScopeContext.Block(0)],
            fn_scope=node,
            renames=copy.deepcopy(self.ctx.renames),
        )
        if self.ctx.in_class and node.items:
            inner.class_deduce = (node.items[0].name, set())
        visitor = ScopingVisitor(ctx=inner)
        for rm in inner.renames:
            rm.pop(node.name, None)
        visitor.bind_name(node.name, node)
        for arg in node.items:
            param_name = arg.name.lstrip("*")
            for rm in inner.renames:
                rm.pop(param_name, None)
            visitor.bind_name(param_name, node, source=arg)
            if arg.default:
                self.visit(arg.default)
        inner.scope.pop()

        inner.scope.append(ScopeContext.Block(0, node.suite))
        visitor.visit(node.suite)
        visitor.process_child_captures()
        inner.scope.pop()

        attr = Bindings(captures=dict(inner.captures))
        for name, capture in inner.captures.items():
            self.ctx.child_captures.setdefault(name, capture)
        # Recursive capture if used
        if len(inner.map.get(node.name, [])) == 1 and node.name in inner.first_seen:
            attr.captures[node.name] = Bindings.Scope.Read
        for name, values in inner.map.items():
            attr.bindings[name] = Bindings.Binding(name, len(values))
            capture = inner.child_captures.get(name)
            if capture is None:
                capture = inner.captures.get(name)
            if capture is Bindings.Scope.Nonlocal:
                attr.bindings[name].is_nonlocal = True
                self.ctx.child_captures[name] = Bindings.Scope.Nonlocal
        node.set(ast.Attr.Bindings, attr)
        if deduced := inner.class_deduce[1]:
            node.set(ast.Attr.ClassDeduce, list(deduced))

    def bind_name(self, name: str, node: ast.Node, source: ast.Node | None = None):
        """
        node: current node (typically IdExpr)
                source: originating node (e.g., AssignStmt); if None, same as node
        """
        if self.ctx.in_class:
            return
        source = source or node
        if self.ctx.loop_mutations and not (
            isinstance(source, ast.AssignStmt) and source.rhs is None
        ):
            self.ctx.loop_mutations[-1].vars.add(name)
        capture = self.ctx.captures.get(name)
        if capture is Bindings.Scope.Read:
            if self.ctx.fn_scope:
                raise ScopeError(
                    self.ctx.first_seen[name],
                    f"local variable '{name}' referenced before assignment at {source.info}",
                )
            # Earlier module reads can resolve to a builtin or existing global binding.
            del self.ctx.captures[name]
            self.ctx.map.setdefault(name, []).insert(0, ScopeContext.Item(node, self.ctx.get_scope()))
        elif capture and node:
            self.update_name(name, node, has_used_var=False)
        elif capture is None:
            child = self.ctx.child_captures.get(name)
            items = self.ctx.map.setdefault(name, [])
            if child and child is not Bindings.Scope.Global and self.ctx.fn_scope:
                new_scope = [self.ctx.scope[0].id]
                suite = self.ctx.scope[0].suite
                assert suite, "invalid suite"
                attr = suite.setdefault(ast.Attr.Bindings, Bindings())
                attr.bindings[name] = Bindings.Binding(
                    name, is_nonlocal=child is Bindings.Scope.Nonlocal
                )
                items.append(ScopeContext.Item(None, new_scope))
            items.insert(0, ScopeContext.Item(node, self.ctx.get_scope()))
        if (value := self.dominate(name)) is not None:
            self.fix_conditional(name, value)

    def read_name(self, name: str, source: ast.Node):
        if name not in self.ctx.first_seen:
            self.ctx.first_seen[name] = source
        if name not in self.ctx.map:
            self.ctx.captures[name] = Bindings.Scope.Read
        if (value := self.dominate(name)) is not None:
            self.fix_conditional(name, value)

    def update_name(self, name: str, node: ast.Node | None, has_used_var: bool, report_errors=True):
        if node:
            if (attr := node.get(ast.Attr.Bindings, Bindings)) is not None:
                attr.bindings.pop(name, None)
            node.attributes.pop(ast.Attr.ExprDominatedUsed, None)
            node.set(ast.Attr.ExprDominatedUsed if has_used_var else ast.Attr.ExprDominated)
        if report_errors and isinstance(node, (ast.FunctionStmt, ast.ClassStmt)):
            raise ScopeError(node, f"cannot bind '{name}' to a class or a function")

    def fix_conditional(self, name: str, item: ScopeContext.Item):
        """
        Track loop variables to dominate them later.
        Example:
          x = 1
          while True:
            if x > 10: break
            x = x + 1
        Here, x must be dominated after the loop to ensure that it gets updated.
        """

        scope = self.ctx.get_scope()
        for idx in range(len(self.ctx.scope) - 1, -1, -1):
            seen = self.ctx.scope[idx].seen_names
            if seen is not None:
                if is_inside(item.scope, scope):
                    break
                seen.add(name)
            scope.pop()
        # Variable binding check for variables that are defined within conditional blocks
        if item.access_checked:
            scope = self.ctx.get_scope()
            checked = any(is_inside(scope, a) for a in reversed(item.access_checked))
            if not checked:
                if item.binding is None or not item.binding.has(ast.Attr.Bindings):
                    # If the expression is not conditional, we can just do the check once
                    item.access_checked.append(self.ctx.get_scope())

    def dominate(
        self, name: str, allow_shadow: bool = True, report_errors=True
    ) -> ScopeContext.Item | None:
        """
        Get an item from the context. Perform domination analysis for accessing items
        defined in the conditional blocks (i.e., Python scoping).
        """

        def longest_common_prefix(a, b):
            common = min(len(a), len(b))
            while common > 0 and a[common - 1] != b[common - 1].id:
                common -= 1
            return common

        values = self.ctx.map.get(name, [])
        if not values:
            return None
        last_good_idx = 0
        while last_good_idx < len(values) and values[last_good_idx].ignore:
            last_good_idx += 1
        common_scope = len(self.ctx.scope)
        # Iterate through all bindings with the given name and find the closest binding
        # that dominates the current scope.
        for idx, item in enumerate(values):
            if item.ignore:
                continue
            if is_inside(self.ctx.get_scope(), item.scope):
                common_scope = len(item.scope)
                last_good_idx = idx
                break
            assert item.scope[0] == 0 and self.ctx.scope[0].id == 0, "bad scoping"
            # Find the longest block prefix between the binding and the current common scope.
            common_scope = longest_common_prefix(item.scope, self.ctx.scope[:common_scope])
            last_good_idx = idx
        assert last_good_idx < len(values), f"corrupted scoping for {name!r}"
        if not allow_shadow:
            common_scope = longest_common_prefix(values[-1].scope, self.ctx.scope[:common_scope])
        last_good = values[last_good_idx]
        has_used_var = False
        if len(last_good.scope) != common_scope:
            scope = self.ctx.get_scope()
            new_scope = scope[:common_scope]
            for scope_idx in range(common_scope - 1, -1, -1):
                if suite := self.ctx.scope[scope_idx].suite:
                    attr = suite.setdefault(ast.Attr.Bindings, Bindings())
                    attr.bindings[name] = Bindings.Binding(name, count=1)
                    new_item = ScopeContext.Item(suite, new_scope, access_checked=[last_good.scope])
                    last_good_idx += 1
                    values.insert(last_good_idx, new_item)
                    last_good = new_item
                    has_used_var = True
                    break
        elif (
            last_good.binding is not None
            and (a := last_good.binding.get(ast.Attr.Bindings, Bindings)) is not None
            and name in a.bindings
        ):
            has_used_var = a.bindings[name].count > 0
        for idx, item in enumerate(values):
            if idx == last_good_idx:
                break
            self.update_name(name, item.binding, has_used_var, report_errors)
            # The current scope is potentially reachable by multiple bindings that are
            # not dominated by a common binding. Create such binding in the scope that
            # dominates (covers) all of them.
            item.scope = list(last_good.scope)
            item.ignore = True
        if (
            not has_used_var
            and last_good.binding
            and (a := last_good.binding.get(ast.Attr.Bindings, Bindings)) is not None
        ):
            # Make sure to prepend a binding declaration: `var` and `var__used__ = False`
            # to the dominating scope.
            # Remove all bindings after the dominant binding.
            a.bindings[name] = Bindings.Binding(name)
        return last_good

    def process_child_captures(self):
        for name, capture in self.ctx.child_captures.items():
            if (
                (values := self.ctx.map.get(name))
                and values[-1].binding
                and isinstance(values[-1].binding, ast.ClassStmt)
            ):
                continue
            if self.dominate(name) is None:
                # propagate!
                self.ctx.captures.setdefault(name, capture)
