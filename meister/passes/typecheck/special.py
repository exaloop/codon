# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from typing import TYPE_CHECKING, cast

from ... import ast, cache
from ...ast.types import Stdlib
from ...bridge import CODON, Codon, Dict, List, Tuple
from ...error import TypecheckError
from . import TypeContext, access, infer, utils

if TYPE_CHECKING:
    from . import TypeVisitor


def register_virtual_call(ctx, method, receiver):
    if (
        not receiver.can_realize() or receiver.is_tuple or not len(method)
        or not method.ast or not method.ast.has(ast.Attr.ParentClass)
        or method.ast.has(ast.Attr.StaticMethod) or utils.is_dispatch(method)
    ):
        return 0
    self_type = method[0].cls
    member = utils.get_unmangled_name(ctx, method.func_name)
    if not self_type or self_type.is_tuple or member in (
        "__init__", "__new__", "__raw__", "__tuplesize__", "__repr_default__",
    ):
        return 0
    # A later definition can give the receiver RTTI. Check when building tables.
    key = f"$virtual.{receiver.realized_name()}:{method.realized_name()}"
    identifier = ctx.cache.thunk_ids.setdefault(key, len(ctx.cache.thunk_ids) + 1)
    ctx.cache.virtual_calls.setdefault(identifier, cache.VirtualCall(method, receiver))
    return identifier


def get_virtual_call_id(cc, expr):
    identifier = expr.get(ast.Attr.ExprVirtual, int, 0)
    if identifier <= 0:
        return 0
    call = cc.virtual_calls.get(identifier)
    return 0 if call and not call.active else identifier


def value_method_id(ctx, method):
    """
    Returns a stable value-adapter ID from the shared virtual-method ID registry.
    @param method the adapter name, kept in a separate internal key namespace
    @return the existing or newly allocated nonzero method ID
    """
    return ctx.cache.thunk_ids.setdefault("$any." + method, len(ctx.cache.thunk_ids) + 1)


def prepare_vtables(ctx):
    """Realize virtual and cooperative super targets before checking constructors."""
    from . import TypeVisitor, classes

    visitor = TypeVisitor(ctx)

    def typed_argument(typ):
        return ast.NoneExpr(type=typ, done=True)

    def subtype(source: ast.types.Type, destination: ast.types.Type) -> bool:
        # virtual results are covariant;
        # arguments flow in the opposite direction, from caller to implementation.
        if source.unify(destination, None) >= 0:
            return True
        cls, base = source.cls, destination.cls
        if cls is None or base is None or cls.is_tuple or base.is_tuple:
            return False
        base_u = Codon.unwrap(base)
        return any(parent.unify(base_u, None) >= 0 for parent in utils.get_mro(ctx, cls))

    def adapt_target(signature, receiver, target):
        # The thunk passes the original object.
        if not subtype(receiver, target[0]):
            raise TypecheckError(
                target.ast,
                f"function {utils.get_unmangled_name(ctx, receiver.name)}."
                f"{utils.get_unmangled_name(ctx, target.func_name)} cannot receive {receiver} as {target[0]}",
            )
        if not subtype(target.ret_type, signature.ret_type):
            # return types are covariant (derived class can return an extended/derived type)
            raise TypecheckError(
                signature.ast,
                f"function {utils.get_unmangled_name(ctx, receiver.name)}."
                f"{utils.get_unmangled_name(ctx, target.func_name)} returns {target.ret_type}, expected {signature.ret_type}",
            )
        # dispatch_variance: a covariant result also needs a wrapper so the CIR call
        # retains its declared return type; the wrapper performs the result upcast.
        compatible = (
            len(signature) == len(target)
            and signature.ret_type.realized_name() == target.ret_type.realized_name()
            and all(
                signature[i].realized_name() == target[i].realized_name()
                for i in range(1, len(signature))
            )
        )
        if compatible:
            return target
        params: List[ast.Param] = []
        args: List[ast.CallExpr.Arg] = []
        placeholders: List[ast.Expr] = []
        idx = generic_idx = 0
        for param in signature.ast.items:
            stars, source_name = param.get_name_with_stars()
            source_name = utils.get_unmangled_name(ctx, source_name)
            argument_name = source_name if param.kind is ast.Param.Kind.KeywordOnly else ""
            captured = source_name.startswith("$")
            if not param.is_value():
                literal = signature.func_generics[generic_idx].type.literal
                generic_idx += 1
                if literal and not captured:
                    args.append(ast.CallExpr.Arg(literal.get_static_expr(), name=argument_name))
                continue
            if captured:
                continue
            typ = signature[idx]
            typ = typ.literal.runtime_type if typ.literal else typ
            name = f"argument{idx}"
            params.append(ast.Param(name, ast.IdExpr(typ.realized_name())))
            value: ast.Expr = ast.IdExpr(name)
            if not idx:
                value = ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Type, func="_force_cast")),
                    [value, ast.IdExpr(target[0].realized_name())],
                )
            elif stars == 1:
                value = ast.StarExpr(value)
            elif stars == 2:
                value = ast.KeywordStarExpr(value)
            args.append(ast.CallExpr.Arg(value, name=argument_name))
            placeholders.append(typed_argument(typ))
            idx += 1
        assert idx == len(signature), "dispatch signature argument count mismatch"
        name = utils.get_temporary_var(ctx, "dispatch.adapter")
        adapter = ast.FunctionStmt(
            name,
            ast.IdExpr(signature.ret_type.realized_name()),
            params,
            ast.ReturnStmt(expr=ast.CallExpr(ast.IdExpr(target.func_name), args)),
        )
        ctx.cache.scope(ast.SuiteStmt(adapter))
        adapter.set(ast.Attr.ExprTime, ctx.time)
        visitor.visit_stmt(adapter)
        call = visitor.visit_expr(ast.CallExpr(ast.IdExpr(name), placeholders))
        return cast(ast.CallExpr, call).expr.type.require_func

    def virtual_arguments(signature, receiver):
        args: List[ast.CallExpr.Arg] = []
        idx = generic_idx = 0
        for param in signature.ast.items:
            stars, name = param.get_name_with_stars()
            name = utils.get_unmangled_name(ctx, name)
            argument_name = name if param.kind is ast.Param.Kind.KeywordOnly else ""
            captured = name.startswith("$")
            if not param.is_value():
                typ = signature.func_generics[generic_idx].type
                generic_idx += 1
                if typ.literal and not captured:
                    args.append(ast.CallExpr.Arg(typed_argument(typ), name=argument_name))
                continue
            if captured:
                continue
            typ = signature[idx] if idx else receiver
            idx += 1
            typ = typ.literal.runtime_type if typ.literal else typ
            # The signature stores variadic arguments in their packed runtime form.
            # Reconstruct the source call for overload resolution: passing a pack as
            # one argument would repack it on every virtual-realization iteration.
            # Keep the signature itself packed for dispatch and adapter generation.
            if stars == 1:
                args.extend(
                    ast.CallExpr.Arg(typed_argument(g.type)) for g in typ.require_cls.generics
                )
            elif stars == 2:
                names = ctx.cache.generated_tuple_names[typ.require_cls[0].require_int]
                args.extend(
                    ast.CallExpr.Arg(typed_argument(value), name=key)
                    for key, value in zip(names, typ.require_cls[1].require_cls)
                )
            else:
                args.append(ast.CallExpr.Arg(typed_argument(typ), name=argument_name))
        return args

    def super_arguments(signature, receiver):
        args = [ast.CallExpr.Arg(typed_argument(receiver))]
        args.extend(ast.CallExpr.Arg(typed_argument(typ)) for typ in signature[1].require_cls)
        names = ctx.cache.generated_tuple_names[signature[2].require_cls[0].require_int]
        args.extend(
            ast.CallExpr.Arg(typed_argument(value), name=key)
            for key, value in zip(names, signature[2].require_cls[1].require_cls)
        )
        return args

    def find_target(
        receiver: ast.types.Class, member: str, args: List[ast.CallExpr.Arg], require_own: bool
    ) -> ast.types.Function | None:
        methods = utils.matching_methods(
            ctx, receiver, utils.find_method(ctx, receiver, member), args
        )
        for method in methods:
            if not require_own or method.ast.get(ast.Attr.ParentClass, str) == receiver.name:
                return method
        return None

    def realize_target(
        target: ast.types.Function,
        args: List[ast.CallExpr.Arg],
        bound: ast.types.Type | None = None,
    ) -> ast.types.Function:
        request = ast.CallExpr(ast.IdExpr(target.func_name, type=bound), args)
        request.set(ast.Attr.Internal)
        call = visitor.visit_expr(request)
        assert infer.realize(ctx, call.type), "cannot realize dispatch return type"
        resolved = cast(ast.CallExpr, call).expr.type.require_func
        assert resolved.can_realize(), "bad dispatch realization"
        return resolved

    def descendants(base, identifier):
        for name in sorted(utils.get_class(ctx, base).descendants):
            for _, realization in sorted(
                utils.get_class(ctx, name).realizations.items(), key=lambda x: x[0]
            ):
                if identifier not in realization.vtable:
                    yield realization

    def realize_descendant_virtuals(identifier, call):
        base = call.receiver
        cls = utils.get_class(ctx, base)
        if not cls.has_rtti():
            return False
        method = call.signature
        member = utils.get_unmangled_name(ctx, method.func_name)
        base_name = base.realized_name()
        self_name = method[0].realized_name()
        if self_name != base_name:
            # Only an upcast preserves the object whose RTTI the call must look up.
            realization = cls.realizations.get(base_name)
            if not realization or all(p.realized_name() != self_name for p in realization.bases):
                return False

        def compatible(realization):
            return any(parent.realized_name() == base_name for parent in realization.bases)

        # AOT calls can stay direct until another receiver is realized. Later
        # JIT cells can introduce a receiver after the call has been compiled.
        if not call.active and not ctx.cache.options.jit:
            call.active = any(
                realization.type.realized_name() != base_name and compatible(realization)
                for name in cls.descendants
                for realization in utils.get_class(ctx, name).realizations.values()
            )
            if not call.active:
                return False
        call.active = True
        added = False
        for realization in list(descendants(base, identifier)):
            receiver = realization.type
            exact = receiver.realized_name() == base_name
            if not exact and not compatible(realization):
                continue
            resolved: ast.types.Function | None = method
            if not exact:
                arguments = virtual_arguments(method, receiver)
                resolved = None
                for target in utils.find_method(ctx, receiver, member):
                    if not utils.accepts_call_shape(ctx, target, arguments):
                        continue
                    bound = utils.instantiate(ctx, target, receiver)
                    inherited = target.func_name == method.func_name
                    has_self = False
                    for i, generic in enumerate(bound.func_generics):
                        if utils.get_unmangled_name(ctx, generic.name) == "Self":
                            has_self = True
                        elif inherited:
                            utils.unify(ctx, generic.type, method.func_generics[i].type)
                    if utils.match_callable(ctx, bound, arguments, instantiated=True) < 0:
                        continue
                    # Keep the lexical owner while specializing Self for the runtime receiver.
                    resolved = method if inherited and not has_self else realize_target(target, arguments, bound)
                    break
                if resolved is None:
                    raise TypecheckError(
                        method.ast, f"no compatible virtual implementation of {base}.{member} for {receiver}",
                    )
            adapted = adapt_target(method, receiver, Codon.unwrap(resolved))
            realization.vtable[identifier] = adapted
            if not CODON:
                realization.ir.runtime_info.methods[identifier] = (
                    utils.get_function(ctx, adapted).realizations[adapted.realized_name()].ir
                )
            added = True
        return added

    added = True
    while added:
        added = False
        for identifier, call in sorted(list(ctx.cache.virtual_calls.items()), key=lambda x: x[0]):
            added |= realize_descendant_virtuals(identifier, call)
        # Realizing a target can register more super calls; process a snapshot.
        for identifier, signature in sorted(
            list(ctx.cache.super_calls.items()), key=lambda x: x[0]
        ):
            lexical = signature[0].require_cls[0].require_cls
            member = utils.extract_func_generic(signature).require_str
            for realization in list(descendants(lexical, identifier)):
                mro = utils.get_mro(ctx, realization.type)
                # super continues after the lexical class in the runtime receiver's MRO.
                # TODO: use next() down with a default ...
                anchor = -1
                for idx, base in enumerate(mro):
                    if base.realized_name() == lexical.realized_name():
                        anchor = idx
                        break
                if anchor < 0:
                    continue
                for candidate in mro[anchor + 1 :]:
                    receiver = candidate.require_cls
                    args = super_arguments(signature, receiver)
                    target = find_target(receiver, member, args, True)
                    if target is not None:
                        resolved = realize_target(Codon.unwrap(target), args)
                        realization.vtable[identifier] = adapt_target(
                            ctx.cache.super_call_signatures[identifier], receiver, resolved
                        )
                        adapted = realization.vtable[identifier]
                        if not CODON:
                            realization.ir.runtime_info.methods[identifier] = (
                                utils.get_function(ctx, adapted)
                                .realizations[adapted.realized_name()]
                                .ir
                            )
                        added = True
                        break
        if not CODON:
            added |= realize_value_methods(ctx, visitor)
    for _, fn in sorted(ctx.cache.functions.items(), key=lambda x: x[0]):
        for _, realization in sorted(fn.realizations.items(), key=lambda x: x[0]):
            if realization.check_initialization and realization.ast is not None:
                classes.check_field_initialization(
                    ctx, realization.type, Codon.unwrap(realization.ast)
                )


