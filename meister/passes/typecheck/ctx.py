# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

import copy
from contextlib import contextmanager
from dataclasses import dataclass
from sys import intern
from typing import cast

from ... import cache
from ...ast import nodes as ast
from ...ast import types
from ...bridge import Codon, Literal, static
from ...cache import Import


@dataclass(init=False)
class NarrowingPath:
    root: str
    fields: list[str]

    def __init__(self, root: str, fields: list[str] | None = None):
        self.root = root
        self.fields = [] if fields is None else fields

    def __eq__(self, other: NarrowingPath) -> bool:
        return self.root == other.root and self.fields == other.fields

    def __hash__(self) -> int:
        h = hash(self.root)
        for f in self.fields:
            h = h ^ (hash(f) + 0x9E3779B9 + (h << 6) + (h >> 2))
        return h

    def is_prefix_of(self, other: NarrowingPath) -> bool:
        if self.root != other.root or len(self.fields) > len(other.fields):
            return False
        for i in range(len(self.fields)):
            if self.fields[i] != other.fields[i]:
                return False
        return True

    def has_field(self, field: str) -> bool:
        return field in self.fields


@dataclass(init=False)
class NarrowingFact:
    target_type: types.Type
    stale: bool
    immutable_path: bool

    def __init__(
        self, target_type: types.Type, stale: bool = False, immutable_path: bool = False
    ):
        self.target_type = target_type
        self.stale = stale
        self.immutable_path = immutable_path

    def __copy__(self):
        return NarrowingFact(self.target_type, self.stale, self.immutable_path)


@dataclass(init=False)
class ConditionFacts:
    on_true: dict[NarrowingPath, NarrowingFact]
    on_false: dict[NarrowingPath, NarrowingFact]

    def __init__(
        self,
        on_true: dict[NarrowingPath, NarrowingFact] | None = None,
        on_false: dict[NarrowingPath, NarrowingFact] | None = None,
    ):
        self.on_true = {} if on_true is None else on_true
        self.on_false = {} if on_false is None else on_false

    def empty(self) -> bool:
        return not self.on_true and not self.on_false


@dataclass(init=False)
class StmtNarrowingEffect:
    killed: list[NarrowingPath]
    killed_fields: list[str]
    calls_occurred: bool
    added: dict[NarrowingPath, NarrowingFact]

    def __init__(
        self,
        killed: list[NarrowingPath] | None = None,
        killed_fields: list[str] | None = None,
        calls_occurred: bool = False,
        added: dict[NarrowingPath, NarrowingFact] | None = None,
    ):
        self.killed = [] if killed is None else killed
        self.killed_fields = [] if killed_fields is None else killed_fields
        self.calls_occurred = calls_occurred
        self.added = {} if added is None else added

    def empty(self) -> bool:
        return (
            not self.killed
            and not self.killed_fields
            and not self.calls_occurred
            and not self.added
        )

    def merge_from(self, other: StmtNarrowingEffect):
        self.killed.extend(other.killed)
        self.killed_fields.extend(other.killed_fields)
        self.calls_occurred = self.calls_occurred or other.calls_occurred
        for path, fact in other.added.items():
            self.added[path] = copy.copy(fact)


@dataclass(init=False)
class Item:
    """
    Typecheck context identifier.
    Can be either a function, a class (type), or a variable.
    """

    # Unique identifier (canonical name)
    canonical: str
    # Base name (e.g., foo.bar.baz)
    base: str
    # Full module name
    module: str
    # Type
    type: types.Type
    # Information about number of nested conditionals (blocks).
    block_level: int = 0
    # Specifies at which time the name was added to the context.
    # Used to prevent using later definitions early (can happen in
    # advanced type checking iterations).
    time: int = 0
    # Set if an identifier is a class or a function generic
    generic: bool = False
    # Points to another type in case this type is not useful
    # [used within isinstance blocks].
    alternative: Item | None = None
    info: ast.Node.SrcInfo

    def __init__(
        self,
        canonical: str,
        base: str,
        module: str,
        typ: types.Type,
        block_level: int = 0,
        time: int = 0,
        generic: bool = False,
        alternative: Item | None = None,
        info: ast.Node.SrcInfo | None = None,
    ):
        self.canonical = canonical
        self.base = intern(base)
        self.module = intern(module)
        self.type = typ
        self.block_level = block_level
        self.time = time
        self.generic = generic
        self.alternative = alternative
        self.info = info or ast.Node.SrcInfo()

    def __bool__(self) -> bool:
        return True

    def __copy__(self):
        return Codon.shallow_copy(self)

    def is_var(self):
        return not self.generic and not self.func and not self.is_type

    @property
    def func(self):
        return self.type.func

    @property
    def is_type(self):
        return self.type == types.Stdlib.Type

    def is_global(self):
        """True if we are at the toplevel."""
        return self.block_level == 0 and not self.base

    def is_conditional(self):
        """
        True if an identifier is within a conditional block
        (i.e., a block that might not be executed during the runtime)
        True if we are within a conditional block.
        """
        return self.block_level > 0

    @property
    def static_kind(self) -> types.Type.Behaviour:
        return self.type.static_kind


