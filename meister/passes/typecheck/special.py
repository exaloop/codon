# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING, cast

from ... import ast
from ...ast.types import Stdlib
from ...error import TypecheckError
from . import access, coerce, infer, narrowing, utils
from . import overload as tc_overload

if TYPE_CHECKING:
    from . import TypeVisitor


def transform_named_tuple(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform named tuples.
    @example
    `namedtuple("NT", ["a", ("b", int)])` -> ```@tuple
    class NT[T1]:
    a: T1
    b: int```
    """

    # Ensure that namedtuple call is valid
    assert expr.expr.type
    name = utils.extract_func_generic(expr.expr.type).require_str
    if len(expr.items) != 1:
        raise TypecheckError(expr, "namedtuple() takes 2 static arguments")
    # Construct the class statement
    generics: list[ast.Param] = []
    params: list[ast.Param] = []
    original = expr.items[0].value.orig
    if not isinstance(original, ast.TupleExpr):
        raise TypecheckError(expr, "namedtuple() takes 2 static arguments")
    type_idx = 1
    for item in original.items:
        if isinstance(item, ast.StringExpr):
            generic_name = f"T{type_idx}"
            generics.append(
                ast.Param(
                    generic_name,
                    type=ast.IdExpr(ast.types.Stdlib.Type),
                    status=ast.Param.Status.Generic,
                )
            )
            params.append(ast.Param(item.get_value(), type=ast.IdExpr(generic_name)))
            type_idx += 1
            continue
        if isinstance(item, ast.TupleExpr):
            if len(item.items) == 2 and isinstance((name_expr := item.items[0]), ast.StringExpr):
                type_expr = self.visit_expr(item.items[1], enforce_type=True)
                params.append(ast.Param(name_expr.get_value(), type=type_expr))
                continue
        raise TypecheckError(expr, "namedtuple() takes 2 static arguments")
    params.extend(generics)
    class_suite: ast.Stmt = ast.SuiteStmt(
        ast.ClassStmt(name, items=params, decorators=[cast(ast.Expr, ast.IdExpr("tuple"))])
    )
    self.ctx.cache.scope(class_suite)
    class_suite = self.visit_stmt(class_suite)
    self.ctx.prepend_stmts[-1].append(class_suite)
    return self.visit_expr(ast.IdExpr(name), enforce_type=True)


def transform_functools_partial(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """
    Transform partial calls (Python syntax).
    @example
    `partial(foo, 1, a=2)` -> `foo(1, a=2, ...)`
    """

    from .call import transform_call_args

    arguments = list(expr.items)
    prepends: list[ast.Stmt] = []
    # Unpack only the prefix to find the proper target.
    # Remaining arguments must keep their context and evaluation order.
    while arguments and isinstance(arguments[0].value, ast.StarExpr):
        prefix = ast.CallExpr(expr.expr, [arguments[0]])
        part = tc_overload.PartialCallData()
        if not transform_call_args(self, prefix, part):
            return None
        arguments = prefix.items + arguments[1:]
        for _, value in part.empty_expansions:
            prepends.append(ast.ExprStmt(value))
    if not arguments:
        raise TypecheckError(expr, "partial() takes 1 or more arguments")
    args = arguments[1:]
    args.append(ast.CallExpr.Arg(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)))
    target = arguments[0].value
    if utils.has_side_effect(target):
        name = utils.get_temporary_var(self.ctx, "partial_fn")
        prepends.append(ast.AssignStmt(ast.IdExpr(name), target, utils.get_param_type(target.type)))
        target = ast.IdExpr(name)
    call: ast.Expr = ast.CallExpr(target, args)
    if prepends:
        call = ast.StmtExpr(prepends, expr=call)
    return self.visit_expr(call)


def transform_super_f(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Typecheck superf method. This method provides the access to the previous matching
    overload.
    @example
    ```class cls:
    def foo(): print('foo 1')
    def foo():
    superf()  # access the previous foo
    print('foo 2')
    cls.foo()```
    prints "foo 1" followed by "foo 2"
    """

    base = self.ctx.base
    assert base.type and base.type.func
    fn_type = base.type.func
    # Find list of matching superf methods
    supers: list[ast.types.Function] = []
    if not utils.is_dispatch_type(fn_type):
        if parent_name := fn_type.ast.get(ast.Attr.ParentClass, str):
            parent_cls_data = utils.get_class(self.ctx, parent_name)
            if parent_cls_data:
                if method_root := parent_cls_data.methods.get(
                    utils.get_unmangled_name(self.ctx, fn_type.func_name)
                ):
                    for overload in utils.get_overloads(self.ctx, method_root):
                        if utils.is_dispatch(overload):
                            continue
                        if overload == fn_type.func_name:
                            break
                        overload_fn = utils.get_function(self.ctx, overload)
                        if overload_fn and overload_fn.type:
                            supers.append(overload_fn.type)
                    supers.reverse()
    if not supers:
        raise TypecheckError(expr, "no superf methods found")
    inner_call = expr.items[0].value
    assert len(expr.items) == 1 and isinstance(inner_call, ast.CallExpr), "bad superf call"

    new_args = [ast.CallExpr.Arg(arg.value) for arg in inner_call.items]
    methods = tc_overload.matching_methods(
        self.ctx,
        fn_type.func_parent.cls if fn_type.func_parent else None,
        supers,
        new_args,
    )
    if not methods:
        raise TypecheckError(expr, "no superf methods found")
    return self.visit_expr(ast.CallExpr(ast.IdExpr(methods[0].func_name), new_args))


def transform_super(self: TypeVisitor) -> ast.Expr:
    """
    Typecheck and transform super method. Replace it with the current self object cast
    to the first inherited type.
    TODO: only an empty super() is currently supported.
    """

    base = self.ctx.base
    if base is None or base.type is None:
        raise TypecheckError(self.ctx.node_stack[-1], "no super methods found")
    fn_type = base.type.func
    if not fn_type:
        raise TypecheckError(self.ctx.node_stack[-1], "no super methods found")
    if not fn_type.ast or not fn_type.ast.has(ast.Attr.Method) or len(fn_type) == 0:
        raise TypecheckError(self.ctx.node_stack[-1], "no super methods found")
    self_type = fn_type[0].require_cls
    self_expr = ast.IdExpr(fn_type.ast.items[0].name, type=self_type)
    lexical: ast.types.Class = (
        fn_type.func_parent.cls if fn_type.func_parent and fn_type.func_parent.cls else self_type
    )
    # Self may specialize an inherited method for a derived receiver. super()
    # must still start after the method's defining class, not after Self.
    type_expr = ast.IdExpr(lexical.name, type=utils.instantiate_type_var(self.ctx, lexical))
    return self.visit_expr(
        ast.CallExpr(
            ast.IdExpr(ast.types.mangle(cls=Stdlib.SuperType, func="__new__")),
            items=[type_expr, self_expr],
        )
    )


def transform_ptr(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """
    Typecheck __ptr__ method. This method creates a pointer to an object. Ensure that
    the argument is a variable binding.
    """

    arg = expr.items[0].value = self.visit_expr(expr.items[0].value)
    head = utils.get_head_expr(arg)
    while True:
        if not utils.extract_type(self.ctx, head).cls:
            return None
        if isinstance(head, ast.IdExpr):
            value = self.ctx.find_at(head.value, self.ctx.time)
            if value is None or not value.is_var():
                raise TypecheckError(
                    expr,
                    "__ptr__() only takes identifiers or fields rooted in identifiers as arguments",
                )
            break
        if isinstance(head, ast.DotExpr) and head.expr:
            head = head.expr
        else:
            raise TypecheckError(
                expr,
                "__ptr__() only takes identifiers or fields rooted in identifiers as arguments",
            )

    assert expr.type and arg.type
    expr.type |= utils.instantiate(
        self.ctx, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Ptr), [arg.type]
    )
    if arg.done:
        expr.done = True
    return None


def transform_array(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Typecheck __array__ method. This method creates a stack-allocated array via alloca."""

    assert expr.type and expr.expr.type
    parent_type = expr.expr.type.require_func.func_parent
    assert parent_type
    expr.type |= utils.instantiate(
        self.ctx,
        utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Ptr),
        [parent_type.require_cls[0]],
    )
    if infer.realize(self.ctx, expr.type):
        expr.done = True
    return None


def expand_class_info_or(
    self: TypeVisitor, fn_name: str, src_obj: ast.Expr, targets: list[ast.Expr]
) -> ast.Expr:
    def make_bool(val: bool) -> ast.Expr:
        res: ast.Expr = ast.BoolExpr(val)
        if not utils.is_type_expr(src_obj) and utils.has_side_effect(src_obj):
            return self.visit_expr(ast.StmtExpr(ast.ExprStmt(src_obj), res))
        return self.visit_expr(res)

    if not targets:
        return make_bool(False)
    bind: ast.Stmt | None = None
    target_obj: ast.Expr = src_obj
    if not utils.is_type_expr(src_obj) and utils.has_side_effect(src_obj):
        tmp = utils.get_temporary_var(self.ctx, "inst")
        bind = ast.AssignStmt(ast.IdExpr(tmp), src_obj)
        target_obj = ast.IdExpr(tmp)
    result: ast.Expr = ast.BoolExpr(False)
    for t in targets:
        result = ast.BinaryExpr(
            result, "||", ast.CallExpr(ast.IdExpr(fn_name), [target_obj.clone(), t])
        )
    if bind is not None:
        result = ast.StmtExpr(bind, result)
    return self.visit_expr(result)


def transform_is_instance(
    self: TypeVisitor, expr: ast.CallExpr, allow_dynamic: bool = True
) -> ast.Expr | None:
    """
    Transform isinstance / static.isinstance method to a static or runtime boolean expression.
    Special cases:
    `isinstance(obj, ByVal)` is True if `type(obj)` is a tuple type
    `isinstance(obj, ByRef)` is True if `type(obj)` is a reference type
    """

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    if allow_dynamic and expr.items[0].value:
        expr.items[0].value.set(ast.Attr.ExprNoNarrow)
    obj_arg = expr.items[0].value = self.visit_expr(expr.items[0].value)
    assert obj_arg.type
    obj_type_opt = obj_arg.type.cls
    if not obj_type_opt or not obj_type_opt.can_realize():
        return None
    if allow_dynamic and expr.items[0].value:
        expr.items[0].value.set(ast.Attr.ExprNoNarrow)
    obj_arg = expr.items[0].value = self.visit_expr(obj_arg)  # again to realize it

    obj_is_type = utils.is_type_expr(obj_arg)
    fn_name = (
        Stdlib.IsInstance
        if allow_dynamic
        else ast.types.mangle("std.internal.static", func="isinstance")
    )

    def make_bool(val: bool, src_obj: ast.Expr) -> ast.Expr:
        res: ast.Expr = ast.BoolExpr(val)
        if not utils.is_type_expr(src_obj) and utils.has_side_effect(src_obj):
            return self.visit_expr(ast.StmtExpr(ast.ExprStmt(src_obj), res))
        return self.visit_expr(res)

    obj_type = utils.extract_class_type(self.ctx, obj_type_opt)
    type_expr = expr.items[1].value
    tup_expr: ast.TupleExpr | None = None
    if isinstance(type_expr, ast.TupleExpr):
        tup_expr = type_expr
    elif isinstance(type_expr, ast.CallExpr) and isinstance(type_expr.orig, ast.TupleExpr):
        tup_expr = type_expr.orig
    if tup_expr is not None:
        # Handle `isinstance(obj, (type1, type2, ...))`
        targets = [item.clone() for item in tup_expr.items]
        return expand_class_info_or(self, fn_name, obj_arg, targets)

    target_type = utils.extract_type(self.ctx, type_expr)
    if utils.is_type_expr(type_expr) and target_type == ast.types.Stdlib.Type:
        return make_bool(obj_is_type or obj_type == ast.types.Stdlib.TypeWrap, obj_arg)
    if isinstance(type_expr, ast.IdExpr):
        if type_expr.value == f"{Stdlib.Type}[{Stdlib.ByVal}]":
            return make_bool(obj_type.is_tuple, obj_arg)
        if type_expr.value == f"{Stdlib.Type}[{Stdlib.ByRef}]":
            return make_bool(not obj_type.is_tuple, obj_arg)
        if type_expr.value == f"{Stdlib.Type}[{Stdlib.Tuple}]":
            if (
                not allow_dynamic
                or obj_is_type
                or (
                    not obj_type.union
                    and obj_type != ast.types.Stdlib.Optional
                    and obj_type != ast.types.Stdlib.Any
                )
            ):
                return make_bool(obj_type == ast.types.Stdlib.Tuple, obj_arg)
    if type_expr.type == Stdlib.PyObject:
        if allow_dynamic and not obj_is_type and obj_type == Stdlib.PyObject:
            return self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle("std.internal.python", func="_isinstance")),
                    items=[obj_arg, type_expr],
                )
            )
        return make_bool(False, obj_arg)

    type_expr = expr.items[1].value = self.visit_expr(type_expr, enforce_type=True)
    target_type = utils.extract_type(self.ctx, type_expr)
    target_cls = target_type.cls
    incomplete = self.ctx.cache.incomplete_classes
    if not target_cls or target_cls.name in incomplete or obj_type.name in incomplete:
        return None

    # Support isinstance(obj, LiteralTuple)
    if target_cls == ast.types.Stdlib.LiteralTuple and (
        not allow_dynamic
        or obj_is_type
        or (
            obj_type != ast.types.Stdlib.Any
            and not obj_type.union
            and obj_type != ast.types.Stdlib.Optional
        )
    ):
        return make_bool(obj_type.literal_tuple, obj_arg)

    # Check exact / generic static type match
    if target_cls.name == obj_type.name:
        storage = (
            utils.get_tuple_storage_type(self.ctx, obj_type)
            if obj_type.literal_tuple and not target_cls.literal_tuple
            else obj_type
        )
        if utils.can_unify(storage, target_type):
            return make_bool(True, obj_arg)

    # Support `isinstance(obj, T1 | T2)` / `isinstance(obj, Union[T1, T2])`
    if (target_union := target_type.union) and target_union.can_realize():
        union_targets: list[ast.Expr] = []
        for m in target_union.get_realization_types():
            rm = infer.realize(self.ctx, m)
            if not rm or not rm.cls:
                return None
            union_targets.append(ast.IdExpr(rm.cls.realized_name()))
        return expand_class_info_or(self, fn_name, obj_arg, union_targets)

    # Compile-time RTTI superclass match
    target_data = utils.get_class(self.ctx, target_cls)
    obj_data = utils.get_class(self.ctx, obj_type)
    if target_data and obj_data and target_data.has_rtti() and obj_data.has_rtti():
        if utils.is_subtype_mro(self.ctx, obj_type, target_type):
            return make_bool(True, obj_arg)

    if not allow_dynamic or obj_is_type:
        return make_bool(False, obj_arg)

    # MatchKind: 0 = Never, 1 = Always, 2 = Dynamic
    def classify(src: ast.types.Class | None, dst: ast.types.Type) -> int:
        dst_cls = dst.cls
        if not src or not dst_cls:
            return 0
        if (
            dst_cls == ast.types.Stdlib.Tuple
            and not dst_cls.generics
            and src != ast.types.Stdlib.Any
            and src != ast.types.Stdlib.Optional
            and not src.union
        ):
            return 1 if src == ast.types.Stdlib.Tuple else 0
        if (
            dst_cls == ast.types.Stdlib.LiteralTuple
            and src != ast.types.Stdlib.Any
            and src != ast.types.Stdlib.Optional
            and not src.union
        ):
            return 1 if src.literal_tuple else 0
        if dst_cls.name == src.name:
            storage = (
                utils.get_tuple_storage_type(self.ctx, src)
                if src.literal_tuple and not dst_cls.literal_tuple
                else src
            )
            if utils.can_unify(storage, dst):
                return 1
            if not src.union:
                return 0
        if src == ast.types.Stdlib.Any:
            return 2
        if src == ast.types.Stdlib.Optional:
            inner = src[0].cls
            if not inner:
                return 0
            if inner == ast.types.Stdlib.NoneType:
                return 1 if dst_cls == ast.types.Stdlib.NoneType else 0
            if dst_cls == ast.types.Stdlib.NoneType:
                return 2
            return 0 if classify(inner, dst) == 0 else 2
        if src.union:
            any_always = False
            any_never = False
            any_dyn = False
            for m in src.union.get_realization_types():
                k = classify(m.cls, dst)
                if k == 1:
                    any_always = True
                elif k == 0:
                    any_never = True
                else:
                    any_dyn = True
            if not any_never and not any_dyn and any_always:
                return 1
            if not any_always and not any_dyn:
                return 0
            return 2
        if src == Stdlib.PyObject and dst_cls == Stdlib.PyObject:
            return 2
        dst_data = utils.get_class(self.ctx, dst_cls)
        src_data = utils.get_class(self.ctx, src)
        if dst_data and src_data and dst_data.has_rtti() and src_data.has_rtti():
            if utils.is_subtype_mro(self.ctx, src, dst):
                return 1
            if utils.is_subtype_mro(self.ctx, dst_cls, src):
                return 2
        return 0

    # Runtime check for Union values
    if obj_type.union:
        union_types = obj_type.union.get_realization_types()
        matches: list[tuple[int, int]] = []
        all_always = bool(union_types)
        for ui, u_typ in enumerate(union_types):
            k = classify(u_typ.cls, target_type)
            if k != 1:
                all_always = False
            if k != 0:
                matches.append((ui, k))
        if all_always:
            return make_bool(True, obj_arg)
        if not matches:
            return make_bool(False, obj_arg)

        bind: ast.Stmt | None = None
        target_obj: ast.Expr = obj_arg
        if utils.has_side_effect(obj_arg) and (len(matches) > 1 or matches[0][1] == 2):
            tmp = utils.get_temporary_var(self.ctx, "inst")
            bind = ast.AssignStmt(ast.IdExpr(tmp), obj_arg)
            target_obj = ast.IdExpr(tmp)
        result_expr: ast.Expr | None = None
        for tag, kind in matches:
            tag_arg = target_obj.clone()
            tag_arg.set(ast.Attr.ExprNoNarrow)
            tag_check: ast.Expr = ast.BinaryExpr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")),
                    [tag_arg],
                ),
                "==",
                ast.IntExpr(tag),
            )
            clause = tag_check
            if kind == 2:
                rm = infer.realize(self.ctx, union_types[tag])
                if not rm or not rm.cls:
                    return None
                data_arg = target_obj.clone()
                data_arg.set(ast.Attr.ExprNoNarrow)
                data_expr = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                    [data_arg, ast.IdExpr(rm.cls.realized_name())],
                )
                clause = ast.BinaryExpr(
                    tag_check,
                    "&&",
                    ast.CallExpr(ast.IdExpr(Stdlib.IsInstance), [data_expr, type_expr.clone()]),
                )
            result_expr = (
                ast.BinaryExpr(result_expr, "||", clause) if result_expr is not None else clause
            )
        assert result_expr is not None
        if bind is not None:
            result_expr = ast.StmtExpr(bind, result_expr)
        transformed = self.visit_expr(result_expr)
        if target_type.can_realize():
            on_false: ast.types.Type | None = None
            if len(union_types) == 2 and len(matches) == 1 and matches[0][1] == 1:
                other = union_types[1 - matches[0][0]].cls
                if other and other.can_realize() and other != ast.types.Stdlib.NoneType:
                    on_false = other
            narrowing.set_condition_facts(self.ctx, transformed, obj_arg, target_type, on_false)
        return transformed

    # Runtime check for Optional values
    if obj_type == ast.types.Stdlib.Optional:
        inner = obj_type[0].cls
        if not inner:
            return make_bool(False, obj_arg)
        if inner == ast.types.Stdlib.NoneType:
            return make_bool(target_cls == ast.types.Stdlib.NoneType, obj_arg)
        if target_cls == ast.types.Stdlib.NoneType:
            transformed = self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="_isinstance")),
                    [obj_arg, ast.IdExpr(Stdlib.NoneType)],
                )
            )
            if inner.can_realize():
                narrowing.set_condition_facts(
                    self.ctx,
                    transformed,
                    obj_arg,
                    utils.get_stdlib_type(self.ctx, Stdlib.NoneType),
                    inner,
                )
            return transformed
        inner_kind = classify(inner, target_type)
        if inner_kind == 0:
            return make_bool(False, obj_arg)
        if target_type.can_realize():
            transformed = self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="_isinstance")),
                    [obj_arg, type_expr],
                )
            )
            narrowing.set_condition_facts(self.ctx, transformed, obj_arg, target_type)
            return transformed
        if inner_kind == 1:
            transformed = self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Optional, func="__has__")),
                    [obj_arg],
                )
            )
            narrowing.set_condition_facts(self.ctx, transformed, obj_arg, inner)
            return transformed
        bind = None
        target_obj = obj_arg
        if utils.has_side_effect(obj_arg):
            tmp = utils.get_temporary_var(self.ctx, "inst")
            bind = ast.AssignStmt(ast.IdExpr(tmp), obj_arg)
            target_obj = ast.IdExpr(tmp)
        check: ast.Expr = ast.BinaryExpr(
            ast.CallExpr(ast.DotExpr(target_obj.clone(), "__has__")),
            "&&",
            ast.CallExpr(
                ast.IdExpr(Stdlib.IsInstance),
                [ast.CallExpr(ast.DotExpr(target_obj.clone(), "__val__")), type_expr.clone()],
            ),
        )
        if bind is not None:
            check = ast.StmtExpr(bind, check)
        return self.visit_expr(check)

    # Handle Anys
    instance_call = "_isinstance"
    if obj_type == ast.types.Stdlib.Any:
        transformed = self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func=instance_call)),
                items=[obj_arg, type_expr],
            )
        )
        narrowing.set_condition_facts(self.ctx, transformed, obj_arg, target_type)
        return transformed

    if target_data and obj_data and target_data.has_rtti() and obj_data.has_rtti():
        # Check whether the target can be a subtype of the value's static type. Besides
        # rejecting unrelated classes, this specializes target generics through its base
        # type (e.g. Future[int] against Task[R] binds R to int).
        for target_base in utils.get_mro(self.ctx, target_cls):
            undo = ast.types.Type.UnifyContext()
            if target_base.unify(obj_type, undo) >= 0:
                transformed = self.visit_expr(
                    ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func=instance_call)),
                        items=[obj_arg, type_expr],
                    )
                )
                narrowing.set_condition_facts(self.ctx, transformed, obj_arg, target_type)
                return transformed
            undo.undo()

    return make_bool(False, obj_arg)


def transform_is_subclass(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform issubclass(cls, classinfo) following Python semantics."""
    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    cls_expr = expr.items[0].value = self.visit_expr(expr.items[0].value)
    assert cls_expr.type
    raw_typ = cls_expr.type.cls
    if not raw_typ or not raw_typ.can_realize():
        return None
    cls_expr = expr.items[0].value = self.visit_expr(cls_expr)
    raw_typ = cls_expr.cls
    if not raw_typ:
        return None

    type_expr = expr.items[1].value
    tup_expr: ast.TupleExpr | None = None
    if isinstance(type_expr, ast.TupleExpr):
        tup_expr = type_expr
    elif isinstance(type_expr, ast.CallExpr) and isinstance(type_expr.orig, ast.TupleExpr):
        tup_expr = type_expr.orig
    if tup_expr is not None:
        targets = [item.clone() for item in tup_expr.items]
        return expand_class_info_or(self, Stdlib.IsSubclass, cls_expr, targets)

    # Python interop
    if type_expr.type == Stdlib.PyObject and raw_typ == Stdlib.PyObject:
        return self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle("std.internal.python", func="_issubclass")),
                items=[cls_expr, type_expr],
            )
        )

    if not utils.is_type_expr(cls_expr) and raw_typ != ast.types.Stdlib.TypeWrap:
        raise TypecheckError(cls_expr, "issubclass() arg 1 must be a class")

    cls_type = (
        raw_typ[0].cls
        if raw_typ == ast.types.Stdlib.TypeWrap
        else utils.extract_class_type(self.ctx, raw_typ)
    )
    if not cls_type or not cls_type.can_realize():
        return None

    def make_bool(val: bool) -> ast.Expr:
        res: ast.Expr = ast.BoolExpr(val)
        if not utils.is_type_expr(cls_expr) and utils.has_side_effect(cls_expr):
            return self.visit_expr(ast.StmtExpr(ast.ExprStmt(cls_expr), res))
        return self.visit_expr(res)

    # Pseudotypes
    if (
        utils.is_type_expr(type_expr)
        and utils.extract_type(self.ctx, type_expr) == ast.types.Stdlib.Type
    ):
        return make_bool(cls_type == ast.types.Stdlib.Type)
    if isinstance(type_expr, ast.IdExpr):
        if type_expr.value == f"{Stdlib.Type}[{Stdlib.Tuple}]":
            return make_bool(cls_type == ast.types.Stdlib.Tuple)
        if type_expr.value == f"{Stdlib.Type}[{Stdlib.ByVal}]":
            return make_bool(cls_type.is_tuple)
        if type_expr.value == f"{Stdlib.Type}[{Stdlib.ByRef}]":
            return make_bool(not cls_type.is_tuple)
    if type_expr.type == Stdlib.PyObject:
        return make_bool(False)

    type_expr = expr.items[1].value = self.visit_expr(type_expr, enforce_type=True)
    target_type = utils.extract_type(self.ctx, type_expr)
    target_cls = target_type.cls
    incomplete = self.ctx.cache.incomplete_classes
    if not target_cls or target_cls.name in incomplete or cls_type.name in incomplete:
        return None

    if target_cls == ast.types.Stdlib.LiteralTuple:
        return make_bool(cls_type.literal_tuple)

    if target_cls.name == cls_type.name:
        storage = (
            utils.get_tuple_storage_type(self.ctx, cls_type)
            if cls_type.literal_tuple and not target_cls.literal_tuple
            else cls_type
        )
        if utils.can_unify(storage, target_type):
            return make_bool(True)

    if (target_union := target_type.union) and target_union.can_realize():
        union_targets: list[ast.Expr] = []
        for m in target_union.get_realization_types():
            rm = infer.realize(self.ctx, m)
            if not rm or not rm.cls:
                return None
            union_targets.append(ast.IdExpr(rm.cls.realized_name()))
        return expand_class_info_or(self, Stdlib.IsSubclass, cls_expr, union_targets)

    target_data = utils.get_class(self.ctx, target_cls)
    cls_data = utils.get_class(self.ctx, cls_type)
    if (
        target_data
        and cls_data
        and target_data.has_rtti()
        and cls_data.has_rtti()
        and utils.is_subtype_mro(self.ctx, cls_type, target_type)
    ):
        return make_bool(True)

    return make_bool(False)


