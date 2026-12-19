### Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

from dataclasses import dataclass
from enum import Enum
from pathlib import Path
from typing import TYPE_CHECKING, cast

from .ast import nodes as ast
from .ast import types
from .bridge import CODON, Callable

if TYPE_CHECKING:
    from .passes.typecheck.ctx import TypeContext


FILE_GENERATED: str = "<generated>"
MODULE_MAIN: str = "__main__"
STDLIB_INTERNAL_MODULE: str = "internal"
MAIN_IMPORT: str = ""
STDLIB_IMPORT: str = ":stdlib:"
FN_DISPATCH_SUFFIX: str = ":dispatch"
FN_SETTER_SUFFIX: str = ":set_"
VAR_CLASS_TOPLEVEL: str = ":toplevel"
VAR_USED_SUFFIX: str = ":used"
MAX_ERRORS: int = 5
MAX_TUPLE: int = 2048
MAX_INT_WIDTH: int = 10000
MAX_REALIZATION_DEPTH: int = 200
MAX_STATIC_ITER: int = 1024


@dataclass
class FrontendOptions:
    # true if compiling in debug mode
    debug: bool = True
    # Prefer a shorter release optimization pipeline for edit/run cycles.
    quick: bool = False
    # Maximum workers for independent CIR dataflow analyses (0 uses available cores).
    threads: int = 4
    # true if compiling in JIT mode
    jit: bool = False
    # true if compiling as a Python extension
    pyext: bool = False
    # true if compiling with Python (vs. C) numerical semantics
    pynum: bool = True
    # true to enable automatic Python fallback of imports
    autopy: bool = False
    # true to use unordered dictionary implementation
    unordereddict: bool = False
    # Compiler fixtures use the optimization pipeline in both debug and release.
    test: bool = False
    # Apply LLVM fast-math flags to floating-point operations.
    fast_math: bool = False
    auto_free: bool = False
    native: bool = True
    disabled: list[str] | None = None
    libdevice: str = "/usr/local/cuda/nvvm/libdevice/libdevice.10.bc"
    gpu_name: str = "sm_30"
    gpu_features: str = "+ptx42"
    ptx: str = ""
    plugins: list[str] | None = None

    def get_early_defines(self) -> dict[str, str]:
        import sys

        # Match the insertion order observed in the C++ compiler's dumps.
        return {
            "__windows__": str(int(sys.platform == "win32")),
            "__apple__": str(int(sys.platform == "darwin")),
            "__codon_version_minor__": "20",
            "__codon_version_major__": "0",
            "__codon_version_micro__": "7",
            "__dict_unordered__": str(int(self.unordereddict)),
            "__py_extension__": str(int(self.pyext)),
            "__py_numerics__": str(int(self.pynum)),
            "__debug__": str(int(self.debug)),
        }


@dataclass(init=False)
class Import:
    """Module (import) data."""

    @dataclass
    class File:
        class Status(Enum):
            StdLibrary = 1
            External = 2

        status: Import.File.Status = Status.StdLibrary
        # Absolute path of an import.
        path: str = ""
        # Module name (e.g. foo.bar.baz).
        module: str = ""

    # Relative module name (e.g., `foo.bar`)
    name: str
    # Absolute filename of an import.
    filename: str
    # Import typechecking context.
    ctx: TypeContext
    # Unique import variable for checking already loaded imports.
    import_var: str = ""
    # File content (line:col indexable)
    content: list[str]
    # Set if loaded at toplevel
    loaded_at_toplevel: bool = True

    def __init__(
        self,
        name: str,
        filename: str,
        ctx: TypeContext,
        import_var: str = "",
        content: list[str] | None = None,
        loaded_at_toplevel: bool = True,
    ):
        self.name = name
        self.filename = filename
        self.ctx = ctx
        self.import_var = import_var
        self.content = [] if content is None else content
        self.loaded_at_toplevel = loaded_at_toplevel

    def __bool__(self) -> bool:
        return True