def realize_value_methods(ctx, visitor):
    requests = []
    for method, count, fallback in [
        ("__hash__", 1, "_unsupported_hash"),
        ("__eq__", 2, "_unsupported_equal"),
        ("value_dict", 1, ""),
    ]:
        owner = "TypeInfo" if method == "value_dict" else "Any"
        fn = utils.get_function(ctx, ast.types.mangle(cls=owner, func=method))
        if fn and fn.realizations:
            requests.append(
                (
                    "_dict_value"
                    if method == "value_dict"
                    else "_hash_value"
                    if method == "__hash__"
                    else "_equal_values",
                    count,
                    fallback,
                )
            )
    if not requests:
        return False
    pending = []
    for name, generic in [
        (ast.types.mangle(cls="TypeInfo", func="_get"), True),
        (ast.types.mangle("std.internal.types.rtti", func="get_typeinfo"), False),
    ]:
        fn = utils.get_function(ctx, name)
        for _, realization in sorted(fn.realizations.items()) if fn else []:
            typ = utils.extract_func_generic(realization.type) if generic else realization.type[0]
            pending.append(infer.make_ir_type(ctx, typ.require_cls))
    pending.extend(
        typ
        for typ in ctx.cache.module.types
        if typ.runtime_info and typ.runtime_info.value_accessed
    )
    seen, added = set(), False
    while pending:
        handle = pending.pop()
        if handle is None or handle in seen:
            continue
        seen.add(handle)
        if handle.ast_type and handle.ast_type == ast.types.Stdlib.Any:
            continue
        pending.extend(handle.get_used_types())
        info = handle.runtime_info
        if info is None:
            continue
        typ = handle.ast_type.require_cls
        key = typ.realized_name()
        realization = utils.get_class_realization(ctx, typ)
        for name in sorted(utils.get_class(ctx, typ).descendants):
            for _, child in sorted(utils.get_class(ctx, name).realizations.items()):
                if any(base.realized_name() == key for base in child.bases):
                    pending.append(child.ir)
        for member, count, fallback in requests:
            if member == "_dict_value":
                root = utils.get_stdlib_type(ctx, ast.types.Stdlib.Dict)
                if not any(base.ast_type.require_cls.name == root.name for base in info.mro):
                    continue
            identifier = value_method_id(ctx, member)
            if identifier in info.methods:
                continue
            pointer = utils.get_class_field_types(
                ctx, utils.get_stdlib_type(ctx, ast.types.Stdlib.Any)
            )[0]
            args = [ast.NoneExpr(type=pointer, done=True) for _ in range(count)]
            args.append(ast.IdExpr(key))
            contexts = {id(imp.ctx): imp.ctx for imp in ctx.cache.imports.values() if imp.ctx}
            # TODO: generalize this to be able to typecheck any fn/code blocks with error
            # recovery
            with ctx.binding_checkpoint_group(contexts.values()) as checkpoints:
                incomplete = {
                    (name, key)
                    for name, fn in ctx.cache.functions.items()
                    for key, real in fn.realizations.items()
                    if not real.ir
                }
                try:
                    call = visitor.visit_expr(
                        ast.CallExpr(
                            ast.IdExpr(ast.types.mangle(cls="TypeInfo", func=member)), args
                        )
                    )
                except TypecheckError:
                    checkpoints.rollback()
                    for name, fn in ctx.cache.functions.items():
                        for real_key, real in list(fn.realizations.items()):
                            if not real.ir and (name, real_key) not in incomplete:
                                del fn.realizations[real_key]
                    if not fallback:
                        raise
                    call = visitor.visit_expr(
                        ast.CallExpr(
                            ast.IdExpr(ast.types.mangle(cls="TypeInfo", func=fallback)), args
                        )
                    )
            realization.value_methods[identifier] = call.expr.type.require_func
            resolved = call.expr.type.require_func
            info.methods[identifier] = (
                utils.get_function(ctx, resolved).realizations[resolved.realized_name()].ir
            )
            added = True
    return added


def generate_function_call_internal_ast(function: ast.types.Function):
    # Special case: Function.__call_internal__
    # TODO: move to IR one day
    llvm_lines, llvm_args = [], []
    arg_tuple = function[1].require_cls
    assert arg_tuple == ast.types.Stdlib.Tuple, f"bad function base: {function[1]!r}"
    arg_count = len(arg_tuple.generics)
    _, arg_name = function.ast.items[1].get_name_with_stars()
    items = []
    for idx in range(arg_count):
        llvm_lines.append(f"%{idx} = extractvalue {{}} %args, {idx}")
        items.append(ast.ExprStmt(ast.IdExpr(arg_name)))
    items.append(ast.ExprStmt(ast.IdExpr("TR")))
    for idx in range(arg_count):
        items.append(ast.ExprStmt(ast.IndexExpr(ast.IdExpr(arg_name), index=ast.IntExpr(idx))))
        llvm_args.append(f"{{}} %{idx}")
    items.append(ast.ExprStmt(ast.IdExpr("TR")))
    llvm_lines.append(f"%{arg_count} = call {{}} %self({','.join(llvm_args)})")
    llvm_lines.append(f"ret {{}} %{arg_count}")
    items.insert(0, ast.ExprStmt(ast.StringExpr("\n".join(llvm_lines))))
    return ast.SuiteStmt(items)


def generate_union_new_ast(function: ast.types.Function):
    parent = function.func_parent
    union = None if parent is None else parent.union
    assert union, f"expected union, got {parent}"
    return ast.SuiteStmt(
        ast.ReturnStmt(
            expr=ast.CallExpr(
                ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), "_new"),
                items=[ast.IdExpr(function.ast.items[0].name), ast.IdExpr(union.realized_name())],
            )
        )
    )


def generate_union_tag_ast(ctx: TypeContext, function: ast.types.Function):
    # return Union._get_data(union, T0)
    tag = utils.extract_func_generic(function).require_int
    union = function[0].require_union
    union_types = union.get_realization_types()
    if tag < 0 or tag >= len(union_types):
        raise TypecheckError(ctx.node_stack[-1], "bad union tag")
    self_var = function.ast.items[0].name
    return ast.SuiteStmt(
        ast.ReturnStmt(
            expr=ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                items=[ast.IdExpr(self_var), ast.IdExpr(union_types[tag].realized_name())],
            )
        )
    )


def generate_union_iterator_ast(ctx, fn):
    """
    Acquire the active iterator eagerly and join its element types.

    Generate eager iterator acquisition for the active union alternative.
    Join yielded element types rather than returning a union of generator objects,
    so ordinary loops can consume heterogeneous iterable alternatives.
    This dispatcher must not itself yield: iter(value) must run the active __iter__
    immediately, including its side effects and exceptions, rather than at next().
    """
    from . import TypeVisitor

    visitor = TypeVisitor(ctx)
    alternatives = fn[0].require_union.get_realization_types()
    elements, iterable = {}, [False] * len(alternatives)
    for tag, alternative in enumerate(alternatives):
        ctx.add_block()
        try:
            name = utils.get_temporary_var(ctx, "iterable")
            ctx.add_item(name, name, alternative)
            value = ast.IdExpr(name, type=alternative)
            if not access.access_attribute(visitor, value, "__iter__")[1]:
                continue
            iterator = visitor.visit_expr(ast.CallExpr(ast.DotExpr(ast.IdExpr(name), "__iter__")))
            if iterator.type != ast.types.Stdlib.Generator:
                raise TypecheckError(ctx.info, "expected iterable expression")
            element = iterator.type.require_cls[0]
            # Distinct containers with the same element type need no per-element union box.
            elements[element.realized_name()] = element
            iterable[tag] = True
        finally:
            # Union[list[int], int] remains iterable when its list alternative is active.
            # A missing method leaves this tag to the runtime TypeError fallback below.
            ctx.pop_block()
    element_type = (
        ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            [cast(ast.Expr, ast.IdExpr(name)) for name in sorted(elements)],
        )
        if len(elements) > 1
        else None
    )
    suite = ast.SuiteStmt()
    for tag, alternative in enumerate(alternatives):
        if not iterable[tag]:
            continue
        value = ast.CallExpr(
            ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
            [ast.IdExpr("union"), ast.IdExpr(alternative.realized_name())],
        )
        iterator = ast.CallExpr(ast.DotExpr(value, "__iter__"))
        if element_type is not None:
            iterator = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_iter_union")),
                [cast(ast.Expr, iterator), cast(ast.Expr, Codon.unwrap(element_type).clone())],
            )
        condition = ast.BinaryExpr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")), [ast.IdExpr("union")]
            ),
            "==",
            ast.IntExpr(tag),
        )
        suite.add(ast.IfStmt(condition, ast.ReturnStmt(expr=iterator)))
    suite.add(fn.ast.suite.clone())
    return suite