def transform_has_attr(
    self: TypeVisitor, expr: ast.CallExpr, allow_dynamic: bool = False
) -> ast.Expr | None:
    """
    Transform hasattr method to a static boolean expression.
    This method also supports additional argument types that are used to check
    for a matching overload (not available in Python).
    """

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool
    typ: ast.types.Class | None = utils.extract_class_type(self.ctx, expr.items[0].value)
    if typ is not None and typ == ast.types.Stdlib.TypeWrap:
        typ = typ[0].cls
    if typ is None:
        return None

    assert expr.expr.type
    attr = utils.extract_func_generic(expr.expr.type).require_str
    arg_types: list[tuple[str, ast.types.Type]] = []
    arg_types.append(("", typ))
    positional = expr.items[1].value
    if isinstance(positional, ast.CallExpr):
        for arg in positional.items:
            arg.value = self.visit_expr(arg.value)
            if arg.value.cls is None:
                return None
            arg_type = utils.extract_type(self.ctx, arg.value)
            if arg_type == ast.types.Stdlib.TypeWrap:
                arg_type = arg_type.require_cls[0]
            arg_types.append(("", arg_type))
    for name, named_expr in utils.extract_record(self.ctx, expr.items[2].value):
        named_expr = self.visit_expr(named_expr)
        named_type = utils.extract_type(self.ctx, named_expr)
        if named_type == ast.types.Stdlib.TypeWrap:
            named_type = named_type.require_cls[0]
        arg_types.append((name, named_type))

    if (union := typ.union) and allow_dynamic:
        condition: ast.Expr | None = None
        for u_typ in union.get_realization_types():
            realized_u = infer.realize(self.ctx, u_typ)
            if not realized_u:
                return None
            type_expr = ast.IdExpr(realized_u.realized_name())
            branch: ast.Expr = ast.BinaryExpr(
                ast.CallExpr(ast.IdExpr(Stdlib.IsInstance), items=[expr.items[0].value, type_expr]),
                op="&&",
                rexpr=ast.CallExpr(
                    ast.IdExpr(Stdlib.HasAttr), items=[type_expr, ast.StringExpr(attr)]
                ),
            )
            condition = (
                branch if condition is None else ast.BinaryExpr(condition, op="||", rexpr=branch)
            )
        return self.visit_expr(ast.BoolExpr(False) if condition is None else condition)

    # enum_test: __members__ is an ordinary ClassVar, so hasattr must include
    # class variables just as attribute lookup does (also through instances).
    exists = (
        bool(utils.find_method(self.ctx, typ, attr))
        or (utils.find_member(self.ctx, typ, attr) is not None)
        or (attr in utils.get_class(self.ctx, typ).class_vars)
    )
    if exists and len(arg_types) > 1:
        call_args: list[ast.CallExpr.Arg] = []
        for name, arg_type in arg_types:
            call_args.append(ast.CallExpr.Arg(ast.NoneExpr(type=arg_type), name=name))
        methods = utils.find_method(self.ctx, typ, attr)
        exists = bool(tc_overload.matching_methods(self.ctx, typ, methods, call_args))

    if (
        not exists
        and typ == ast.types.Stdlib.Any
        and not utils.is_type_expr(expr.items[0].value)
        and len(arg_types) == 1
        and (allow_dynamic or not (attr.startswith("__") and attr.endswith("__")))
    ):
        return self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="_hasattr")),
                items=[expr.items[0].value, ast.StringExpr(attr)],
            )
        )
    cls_data = utils.get_class(self.ctx, typ)
    if not exists and allow_dynamic and cls_data and cls_data.has_rtti():
        return self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_hasattr")),
                items=[expr.items[0].value, ast.StringExpr(attr)],
            )
        )
    return self.visit_expr(ast.BoolExpr(exists))


