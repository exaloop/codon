# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from pathlib import Path
from typing import TYPE_CHECKING, cast

from ... import ast, cache
from ...ast.types import Stdlib
from ...bridge import Codon, List
from ...error import TypecheckError
from . import classes, infer, utils
from .ctx import TypeContext

if TYPE_CHECKING:
    from . import TypeVisitor


def typecheck_import(self: TypeVisitor, node: ast.ImportStmt) -> ast.Stmt:
    """
    Import and parse a new module into its own context.
        Also handle special imports ( see @c transformSpecialImport ).
        To simulate Python's dynamic import logic and import stuff only once,
        each import statement is guarded as follows:
        if not _import_N_done:
        _import_N()
        _import_N_done = True
        See @c transformNewImport and below for more details.

    Transform special `from C` and `from python` imports.
    See @c transformCImport, @c transformCDLLImport and @c transformPythonImport
    """

    assert not self.ctx.in_class
    # Transform special `from C` and `from python` imports.
    match node:
        case ast.ImportStmt(from_expr=ast.IdExpr(value="C"), what=ast.IdExpr(value=value)):
            if node.is_c_var():
                # C variable imports
                assert node.ret
                return transform_c_var_import(self, value, Codon.unwrap(node.ret), node.as_)
            else:
                # C function imports
                return transform_c_import(self, value, node.args, node.ret, node.as_)
        case ast.ImportStmt(from_expr=ast.IdExpr(value="C"), what=what) if (
            what is not None and isinstance(Codon.unwrap(what), ast.DotExpr)
        ):
            # dylib C imports
            what_dot = cast(ast.DotExpr, Codon.unwrap(what))
            return transform_cdll_import(
                self,
                what_dot.expr,
                what_dot.member,
                node.args,
                node.ret,
                node.as_,
                not node.is_c_var(),
            )
        case ast.ImportStmt(from_expr=ast.IdExpr(value="python"), what=what) if what is not None:
            return transform_python_import(self, Codon.unwrap(what), node.args, node.ret, node.as_)
        case _:
            pass

    def code(expr: ast.Expr) -> str:
        match expr:
            case ast.IdExpr(value=value):
                return value
            case ast.DotExpr(expr=inner, member=member):
                return f"{code(inner)}.{member}"
            case _:
                raise TypecheckError(expr, f"unexpected import expression {expr}")

    # Fetch the import
    components = get_import_path(node.from_expr, node.dots)
    path = "/".join(components)
    relative = node.dots > 0
    bare_relative_from = relative and not node.from_expr
    import_file_opt = self.ctx.cache.get_import_file(path, self.ctx.filename)
    if import_file_opt is None:
        if bare_relative_from:
            assert node.what is not None
            what_u = Codon.unwrap(node.what)
            what_as = node.as_ or cast(ast.IdExpr, what_u).value
            return self.visit_stmt(ast.ImportStmt(what_u, as_=what_as, dots=node.dots))
        if (
            not self.ctx.type_only_imports
            and node.dots == 0
            and (self.ctx.auto_python or self.ctx.cache.options.autopy)
        ):
            assert node.from_expr
            python_name = code(Codon.unwrap(node.from_expr))
            if node.what:
                python_name += "." + code(Codon.unwrap(node.what))
            utils.warning(f"importing '{python_name}' from Python", node.info)
            name_expr = self.ctx.cache.parse_expr(python_name)
            assert isinstance(name_expr, ast.Expr)
            python_import = ast.ImportStmt(
                ast.IdExpr("python"),
                name_expr,
                args=node.args,
                ret=node.ret,
                as_=node.as_,
            )
            return self.visit_stmt(python_import)
        display_name = "." * node.dots
        for component in components:
            if component == "..":
                continue
            if display_name and display_name[-1] != ".":
                display_name += f".{component}"
            else:
                display_name += component
        if (
            display_name
            and all(c == "." for c in display_name)
            and node.what is not None
            and isinstance(Codon.unwrap(node.what), ast.IdExpr)
        ):
            display_name = cast(ast.IdExpr, Codon.unwrap(node.what)).value
        raise TypecheckError(node, f"no module named '{display_name}'")

    import_file = Codon.unwrap(import_file_opt)
    # If the file has not been seen before, load it into cache
    handled = True
    result: ast.Stmt | None = None
    if import_file.path not in self.ctx.cache.imports:
        result = transform_new_import(self, import_file)
        if not result:
            # we need an import
            handled = False
    imported = utils.get_import_module(self.ctx, import_file.path)
    import_var = imported.import_var
    # The main module has no runtime import variable. Check its identity
    # instead, so `from internal import gc` is not mistaken for a main-module import.
    if imported.ctx.module.module == cache.MODULE_MAIN and not self.ctx.is_stdlib_loading:
        raise TypecheckError(node, f"cannot import main module '{import_file.module}'")
    if not imported.loaded_at_toplevel:
        handled = False

    # Construct `if _import_done.__invert__(): (_import(); _import_done = True)`.
    # Do not do this during the standard library loading (we assume that standard library
    # imports are "clean" and do not need guards). Note that the importVar is empty if
    # the import has been loaded during the standard library loading.
    if not handled and not self.ctx.type_only_imports:
        result = ast.ExprStmt(
            ast.CallExpr(ast.IdExpr(ast.types.mangle(func=f"{import_var}_call", no_core=True)))
        )

    # Import requested identifiers from the import's scope to the current scope
    # TODO: use match statement as before!
    if node.what is None:  # import foo
        name = path if not node.as_ else node.as_
        imported_item = self.ctx[import_var]
        self.ctx.add(name, imported_item)
    elif (
        isinstance(Codon.unwrap(node.what), ast.IdExpr)
        and cast(ast.IdExpr, Codon.unwrap(node.what)).value == "*"
    ):  # from foo import *
        assert not node.as_
        # Just copy all symbols from import's context here.
        for name, value in imported.ctx:
            if not name.startswith("_") or (
                self.ctx.is_stdlib_loading
                and (import_file.module == "internal.core" or name.startswith("__"))
            ):
                # Bootstrap needs core's private helpers.
                imported_item = value[0]
                if imported_item.is_conditional() and "." not in name:
                    if replacement := imported.ctx.get(name):
                        imported_item = Codon.unwrap(replacement)
                # Imports should ignore noShadow property
                self.ctx.add(name, imported_item)
    else:  # from foo import bar
        what_u = Codon.unwrap(node.what)
        assert isinstance(what_u, ast.IdExpr), "not a valid import what expression"
        what_id = cast(ast.IdExpr, what_u)
        # Make sure that we are importing an existing global symbol
        found = imported.ctx.get(what_id.value) if relative else imported.ctx.find_at(what_id.value)
        if (
            not found
            and relative
            and Path(import_file.path).name in ("__init__.codon", "__init__.py")
            and self.ctx.cache.get_import_file(
                (path + "/" if path else "") + what_id.value, self.ctx.filename
            )
        ):
            # If the package does not export the name, import its submodule instead.
            submodule: ast.Expr = (
                cast(ast.Expr, ast.DotExpr(Codon.unwrap(node.from_expr), what_id.value))
                if node.from_expr
                else cast(ast.Expr, what_id)
            )
            relative_import = ast.ImportStmt(
                submodule, as_=node.as_ or what_id.value, dots=node.dots
            )
            return self.visit_stmt(
                ast.SuiteStmt(relative_import)
                if result is None
                else ast.SuiteStmt(Codon.unwrap(result), relative_import)
            )
        if not found and relative and not bare_relative_from:
            found = imported.ctx.find_at(what_id.value)
        if not found:
            raise TypecheckError(
                what_id,
                f"cannot import name '{what_id.value}' from '{import_file.module}'",
            )
        found_u = Codon.unwrap(found)
        if found_u.is_conditional():
            if replacement := imported.ctx.get(what_id.value):
                found_u = Codon.unwrap(replacement)
        # Imports should ignore noShadow property
        self.ctx.add(what_id.value if not node.as_ else node.as_, found_u)
    return self.visit_stmt(ast.SuiteStmt() if result is None else Codon.unwrap(result))