def generate_union_binary_ast(ctx, fn):
    """
    Dispatch native binary operators for each active pair, joining distinct results.

    Generate binary operator dispatch for the active pair of operand types.
    Either operand may be concrete or a union; retain native results such as boolean
    ndarrays, joining result types only when supported pairs return different types.
    """
    from . import TypeVisitor, ops

    operation = utils.extract_func_generic(fn).str
    if operation is None:
        return None
    visitor = TypeVisitor(ctx)
    left, right = fn[0], fn[1]
    left_types: List[ast.types.Type] = (
        [cast(ast.types.Type, t) for t in left.require_union.get_realization_types()]
        if left.union
        else [left]
    )
    right_types: List[ast.types.Type] = (
        [cast(ast.types.Type, t) for t in right.require_union.get_realization_types()]
        if right.union
        else [right]
    )
    candidates: List[Tuple[ast.Expr | None, ast.Expr]] = []
    results: Dict[str, ast.types.Type] = {}
    for left_tag, lt in enumerate(left_types):
        for right_tag, rt in enumerate(right_types):
            ctx.add_block()
            try:
                ln, rn = utils.get_temporary_var(ctx, "left"), utils.get_temporary_var(ctx, "right")
                ctx.add_item(ln, ln, lt)
                ctx.add_item(rn, rn, rt)
                # Probe magic-method availability without rejecting the whole union when a
                # pair is unsupported. Such pairs use the runtime TypeError fallback below.
                # Ordinary operator resolution also preserves reflected methods such as __rsub__.
                compared = ops.transform_binary_magic(
                    visitor,
                    ast.BinaryExpr(
                        visitor.visit_expr(ast.IdExpr(ln)),
                        operation,
                        visitor.visit_expr(ast.IdExpr(rn)),
                    ),
                )
                if not compared:
                    continue
                result = compared.type
                assert result.can_realize(), f"cannot realize {result!r}"
                results[result.realized_name()] = result
            finally:
                ctx.pop_block()
            values: List[ast.Expr] = []
            condition: ast.Expr | None = None
            for name, original, selected, tag in [
                ("left", left, lt, left_tag),
                ("right", right, rt, right_tag),
            ]:
                value: ast.Expr = ast.IdExpr(name)
                if original.union:
                    value = ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                        [value, ast.IdExpr(selected.realized_name())],
                    )
                    matches = ast.BinaryExpr(
                        ast.CallExpr(
                            ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")),
                            [ast.IdExpr(name)],
                        ),
                        "==",
                        ast.IntExpr(tag),
                    )
                    condition = (
                        ast.BinaryExpr(Codon.unwrap(condition), "&&", matches)
                        if condition is not None
                        else matches
                    )
                values.append(value)
            candidates.append(
                (condition, cast(ast.Expr, ast.BinaryExpr(values[0], operation, values[1])))
            )
    # Keep a shared native result type, such as ndarray[bool] for array comparisons.
    # Arithmetic can return different dtypes across branches, requiring a result union.
    result_type = (
        ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            [cast(ast.Expr, ast.IdExpr(name)) for name in sorted(results)],
        )
        if len(results) > 1
        else None
    )
    suite = ast.SuiteStmt()
    for condition, value in candidates:
        if result_type is not None:
            value = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_new")),
                [value, cast(ast.Expr, Codon.unwrap(result_type).clone())],
            )
        assert condition is not None
        suite.add(ast.IfStmt(Codon.unwrap(condition), ast.ReturnStmt(expr=value)))
    # The original generated-method stub reports unsupported active operand pairs.
    suite.add(fn.ast.suite.clone())
    return suite


def generate_union_dispatch_ast(ctx, fn):
    """
    Dispatch receiver and argument alternatives, preserving explicitly accepted unions.

    Generate attribute access or calls for a union receiver/callable.
    Method lookup can return a union of bound callables. Selecting that callable alone
    is insufficient for generic methods: their bodies also need the active types of
    union-valued positional and keyword arguments, rather than the unions themselves.
    """
    from . import TypeVisitor

    attr = utils.extract_func_generic(fn).str
    if attr is None:
        return None
    visitor = TypeVisitor(ctx)
    union = fn[0].require_union
    suite = cast(ast.SuiteStmt, utils.get_function(ctx, fn.func_name).ast.suite.clone())
    is_call = fn[1] == ast.types.Stdlib.Tuple and fn[2] == ast.types.Stdlib.FixedDict
    arguments: List[Tuple[str, ast.types.Type]] = []
    if is_call:
        arguments.extend(("", typ) for typ in fn[1].require_cls)
        keywords = fn[2].require_cls
        names = ctx.cache.generated_tuple_names[keywords[0].require_int]
        arguments.extend(zip(names, keywords[1].require_cls))

    # Read saved argument packs so dispatch never repeats source argument effects.
    # Null keeps the union intact for tag tests; the original type keeps it intact
    # for union-typed parameters. Only a concrete member denotes a payload extraction.
    def argument_value(
        index: int, selected: ast.types.Type | None, args: str, kwargs: str
    ) -> ast.Expr:
        name, original = arguments[index]
        value: ast.Expr = (
            ast.IndexExpr(ast.IdExpr(kwargs), ast.StringExpr(name))
            if name
            else ast.IndexExpr(ast.IdExpr(args), ast.IntExpr(index))
        )
        if selected is not None and selected is not original and original.union:
            value = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
                [value, ast.IdExpr(selected.realized_name())],
            )
        return value

    candidates: List[Tuple[ast.Expr, ast.Expr]] = []
    results: Dict[str, ast.types.Type] = {}
    for tag, typ in enumerate(union.get_realization_types()):
        condition = ast.BinaryExpr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")), [ast.IdExpr("union")]
            ),
            "==",
            ast.IntExpr(tag),
        )
        receiver = ast.CallExpr(
            ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_data")),
            [ast.IdExpr("union"), ast.IdExpr(typ.realized_name())],
        )
        if is_call:
            # Splitting N int|str arguments creates 2^N branches even if their declared
            # parameters already accept int|str. Probe the original argument types first
            # and preserve a union only when every viable signature accepts it intact;
            # otherwise its active member can affect overload selection or specialization.
            # Preserve keyword names and omit unsupplied arguments so ordinary call
            # matching still handles overloads, defaults and bound receiver arguments.
            signature_args = [
                ast.CallExpr.Arg(ast.NoneExpr(type=actual), name=name) for name, actual in arguments
            ]
            preserve = [True] * len(arguments)
            matched = False

            def inspect_signature(function: ast.types.Type, partial: ast.types.Class | None):
                nonlocal matched
                accepted: List[bool] = []
                if utils.can_call(ctx, function, signature_args, partial, accepted) < 0:
                    return
                matched = True
                preserve[:] = [old and new for old, new in zip(preserve, accepted)]

            if typ.partial:
                inspect_signature(
                    utils.instantiate(ctx, typ.partial_func.generalize(0)), typ.partial
                )
            else:
                for method in utils.find_method(ctx, typ.require_cls, "__call__"):
                    if method:
                        inspect_signature(utils.instantiate(ctx, method, typ.require_cls), None)
            if not matched:
                preserve[:] = [False] * len(arguments)
            selected: List[ast.types.Type | None] = [None for _ in range(len(arguments))]

            def dispatch(index, selected_condition):
                if index < len(arguments):
                    original = arguments[index][1]
                    if original.union and not preserve[index]:
                        for arg_tag, member in enumerate(
                            original.require_union.get_realization_types()
                        ):
                            selected[index] = member
                            matches = ast.BinaryExpr(
                                ast.CallExpr(
                                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_get_tag")),
                                    [argument_value(index, None, "args", "kwargs")],
                                ),
                                "==",
                                ast.IntExpr(arg_tag),
                            )
                            dispatch(
                                index + 1, ast.BinaryExpr(selected_condition.clone(), "&&", matches)
                            )
                    else:
                        selected[index] = original
                        # Expand only arguments that need concrete dispatch. Explicitly accepted union
                        # parameters stay intact; generic and member-specific signatures still select
                        # a concrete call through runtime tag checks.
                        dispatch(index + 1, selected_condition)
                    return
                probe = [
                    ast.CallExpr.Arg(ast.NoneExpr(type=value), name=name)
                    for (name, _), value in zip(arguments, selected)
                ]
                # Skip incompatible signatures before realizing their bodies. An unsupported
                # active combination reaches the original runtime TypeError fallback instead.
                if typ.partial:
                    function = utils.instantiate(ctx, typ.partial_func.generalize(0))
                    if utils.can_call(ctx, function, probe, typ.partial) < 0:
                        return
                elif not utils.matching_methods(
                    ctx, typ.require_cls, utils.find_method(ctx, typ.require_cls, "__call__"), probe
                ):
                    return
                ctx.add_block()
                try:
                    var, var_args, var_kwargs = [
                        utils.get_temporary_var(ctx, name) for name in ("union", "args", "kwargs")
                    ]
                    ctx.add_item(var, var, typ)
                    ctx.add_item(var_args, var_args, fn[1])
                    ctx.add_item(var_kwargs, var_kwargs, fn[2])
                    values = [
                        ast.CallExpr.Arg(
                            argument_value(i, value, var_args, var_kwargs), name=arguments[i][0]
                        )
                        for i, value in enumerate(selected)
                    ]
                    # Realize each viable call before joining branch results: the same generic
                    # method may return int for one argument tag and str for another.
                    result = visitor.visit_expr(ast.CallExpr(ast.IdExpr(var), values)).type
                    assert result.can_realize(), f"cannot realize {result!r}"
                    results[result.realized_name()] = result
                finally:
                    ctx.pop_block()
                values = [
                    ast.CallExpr.Arg(
                        argument_value(i, value, "args", "kwargs"), name=arguments[i][0]
                    )
                    for i, value in enumerate(selected)
                ]
                candidates.append(
                    (
                        cast(ast.Expr, selected_condition),
                        cast(ast.Expr, ast.CallExpr(receiver.clone(), values)),
                    )
                )

            dispatch(0, condition)
            continue
        # Do full expression typechecking.
        ctx.add_block()
        try:
            name = utils.get_temporary_var(ctx, "union")
            ctx.add_item(name, name, typ)
            identifier = ast.IdExpr(name, type=typ)
            result = None
            if access.access_attribute(visitor, identifier, attr)[1]:
                result = visitor.visit_expr(ast.DotExpr(identifier, attr)).type
        finally:
            ctx.pop_block()
        if result:
            assert result.can_realize(), f"cannot realize {result!r}"
            results[result.realized_name()] = result
            candidates.append(
                (cast(ast.Expr, condition), cast(ast.Expr, ast.DotExpr(receiver, attr)))
            )
    wrapper = (
        ast.InstantiateExpr(
            ast.IdExpr(ast.types.Stdlib.Union),
            [cast(ast.Expr, ast.IdExpr(name)) for name in sorted(results)],
        )
        if len(results) > 1
        else None
    )
    for condition, value in candidates:
        if wrapper is not None:
            value = ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.Union, func="_new")),
                [value, cast(ast.Expr, Codon.unwrap(wrapper))],
            )
        suite.add(ast.IfStmt(condition, ast.ReturnStmt(expr=value)))
    # Move the final check to the end
    suite.add(suite.items[0])
    del suite.items[0]
    return suite