@dataclass(init=False)
class ClassData:
    """Stores class data for each class (type) in the source code."""

    @dataclass
    class Field:
        # Field name.
        name: str
        # A corresponding generic field type.
        type: types.Type | None
        # Base class name (if available)
        base_class: str = ""
        type_expr: ast.Expr | None = None
        auto_deduced: bool = False

        def get_type(self):
            return self.type

        def __bool__(self) -> bool:
            return True

    @dataclass(init=False)
    class Realization:
        # Realized class type.
        type: types.Class
        # A list of field names and realization's realized field types.
        fields: list[tuple[str, types.Type]]
        # IR type pointer.
        ir: object | None = None
        # Bases (in MRO order)
        bases: list[types.Class]
        # Realization vtable (for each base class).
        # Maps {base, function signature} to {thunk realization, thunk ID}.
        # Base can be the realization itself.
        # Order is important so map is used instead of unordered_map.
        vtable: dict[int, types.Function]
        # Realization ID
        id: int = 0
        value_accessed: bool = False
        value_methods: dict[int, types.Function]

        def __init__(
            self,
            type: types.Class,
            fields: list[tuple[str, types.Type]] | None = None,
            ir: object | None = None,
            bases: list[types.Class] | None = None,
            vtable: dict[int, types.Function] | None = None,
            id: int = 0,
        ):
            self.type = type
            self.fields = [] if fields is None else fields
            self.ir = ir
            self.bases = [] if bases is None else bases
            self.vtable = {} if vtable is None else vtable
            self.id = id
            self.value_accessed = False
            self.value_methods = {}

        def __bool__(self) -> bool:
            return True

    # Module information
    module: str = ""
    # Generic (unrealized) class template AST.
    ast: ast.ClassStmt | None = None
    # Non-simplified AST. Used for base class instantiation.
    original_ast: ast.ClassStmt | None = None
    # Class method lookup table. Each non-canonical name points
    # to a root function name of a corresponding method.
    methods: dict[str, str]
    # A list of class' ClassData.Field instances. List is needed (instead of map) because
    # the order of the fields matters.
    fields: list[ClassData.Field]
    # Dictionary of class variables: a name maps to a canonical name.
    class_vars: dict[str, str]
    # Realization lookup table that maps a realized class name to the corresponding
    # ClassRealization instance.
    realizations: dict[str, ClassData.Realization]
    # List of virtual method names
    virtuals: set[str]
    # MRO
    mro: list[types.Class]
    # Classes whose base is this class
    descendants: set[str]
    deduced_init_generics: dict[str, str]
    jit_cell: int = 0

    def __init__(
        self,
        module: str = "",
        ast: ast.ClassStmt | None = None,
        original_ast: ast.ClassStmt | None = None,
        methods: dict[str, str] | None = None,
        fields: list[ClassData.Field] | None = None,
        class_vars: dict[str, str] | None = None,
        realizations: dict[str, ClassData.Realization] | None = None,
        virtuals: set[str] | None = None,
        mro: list[types.Class] | None = None,
        descendants: set[str] | None = None,
        jit_cell: int = 0,
    ):
        self.module = module
        self.ast = ast
        self.original_ast = original_ast
        self.methods = {} if methods is None else methods
        self.fields = [] if fields is None else fields
        self.deduced_init_generics = {}
        self.class_vars = {} if class_vars is None else class_vars
        self.realizations = {} if realizations is None else realizations
        self.virtuals = set() if virtuals is None else virtuals
        self.mro = [] if mro is None else mro
        self.descendants = set() if descendants is None else descendants
        self.jit_cell = jit_cell

    def has_rtti(self):
        return len(self.mro) > 1 or self.ast.name == types.Stdlib.Object

    def __bool__(self) -> bool:
        return True


@dataclass(init=False)
class FunctionData:
    @dataclass(init=False)
    class Realization:
        # Realized function type.
        type: types.Function
        # Realized function AST (stored here for later realization in code generations
        # stage).
        ast: ast.FunctionStmt | None = None
        # IR function pointer.
        ir: object | None = None
        # Resolved captures
        captures: list[str]
        # Super-dispatch targets are checked through their caller.
        # Whether this constructor requires an independent field-initialization check.
        # Targets realized only for super() dispatch are checked through the caller.
        check_initialization: bool

        def __init__(
            self,
            type: types.Function,
            ast: ast.FunctionStmt | None = None,
            ir: object | None = None,
            captures: list[str] | None = None,
            check_initialization: bool = False,
        ):
            self.type = type
            self.ast = ast
            self.ir = ir
            self.captures = [] if captures is None else captures
            self.check_initialization = check_initialization

        def __bool__(self) -> bool:
            return True

    # Module information
    module: str = ""
    root_name: str = ""
    # Generic (unrealized) function template AST.
    ast: ast.FunctionStmt | None = None
    # Unrealized function type.
    type: types.Function | None = None
    # Non-simplified AST.
    orig_ast: ast.FunctionStmt | None = None
    is_toplevel: bool = False
    # Realization lookup table that maps a realized function name to the corresponding
    # FunctionRealization instance.
    realizations: dict[str, FunctionData.Realization]
    captures: set[str]

    def __init__(
        self,
        module: str = "",
        root_name: str = "",
        ast: ast.FunctionStmt | None = None,
        type: types.Function | None = None,
        orig_ast: ast.FunctionStmt | None = None,
        is_toplevel: bool = False,
        realizations: dict[str, FunctionData.Realization] | None = None,
        captures: set[str] | None = None,
    ):
        self.module = module
        self.root_name = root_name
        self.ast = ast
        self.type = type
        self.orig_ast = orig_ast
        self.is_toplevel = is_toplevel
        self.realizations = {} if realizations is None else realizations
        self.captures = set() if captures is None else captures

    def __bool__(self) -> bool:
        return True