def get_import_path(from_expr: ast.Expr | None, dots: int = 0) -> List[str]:
    """
    Transform Dot(Dot(a, b), c...) into "{a, b, c, ...}".
    Useful for getting import paths.
    """

    # Path components
    components: List[str] = []
    if from_expr is not None:
        current: ast.Expr = Codon.unwrap(from_expr)
        while isinstance(current, ast.DotExpr):
            dot_c = cast(ast.DotExpr, current)
            components.append(dot_c.member)
            current = dot_c.expr
        assert isinstance(current, ast.IdExpr), "invalid import statement"
        components.append(cast(ast.IdExpr, current).value)
    # Handle dots (i.e., `..` in `from ..m import x`)
    for _ in range(1, dots):
        components.append("..")
    components.reverse()
    return components


def transform_c_import(
    self: TypeVisitor,
    name: str,
    args: List[ast.Param],
    ret: ast.Expr | None,
    alt_name: str,
) -> ast.Stmt:
    """
    Transform a C function import.
    @example
    `from C import foo(int) -> float as f` ->
    ```@.c
    def foo(a1: int) -> float:
    pass
    f = foo # if altName is provided```
    No return type implies void return type. *args is treated as C VAR_ARGS.
    """

    fn_args: List[ast.Param] = []
    has_var_args = False
    for idx, arg in enumerate(args):
        assert not arg.name, "unexpected argument name"
        assert not arg.default, "unexpected default argument"
        assert arg.type, "missing type"
        arg_t = Codon.unwrap(arg.type)
        if isinstance(arg_t, ast.EllipsisExpr) and idx + 1 == len(args):
            # C VAR_ARGS support
            has_var_args = True
            fn_args.append(ast.Param("*args"))
        else:
            cloned_type = arg_t.clone()
            fn_args.append(ast.Param(f"a{idx}", type=cloned_type))
    # avoid canonicalName == name
    self.ctx.generate_canonical_name(name)
    ret_type: ast.Expr = (
        ast.IdExpr(ast.types.Stdlib.NoneType) if ret is None else Codon.unwrap(ret).clone()
    )
    function = ast.FunctionStmt(name, ret=ret_type, items=fn_args)
    function.set(ast.Attr.C)
    if has_var_args:
        function.set(ast.Attr.CVarArg)
    # Already in the preamble
    result = self.visit_stmt(function)
    if alt_name:
        self.ctx.add(alt_name, self.ctx[name])
        self.ctx.remove(name)
    return result


