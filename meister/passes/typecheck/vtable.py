# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from ... import ast, cache
from ...ast.types import Stdlib
from ...bridge import CODON
from ...error import TypecheckError
from . import infer, utils
from . import overload as tc_overload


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
        return any(parent.unify(base, None) >= 0 for parent in utils.get_mro(ctx, cls))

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
        params: list[ast.Param] = []
        args: list[ast.CallExpr.Arg] = []
        placeholders: list[ast.Expr] = []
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
        assert isinstance(call, ast.CallExpr)
        return call.expr.type.require_func

    def virtual_arguments(signature, receiver):
        args: list[ast.CallExpr.Arg] = []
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
        owner_class: ast.types.Class,
        receiver: ast.types.Class,
        member: str,
        args: list[ast.CallExpr.Arg],
    ) -> ast.types.Function | None:
        methods = tc_overload.matching_methods(
            ctx, receiver, utils.find_method(ctx, owner_class, member), args
        )
        for method in methods:
            if method.ast.get(ast.Attr.ParentClass, str) == owner_class.name:
                return method
        return None

    def realize_target(
        target: ast.types.Function,
        args: list[ast.CallExpr.Arg],
        bound: ast.types.Type | None = None,
    ) -> ast.types.Function:
        request = ast.CallExpr(ast.IdExpr(target.func_name, type=bound), args)
        request.set(ast.Attr.Internal)
        call = visitor.visit_expr(request)
        assert isinstance(call, ast.CallExpr)
        assert infer.realize(ctx, call.type), "cannot realize dispatch return type"
        resolved = call.expr.type.require_func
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
                    if not tc_overload.accepts_call_shape(ctx, target, arguments):
                        continue
                    bound = utils.instantiate(ctx, target, receiver)
                    inherited = target.func_name == method.func_name
                    has_self = False
                    for i, generic in enumerate(bound.func_generics):
                        if utils.get_unmangled_name(ctx, generic.name) == "Self":
                            has_self = True
                        elif inherited:
                            utils.unify(ctx, generic.type, method.func_generics[i].type)
                    if tc_overload.match_callable(ctx, bound, arguments, instantiated=True) < 0:
                        continue
                    # Keep the lexical owner while specializing Self for the runtime receiver.
                    resolved = method if inherited and not has_self else realize_target(target, arguments, bound)
                    break
                if resolved is None:
                    raise TypecheckError(
                        method.ast, f"no compatible virtual implementation of {base}.{member} for {receiver}",
                    )
            adapted = adapt_target(method, receiver, resolved)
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
                runtime_receiver = realization.type
                for candidate in mro[anchor + 1 :]:
                    owner_class = candidate.require_cls
                    args = super_arguments(signature, runtime_receiver)
                    target = find_target(owner_class, runtime_receiver, member, args)
                    if target is not None:
                        resolved = realize_target(
                            target, args, utils.instantiate(ctx, target, runtime_receiver)
                        )
                        realization.vtable[identifier] = adapt_target(
                            ctx.cache.super_call_signatures[identifier], runtime_receiver, resolved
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
                classes.check_field_initialization(ctx, realization.type, realization.ast)


def realize_value_methods(ctx, visitor):
    requests = []
    pointer = None
    for owner, method, adapter, fallback in [
        ("Any", "__hash__", "_hash_value", "_unsupported_hash"),
        ("Any", "__eq__", "_equal_values", "_unsupported_equal"),
        ("TypeInfo", "value_dict", "_dict_value", ""),
        ("Any", "__deepcopy__", "_deepcopy_value", "_unsupported_deepcopy"),
    ]:
        fn = utils.get_function(ctx, ast.types.mangle(cls=owner, func=method))
        if fn and fn.realizations:
            if pointer is None:
                pointer = utils.get_class_field_types(ctx, utils.get_stdlib_type(ctx, Stdlib.Any))[0]
            arg_types = [pointer]
            if method == "__eq__":
                arg_types.append(pointer)
            elif method == "__deepcopy__":
                arg_types.append(next(iter(fn.realizations.values())).type[1])
            requests.append((adapter, arg_types, fallback))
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
        if handle.ast_type and (
            handle.ast_type == Stdlib.Any or handle.ast_type == Stdlib.UnrealizedType
        ):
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
        for member, arg_types, fallback in requests:
            if member == "_dict_value":
                root = utils.get_stdlib_type(ctx, ast.types.Stdlib.Dict)
                if not any(base.ast_type.require_cls.name == root.name for base in info.mro):
                    continue
            identifier = value_method_id(ctx, member)
            if identifier in info.methods:
                continue
            def realize_adapter(name):
                args = [ast.NoneExpr(type=typ, done=True) for typ in arg_types]
                args.append(ast.IdExpr(key))
                call = visitor.visit_expr(
                    ast.CallExpr(ast.IdExpr(ast.types.mangle(cls="TypeInfo", func=name)), args)
                )
                fn = call.expr.type.func if isinstance(call, ast.CallExpr) and call.expr.type else None
                if fn is not None and infer.realize(ctx, fn):
                    data = utils.get_function(ctx, fn)
                    if data is not None and fn.realized_name() in data.realizations:
                        return fn
                raise TypecheckError(ctx.info, f"cannot realize value method '{name}'")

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
                    resolved = realize_adapter(member)
                except TypecheckError:
                    checkpoints.rollback()
                    for name, fn in ctx.cache.functions.items():
                        for real_key, real in list(fn.realizations.items()):
                            if not real.ir and (name, real_key) not in incomplete:
                                del fn.realizations[real_key]
                    if not fallback:
                        raise
                    resolved = realize_adapter(fallback)
            realization.value_methods[identifier] = resolved
            info.methods[identifier] = (
                utils.get_function(ctx, resolved).realizations[resolved.realized_name()].ir
            )
            added = True
    return added