def generate_named_keys_ast(ctx: TypeContext, function: ast.types.Function):
    idx = utils.extract_func_generic(function).require_int
    if idx < 0 or idx >= len(ctx.cache.generated_tuple_names):
        raise TypecheckError(ctx.node_stack[-1], "bad namedkeys idx")
    values: List[ast.Expr] = [
        cast(ast.Expr, ast.StringExpr(name)) for name in ctx.cache.generated_tuple_names[idx]
    ]
    return ast.SuiteStmt(ast.ReturnStmt(expr=ast.TupleExpr(values)))


def generate_tuple_mul_ast(function: ast.types.Function) -> ast.SuiteStmt | None:
    count = max(0, utils.extract_func_generic(function).require_int)
    tuple_type = function[0].cls
    if not tuple_type or tuple_type != ast.types.Stdlib.Tuple:
        return None
    items: List[ast.Expr] = [
        cast(
            ast.Expr, ast.IndexExpr(ast.IdExpr(function.ast.items[0].name), index=ast.IntExpr(idx))
        )
        for _ in range(count)
        for idx in range(len(tuple_type.generics))
    ]
    return ast.SuiteStmt(ast.ReturnStmt(expr=ast.TupleExpr(items)))


def generate_special_ast(ctx: TypeContext, function: ast.types.Function) -> ast.SuiteStmt | None:
    """Generate ASTs for dynamically generated functions."""

    # Clone the generic AST that is to be realized
    ast_node = function.ast
    if (
        ast_node.has(ast.Attr.AutoGenerated)
        and ast_node.name.endswith(".__iter__:0")
        and utils.is_heterogenous(ctx, function[0].require_cls)
    ):
        # Special case: do not realize auto-generated heterogenous __iter__
        raise TypecheckError(ctx.node_stack[-1], "expected iterable expression")
    if (
        ast_node.has(ast.Attr.AutoGenerated)
        and ast_node.name.endswith(".__getitem__:0")
        and utils.is_heterogenous(ctx, function[0].require_cls)
    ):
        # Special case: do not realize auto-generated heterogenous __getitem__
        raise TypecheckError(ctx.node_stack[-1], "expected iterable expression")
    if ast_node.name.startswith(
        (Stdlib.Function + ".__call_internal__", ast.types.mangle("std.internal.dlopen", func="_call_c"))
    ):
        return generate_function_call_internal_ast(function)
    if ast_node.name.startswith(Stdlib.Union + ".__new__"):
        return generate_union_new_ast(function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="_tag")):
        return generate_union_tag_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="_dispatch")):
        return generate_union_dispatch_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="__iter__")):
        return generate_union_iterator_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Union, func="_binary")):
        return generate_union_binary_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.FixedDict, func="_keys")):
        return generate_named_keys_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.Magic, func="mul")):
        return generate_tuple_mul_ast(function)
    if ast_node.name.startswith(ast.types.mangle(cls="TypeInfo", func="_init_params")):
        return generate_type_info_init_ast(ctx, function)
    if ast_node.name.startswith(ast.types.mangle(cls="TypeInfo", func="_value_method_id")):
        return ast.SuiteStmt(
            ast.ReturnStmt(
                expr=ast.IntExpr(
                    value_method_id(ctx, utils.extract_func_generic(function).require_str)
                )
            )
        )
    if ast_node.name.startswith(ast.types.mangle(cls=Stdlib.SuperType, func="_dispatch")):
        return generate_super_dispatch_ast(ctx, function)
    return None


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
    generics: List[ast.Param] = []
    params: List[ast.Param] = []
    orig_opt = expr.items[0].value.orig
    if orig_opt is None or not isinstance(Codon.unwrap(orig_opt), ast.TupleExpr):
        raise TypecheckError(expr, "namedtuple() takes 2 static arguments")
    original = cast(ast.TupleExpr, Codon.unwrap(orig_opt))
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
            params.append(
                ast.Param(cast(ast.StringExpr, item).get_value(), type=ast.IdExpr(generic_name))
            )
            type_idx += 1
            continue
        if isinstance(item, ast.TupleExpr):
            tup_item = cast(ast.TupleExpr, item)
            if len(tup_item.items) == 2 and isinstance(tup_item.items[0], ast.StringExpr):
                type_expr = self.visit_expr(tup_item.items[1], enforce_type=True)
                params.append(
                    ast.Param(cast(ast.StringExpr, tup_item.items[0]).get_value(), type=type_expr)
                )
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
    prepends: List[ast.Stmt] = []
    # Unpack only the prefix to find the proper target.
    # Remaining arguments must keep their context and evaluation order.
    while arguments and isinstance(arguments[0].value, ast.StarExpr):
        prefix = ast.CallExpr(expr.expr, [arguments[0]])
        part = utils.PartialCallData()
        if not transform_call_args(self, prefix, part):
            return None
        arguments = prefix.items + arguments[1:]
        prepends.extend(cast(ast.Stmt, ast.ExprStmt(value)) for _, value in part.empty_expansions)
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
    fn_type = Codon.unwrap(base.type.func)
    # Find list of matching superf methods
    supers: List[ast.types.Function] = []
    if not utils.is_dispatch_type(fn_type):
        if parent_name := fn_type.ast.get(ast.Attr.ParentClass, str):
            parent_cls_data = utils.get_class(self.ctx, Codon.unwrap(parent_name))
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
                            supers.append(Codon.unwrap(overload_fn.type))
                    supers.reverse()
    if not supers:
        raise TypecheckError(expr, "no superf methods found")
    assert len(expr.items) == 1 and isinstance(expr.items[0].value, ast.CallExpr), "bad superf call"
    inner_call = cast(ast.CallExpr, expr.items[0].value)

    new_args = [ast.CallExpr.Arg(arg.value) for arg in inner_call.items]
    methods = utils.matching_methods(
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
    fn_type_opt = base.type.func
    if not fn_type_opt:
        raise TypecheckError(self.ctx.node_stack[-1], "no super methods found")
    fn_type = Codon.unwrap(fn_type_opt)
    if not fn_type.ast or not fn_type.ast.has(ast.Attr.Method) or len(fn_type) == 0:
        raise TypecheckError(self.ctx.node_stack[-1], "no super methods found")
    self_type = fn_type[0].require_cls
    self_expr = ast.IdExpr(fn_type.ast.items[0].name, type=self_type)
    lexical: ast.types.Class = (
        Codon.unwrap(fn_type.func_parent.cls)
        if fn_type.func_parent and fn_type.func_parent.cls
        else self_type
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
            value = self.ctx.find_at(cast(ast.IdExpr, head).value, self.ctx.time)
            if value is None or not value.is_var():
                raise TypecheckError(
                    expr, "__ptr__() only takes identifiers or fields rooted in identifiers as arguments"
                )
            break
        if isinstance(head, ast.DotExpr) and cast(ast.DotExpr, head).expr:
            head = cast(ast.DotExpr, head).expr
        else:
            raise TypecheckError(
                expr, "__ptr__() only takes identifiers or fields rooted in identifiers as arguments"
            )

    assert expr.type and arg.type
    expr.type |= utils.instantiate(
        self.ctx, utils.get_stdlib_type(self.ctx, ast.types.Stdlib.Ptr), [Codon.unwrap(arg.type)]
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


def transform_is_instance(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """
    Transform isinstance method to a static boolean expression.
    Special cases:
    `isinstance(obj, ByVal)` is True if `type(obj)` is a tuple type
    `isinstance(obj, ByRef)` is True if `type(obj)` is a reference type
    """

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    # again to realize it
    obj_arg = expr.items[0].value = self.visit_expr(expr.items[0].value)
    assert obj_arg.type
    obj_type_opt = obj_arg.type.cls
    if not obj_type_opt or not Codon.unwrap(obj_type_opt).can_realize():
        return None
    obj_arg = expr.items[0].value = self.visit_expr(obj_arg)  # again to realize it

    obj_type = utils.extract_class_type(self.ctx, Codon.unwrap(obj_type_opt))
    type_expr = expr.items[1].value
    match type_expr:
        # Handle `isinstance(obj, (type1, type2, ...))`
        case ast.CallExpr(orig=ast.TupleExpr(items=items)):
            result: ast.Expr = self.visit_expr(ast.BoolExpr(False))
            for item in items:
                result = self.visit_expr(
                    ast.BinaryExpr(
                        result,
                        op="||",
                        rexpr=ast.CallExpr(ast.IdExpr(Stdlib.IsInstance), items=[obj_arg, item]),
                    )
                )
            return result

    target_type = utils.extract_type(self.ctx, type_expr)
    if utils.is_type_expr(type_expr) and target_type == ast.types.Stdlib.Type:
        return self.visit_expr(
            ast.BoolExpr(utils.is_type_expr(obj_arg) or obj_type == ast.types.Stdlib.TypeWrap)
        )
    match type_expr:
        case ast.IdExpr(value=value) if value == f"{Stdlib.Type}[{Stdlib.Tuple}]":
            return self.visit_expr(ast.BoolExpr(obj_type == ast.types.Stdlib.Tuple))
        case ast.IdExpr(value=value) if value == f"{Stdlib.Type}[{Stdlib.ByVal}]":
            return self.visit_expr(ast.BoolExpr(obj_type.is_tuple))
        case ast.IdExpr(value=value) if value == f"{Stdlib.Type}[{Stdlib.ByRef}]":
            return self.visit_expr(ast.BoolExpr(not obj_type.is_tuple))
        case _ if not target_type.union and obj_type.union:
            union_types = Codon.unwrap(obj_type.union).get_realization_types()
            if not utils.is_type_expr(obj_arg) and any(
                member == ast.types.Stdlib.Optional for member in union_types
            ):
                return self.visit_expr(
                    ast.CallExpr(
                        ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), "_isinstance"),
                        [obj_arg, type_expr],
                    )
                )
            matching_tag = -1
            for idx, union_type in enumerate(union_types):
                undo = ast.types.Type.UnifyContext()
                score = target_type.unify(union_type, undo)
                undo.undo()
                if score >= 0:
                    matching_tag = idx
                    break
            if matching_tag == -1:
                return self.visit_expr(ast.BoolExpr(False))
            return self.visit_expr(
                ast.BinaryExpr(
                    ast.CallExpr(
                        ast.DotExpr(ast.IdExpr(ast.types.Stdlib.Union), "_get_tag"), [obj_arg]
                    ),
                    "==",
                    ast.IntExpr(matching_tag),
                )
            )
        case _ if type_expr.type == Stdlib.PyObject:
            if obj_type == Stdlib.PyObject:
                return self.visit_expr(
                    ast.CallExpr(
                        ast.IdExpr(ast.types.mangle("std.internal.python", func="_isinstance")),
                        items=[obj_arg, type_expr],
                    )
                )
            else:
                return self.visit_expr(ast.BoolExpr(False))

    type_expr = expr.items[1].value = self.visit_expr(type_expr, enforce_type=True)
    target_cls_opt = utils.extract_type(self.ctx, type_expr).cls
    incomplete = self.ctx.cache.incomplete_classes
    if not target_cls_opt:
        return None
    target_cls = Codon.unwrap(target_cls_opt)
    if target_cls.name in incomplete or obj_type.name in incomplete:
        return None
    if target_cls == ast.types.Stdlib.LiteralTuple and obj_type != ast.types.Stdlib.Any:
        return self.visit_expr(ast.BoolExpr(obj_type.literal_tuple))

    # Check type match
    if target_cls.name == obj_type.name:
        undo = ast.types.Type.UnifyContext()
        storage = (
            utils.get_tuple_storage_type(self.ctx, obj_type)
            if obj_type.literal_tuple and not target_cls.literal_tuple
            else obj_type
        )
        score = storage.unify(target_cls, undo)
        undo.undo()
        if score >= 0:
            return self.visit_expr(ast.BoolExpr(True))

    instance_call = "_isinstance"
    if obj_type == ast.types.Stdlib.Any and not utils.is_type_expr(obj_arg):
        return self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls="Any", func=instance_call)),
                items=[obj_arg, type_expr],
            )
        )

    # Check RTTI super types
    target_data = utils.get_class(self.ctx, target_cls)
    obj_data = utils.get_class(self.ctx, obj_type)
    assert target_data and obj_data
    if target_data and obj_data and target_data.has_rtti() and obj_data.has_rtti():
        obj_data = utils.get_class(self.ctx, obj_type)
        assert obj_data
        for base in obj_data.mro:
            typ = utils.instantiate(self.ctx, base, obj_type)
            if mro_type := infer.realize(self.ctx, typ):
                if Codon.unwrap(mro_type) | target_cls:
                    return self.visit_expr(ast.BoolExpr(True))

        # Check whether the target can be a subtype of the value's static type. Besides
        # rejecting unrelated classes, this specializes target generics through its base
        # type (e.g. Future[int] against Task[R] binds R to int).
        for target_base in utils.get_mro(self.ctx, target_cls):
            undo = ast.types.Type.UnifyContext()
            if target_base.unify(obj_type, undo) >= 0:
                return self.visit_expr(
                    ast.CallExpr(
                        ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func=instance_call)),
                        items=[obj_arg, type_expr],
                    )
                )
            undo.undo()

    return self.visit_expr(ast.BoolExpr(False))