def transform_c_var_import(
    self: TypeVisitor,
    name: str,
    type_expr: ast.Expr,
    alt_name: str,
) -> ast.Stmt:
    """
    Transform a C variable import.
    @example
    `from C import foo: int as f` ->
    ```f: int = "foo"```
    """
    canonical = self.ctx.generate_canonical_name(name)
    type_expr = self.visit_expr(type_expr.clone(), enforce_type=True)
    linked_type = ast.types.Link(
        cache=self.ctx.cache,
        kind=ast.types.Link.Kind.Link,
        type=utils.extract_class_type(self.ctx, type_expr),
    )
    value = self.ctx.add_item(
        name if not alt_name else alt_name, canonical, linked_type, self.ctx.time
    )
    lhs = ast.IdExpr(canonical, type=value.type, done=True)
    lhs.set(ast.Attr.ExprExternVar)
    assignment = ast.AssignStmt(lhs, type_expr=type_expr, done=True)
    return assignment


def transform_cdll_import(
    self: TypeVisitor,
    dylib: ast.Expr,
    name: str,
    args: List[ast.Param],
    ret: ast.Expr | None,
    alt_name: str,
    is_function: bool,
) -> ast.Stmt:
    """
    Transform a dynamic C import.
    @example
    `from C import lib.foo(int) -> float as f` ->
    `f = _dlsym_c(lib, "foo", Fn=Function[[int], float]); f`
    The callable adapter preserves the platform C ABI for the loaded pointer.
    No return type implies void return type.
    """
    type_expr: ast.Expr
    if is_function:
        arg_types = ast.ListExpr()
        return_type: ast.Expr = (
            ast.IdExpr(ast.types.Stdlib.NoneType) if ret is None else Codon.unwrap(ret).clone()
        )
        for arg in args:
            assert not arg.name, "unexpected argument name"
            assert not arg.default, "unexpected default argument"
            assert arg.type, "missing type"
            arg_types.items.append(Codon.unwrap(arg.type).clone())
        type_expr = ast.IndexExpr(
            ast.IdExpr(ast.types.Stdlib.Function),
            index=ast.TupleExpr([cast(ast.Expr, arg_types), return_type]),
        )
    else:
        assert ret
        type_expr = Codon.unwrap(ret).clone()
    call = ast.CallExpr(
        ast.IdExpr("_dlsym_c" if is_function else "_dlsym"),
        items=[
            ast.CallExpr.Arg(dylib.clone()),
            ast.CallExpr.Arg(ast.StringExpr(name)),
            ast.CallExpr.Arg(type_expr, name="Fn"),
        ],
    )
    assignment = ast.AssignStmt(ast.IdExpr(alt_name or name), rhs=call)
    return self.visit_stmt(assignment)