@dataclass(init=False)
class Base:
    """
    Holds the information about current base.
    A base is defined as a function or a class block.
    """

    @dataclass
    class LoopData:
        """
        A stack of nested loops enclosing the current statement used for transforming
        "break" statement in loop-else constructs. Each loop is defined by a "break"
        variable created while parsing a loop-else construct. If a loop has no else
        block, the corresponding loop variable is empty.
        """

        break_var: str = ""
        # False if a loop has continue/break statement.
        # Used for flattening static loops.
        flat: bool = True

        def __bool__(self) -> bool:
            return True

        def __copy__(self):
            return Codon.shallow_copy(self)

    @dataclass
    class DeduceData:
        # Set if the base is class base and if class is marked with @deduce.
        # Stores the list of class fields in the order of traversal.
        deduced_members: list[str] | None = None
        # Canonical name of `self` parameter that is used to deduce class fields
        # (e.g., self in self.foo).
        self_name: str = ""

    # Canonical name of a function or a class that owns this base.
    name: str = ""
    # Function type
    type: types.Type | None = None
    # The return type of currently realized function
    return_type: types.Type | None = None
    # Typechecking iteration
    iteration: int = 0
    # Only set for functions.
    func: ast.FunctionStmt | None = None
    suite: ast.Stmt | None = None
    # Index of the parent base
    parent: int = 0
    deduce: DeduceData
    # Map of identifiers that are to be fetched from Python.
    py_captures: set[str] | None = None

    # A stack of nested loops enclosing the current statement used for transforming
    # "break" statement in loop-else constructs. Each loop is defined by a "break"
    # variable created while parsing a loop-else construct. If a loop has no else
    # block, the corresponding loop variable is empty.
    loops: list[LoopData]
    pending_defaults: dict[int, set[types.Type]]
    # Collect reached returns before committing to a result type or wrapping them.
    infer_return_type: bool
    # Reached returns and whether each was originally bare, for nullable joining.
    return_statements: list[tuple[ast.ReturnStmt, bool]]
    recursive_dependencies: set[types.Type]
    has_dependents: bool
    NONE_ARGUMENT_DEFAULT_PRIORITY = -1

    def __init__(
        self,
        name: str = "",
        type: types.Type | None = None,
        return_type: types.Type | None = None,
        iteration: int = 0,
        func: ast.FunctionStmt | None = None,
        suite: ast.Stmt | None = None,
        parent: int = 0,
        deduce: DeduceData | None = None,
        py_captures: set[str] | None = None,
        loops: list[LoopData] | None = None,
        pending_defaults: dict[int, set[types.Type]] | None = None,
    ):
        self.name = intern(name)
        self.type = type
        self.return_type = return_type
        self.iteration = iteration
        self.func = func
        self.suite = suite
        self.parent = parent
        self.deduce = deduce or Base.DeduceData()
        self.py_captures = py_captures
        self.loops = [] if loops is None else loops
        self.pending_defaults = {} if pending_defaults is None else pending_defaults
        self.infer_return_type = False
        self.return_statements = []
        self.recursive_dependencies = set()
        self.has_dependents = False

    def __bool__(self) -> bool:
        return True

    def __copy__(self):
        return Codon.shallow_copy(self)

    @property
    def loop(self) -> LoopData | None:
        return None if not self.loops else self.loops[-1]

    @property
    def is_type(self):
        return self.func is None