def transform_static_len(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """
    Transform staticlen method to a static integer expression. This method supports only
    static strings and tuple types.
    """

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Int

    expr.items[0].value = self.visit_expr(expr.items[0].value)
    typ = utils.extract_type(self.ctx, expr.items[0].value)
    if (static_s := typ.str) is not None:
        # Case: staticlen on static strings
        return self.visit_expr(ast.IntExpr(len(Codon.unwrap(static_s))))
    if union := typ.union:
        if infer.realize(self.ctx, typ):
            return self.visit_expr(ast.IntExpr(len(Codon.unwrap(union).get_realization_types())))
        return None
    typ_cls = typ.cls
    if not typ_cls:
        return None
    typ_c = Codon.unwrap(typ_cls)
    if not typ_c.is_tuple:
        raise TypecheckError(expr, "expected tuple type")
    return self.visit_expr(ast.IntExpr(len(utils.get_class_fields(self.ctx, typ_c))))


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
    typ_opt: ast.types.Class | None = utils.extract_class_type(self.ctx, expr.items[0].value)
    if typ_opt is not None and Codon.unwrap(typ_opt) == ast.types.Stdlib.TypeWrap:
        typ_opt = Codon.unwrap(typ_opt)[0].cls
    if typ_opt is None:
        return None
    typ = Codon.unwrap(typ_opt)

    assert expr.expr.type
    attr = utils.extract_func_generic(expr.expr.type).require_str
    arg_types: List[Tuple[str, ast.types.Type]] = [("", cast(ast.types.Type, typ))]
    positional = expr.items[1].value
    if isinstance(positional, ast.CallExpr):
        for arg in cast(ast.CallExpr, positional).items:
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
        for u_typ in Codon.unwrap(union).get_realization_types():
            realized_u = infer.realize(self.ctx, u_typ)
            if not realized_u:
                return None
            type_expr = ast.IdExpr(Codon.unwrap(realized_u).realized_name())
            branch: ast.Expr = ast.BinaryExpr(
                ast.CallExpr(
                    ast.IdExpr(Stdlib.IsInstance),
                    items=[expr.items[0].value, cast(ast.Expr, type_expr)],
                ),
                op="&&",
                rexpr=ast.CallExpr(
                    ast.IdExpr(Stdlib.HasAttr),
                    items=[cast(ast.Expr, type_expr), cast(ast.Expr, ast.StringExpr(attr))],
                ),
            )
            condition = (
                branch
                if condition is None
                else ast.BinaryExpr(Codon.unwrap(condition), op="||", rexpr=branch)
            )
        return self.visit_expr(
            cast(ast.Expr, ast.BoolExpr(False)) if condition is None else Codon.unwrap(condition)
        )

    # enum_test: __members__ is an ordinary ClassVar, so hasattr must include
    # class variables just as attribute lookup does (also through instances).
    exists = (
        bool(utils.find_method(self.ctx, typ, attr))
        or (utils.find_member(self.ctx, typ, attr) is not None)
        or (attr in utils.get_class(self.ctx, typ).class_vars)
    )
    if exists and len(arg_types) > 1:
        call_args: List[ast.CallExpr.Arg] = []
        for name, arg_type in arg_types:
            call_args.append(ast.CallExpr.Arg(ast.NoneExpr(type=arg_type), name=name))
        methods = utils.find_method(self.ctx, typ, attr)
        exists = bool(utils.matching_methods(self.ctx, typ, methods, call_args))

    cls_data = utils.get_class(self.ctx, typ)
    if not exists and allow_dynamic and cls_data and cls_data.has_rtti():
        return self.visit_expr(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_hasattr")),
                items=[expr.items[0].value, cast(ast.Expr, ast.StringExpr(attr))],
            )
        )
    return self.visit_expr(ast.BoolExpr(exists))