def transform_python_import(
    self: TypeVisitor,
    what: ast.Expr,
    args: List[ast.Param],
    ret: ast.Expr | None,
    alt_name: str,
) -> ast.Stmt:
    """
    Transform a Python module and function imports.
    @example
    `from python import module as f` -> `f = pyobj._import("module")`
    `from python import lib.foo(int) -> float as f` ->
    ```def f(a0: int) -> float:
    f = pyobj._import("lib")._getattr("foo")
    return float.__from_py__(f(a0))```
    If a return type is nullptr, the function just returns f (raw pyobj).
    """

    # Get a module name (e.g., os.path)
    components = get_import_path(what)
    assert components

    # Simple import: `from python import foo.bar` -> `bar = pyobj._import("foo.bar")`
    if not ret and not args:
        call = ast.CallExpr(
            ast.DotExpr(ast.IdExpr(Stdlib.PyObject), member="_import"),
            items=[ast.StringExpr(".".join(components))],
        )
        assignment = ast.AssignStmt(ast.IdExpr(alt_name or components[-1]), rhs=call)
        return self.visit_stmt(assignment)

    # Python function import:
    # `from python import foo.bar(int) -> float` ->
    # ```def bar(a1: int) -> float:
    # f = pyobj._import("foo")._getattr("bar")
    # return float.__from_py__(f(a1))```

    # f = pyobj._import("foo")._getattr("bar")
    module_import = ast.CallExpr(
        ast.DotExpr(ast.IdExpr(Stdlib.PyObject), member="_import"),
        items=[ast.StringExpr(".".join(components[:-1]))],
    )
    getattr_call = ast.CallExpr(
        ast.DotExpr(module_import, member="_getattr"), items=[ast.StringExpr(components[-1])]
    )
    local_fn = ast.AssignStmt(ast.IdExpr("f"), rhs=getattr_call)

    # Arguments: f(a1, ...)
    fn_params: List[ast.Param] = []
    call_args: List[ast.Expr] = []
    for idx, arg in enumerate(args):
        fn_params.append(
            ast.Param(f"a{idx}", type=Codon.unwrap(arg.type).clone() if arg.type else None)
        )
        call_args.append(ast.IdExpr(f"a{idx}"))
    # `return ret.__from_py__(f(a1, ...))`
    return_type: ast.Expr
    if ret is not None and not isinstance(Codon.unwrap(ret), ast.NoneExpr):
        return_type = Codon.unwrap(ret).clone()
    else:
        return_type = ast.IdExpr(ast.types.Stdlib.NoneType)
    python_call = ast.CallExpr(ast.IdExpr("f"), items=call_args)
    ret_expr = ast.CallExpr(
        ast.DotExpr(return_type.clone(), member="__from_py__"),
        items=[ast.DotExpr(python_call, member="p")],
    )
    # Create a function
    fn = ast.FunctionStmt(
        alt_name or components[-1],
        ret=return_type,
        items=fn_params,
        suite=ast.SuiteStmt(local_fn, ast.ReturnStmt(expr=ret_expr)),
    )
    return self.visit_stmt(fn)