@dataclass
class VirtualCall:
    signature: types.Function
    receiver: types.Class
    active: bool = False


@dataclass(init=False)
class Cache:
    """
    Cache encapsulation that holds data structures shared across various transformation
    stages (AST transformation, type checking etc.). The subsequent stages (e.g. type
    checking) assumes that previous stages populated this structure correctly.
    Implemented to avoid a bunch of global objects.
    """

    argv0: str = ""
    # Filesystem object used for accessing files.
    fs: Filesystem
    # Stores a count for each identifier (name) seen in the code.
    # Used to generate unique identifier for each name in the code (e.g. Foo -> Foo.2).
    identifier_count: dict[str, int]
    # Maps a unique identifier back to the original name in the code
    # (e.g. Foo.2 -> Foo).
    reverse_identifier_lookup: dict[str, str]
    # Number of code-generated source code positions. Used to generate the next unique
    # source-code position information.
    generated_info_count: int = 0
    # Number of unbound variables so far. Used to generate the next unique unbound
    # identifier.
    unbound_count: int = 256
    # Number of auto-generated variables so far. Used to generate the next unique
    # variable name in getTemporaryVar() below.
    var_count: int = 0
    # Scope counter. Each conditional block gets a new scope ID.
    block_count: int = 1
    # Compiler
    compiler: object | None = None
    # IR module.
    module: object | None = None
    # Table of imported files that maps an absolute filename to an Import structure.
    # By convention, the key of the Codon's standard library is ":stdlib:",
    # and the main module is "".
    imports: dict[str, Import]
    # Set of unique (canonical) global identifiers for marking such variables as global
    # in code-generation step and in JIT.
    globals: dict[str, object | None]
    # Class lookup table that maps a canonical class identifier to the corresponding
    # Class instance.
    classes: dict[str, ClassData]
    incomplete_classes: set[str]
    class_realization_cnt: int = 0
    thunk_ids: dict[str, int]
    virtual_calls: dict[int, VirtualCall]
    super_calls: dict[int, types.Function]
    super_call_signatures: dict[int, types.Function]
    # Function lookup table that maps a canonical function identifier to the
    # corresponding Function instance.
    functions: dict[str, FunctionData]
    # Maps a "root" name of each function to the list of names of the function
    # overloads (canonical names).
    overloads: dict[str, list[str]]
    # Pointer to the later contexts needed for IR API access.
    type_ctx: TypeContext | None
    codegen_ctx: object | None = None
    # Set of function realizations that are to be translated to IR.
    pending_realizations: set[tuple[str, str]]
    # Custom operators
    custom_block_stmts: dict[str, tuple[bool, Callable[[TypeContext, ast.Stmt], ast.Stmt]]]
    custom_expr_stmts: dict[str, Callable[[TypeContext, ast.Expr | None], ast.Stmt]]
    options: FrontendOptions
    jit_cell: int = 0
    generated_tuples: set[int]
    generated_kw_tuples: dict[str, int]
    generated_tuple_names: list[list[str]]
    py_module: object | None = None
    _timings: dict[str, float]
    deferred_realizations: dict[str, set[types.Type]]
    nested_functions: dict[str, str]

    def __init__(
        self,
        argv0: str,
        fs: Filesystem | None = None,
        identifier_count: dict[str, int] | None = None,
        reverse_identifier_lookup: dict[str, str] | None = None,
        generated_info_count: int = 0,
        unbound_count: int = 256,
        var_count: int = 0,
        block_count: int = 1,
        compiler: object | None = None,
        module: object | None = None,
        imports: dict[str, Import] | None = None,
        globals: dict[str, object | None] | None = None,
        classes: dict[str, ClassData] | None = None,
        class_realization_cnt: int = 0,
        thunk_ids: dict[str, int] | None = None,
        functions: dict[str, FunctionData] | None = None,
        overloads: dict[str, list[str]] | None = None,
        type_ctx: TypeContext | None = None,
        codegen_ctx: object | None = None,
        pending_realizations: set[tuple[str, str]] | None = None,
        custom_block_stmts: dict[str, tuple[bool, Callable[[TypeContext, ast.Stmt], ast.Stmt]]]
        | None = None,
        custom_expr_stmts: dict[str, Callable[[TypeContext, ast.Expr | None], ast.Stmt]]
        | None = None,
        is_jit: bool = False,
        jit_cell: int = 0,
        generated_tuples: set[int] | None = None,
        generated_kw_tuples: dict[str, int] | None = None,
        generated_tuple_names: list[list[str]] | None = None,
        python_compat: bool = True,
        python_ext: bool = False,
        py_module: object | None = None,
        options: FrontendOptions | None = None,
    ):
        from .passes.typecheck.ctx import TypeContext

        self.argv0 = argv0
        self.fs = fs or Filesystem(argv0=self.argv0)
        self.identifier_count = {} if identifier_count is None else identifier_count
        self.reverse_identifier_lookup = (
            {} if reverse_identifier_lookup is None else reverse_identifier_lookup
        )
        self.generated_info_count = generated_info_count
        self.unbound_count = unbound_count
        self.var_count = var_count
        self.block_count = block_count
        self.compiler = compiler
        self.module = module
        self.imports = {} if imports is None else imports
        self.globals = {} if globals is None else globals
        self.classes = {} if classes is None else classes
        self.incomplete_classes = set()
        self.class_realization_cnt = class_realization_cnt
        self.thunk_ids = {} if thunk_ids is None else thunk_ids
        self.virtual_calls = {}
        self.super_calls = {}
        self.super_call_signatures = {}
        self.functions = {} if functions is None else functions
        self.overloads = {} if overloads is None else overloads
        self.type_ctx = type_ctx or TypeContext(self, ".root")
        self.codegen_ctx = codegen_ctx
        self.pending_realizations = set() if pending_realizations is None else pending_realizations
        self.deferred_realizations = {}
        self.nested_functions = {}
        self.custom_block_stmts = {} if custom_block_stmts is None else custom_block_stmts
        self.custom_expr_stmts = {} if custom_expr_stmts is None else custom_expr_stmts
        self.options = (
            options
            if options is not None
            else FrontendOptions(jit=is_jit, pyext=python_ext, pynum=python_compat)
        )
        version = self.options.get_early_defines()
        if not CODON:
            from .plugins import PluginManager

            self.plugins = PluginManager(
                self.fs,
                tuple(
                    int(version[f"__codon_version_{part}__"])
                    for part in ("major", "minor", "micro")
                ),
            )
        self.jit_cell = jit_cell
        self.generated_tuples = set() if generated_tuples is None else generated_tuples
        self.generated_kw_tuples = {} if generated_kw_tuples is None else generated_kw_tuples
        self.generated_tuple_names = (
            [[]] if generated_tuple_names is None else generated_tuple_names
        )
        self.py_module = py_module
        self._timings = {}
        if CODON:
            self.module = None
        else:
            if self.module is None:
                from .ir import Module

                self.module = Module(self)

    def get_temporary_var(self, prefix: str = "", sigil: str = "%") -> str:
        """
        Return a uniquely named temporary variable of a format
        "{sigil}_{prefix}{counter}". A sigil should be a non-lexable symbol.
        """
        self.var_count += 1
        name = f"{f'{sigil}_' if sigil else ''}{prefix}_{self.var_count}"
        return name

    def rev(self, value: str) -> str:
        """
        Get the non-canonical version of a canonical name.
        """
        if item := self.reverse_identifier_lookup.get(value):
            return item
        assert False, f"'{value}' has no non-canonical name"

    def generate_src_info(self, file="<generated>") -> ast.Node.SrcInfo:
        """
        Generate a unique SrcInfo for internally generated AST nodes.
        """
        result = ast.Node.SrcInfo(
            file,
            self.generated_info_count,
            self.generated_info_count,
            0,
        )
        self.generated_info_count += 1
        return result

    def get_content(self, info: ast.Node.SrcInfo) -> str:
        """
        Get file contents at the given location.
        """
        if not (imported := self.imports.get(info.file)):
            return ""
        content = imported.content[
            max(0, info.line - 1) : min(info.end_line, len(imported.content))
        ]
        if not content:
            return ""
        content[0] = content[0][info.col - 1 :]
        content[-1] = content[-1][: info.end_col]
        return "".join(content)

    def get_class(self, typ: types.Class) -> ClassData:
        return self.classes[typ.name]

    def get_method(self, typ: types.Class, member: str) -> str:
        """
        Find the canonical name of a class method.
        """
        if cls := self.get_class(typ):
            return cls.methods[member]
        assert False, f"cannot find '{member}' in '{typ.name}'"

    def find_class(self, name: str) -> types.Class | None:
        """
        Realization API.

        Find a class with a given canonical name and return a matching types::Type pointer
        or a nullptr if a class is not found.
        Returns an _uninstantiated_ type.
        """
        if self.type_ctx is None:
            return None
        if (item := self.type_ctx.get(name)) and item.is_type:
            if (cls := item.type.cls) and cls.generics:
                return cls[0].cls
        return None

    def find_function(self, name: str) -> types.Function | None:
        """
        Find a function with a given canonical name and return a matching types::Type
        pointer or a nullptr if a function is not found.
        Returns an _uninstantiated_ type.
        """
        if self.type_ctx is None:
            return None
        for n in (name, f"{name}:0"):
            if (item := self.type_ctx.get(n)) and item.func:
                return item.type.func
        return None

    def find_method(
        self, typ: types.Class, member: str, args: list[types.Type]
    ) -> types.Function | None:
        """
        Find the class method in a given class type that best matches the given arguments.
        Returns an _uninstantiated_ type.
        """
        from .passes.typecheck.utils import best_method

        assert self.type_ctx
        return best_method(self.type_ctx, typ, member, args)

    # Given a class type and the matching generic vector, instantiate the type and
    # realize it.
    def realize_type(self, typ, generics: list[types.Type] | None = None):
        from .passes.typecheck.infer import realize
        from .passes.typecheck.utils import get_stdlib_type, instantiate

        assert self.type_ctx

        cls_type = get_stdlib_type(self.type_ctx, typ) if isinstance(typ, str) else typ

        if realized := realize(self.type_ctx, instantiate(self.type_ctx, cls_type, generics or [])):
            if cls := realized.cls:
                return self.classes[cls.name].realizations[cls.realized_name()].ir
        return None

    # Given a function type and function arguments, instantiate the type and
    # realize it. The first argument is the function return type.
    # You can also pass function generics if a function has one (e.g. T in def
    # foo[T](...)). If a generic is used as an argument, it will be auto-deduced. Pass
    # only if a generic cannot be deduced from the provided args.
    def realize_function(
        self,
        typ: types.Function,
        args: list[types.Type],
        generics: list[types.Type] | None = None,
        parent_class: types.Class | None = None,
    ):
        from .passes.typecheck.infer import realize
        from .passes.typecheck.utils import instantiate

        assert self.type_ctx

        fn_ir = None
        fn_type = instantiate(self.type_ctx, typ, parent_class)
        if not isinstance(fn_type, types.Function) or len(args) != len(fn_type) + 1:
            return None
        undo = types.Type.UnifyContext()
        return_type = fn_type.ret_type
        if return_type.unify(args[0], undo) < 0:
            undo.undo()
            return None
        for idx in range(1, len(args)):
            undo = types.Type.UnifyContext()
            if fn_type[idx - 1].unify(args[idx], undo) < 0:
                undo.undo()
                return None
        if generics:
            if len(generics) != len(fn_type.func_generics):
                return None
            for idx in range(len(generics)):
                undo = types.Type.UnifyContext()
                if fn_type.func_generics[idx].type.unify(generics[idx], undo) < 0:
                    undo.undo()
                    return None
        if realized := realize(self.type_ctx, fn_type):
            from .passes.typecheck.special import prepare_vtables

            check_init = False
            if realized.ast and self.rev(realized.ast.name) == "__init__":
                self.functions[realized.ast.name].realizations[
                    realized.realized_name()
                ].check_initialization = True
                check_init = True
            if self.pending_realizations or check_init:
                prepare_vtables(self.type_ctx)
            pending = self.pending_realizations.copy()
            for key in pending:
                # copy it as it might be modified
                if template := self.functions[key[0]].ast:
                    self.translate(template.clone())
            if isinstance(realized, types.Function) and realized.ast:
                fn_ir = self.functions[realized.ast.name].realizations[realized.realized_name()].ir
        return fn_ir

    def make_tuple(self, types: list[types.Type]):
        from .passes.typecheck.classes import generate_tuple
        from .passes.typecheck.utils import instantiate

        assert self.type_ctx

        typ = instantiate(self.type_ctx, generate_tuple(self.type_ctx, len(types)), types)
        return self.realize_type(typ, types)

    def make_function(self, signature: list[types.Type]):
        from .passes.typecheck.classes import generate_tuple
        from .passes.typecheck.utils import instantiate

        assert self.type_ctx

        assert signature, "signature must have at least one type"
        ret = signature[0]
        args = instantiate(self.type_ctx, generate_tuple(self.type_ctx, len(signature) - 1), signature[1:])
        return self.realize_type(types.Stdlib.Function, [args, ret])

    def make_union(self, members: list[types.Type]):
        from .passes.typecheck.classes import generate_tuple
        from .passes.typecheck.utils import instantiate

        assert self.type_ctx

        args = instantiate(self.type_ctx, generate_tuple(self.type_ctx, len(members)), members)
        return self.realize_type(types.Stdlib.Union, [args])

    def get_realization_id(self, typ: types.Class) -> int:
        from .passes.typecheck.utils import get_class_realization

        assert self.type_ctx

        realization = get_class_realization(self.type_ctx, typ)
        return realization.id

    def get_base_realization_ids(self, typ: types.Class) -> list[int]:
        from .passes.typecheck.utils import get_class_realization

        assert self.type_ctx

        realization = get_class_realization(self.type_ctx, typ)
        return [self.get_realization_id(base) for base in realization.bases]

    def get_child_realization_ids(self, typ: types.Class) -> list[int]:
        from .passes.typecheck.utils import get_class_realization

        assert self.type_ctx

        parent_id = get_class_realization(self.type_ctx, typ).id
        child_ids = []
        for class_data in self.classes.values():
            for realization in class_data.realizations.values():
                for base in realization.bases:
                    if self.get_realization_id(base) == parent_id:
                        child_ids.append(realization.id)
                        break
        return child_ids

    def parse_expr(self, expr: str) -> ast.Expr:
        from .parser import parse

        node = parse(code=expr, rule="expressions")
        assert isinstance(node, ast.Expr)
        return cast(ast.Expr, node)

    def parse(self, file: str | None = None, code: str | None = None) -> ast.Stmt:
        from .parser import parse

        node = parse(file=file, code=code)
        assert isinstance(node, ast.Stmt)
        return cast(ast.Stmt, node)

    def scope(
        self, node: ast.Stmt, globals: dict[str, int] | None = None, dominate_all: bool = False
    ):
        import time

        from .parser import TIMES
        from .passes import scope

        TIMES.setdefault("S", 0.0)

        t = time.time()
        try:
            # Count number of shadowed names to know which names change or not later on
            ctx = scope.ScopeContext(self, scope=[])
            visitor = scope.ScopingVisitor(ctx)
            with visitor.conditional(node, block_id=0):
                visitor.visit(node)
                visitor.process_child_captures()
                if dominate_all:
                    for name in ctx.map:
                        visitor.dominate(name, report_errors=False)
                if globals is not None:
                    for name, values in ctx.map.items():
                        if (count := sum(1 for v in values if not v.ignore)) > 1:
                            globals[name] = count
        finally:
            TIMES["S"] += time.time() - t

    def typecheck(self, node, ctx: TypeContext | None = None):
        from .passes.typecheck import TypeVisitor

        ctx = ctx or self.type_ctx
        assert ctx
        if isinstance(node, ast.Expr):
            return TypeVisitor(ctx).visit_expr(node)
        else:
            return TypeVisitor(ctx).visit_stmt(node)

    def translate(self, node: ast.Stmt):
        from .passes.translate import TranslateVisitor

        return TranslateVisitor(self.codegen_ctx).translate_stmts(node)

    def parse_code(self, code):
        """C++: cache.cpp:225. Typecheck and attach late parsed initialization."""
        from .error import TypecheckError
        from .ir import SeriesFlow
        from .passes.translate import TranslateVisitor
        from .passes.typecheck import infer, special, utils

        node = self.parse(file="<internal>", code=code)
        ctx = self.imports[MAIN_IMPORT].ctx
        self.scope(node, ctx.global_shadows)
        ctx.prepare_checkpoint()
        preamble = ast.SuiteStmt()
        original = node
        with ctx.substitute("filename", "<internal>"), ctx.substitute("preamble", preamble):
            node = infer.infer_types(ctx, node, True)
        if node is None:
            raise TypecheckError(trace=utils.find_typecheck_errors(ctx, original))
        node = ast.SuiteStmt(preamble, node)
        special.prepare_vtables(ctx)
        # New imports emit initialization, so translate into a fresh block.
        block = self.module.nr(SeriesFlow, "parsed")
        old_series, old_bases = self.codegen_ctx.series, self.codegen_ctx.bases
        try:
            self.codegen_ctx.series = [block]
            self.codegen_ctx.bases = [self.codegen_ctx.main_func]
            TranslateVisitor(self.codegen_ctx).translate_stmts(node)
        finally:
            self.codegen_ctx.series, self.codegen_ctx.bases = old_series, old_bases
        # Module.parse_code discards the returned block. Attach initialization
        # after the preamble but before user code can call the new helpers.
        # Definitions alone leave main unchanged.
        if block.series:
            body = self.codegen_ctx.main_func.body
            start = self.codegen_ctx.main_user_start
            idx = body.series.index(start) if start in body.series else len(body.series)
            body.series.insert(idx, block)
        return [block]

    def populate_python_module(self):
        """C++: cache.cpp:305. Generate Python bindings for Cython-like access."""
        if not self.options.pyext:
            return
        from .passes.typecheck import cython, special

        if self.py_module is None:
            self.py_module = ast.ir.PyModule()
        # Copies: cythonization may mutate class/function caches.
        for name in sorted(self.classes):
            item = cython.cythonize_class(self.type_ctx, name)
            if item.name:
                self.py_module.types.append(item)
        for name in sorted(self.classes[cython.ITERATOR].realizations):
            self.py_module.types.append(cython.cythonize_iterator(self.type_ctx, name))
        for name in sorted(self.functions):
            item = cython.cythonize_function(self.type_ctx, name)
            if item.name:
                self.py_module.functions.append(item)
        special.prepare_vtables(self.type_ctx)
        # Copy pending realizations as translation can modify the set.
        for name, _ in self.pending_realizations.copy():
            self.translate(self.functions[name].ast.clone())

    @staticmethod
    def merge_c3(seqs: list[list[types.Class]]) -> list[types.Class]:
        # Reference: https://www.python.org/download/releases/2.3/mro/
        result = []
        idx = 0
        while True:
            found = False
            candidate = None
            for sequence in seqs:
                if not sequence:
                    continue
                found = True
                not_head = False
                for other in seqs:
                    if other:
                        present = False
                        for item_idx in range(1, len(other)):
                            if present := present or sequence[0].name == other[item_idx].name:
                                break
                        if present:
                            not_head = True
                            break
                if not not_head:
                    candidate = sequence[0]
                    break
            if not found:
                return result
            if candidate is None:
                return []
            result.append(candidate)
            for sequence in seqs:
                if sequence and candidate.name == sequence[0].name:
                    del sequence[0]
            idx += 1

    def get_import_file(
        self, what: str, relative_to: str, force_stdlib: bool = False
    ) -> Import.File | None:
        """
        Find an import file what given an executable path (argv0) either in the standard
        library or relative to a file relativeTo. Set forceStdlib for searching only the
        standard library.
        """
        paths: list[Path] = []
        parent_relative_to = Path(relative_to).parent
        if what != "<jit>":
            if not force_stdlib:
                path = (parent_relative_to / what).with_suffix(".codon")
                if self.fs.exists(path):
                    paths.append(self.fs.canonical(path))
                path = parent_relative_to / what / "__init__.codon"
                if self.fs.exists(path):
                    paths.append(self.fs.canonical(path))
                path = (parent_relative_to / what).with_suffix(".py")
                if self.fs.exists(path):
                    paths.append(self.fs.canonical(path))
                path = parent_relative_to / what / "__init__.py"
                if self.fs.exists(path):
                    paths.append(self.fs.canonical(path))

        def check_plugin(path: Path, requested: str):
            plugin = path / requested
            init = plugin / "stdlib" / requested / "__init__.codon"
            if self.fs.exists(plugin / "plugin.toml") and self.fs.exists(init):
                if not CODON:
                    self.plugins.load(plugin)
                paths.append(self.fs.canonical(init))

        if not paths:
            # Load a plugin maybe
            check_plugin(parent_relative_to, what)
        for stdlib_path in self.fs.get_stdlib_paths()[:]:
            path = (stdlib_path / what).with_suffix(".codon")
            if self.fs.exists(path):
                paths.append(self.fs.canonical(path))
            path = stdlib_path / what / "__init__.codon"
            if self.fs.exists(path):
                paths.append(self.fs.canonical(path))
            # Load a plugin maybe
            check_plugin(stdlib_path, what)
        if not paths:
            return None
        return self.fs.get_root(paths[0])