@dataclass(init=False)
class TypeContext:
    """
    Context class that tracks identifiers during the typechecking.
    """

    @dataclass(init=False)
    class BindingCheckpoint:
        """
        Track bindings changed during a speculative realization.

        Record only bindings changed during a speculative realization. Context stacks
        and other inference state are saved separately by TypeContext.
        """

        ctx: TypeContext
        bindings: dict[str, list[Item] | None]
        saved: TypeContext | None
        previous: TypeContext.BindingCheckpoint | None

        def __init__(self, ctx: TypeContext):
            self.ctx = ctx
            self.bindings = {}
            self.saved = None
            self.previous = ctx._checkpoint
            ctx._checkpoint = self

        def prepare(self):
            if self.saved is None:
                self.saved = self.ctx.save_inference_state()

        def rollback(self):
            if self.saved is None:
                return
            for name, saved in self.bindings.items():
                if saved is not None:
                    self.ctx.map[name] = saved
                elif (current := self.ctx.map.get(name)) and current[-1].is_global():
                    self.ctx.map[name] = [current[-1]]
                else:
                    self.ctx.map.pop(name, None)
            self.ctx.restore_inference_state(self.saved)

        def close(self):
            self.ctx._checkpoint = self.previous

    def __bool__(self) -> bool:
        return True

    def prepare_checkpoint(self):
        checkpoint = self._checkpoint
        while checkpoint is not None:
            checkpoint.prepare()
            checkpoint = checkpoint.previous

    def record_binding(self, name: str):
        checkpoint = self._checkpoint
        while checkpoint is not None:
            checkpoint.prepare()
            if name not in checkpoint.bindings:
                values = self.map.get(name)
                checkpoint.bindings[name] = values.copy() if values is not None else None
            checkpoint = checkpoint.previous

    @dataclass(init=False)
    class CheckpointGroup:
        checkpoints: list[TypeContext.BindingCheckpoint]

        def __init__(self, checkpoints: list[TypeContext.BindingCheckpoint]):
            self.checkpoints = checkpoints

        def rollback(self):
            for checkpoint in self.checkpoints:
                checkpoint.rollback()
                checkpoint.close()

    @contextmanager
    def binding_checkpoint_group(self, contexts):
        checkpoints = [TypeContext.BindingCheckpoint(ctx) for ctx in contexts]
        try:
            self.prepare_checkpoint()
            yield TypeContext.CheckpointGroup(checkpoints)
        finally:
            for checkpoint in reversed(checkpoints):
                checkpoint.close()

    # The absolute path of the current module.
    filename: str = ""
    # Maps a identifier to a stack of objects that share the same identifier.
    # Each object is represented by a nesting level and a pointer to that object.
    # Top of the stack is the current block; the bottom is the outer-most block.
    # Stack is represented as std::deque to allow iteration and access to the outer-most
    # block.
    map: dict[str, list[Item]]
    # Stack of blocks and their corresponding identifiers.
    # Top of the stack is the current block.
    stack: list[list[str]]
    # Set of current context flags.
    flags: set[str]
    # SrcInfo stack used for obtaining source information of the current expression.
    node_stack: list[ast.Node]

    # A pointer to the shared cache.
    cache: cache.Cache
    # Current base stack (the last enclosing base is the last base in the stack).
    bases: list[Base]
    # Current module. The default module is named `__main__`.
    # Module information and its normalized identifier are assigned together.
    _module: cache.Import.File
    _module_identifier: str
    # Set if the standard library is currently being loaded.
    is_stdlib_loading: bool = False
    type_only_imports: bool = False
    defer_type_realization: bool = False
    class_headers: dict[tuple[str, int, int, str], Item]
    # The current type-checking level (for type instantiation and generalization).
    typecheck_level: int = 0
    changed_nodes: int = 0
    # Number of nested realizations. Used to prevent infinite instantiations.
    realization_depth: int = 0
    # Number of nested blocks (0 for toplevel)
    block_level: int = 0
    # True if an early return is found (anything afterwards won't be typechecked)
    return_early: bool = False
    # Stack of static loop control variables (used to emulate goto statements).
    static_loops: list[str]
    # Current statement time.
    time: int = 0
    # Type to be expected upon completed typechecking.
    expected_type: types.Type | None = None
    auto_python: bool = False
    # True if no side-effects allowed
    simple_types: bool = False
    global_shadows: dict[str, int]
    iteration_times: dict[str, float]
    preamble: ast.SuiteStmt
    # Statements to prepend before the current statement.
    prepend_stmts: list[list[ast.Stmt]]
    _checkpoint: TypeContext.BindingCheckpoint | None = None
    narrowings: dict[NarrowingPath, NarrowingFact]
    cond_facts: dict[int, ConditionFacts]
    stmt_effects: dict[int, StmtNarrowingEffect]
    active_stmt_effect: StmtNarrowingEffect | None
    suppress_narrowing: bool

    def __init__(
        self,
        cache: cache.Cache,
        filename: str = "",
        map: dict[str, list[Item]] | None = None,
        stack: list[list[str]] | None = None,
        flags: set[str] | None = None,
        node_stack: list[ast.Node] | None = None,
        bases: list[Base] | None = None,
        module: cache.Import.File | None = None,
        is_stdlib_loading: bool = False,
        typecheck_level: int = 0,
        changed_nodes: int = 0,
        realization_depth: int = 0,
        block_level: int = 0,
        return_early: bool = False,
        static_loops: list[str] | None = None,
        time: int = 0,
        expected_type: types.Type | None = None,
        auto_python: bool = False,
        simple_types: bool = False,
        global_shadows: dict[str, int] | None = None,
        iteration_times: dict[str, float] | None = None,
        preamble: ast.SuiteStmt | None = None,
    ):
        self.cache = cache
        self.filename = filename
        self.map = {} if map is None else map
        # Add a top-level block to the stack.
        self.stack = [[]] if stack is None else stack
        self.flags = set() if flags is None else flags
        # Always have srcInfo() around
        self.node_stack = [cast(ast.Node, ast.NoneExpr())] if node_stack is None else node_stack
        self.bases = [Base()] if bases is None else bases
        self.module = module or Import.File(Import.File.Status.External)
        self.is_stdlib_loading = is_stdlib_loading
        self.type_only_imports = False
        self.defer_type_realization = False
        self.class_headers = {}
        self.typecheck_level = typecheck_level
        self.changed_nodes = changed_nodes
        self.realization_depth = realization_depth
        self.block_level = block_level
        self.return_early = return_early
        self.static_loops = [] if static_loops is None else static_loops
        self.time = time
        self.expected_type = expected_type
        self.auto_python = auto_python
        self.simple_types = simple_types
        self.global_shadows = {} if global_shadows is None else global_shadows
        self.iteration_times = {} if iteration_times is None else iteration_times
        self.preamble = preamble or ast.SuiteStmt()
        self.prepend_stmts = []
        self._checkpoint = None
        self.narrowings = {}
        self.cond_facts = {}
        self.stmt_effects = {}
        self.active_stmt_effect = None
        self.suppress_narrowing = False

    def __copy__(self):
        result = Codon.shallow_copy(self)
        result._checkpoint = None
        for name, value in static.vars(self):
            if isinstance(value, list) or isinstance(value, dict) or isinstance(value, set):
                setattr(result, name, value.copy())

        # Copy map, stack and bases (need its own copies)
        result.map = {name: items.copy() for name, items in self.map.items()}
        result.stack = [block.copy() for block in self.stack]
        result.narrowings = {p: copy.copy(f) for p, f in self.narrowings.items()}
        result.cond_facts = {}
        result.stmt_effects = {}
        result.active_stmt_effect = None
        result.bases = [copy.copy(base) for base in self.bases]
        for base in result.bases:
            base.loops = [copy.copy(loop) for loop in base.loops]
            base.pending_defaults = {
                key: values.copy() for key, values in base.pending_defaults.items()
            }
            base.return_statements = base.return_statements.copy()
            base.recursive_dependencies = base.recursive_dependencies.copy()
        return result

    def save_inference_state(self):
        bindings = self.map
        self.map = {}
        try:
            return copy.copy(self)
        finally:
            self.map = bindings

    def restore_inference_state(self, saved: TypeContext):
        saved.map = self.map
        saved._checkpoint = self._checkpoint
        for name, value in static.vars(saved):
            setattr(self, name, value)

    def add(self, name: str, variable: Item):
        """Add an object to the top of the stack."""
        assert name, "adding an empty identifier"
        self.record_binding(name)
        self.map.setdefault(name, []).insert(0, variable)
        self.stack[0].append(name)

    def remove(self, name: str):
        """Remove the top-most object with a given identifier."""
        self.remove_from_map(name)
        for block in self.stack:
            if name in block:
                block.remove(name)
                return

    def find_all(self, name: str) -> list[Item] | None:
        """Return all objects that share a common identifier or nullptr if it does not exist."""
        return self.map.get(name)

    def add_block(self):
        """Add a new block (i.e. adds a stack level)."""
        self.prepare_checkpoint()
        self.stack.insert(0, [])

    def pop_block(self):
        """Remove the top-most block and all variables it holds."""
        for name in self.stack[0]:
            self.remove_from_map(name)
        self.stack.pop(0)

    def get_block(self) -> list[str]:
        return self.stack[0].copy()

    def remove_from_top_stack(self, name: str):
        if name in self.stack[0]:
            self.stack[0].remove(name)

    def __iter__(self):
        yield from self.map.items()

    def remove_from_map(self, name: str):
        """Remove an identifier from the map only."""
        values = self.map.get(name)
        if values is None:
            return
        self.record_binding(name)
        assert values, f"identifier {name} not found in the map"
        values.pop(0)
        if not values:
            del self.map[name]

    @property
    def info(self) -> ast.Node.SrcInfo:
        return self.node_stack[-1].info

    def add_item(
        self,
        name: str,
        canonical_name: str,
        typ: types.Type,
        time: int = 0,
        info: ast.Node.SrcInfo | None = None,
    ) -> Item:
        """Convenience method for adding an object to the context."""

        assert canonical_name, f"empty canonical name for '{name}'"
        item = Item(
            canonical_name,
            self.base_name,
            self.module_name,
            typ,
            self.block_level,
            info=info,
            time=time,
        )
        self.add(name, item)
        self.add_always_visible(item)
        return item

    def add_toplevel(self, name: str, item: Item):
        """Convenience method for adding an object to the context."""
        self.record_binding(name)
        self.map.setdefault(name, []).insert(0, item)
        return item

    def add_always_visible(self, item: Item, pop: bool = False):
        """
        Add the item to the standard library module, thus ensuring its visibility from all
        modules.
        """
        self.add(item.canonical, item)
        if pop:
            self.stack[0].pop()  # do not remove it later!
        if self.cache.type_ctx and not self.cache.type_ctx.get(item.canonical):
            self.cache.type_ctx.add(item.canonical, item)
            if pop:
                self.cache.type_ctx.stack[0].pop()
            # Realizations etc.
            if item.canonical not in self.cache.reverse_identifier_lookup:
                self.cache.reverse_identifier_lookup[item.canonical] = item.canonical
        return item

    def __getitem__(self, name: str) -> Item:
        if v := self.find_at(name):
            return v
        raise ValueError(f"cannot find an item {name}")

    def get(self, name: str) -> Item | None:
        """Return a top-most object with a given identifier or nullptr if it does not exist."""
        values = self.map.get(name)
        return values[0] if values is not None else None

    def find_at(self, name: str, time: int = 0, in_base: str | None = None) -> Item | None:
        """
        Return a topmost object with a given identifier or None if it does not exist.
        """
        forward = None
        values = self.map.get(name)
        if values:
            if "." in name:
                return values[0]
            base = in_base if in_base is not None else self.base_name
            for item in values:
                same_base = item.base == base
                if not same_base and not base.startswith(item.base):
                    continue
                if same_base and time and item.module == self.module_name and item.time > time:
                    continue
                # Forward names are for annotations. Existing items retain runtime precedence.
                if (
                    not self.defer_type_realization and in_base is None and name != item.canonical
                    and item.is_type and item.canonical in self.cache.incomplete_classes
                ):
                    forward = forward or item
                    continue
                return item

        # Item is not found in the current module. Time to look in the standard library!
        # Note: the standard library items cannot be dominated.
        stdlib_ctx = self.cache.imports[cache.STDLIB_IMPORT].ctx
        if stdlib_ctx is not self and (values := stdlib_ctx.map.get(name)):
            return values[0]
        # Maybe we are looking for a canonical identifier?
        type_ctx = self.cache.type_ctx
        if type_ctx and type_ctx is not self:
            return type_ctx.get(name) or forward
        return forward

    def generate_canonical_name(
        self, name: str, include_base: bool = False, no_suffix: bool = False
    ) -> str:
        """Generate a unique identifier (name) for a given string."""
        new_name = name
        if "." in name:
            return name
        include_base = include_base and not name.startswith("%")
        if (
            not include_base and self.module.module == "internal.core" and self.is_global
            and name and not name.startswith("%")
        ):
            new_name = "." + new_name
        if include_base:
            base = self.base_name or self.module_name
            if base == "std.internal.core":
                no_suffix = True
                base = "."
            new_name = (base if base in ("", ".") else base + ".") + new_name
        number = self.cache.identifier_count.get(new_name, 0)
        self.cache.identifier_count[new_name] = number + 1
        if not no_suffix:
            new_name = f"{new_name}.{number}"
        if name != new_name:
            self.cache.identifier_count[new_name] = self.cache.identifier_count.get(new_name, 0) + 1
        self.cache.reverse_identifier_lookup[new_name] = name
        return new_name

    @property
    def base_name(self) -> str:
        return self.base.name

    @property
    def module_name(self) -> str:
        return self._module_identifier

    @property
    def module(self):
        return self._module

    @module.setter
    def module(self, module):
        self._module = module
        prefix = "std." if module.status is cache.Import.File.Status.StdLibrary else ""
        self._module_identifier = intern((prefix + module.module).removeprefix("__main__"))

    @property
    def module_path(self) -> str:
        """Return the current module path."""
        return self.module.path

    @property
    def is_global(self):
        return len(self.bases) == 1

    @property
    def is_conditional(self):
        """
        True if we are within a conditional block.
        """
        return self.block_level > 0

    @property
    def base(self) -> Base:
        """Get the current base."""
        assert self.bases
        return self.bases[-1]

    @property
    def in_function(self):
        """True if the current base is function."""
        return not self.is_global and not self.bases[-1].is_type

    @property
    def in_class(self):
        """True if the current base is class."""
        return not self.is_global and self.bases[-1].is_type

    def is_outer(self, value: Item):
        """True if an item is defined outside of the current base or a module."""
        return self.base_name != value.base or self.module_name != value.module

    @property
    def class_base(self) -> Base | None:
        """Get the enclosing class base (or nullptr if such does not exist)."""
        if len(self.bases) >= 2 and self.bases[-2].is_type:
            return self.bases[-2]
        return None

    @property
    def nested_realization_count(self):
        """Get the current realization depth (i.e., the number of nested realizations)."""
        return len(self.bases)

    @property
    def realization_stack_name(self) -> str:
        """Get the name of the current realization stack (e.g., `fn1:fn2:...`)."""
        if not self.bases:
            return ""
        names: list[str] = []
        for base in self.bases:
            if base.type is not None:
                names.append(base.type.realized_name())
        return ":".join(names)

    def dump(self, pad: int = 0):
        print(f"current module: {self.module_name} ({self.module_path})")
        base = self.base_name
        print(f"current base:   {self.realization_stack_name} / {base}")
        for name, items in sorted(self.map.items(), key=lambda x: x[0]):
            item = items[0]
            print(f"{' ' * (pad * 2)}{name:.<25}")
            print(
                "   ... kind:      "
                f"{int(item.is_type) * 100 + int(item.func is not None) * 10 + int(item.is_var())}"
            )
            print(f"   ... canonical: {item.canonical}")
            print(f"   ... base:      {item.base}")
            print(f"   ... module:    {item.module}")
            print("   ... type:      " + ("<null>" if item.type is None else repr(item.type)))
            print(f"   ... gnrc/sttc: {item.generic} / {item.static_kind}")

    @contextmanager
    def within_base(self, name: str):
        self.bases.append(Base(name=name))
        self.add_block()
        yield
        self.pop_block()
        self.bases.pop()

    @contextmanager
    def substitute(self, name: Literal[str], value):
        old = getattr(self, name)
        setattr(self, name, value)
        yield
        setattr(self, name, old)