def transform_new_import(self: TypeVisitor, file: cache.Import.File) -> ast.Stmt | None:
    """
    Import a new file into its own context and wrap its top-level statements into a
    function to support Python-like runtime import loading.
    @example
    ```_import_[I]_done = False
    def _import_[I]():
    global [imported global variables]...
    __name__ = [I]
    [imported top-level statements]```
    """

    # Use a clean context to parse a new file
    module_id = file.module.replace(".", "_")
    ctx = TypeContext(
        filename=file.path,
        cache=self.ctx.cache,
        is_stdlib_loading=self.ctx.is_stdlib_loading and not self.ctx.type_only_imports,
        module=file,
        # C++ keeps the preamble on TypecheckVisitor and retains it when the
        # visitor switches to an imported module's context for realization.
        # Imported Python contexts therefore have to share the active preamble.
        preamble=self.ctx.preamble,
    )
    imported = self.ctx.cache.imports.setdefault(
        file.path, cache.Import(file.module, file.path, ctx)
    )
    current_module = self.ctx.cache.imports.get(self.ctx.module.path)
    parent_loaded = (
        True if current_module is None else Codon.unwrap(current_module).loaded_at_toplevel
    )
    imported.loaded_at_toplevel = (
        not self.ctx.type_only_imports
        and parent_loaded
        and (self.ctx.is_stdlib_loading or (self.ctx.is_global and self.ctx.block_level == 0))
    )
    var = utils.get_temporary_var(self.ctx, f"import_{module_id}")
    imported.import_var = var

    # __name__ = [import name]
    initial: ast.Stmt | None = None
    if file.module != "internal.core":
        # str is not defined when loading internal.core; __name__ is not needed anyway
        initial = ast.SuiteStmt(
            ast.AssignStmt(ast.IdExpr("__name__"), ast.StringExpr(ctx.module.module)),
            ast.AssignStmt(ast.IdExpr("__file__"), ast.StringExpr(ctx.module.path)),
        )
        self.ctx.add_block()
        try:
            import_ctr = ast.CallExpr(
                ast.IdExpr(Stdlib.Import + ".__new__"),
                items=[
                    cast(ast.Expr, ast.BoolExpr(False)),
                    cast(ast.Expr, ast.StringExpr(file.path)),
                    cast(ast.Expr, ast.StringExpr(file.module)),
                ],
            )
            import_assignment = ast.AssignStmt(
                ast.IdExpr(var), rhs=import_ctr, type_expr=ast.IdExpr(Stdlib.Import)
            )
            import_assignment = self.visit_stmt(import_assignment)
            self.ctx.preamble.add(import_assignment)
            value = self.ctx[var]
            value.block_level = 0
            value.base = ""
            value.module = cache.MODULE_MAIN
            value.time = 0
        finally:
            self.ctx.pop_block()
        stdlib_module = utils.get_import_module(self.ctx, cache.STDLIB_IMPORT)
        stdlib_module.ctx.add_toplevel(var, value)
        utils.register_global(self.ctx, value.canonical)

    parsed = self.ctx.cache.parse(file=file.path)
    assert isinstance(parsed, ast.Stmt)
    suite = (
        ast.SuiteStmt(parsed) if initial is None else ast.SuiteStmt(Codon.unwrap(initial), parsed)
    )
    self.ctx.cache.scope(suite, ctx.global_shadows, dominate_all=not ctx.is_stdlib_loading)
    if file.module != "internal.core":
        classes.preregister_classes(ctx, suite)

    # Add comment to the top of import for easier dump inspection
    suite = ast.SuiteStmt(ast.CommentStmt(f"import: {file.module} at {file.path}"), suite)
    if ctx.is_stdlib_loading:
        # When loading the standard library, imports are not wrapped.
        # We assume that the standard library has no recursive imports and that all
        # statements are executed before the user-provided code.
        return ctx.cache.typecheck(suite, ctx)

    # Generate import identifier
    internal_return = ast.ReturnStmt()
    internal_return.set(ast.Attr.Internal)  # do not trigger toplevel ReturnStmt error
    stmts = ast.SuiteStmt(
        ast.IfStmt(ast.DotExpr(ast.IdExpr(var), member="loaded"), if_suite=internal_return),
        ast.ExprStmt(
            ast.CallExpr(
                ast.IdExpr(Stdlib.Import + "._set_loaded"),
                items=[ast.CallExpr(ast.IdExpr(Stdlib.PtrOf), items=[ast.IdExpr(var)])],
            )
        ),
        suite,
    )
    # Wrap all imported top-level statements into a function.
    fn_name = f"{var}_call"
    fn = ast.FunctionStmt(fn_name, ret=ast.IdExpr(ast.types.Stdlib.NoneType), suite=stmts)
    transformed = ctx.cache.typecheck(fn, ctx)
    infer.realize(ctx, ctx[fn_name].type)
    if transformed is not None:
        self.ctx.preamble.add(Codon.unwrap(transformed))

    return None