def transform_get_attr(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform getattr method to a DotExpr."""

    assert expr.type and expr.expr.type
    attr = utils.extract_func_generic(expr.expr.type).require_str
    attr_type = utils.extract_type(self.ctx, utils.extract_func_generic(expr.expr.type, 1))
    result_opt, found = access.access_attribute(self, expr.items[0].value, attr)
    typ_t: ast.types.Type = utils.extract_class_type(self.ctx, expr.items[0].value)
    if typ_t == ast.types.Stdlib.TypeWrap:
        typ_t = typ_t.require_cls[0]
    if not found:
        cls_data = utils.get_class(self.ctx, typ_t)
        if cls_data and cls_data.has_rtti():
            return self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_getattr")),
                    items=[
                        expr.items[0].value,
                        cast(ast.Expr, ast.StringExpr(attr)),
                        cast(ast.Expr, ast.IdExpr(attr_type.realized_name())),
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
        else Codon.unwrap(result_opt)
    )
    if attr_type != ast.types.Stdlib.NoneType:
        can_wrap, result = utils.wrap_expr(self.ctx, result, attr_type)
        if can_wrap:
            assert result.type
            result.type |= attr_type
    return result


def transform_set_attr(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """Transform setattr method to a AssignMemberStmt."""

    assert expr.expr.type
    attr = utils.extract_func_generic(expr.expr.type).require_str
    typ_t: ast.types.Type = utils.extract_class_type(self.ctx, expr.items[0].value)
    if typ_t == ast.types.Stdlib.TypeWrap:
        typ_t = typ_t.require_cls[0]
    cls_data = utils.get_class(self.ctx, typ_t)
    if cls_data and cls_data.has_rtti():
        _, found = access.access_attribute(self, expr.items[0].value, attr)
        if not found:
            return self.visit_expr(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.RTTIType, func="_setattr")),
                    items=[
                        expr.items[0].value,
                        cast(ast.Expr, ast.StringExpr(attr)),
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
    cls_type_opt = utils.extract_type(self.ctx, expr.items[0].value).cls
    if not cls_type_opt:
        return expr
    cls_type = Codon.unwrap(cls_type_opt)
    if not utils.is_type_expr(expr.items[0].value) and cls_type == ast.types.Stdlib.FixedDict:
        return self.visit_expr(ast.CallExpr(ast.DotExpr(expr.items[0].value, "keys")))
    # tuple(ClassType) is a tuple type that corresponds to a class
    if utils.is_type_expr(expr.items[0].value):
        if infer.realize(self.ctx, cls_type) is None:
            return expr
        items: List[ast.Expr] = []
        field_types = utils.get_class_field_types(self.ctx, cls_type)
        cls_data = utils.get_class(self.ctx, cls_type)
        assert cls_data
        for idx, field_type in enumerate(field_types):
            realized_type = infer.realize(self.ctx, field_type)
            assert realized_type is not None, (
                f"cannot realize '{cls_data.fields[idx].name}' in {cls_type!r}"
            )
            items.append(ast.IdExpr(Codon.unwrap(realized_type).realized_name()))
        return self.visit_expr(ast.InstantiateExpr(ast.IdExpr(ast.types.Stdlib.Tuple), items=items))
    dot_items: List[ast.Expr] = []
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
    value_type: ast.types.Type = Codon.unwrap(value.type)
    if value_type == ast.types.Stdlib.Optional and value_type.has_unbounds(False):
        return None
    # Metaclass is type[] w/o parameters: type(type) is type
    if utils.is_type_expr(value) or value_type == ast.types.Stdlib.TypeWrap:
        value_type = utils.get_metaclass_type(self.ctx)
    expr.type |= utils.instantiate_type_var(self.ctx, value_type)
    if infer.realize(self.ctx, expr.type) is None:
        return None
    return ast.IdExpr(Codon.unwrap(expr.type).realized_name(), type=expr.type, done=True)


def transform_realized_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform static.realized function to a fully realized type identifier."""

    assert expr.items[0].value.type
    fn_type = utils.extract_type(self.ctx, Codon.unwrap(expr.items[0].value.type))
    if (static_s := fn_type.str) is not None:
        # First arg can just be a literal string of function canonical name
        value = self.ctx.find_at(Codon.unwrap(static_s))
        if value and value.func:
            fn_type = utils.instantiate(self.ctx, value.type)
    else:
        if (
            fn_type.func is None
            and expr.items[0].value.type
            and (partial := expr.items[0].value.type.partial)
            and Codon.unwrap(partial).is_partial_empty
        ):
            generalized = Codon.unwrap(partial).partial_func.generalize(0)
            fn_type = utils.instantiate(self.ctx, generalized)

    fn_opt = fn_type.func
    if not fn_opt:
        raise TypecheckError(expr, "static.realized() only takes functions as a first arg")
    fn = Codon.unwrap(fn_opt)

    assert expr.items[1].value.type
    args_type_opt = expr.items[1].value.type.cls
    if not args_type_opt:
        return None
    args_type = Codon.unwrap(args_type_opt)
    assert args_type.name == ast.types.Stdlib.Tuple
    call_args = [
        ast.CallExpr.Arg(
            ast.NoneExpr(type=(arg.require_cls[0] if arg == ast.types.Stdlib.TypeWrap else arg))
        )
        for arg in args_type
    ]
    changes = ast.types.Type.UnifyContext()
    if utils.can_call(self.ctx, fn, call_args, undo=changes) < 0:
        raise TypecheckError(
            expr.items[0].value, "static.realized() only takes functions as a first arg"
        )
    if realized := infer.realize(self.ctx, fn):
        return ast.IdExpr(Codon.unwrap(realized).realized_name(), type=realized, done=True)
    return None


def transform_static_print_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform __static_print__ function to a fully realized type identifier."""

    import sys

    for arg in cast(ast.CallExpr, expr.items[0].value):
        arg_type: ast.types.Type | None = None if arg.value is None else arg.value.type
        debug_value = "-" if arg_type is None else repr(arg_type)
        realized_name = "-" if arg_type is None else Codon.unwrap(arg_type).realized_name()
        static_suffix = " [static]" if arg_type and arg_type.literal else ""
        print(
            f"[print] {self.ctx.info}: {debug_value} ({realized_name}){static_suffix}",
            file=sys.stderr,
        )
    return None


def transform_has_rtti_fn(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    """Transform static.has_rtti to a static boolean that indicates RTTI status of a type."""

    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool
    arg_type = utils.extract_func_generic(expr.expr.type).cls
    if not arg_type:
        return None

    cls_data = utils.get_class(self.ctx, Codon.unwrap(arg_type))
    assert cls_data
    return self.visit_expr(ast.BoolExpr(cls_data.has_rtti()))


def transform_static_fn_can_call(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """Transform internal.static calls"""

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    typ = utils.extract_class_type(self.ctx, expr.items[0].value)
    input_args = utils.unpack_tuple_types(self, expr.items[1].value)
    keyword_args = utils.unpack_tuple_types(self, expr.items[2].value)
    assert input_args is not None and keyword_args is not None, "bad call to fn_can_call"

    call_args: List[ast.CallExpr.Arg] = []
    for name, arg_type in Codon.unwrap(input_args) + Codon.unwrap(keyword_args):
        # dummy expression
        call_args.append(ast.CallExpr.Arg(ast.NoneExpr(type=arg_type), name=name))
    if typ == ast.types.Stdlib.Function or typ.partial or typ == ast.types.Stdlib.TypeWrap:
        return self.visit_expr(ast.BoolExpr(utils.match_callable(self.ctx, typ, call_args) >= 0))

    print("cannot use fn_can_call on non-functions")
    return self.visit_expr(ast.BoolExpr(False))


def transform_static_fn_arg_has_type(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    fn_opt = utils.extract_function(Codon.unwrap(expr.items[0].value.type))
    if not fn_opt:
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    fn_type = Codon.unwrap(fn_opt)
    idx = utils.extract_func_generic(expr.expr.type).require_int
    can_realize = bool(0 <= idx < len(fn_type) and fn_type[idx] and fn_type[idx].can_realize())
    return self.visit_expr(ast.BoolExpr(can_realize))


def transform_static_fn_arg_get_type(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    fn_opt = utils.extract_function(Codon.unwrap(expr.items[0].value.type))
    if not fn_opt:
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    fn_type = Codon.unwrap(fn_opt)
    idx = utils.extract_func_generic(expr.expr.type).require_int
    arg_type: ast.types.Type | None = None if idx < 0 or idx >= len(fn_type) else fn_type[idx]
    if arg_type is None or not Codon.unwrap(arg_type).can_realize():
        raise TypecheckError(expr, "arg does not have type")
    return self.visit_expr(ast.IdExpr(Codon.unwrap(arg_type).realized_name()))


def transform_static_fn_args(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    fn_opt = utils.extract_function(Codon.unwrap(expr.items[0].value.type))
    if not fn_opt or not isinstance(Codon.unwrap(fn_opt).ast, ast.FunctionStmt):
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    fn_type = Codon.unwrap(fn_opt)
    values: List[ast.Expr] = []
    for arg in fn_type.ast.items:
        if arg.is_generic():
            continue
        _, name = arg.get_name_with_stars()
        values.append(ast.StringExpr(utils.get_unmangled_name(self.ctx, name)))
    return self.visit_expr(ast.TupleExpr(values))


def transform_static_fn_arg_kind(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String

    fn_opt = utils.extract_function(Codon.unwrap(expr.items[0].value.type))
    if not fn_opt or not isinstance(Codon.unwrap(fn_opt).ast, ast.FunctionStmt):
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    fn_type = Codon.unwrap(fn_opt)
    index = utils.extract_func_generic(expr.expr.type).require_int
    params = [arg for arg in fn_type.ast.items if not arg.is_generic()]
    if not 0 <= index < len(params):
        raise TypecheckError(expr, "argument out of bounds")
    argument = params[index]
    stars, _ = argument.get_name_with_stars()
    if stars == 2:
        kind = "var_keyword"
    elif stars == 1:
        kind = "var_positional"
    elif argument.kind is ast.Param.Kind.PositionalOnly:
        kind = "positional_only"
    elif argument.kind is ast.Param.Kind.KeywordOnly:
        kind = "keyword_only"
    else:
        kind = "positional_or_keyword"
    return self.visit_expr(ast.StringExpr(kind))


def transform_static_fn_has_default(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool

    fn_opt = utils.extract_function(Codon.unwrap(expr.items[0].value.type))
    if not fn_opt or not isinstance(Codon.unwrap(fn_opt).ast, ast.FunctionStmt):
        raise TypecheckError(
            expr,
            f"expected a function, got '{expr.items[0].value.type}'",
        )
    fn_type = Codon.unwrap(fn_opt)
    idx = utils.extract_func_generic(expr.expr.type).require_int
    params = [p for p in fn_type.ast.items if not p.is_generic()]
    if idx < 0 or idx >= len(params):
        raise TypecheckError(expr, "arg out of bounds")

    return self.visit_expr(ast.BoolExpr(bool(params[idx].default)))


def transform_static_fn_get_default(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    fn_opt = utils.extract_function(Codon.unwrap(expr.items[0].value.type))
    if not fn_opt or not isinstance(Codon.unwrap(fn_opt).ast, ast.FunctionStmt):
        raise TypecheckError(
            expr,
            f"expected a function, got '{expr.items[0].value.type}'",
        )
    fn_type = Codon.unwrap(fn_opt)
    idx = utils.extract_func_generic(expr.expr.type).require_int
    params = [p for p in fn_type.ast.items if not p.is_generic()]
    if idx < 0 or idx >= len(params):
        raise TypecheckError(expr, "arg out of bounds")

    if default := params[idx].default:
        return self.visit_expr(Codon.unwrap(default))
    return None


def transform_static_fn_wrap_call_args(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    if not expr.items[0].value.cls:
        return None
    assert expr.items[0].value.type
    fn = utils.extract_function(
        utils.extract_type(self.ctx, Codon.unwrap(expr.items[0].value.type))
    )
    if not fn:
        raise TypecheckError(expr, f"expected a function, got '{expr.items[0].value.type}'")
    call = self.visit_expr(
        ast.CallExpr(
            expr.items[0].value,
            [
                cast(ast.Expr, ast.StarExpr(expr.items[1].value)),
                cast(ast.Expr, ast.KeywordStarExpr(expr.items[2].value)),
            ],
        )
    )
    if not call.done:
        return None
    stmts: List[ast.Stmt] = []
    while isinstance(call, ast.StmtExpr):
        st = cast(ast.StmtExpr, call)
        stmts.extend(st.items)
        call = st.expr
    assert isinstance(call, ast.CallExpr), f"expected wrapped function call: {call}"
    call_c = cast(ast.CallExpr, call)
    stmts.append(ast.ExprStmt(call_c.expr))
    return self.visit_expr(ast.StmtExpr(stmts, ast.TupleExpr([arg.value for arg in call_c.items])))


def transform_static_vars(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type and expr.items[0].value.type
    idx_arg_type = utils.extract_func_generic(expr.expr.type)
    if idx_arg_type.cls is None:
        return None

    with_idx = idx_arg_type.require_bool
    arg = self.visit_expr(expr.items[0].value)
    arg_type_opt = arg.cls
    if not arg_type_opt:
        return None
    arg_type = Codon.unwrap(arg_type_opt)

    tuple_items: List[ast.Expr] = []
    for idx, field in enumerate(utils.get_class_fields(self.ctx, arg_type)):
        key = ast.StringExpr(field.name)
        value = ast.DotExpr(expr.items[0].value, member=field.name)
        if with_idx:
            tuple_items.append(
                ast.TupleExpr(
                    [cast(ast.Expr, ast.IntExpr(idx)), cast(ast.Expr, key), cast(ast.Expr, value)]
                )
            )
        else:
            tuple_items.append(ast.TupleExpr([cast(ast.Expr, key), cast(ast.Expr, value)]))
    return self.visit_expr(ast.TupleExpr(tuple_items))


def transform_static_children(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type
    obj_type_opt = utils.extract_func_generic(expr.expr.type).cls
    if not obj_type_opt:
        return None
    obj_type = Codon.unwrap(obj_type_opt)

    tuple_items: List[ast.Expr] = []
    cls_data = utils.get_class(self.ctx, obj_type)
    assert cls_data
    for descendant_name in sorted(cls_data.descendants):
        if descendant_name == obj_type.name:
            continue
        child_data = utils.get_class(self.ctx, descendant_name)
        assert child_data
        for _, realization in sorted(child_data.realizations.items(), key=lambda x: x[0]):
            for base in realization.bases:
                if base.realized_name() == obj_type.realized_name():
                    tuple_items.append(ast.IdExpr(realization.type.realized_name()))
                    break
    return self.visit_expr(ast.TupleExpr(tuple_items))


def transform_static_tuple_type(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr | None:
    assert expr.type and expr.expr.type
    fn_type = expr.expr.type.require_func
    tuple_type_opt = utils.extract_func_generic(fn_type).cls
    if tuple_type_opt is None or infer.realize(self.ctx, tuple_type_opt) is None:
        return None
    tuple_type = Codon.unwrap(tuple_type_opt)

    idx = utils.extract_func_generic(fn_type, 1).require_int
    fields = utils.get_class_fields(self.ctx, tuple_type)
    if idx < 0 or idx >= len(fields):
        raise TypecheckError(expr, "invalid index")
    realized = infer.realize(self.ctx, utils.instantiate(self.ctx, fields[idx].type, tuple_type))
    assert realized
    return self.visit_expr(ast.IdExpr(Codon.unwrap(realized).realized_name()))


def transform_static_format(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform staticlen method to a static integer expression. This method supports only
    static strings and tuple types.
    """

    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String

    fn_type = expr.expr.type.require_func
    format = utils.extract_func_generic(fn_type, 0).require_str
    arg = utils.extract_func_generic(fn_type, 1).require_str
    start = 0
    while True:
        start = format.find("%%", start)
        if start == -1:
            break
        format = format[:start] + "{}" + format[start + 2 :]
        start += 2
    format = format.replace("{}", arg)
    return self.visit_expr(ast.StringExpr(format))


def transform_static_int_to_str(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """Transform int() method to a static string expression."""

    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String
    fn_type = expr.expr.type.require_func
    value = utils.extract_func_generic(fn_type).require_int
    return self.visit_expr(ast.StringExpr(f"{value}"))


def generate_type_info_init_ast(
    ctx: TypeContext, function: ast.types.Function
) -> ast.SuiteStmt | None:

    obj_type_opt = utils.extract_func_generic(function).cls
    if obj_type_opt is None or not obj_type_opt.can_realize():
        return None
    obj_type = Codon.unwrap(obj_type_opt)

    suite = ast.SuiteStmt()
    # Add extra initialization here!
    suite.add(
        ast.AssignStmt(
            ast.DotExpr(ast.IdExpr("self"), member="_base_name"), rhs=ast.StringExpr(obj_type.name)
        )
    )
    if obj_type != ast.types.Stdlib.UnrealizedType:
        for generic in obj_type.generics:
            param_type = generic.type
            if static := param_type.literal:
                param_type = static.runtime_type
            if param_type.func:
                realized_pt = infer.realize(ctx, param_type)
                assert realized_pt and realized_pt.cls
                param_type = Codon.unwrap(realized_pt.cls)
            suite.add(
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls="TypeInfo", func="cache")),
                    items=[
                        ast.CallExpr.Arg(name="vtable", value=ast.IdExpr("vt")),
                        ast.CallExpr.Arg(name="T", value=ast.IdExpr(param_type.realized_name())),
                    ],
                )
            )
            suite.add(
                ast.CallExpr(
                    ast.DotExpr(ast.DotExpr(ast.IdExpr("self"), member="_params"), member="append"),
                    items=[ast.IntExpr(utils.get_class_realization(ctx, param_type).id)],
                )
            )
    for field_idx, (field_name, field_type) in enumerate(
        utils.get_class_realization(ctx, obj_type).fields
    ):
        param_type = field_type
        if static := param_type.literal:
            param_type = static.runtime_type
        suite.add(
            ast.CallExpr(
                ast.IdExpr(ast.types.mangle(cls="TypeInfo", func="cache")),
                items=[
                    ast.CallExpr.Arg(name="vtable", value=ast.IdExpr("vt")),
                    ast.CallExpr.Arg(name="T", value=ast.IdExpr(param_type.realized_name())),
                ],
            )
        )
        suite.add(
            ast.CallExpr(
                ast.DotExpr(ast.DotExpr(ast.IdExpr("self"), member="_fields"), member="append"),
                items=[
                    ast.TupleExpr(
                        [
                            cast(ast.Expr, ast.StringExpr(field_name)),
                            cast(
                                ast.Expr,
                                ast.IntExpr(utils.get_class_realization(ctx, param_type).id),
                            ),
                            cast(
                                ast.Expr,
                                ast.CallExpr(
                                    ast.IdExpr(
                                        ast.types.mangle(cls=Stdlib.Type, func="_get_class_offset")
                                    ),
                                    items=[
                                        cast(ast.Expr, ast.IdExpr(obj_type.realized_name())),
                                        cast(ast.Expr, ast.IntExpr(field_idx)),
                                    ],
                                ),
                            ),
                        ]
                    )
                ],
            )
        )
    return suite