def transform_get_attr(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform getattr method to a DotExpr."""

    assert expr.type and expr.expr.type
    attr = utils.extract_func_generic(expr.expr.type).require_str
    attr_type = utils.extract_type(self.ctx, utils.extract_func_generic(expr.expr.type, 1))
    result_opt, found = access.access_attribute(self, expr.items[0].value, attr)
    typ_t: ast.types.Class | None = utils.extract_class_type(self.ctx, expr.items[0].value)
    if typ_t is not None and typ_t == ast.types.Stdlib.TypeWrap:
        typ_t = typ_t[0].cls
    if not found:
        if typ_t is None:
            return None
        if typ_t == ast.types.Stdlib.Any:
            args: list[ast.Expr] = [expr.items[0].value, ast.StringExpr(attr)]
            if attr_type != ast.types.Stdlib.NoneType:
                args.append(ast.IdExpr(attr_type.realized_name()))
            return self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Any, func="__getattr__")),
                    items=args,
                )
            )
        cls_data = utils.get_class(self.ctx, typ_t)
        if cls_data and cls_data.has_rtti():
            return self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_getattr")),
                    items=[
                        expr.items[0].value,
                        ast.StringExpr(attr),
                        ast.IdExpr(attr_type.realized_name()),
                    ],
                )
            )
        raise TypecheckError(
            expr,
            f"'{utils.extract_type(self.ctx, expr.items[0].value)}' "
            f"object has no attribute '{attr}'",
        )
    result: ast.Expr = (
        self.visit_expr(ast.DotExpr(expr.items[0].value, member=attr))
        if result_opt is None
        else result_opt
    )
    if attr_type != ast.types.Stdlib.NoneType:
        can_wrap, result = coerce.wrap_expr(self.ctx, result, attr_type)
        if can_wrap:
            assert result.type
            result.type |= attr_type
    return result


def transform_set_attr(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform setattr method to a AssignMemberStmt."""

    assert expr.expr.type
    attr = utils.extract_func_generic(expr.expr.type).require_str
    typ_t: ast.types.Class | None = utils.extract_class_type(self.ctx, expr.items[0].value)
    if typ_t is not None and typ_t == ast.types.Stdlib.TypeWrap:
        typ_t = typ_t[0].cls
    if typ_t is None:
        return None
    cls_data = utils.get_class(self.ctx, typ_t)
    if cls_data and cls_data.has_rtti():
        _, found = access.access_attribute(self, expr.items[0].value, attr)
        if not found:
            return self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_setattr")),
                    items=[
                        expr.items[0].value,
                        ast.StringExpr(attr),
                        expr.items[1].value,
                    ],
                )
            )
    return self.visit_expr(
        ast.StmtExpr(
            ast.AssignMemberStmt(expr.items[0].value, member=attr, rhs=expr.items[1].value),
            expr=ast.CallExpr(ast.IdExpr(ast.types.Stdlib.NoneType)),
        )
    )