@dataclass(init=False)
class Filesystem:
    search_paths: list[Path]
    argv0: str = ""
    module0: Path
    extra_paths: list[Path]

    def __init__(self, argv0: str, module0: str = ""):
        import os

        self.search_paths = []
        self.argv0 = argv0
        self.module0 = Path(module0)
        self.extra_paths = []
        if codon_path := os.getenv("CODON_PATH"):
            self.add_search_path(codon_path)
        if self.argv0:
            root = self.executable_path(self.argv0).parent
            for location in (
                "../lib/codon/stdlib",
                "../build/stdlib",
                "build/stdlib",
                "../stdlib",
                "stdlib",
            ):
                self.add_search_path(str(root / location))
            for location in ("../lib/codon/plugins", "../plugins", "plugins"):
                self.add_search_path(str(root / location))

    def canonical(self, path: Path) -> Path:
        return path.resolve(strict=False)

    def add_search_path(self, value: str):
        path = Path(value)
        if path.exists():
            self.search_paths.append(self.canonical(path))

    def get_stdlib_paths(self):
        return self.search_paths

    def read_lines(self, path: Path) -> list[str]:
        import sys

        if str(path) == "-":
            return [line for line in sys.stdin]
        else:
            with open(path, "r") as file:
                return [line for line in file]
        return []

    def set_module0(self, value: str):
        self.module0 = self.canonical(Path(value))

    def get_module0(self) -> Path:
        return Path("") if str(self.module0) in ("", ".") else self.canonical(self.module0)

    @staticmethod
    def executable_path(argv0: str) -> Path:
        """
        Detect an absolute path of the current executable (whose argv0 is known).
        @return Absolute executable path or argv0 if one cannot be found.
        """
        return Path(argv0).resolve(strict=False)

    def exists(self, path: Path):
        return path.exists()

    def get_root(self, source_path: Path):
        is_stdlib = False
        source = source_path.as_posix()
        root = ""
        for path in self.get_stdlib_paths():
            if source.startswith(path.as_posix()):
                root = path.as_posix()
                is_stdlib = True
                break
        module0 = self.get_module0().parent
        module0_string = "" if module0.as_posix() == "." else module0.as_posix()
        if not is_stdlib and module0_string and source.startswith(module0_string):
            root = module0_string
        extension = ".codon"
        if not ((not root or source.startswith(root)) and source.endswith(extension)):
            extension = ".py"
        assert (not root or source.startswith(root)) and source.endswith(extension), (
            f"bad path substitution: {source}, {root}"
        )
        module = source[len(root) + 1 : len(source) - len(extension)]
        module = module.replace("/", ".")
        return Import.File(
            Import.File.Status.External
            if not is_stdlib and root == module0_string
            else Import.File.Status.StdLibrary,
            source,
            module,
        )


@dataclass(init=False)
class ResourceFilesystem(Filesystem):
    allow_external: bool = True
    resources: dict[str, str]

    def __init__(self, argv0: str, module0: str = "", allow_external: bool = True):
        super().__init__(argv0, module0)
        self.allow_external = allow_external
        self.resources = {}
        self.search_paths = [Path("/stdlib")]

    def read_lines(self, path: Path) -> list[str]:
        if str(path) not in self.resources and self.allow_external:
            return super().read_lines(path)
        lines = []
        if path == "-":
            raise FileNotFoundError("<stdin>")
        try:
            lines = self.resources[str(path)].split("\n")
        except KeyError as error:
            raise FileNotFoundError(path) from error
        return lines

    def exists(self, path: Path):
        if str(path) in self.resources:
            return True
        if self.allow_external:
            return super().exists(path)
        return False