def generate_super_dispatch_ast(ctx, fn):
    attr = utils.extract_func_generic(fn).str
    if attr is None:
        return None
    assert (
        fn[1] == ast.types.Stdlib.Tuple and fn[2] == ast.types.Stdlib.FixedDict
    ), "invalid arguments"
    lexical = fn[0].require_cls[0].require_cls
    args = [ast.CallExpr.Arg(ast.NoneExpr())]
    args.extend(ast.CallExpr.Arg(ast.NoneExpr(type=typ)) for typ in fn[1].require_cls)
    keywords = fn[2].require_cls
    names = ctx.cache.generated_tuple_names[keywords[0].require_int]
    args.extend(
        ast.CallExpr.Arg(ast.NoneExpr(type=typ), name=name)
        for name, typ in zip(names, keywords[1].require_cls)
    )
    key = f"super.{lexical.realized_name()}.{attr}({fn[1].realized_name()},{fn[2].realized_name()})"
    identifier = ctx.cache.thunk_ids.setdefault(key, len(ctx.cache.thunk_ids) + 1)
    ctx.cache.super_calls[identifier] = fn
    for base in utils.get_mro(ctx, lexical)[1:]:
        infer.realize(ctx, base)
        args[0].value.type = base
        methods = utils.matching_methods(
            ctx, base.require_cls, utils.find_method(ctx, base.require_cls, attr), args
        )
        if not methods:
            continue
        call = ast.CallExpr(
            ast.DotExpr(ast.IdExpr(base.realized_name()), attr),
            [
                ast.CallExpr(
                    ast.IdExpr(ast.types.mangle(cls=Stdlib.Type, func="_force_cast")),
                    [ast.DotExpr(ast.IdExpr("self"), "_obj"), ast.IdExpr(base.realized_name())],
                ),
                ast.StarExpr(ast.IdExpr("args")),
                ast.KeywordStarExpr(ast.IdExpr("kwargs")),
            ],
        )
        call.set(ast.Attr.ExprVirtual, identifier)
        return ast.SuiteStmt(ast.ReturnStmt(expr=call))
    raise TypecheckError(ctx.info, f"super has no matching method '{attr}'")