def transform_compile_error(expr: ast.CallExpr) -> ast.Expr | None:
    """Raise a compiler error."""

    assert expr.expr.type
    message = utils.extract_func_generic(expr.expr.type).require_str
    raise TypecheckError(expr, message)


def transform_tuple_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """Convert a class to a tuple."""

    for arg in expr.items:
        arg.value = self.visit_expr(arg.value)
    cls_type = utils.extract_type(self.ctx, expr.items[0].value).cls
    if not cls_type:
        return expr
    if not utils.is_type_expr(expr.items[0].value) and cls_type == ast.types.Stdlib.FixedDict:
        return self.visit_expr(ast.CallExpr(ast.DotExpr(expr.items[0].value, "keys")))
    # tuple(ClassType) is a tuple type that corresponds to a class
    if utils.is_type_expr(expr.items[0].value):
        if infer.realize(self.ctx, cls_type) is None:
            return expr
        items: list[ast.Expr] = []
        field_types = utils.get_class_field_types(self.ctx, cls_type)
        cls_data = utils.get_class(self.ctx, cls_type)
        assert cls_data
        for idx, field_type in enumerate(field_types):
            realized_type = infer.realize(self.ctx, field_type)
            assert realized_type is not None, (
                f"cannot realize '{cls_data.fields[idx].name}' in {cls_type!r}"
            )
            items.append(ast.IdExpr(realized_type.realized_name()))
        return self.visit_expr(ast.InstantiateExpr(ast.IdExpr(ast.types.Stdlib.Tuple), items=items))
    dot_items: list[ast.Expr] = []
    var = utils.get_temporary_var(self.ctx, "tup")
    for field in utils.get_class_fields(self.ctx, cls_type):
        dot_items.append(ast.DotExpr(ast.IdExpr(var), member=field.name))
    return self.visit_expr(
        ast.StmtExpr(
            ast.AssignStmt(ast.IdExpr(var), rhs=expr.items[0].value),
            expr=ast.TupleExpr(dot_items),
        )
    )


def transform_type_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform type function to a type IdExpr identifier."""

    expr.items[0].value = self.visit_expr(expr.items[0].value)
    assert expr.type and expr.items[0].value.type
    value = expr.items[0].value
    value_type: ast.types.Type = value.type
    if value_type == ast.types.Stdlib.Optional and value_type.has_unbounds(False):
        return None
    # Metaclass is type[] w/o parameters: type(type) is type
    if utils.is_type_expr(value) or value_type == ast.types.Stdlib.TypeWrap:
        value_type = utils.get_metaclass_type(self.ctx)
    expr.type |= utils.instantiate_type_var(self.ctx, value_type)
    if infer.realize(self.ctx, expr.type) is None:
        return None
    return ast.IdExpr(expr.type.realized_name(), type=expr.type, done=True)