def transform_static_platform(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform staticlen method to a static integer expression. This method supports
    only static strings and tuple types.
    """
    import sys

    assert expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.String
    platform = sys.platform
    if platform not in {"win32", "linux", "darwin"}:
        platform = (
            "unix"
            if any(platform.startswith(p) for p in ("freebsd", "openbsd", "netbsd", "aix"))
            else ""
        )
    if not platform:
        raise TypecheckError(expr, "unsupported platform")
    return self.visit_expr(ast.StringExpr(platform))


def transform_static_contains(self: TypeVisitor, expr: ast.CallExpr) -> ast.Expr:
    """
    Transform static.contains method for literal strings.
    """
    assert expr.type and expr.expr.type
    if unbound := expr.type.unbound:
        unbound._static_kind = ast.types.Type.Behaviour.Bool
    fn = expr.expr.type.require_func
    text = utils.extract_func_generic(fn, 0).require_str
    pattern = utils.extract_func_generic(fn, 1).require_str
    return self.visit_expr(ast.BoolExpr(pattern in text))


def populate_static_tuple_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: List[str]
) -> List[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")

    assert isinstance(iterator.items[0].value, ast.CallExpr)
    call = cast(ast.CallExpr, iterator.items[0].value)
    block: List[ast.Stmt] = []
    for arg in call:
        arg_expr = self.visit_expr(arg.value.clone(clean=True))
        assert arg_expr.type
        static = arg_expr.type.literal
        type_expr: ast.Expr | None = None
        if static:
            type_expr = ast.IdExpr(Codon.unwrap(static).static_kind.literal_name())
        block.append(ast.AssignStmt(ast.IdExpr(vars[0]), rhs=arg_expr, type_expr=type_expr))
    return block


def populate_simple_static_range_loop(iterator: ast.CallExpr, vars: List[str]) -> List[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")

    fn_expr = iterator.expr
    assert fn_expr.type
    end = utils.extract_func_generic(fn_expr.type).require_int
    if end > cache.MAX_STATIC_ITER:
        raise TypecheckError(
            iterator,
            f"static.range too large (expected 0..{cache.MAX_STATIC_ITER}, got instead {end})",
        )

    block: List[ast.Stmt] = []
    for value in range(end):
        block.append(
            ast.AssignStmt(
                ast.IdExpr(vars[0]),
                rhs=ast.IntExpr(value),
                type_expr=ast.IdExpr(Stdlib.LiteralInt),
            )
        )
    return block


def populate_static_range_loop(iterator: ast.CallExpr, vars: List[str]) -> List[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")
    fn_expr = iterator.expr
    assert fn_expr.type

    start = utils.extract_func_generic(fn_expr.type, 0).require_int
    end = utils.extract_func_generic(fn_expr.type, 1).require_int
    step = utils.extract_func_generic(fn_expr.type, 2).require_int
    iter_count = abs(start - end) // abs(step)
    if iter_count > cache.MAX_STATIC_ITER:
        raise TypecheckError(
            iterator,
            f"static.range too large (expected 0..{cache.MAX_STATIC_ITER}, "
            f"got instead {iter_count})",
        )

    value = start
    block: List[ast.Stmt] = []
    while value < end if step > 0 else value > end:
        block.append(
            ast.AssignStmt(
                ast.IdExpr(vars[0]),
                ast.IntExpr(value),
                type_expr=ast.IdExpr(Stdlib.LiteralInt),
            )
        )
        value += step
    return block


def populate_static_fn_overloads_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: List[str]
) -> List[ast.Stmt]:
    if len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")
    fn_expr = iterator.expr
    assert fn_expr.type

    obj_type = utils.extract_func_generic(fn_expr.type, 0).require_cls
    name = utils.extract_func_generic(fn_expr.type, 1).require_str

    overloads: List[str] = []
    if obj_type == ast.types.Stdlib.NoneType:
        assert self.ctx.cache.type_ctx
        if value := self.ctx.cache.type_ctx.get(name):
            assert value.func
            overloads = utils.get_overloads(
                self.ctx, utils.get_root_name(self.ctx, Codon.unwrap(value.func))
            )
    else:
        cls_data = utils.get_class(self.ctx, obj_type)
        assert cls_data
        if method_root := cls_data.methods.get(name):
            overloads = utils.get_overloads(self.ctx, Codon.unwrap(method_root))

    block: List[ast.Stmt] = []
    for method in reversed(overloads):
        fn_data = utils.get_function(self.ctx, method)
        assert fn_data and fn_data.ast
        if utils.is_dispatch(method) or fn_data is None or fn_data.type is None:
            continue
        if utils.is_heterogenous(self.ctx, obj_type):
            if fn_data.ast.has(ast.Attr.AutoGenerated) and (
                fn_data.ast.name.endswith(".__iter__:0")
                or fn_data.ast.name.endswith(".__getitem__:0")
            ):
                # ignore __getitem__ and other heterogenuous methods
                continue
        val_expr: ast.Expr = ast.IdExpr(method)
        if obj_type != ast.types.Stdlib.NoneType and any(
            utils.get_unmangled_name(self.ctx, g.name) == "Self"
            for g in Codon.unwrap(fn_data.type).func_generics
        ):
            self_t = utils.get_self_type(self.ctx, obj_type)
            assert self_t
            val_expr = ast.CallExpr(
                val_expr,
                [
                    ast.CallExpr.Arg(ast.IdExpr(Codon.unwrap(self_t).realized_name()), name="Self"),
                    ast.CallExpr.Arg(ast.EllipsisExpr(ast.EllipsisExpr.Kind.Partial)),
                ],
            )
        block.append(ast.AssignStmt(ast.IdExpr(vars[0]), rhs=val_expr))
    return block


def populate_static_enumerate_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: List[str]
) -> List[ast.Stmt]:
    if len(vars) != 2:
        raise TypecheckError(iterator, "expected two items")
    fn_expr = iterator.expr
    assert fn_expr.type
    tuple_type_opt = fn_expr.type.require_cls[0].cls

    block: List[ast.Stmt] = []
    if tuple_type_opt and Codon.unwrap(tuple_type_opt).is_tuple:
        fields = utils.get_class_fields(self.ctx, Codon.unwrap(tuple_type_opt))
        for idx in range(len(fields)):
            block.append(
                ast.SuiteStmt(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    ),
                    ast.AssignStmt(
                        ast.IdExpr(vars[1]),
                        rhs=ast.IndexExpr(iterator.items[0].value.clone(), ast.IntExpr(idx)),
                    ),
                )
            )
    else:
        raise TypecheckError(iterator, "static.enumerate needs a tuple")
    return block


def populate_static_vars_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: List[str]
) -> List[ast.Stmt]:
    fn_expr = iterator.expr
    assert fn_expr.type

    with_idx = utils.extract_func_generic(fn_expr.type).require_bool
    if not with_idx and len(vars) != 2:
        raise TypecheckError(iterator, "expected two items")
    if with_idx and len(vars) != 3:
        raise TypecheckError(iterator, "expected three items")

    obj_type = fn_expr.type.require_cls[0].require_cls
    idx = 0
    block: List[ast.Stmt] = []
    if obj_type == ast.types.Stdlib.TypeWrap:
        cls_data = utils.get_class(self.ctx, utils.extract_class_type(self.ctx, obj_type[0]))
        assert cls_data
        for field_name, field_var in sorted(cls_data.class_vars.items(), key=lambda x: x[0]):
            stmts: List[ast.Stmt] = []
            if with_idx:
                stmts.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]),
                    rhs=ast.StringExpr(field_name),
                    type_expr=ast.IdExpr(Stdlib.LiteralStr),
                )
            )
            stmts.append(
                ast.AssignStmt(ast.IdExpr(vars[int(with_idx) + 1]), rhs=ast.IdExpr(field_var))
            )
            block.append(ast.SuiteStmt(stmts))
            idx += 1
    else:
        for field in utils.get_class_fields(self.ctx, obj_type):
            stmts2: List[ast.Stmt] = []
            if with_idx:
                stmts2.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts2.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]),
                    rhs=ast.StringExpr(field.name),
                    type_expr=ast.IdExpr(Stdlib.LiteralStr),
                )
            )
            stmts2.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx) + 1]),
                    rhs=ast.DotExpr(
                        cast(ast.Expr, iterator.items[0].value.clone()), member=field.name
                    ),
                )
            )
            block.append(ast.SuiteStmt(stmts2))
            idx += 1
    return block


def populate_static_var_types_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: List[str]
) -> List[ast.Stmt]:
    fn_expr = iterator.expr
    assert fn_expr.type

    realized_opt = infer.realize(self.ctx, utils.extract_func_generic(fn_expr.type, 0))
    with_idx = utils.extract_func_generic(fn_expr.type, 1).require_bool
    if not with_idx and len(vars) != 1:
        raise TypecheckError(iterator, "expected one item")
    if with_idx and len(vars) != 2:
        raise TypecheckError(iterator, "expected two items")
    assert realized_opt, (
        "vars_types expects a realizable type, got "
        f"'{utils.extract_func_generic(fn_expr.type, 0)}' instead"
    )
    realized = Codon.unwrap(realized_opt)

    block: List[ast.Stmt] = []
    if union := realized.union:
        for idx, union_type in enumerate(Codon.unwrap(union).get_realization_types()):
            stmts: List[ast.Stmt] = []
            if with_idx:
                stmts.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts.append(
                ast.AssignStmt(ast.IdExpr(vars[1]), rhs=ast.IdExpr(union_type.realized_name()))
            )
            block.append(ast.SuiteStmt(stmts))
    else:
        realized_cls = realized.require_cls
        for field_idx, field in enumerate(utils.get_class_fields(self.ctx, realized_cls)):
            field_type_opt = infer.realize(
                self.ctx, utils.instantiate(self.ctx, field.type, realized_cls)
            )
            assert field_type_opt is not None, f"cannot realize '{field.type!r}'"
            field_type = Codon.unwrap(field_type_opt)
            stmts2: List[ast.Stmt] = []
            if with_idx:
                stmts2.append(
                    ast.AssignStmt(
                        ast.IdExpr(vars[0]),
                        rhs=ast.IntExpr(field_idx),
                        type_expr=ast.IdExpr(Stdlib.LiteralInt),
                    )
                )
            stmts2.append(
                ast.AssignStmt(
                    ast.IdExpr(vars[int(with_idx)]), rhs=ast.IdExpr(field_type.realized_name())
                )
            )
            block.append(ast.SuiteStmt(stmts2))
    return block


def populate_static_methods_loop(
    self: TypeVisitor, iterator: ast.CallExpr, vars: List[str]
) -> List[ast.Stmt]:
    fn_expr = iterator.expr
    assert fn_expr.type

    realized_opt = infer.realize(self.ctx, utils.extract_func_generic(fn_expr.type, 0))
    assert realized_opt, (
        "methods expects a realizable type, got "
        f"'{utils.extract_func_generic(fn_expr.type, 0)}' instead"
    )
    realized = Codon.unwrap(realized_opt)
    if realized == ast.types.Stdlib.TypeWrap:
        realized = realized.require_cls[0]
    realized_cls = realized.require_cls
    cls_data = utils.get_class(self.ctx, realized_cls)
    assert cls_data
    block: List[ast.Stmt] = []
    for method_name in sorted(cls_data.methods):
        block.append(
            ast.SuiteStmt(
                ast.AssignStmt(
                    ast.IdExpr(vars[0]),
                    rhs=ast.StringExpr(method_name),
                    type_expr=ast.IdExpr(Stdlib.LiteralStr),
                )
            )
        )
    return block


def populate_static_heterogenous_tuple_loop(
    self: TypeVisitor, iterator: ast.Expr, vars: List[str]
) -> Tuple[ast.Stmt | None, List[ast.Stmt]]:
    tuple_var = ""
    preamble: ast.Stmt | None = None
    if not isinstance(iterator, ast.IdExpr):
        tuple_var = utils.get_temporary_var(self.ctx, "tuple")
        preamble = ast.AssignStmt(ast.IdExpr(tuple_var), rhs=iterator)
    else:
        tuple_var = cast(ast.IdExpr, iterator).value

    block: List[ast.Stmt] = []
    assert iterator.cls
    for idx in range(len(Codon.unwrap(iterator.cls))):
        suite = ast.SuiteStmt()
        if len(vars) > 1:
            for var_idx, var in enumerate(vars):
                suite.add(
                    ast.AssignStmt(
                        ast.IdExpr(var),
                        rhs=ast.IndexExpr(
                            ast.IndexExpr(ast.IdExpr(tuple_var), index=ast.IntExpr(idx)),
                            index=ast.IntExpr(var_idx),
                        ),
                    )
                )
        else:
            suite.add(
                ast.AssignStmt(
                    ast.IdExpr(vars[0]),
                    rhs=ast.IndexExpr(ast.IdExpr(tuple_var), index=ast.IntExpr(idx)),
                )
            )
        block.append(suite)
    return preamble, block
