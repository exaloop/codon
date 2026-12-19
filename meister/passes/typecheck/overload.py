# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>


from dataclasses import dataclass
from typing import cast

from ... import ast
from ...bridge import Codon
from ...error import TypecheckError
from . import coerce, infer, utils
from .classes import generate_tuple
from .ctx import TypeContext


@dataclass(init=False)
class PartialCallData:
    """Holds partial call information for a CallExpr."""

    # Unpacking side effects.
    empty_expansions: list[tuple[int, ast.Expr]]
    # true if the call is partial
    is_partial: bool = False
    # set if calling a partial type itself
    var: str = ""
    # mask of known arguments
    known: list[ast.types.Class.Flag]
    # partial *args/**kwargs expressions
    args: ast.Expr | None = None
    kw_args: ast.Expr | None = None

    def __init__(self):
        self.empty_expansions = []
        self.is_partial = False
        self.var = ""
        self.known = []
        self.args = None
        self.kw_args = None


def best_method(
    ctx: TypeContext, typ: ast.types.Class, member: str, args
) -> ast.types.Function | None:
    """
    Select the best method indicated of an object that matches the given argument
    types. See @c findMatchingMethods for details.
    """
    call_args: list[ast.CallExpr.Arg] = []
    for arg in args:
        if arg is None:
            call_args.append(ast.CallExpr.Arg(value=ast.NoneExpr()))
        else:
            a = Codon.unwrap(arg)
            if isinstance(a, ast.types.Type):
                # dummy expression
                call_args.append(ast.CallExpr.Arg(value=ast.NoneExpr(type=a)))
            elif isinstance(a, ast.Expr):
                call_args.append(ast.CallExpr.Arg(value=a))
            elif isinstance(a, tuple):
                # dummy expression
                call_args.append(ast.CallExpr.Arg(name=a[0], value=ast.NoneExpr(type=a[1])))
    methods = utils.find_method(ctx, typ, member)
    if matches := matching_methods(ctx, typ, methods, call_args):
        return matches[0]
    return None


def matching_methods(
    ctx: TypeContext,
    typ: ast.types.Class | None,
    methods: list[ast.types.Function],
    args: list[ast.CallExpr.Arg],
    partial: ast.types.Class | None = None,
) -> list[ast.types.Function]:
    """
    Select the best method among the provided methods given the list of arguments.
    See @c reorderNamedArgs for details.
    """

    # Pick the last method that accepts the given arguments.
    results: list[ast.types.Function] = []
    pending_literals = any(isinstance(arg.value, ast.DictExpr) for arg in args)
    fixed = [True] * len(args) if pending_literals else []
    for method in methods:
        if not method:
            continue  # avoid overloads that have not been seen yet
        # Captured/partial arguments need the full reorder path. Other calls can
        # reject impossible shapes before allocating a type
        if not partial and not (typ and typ.partial) and not accepts_call_shape(ctx, method, args):
            continue
        fn = utils.instantiate(ctx, method, typ).func
        candidate_fixed: list[bool] | None = [] if pending_literals else None
        if (
            fn is not None
            and match_callable(
                ctx,
                fn,
                args,
                captured=partial,
                instantiated=True,
                fixed_literals=candidate_fixed,
            )
            >= 0
        ):
            results.append(method)
            if candidate_fixed is not None:
                for index in range(len(fixed)):
                    fixed[index] = fixed[index] and index < len(candidate_fixed) and candidate_fixed[index]
    # Ordinary dict interpretation wins if any viable overload accepts it.
    # Keep only the representation hint; parameter binding does the expansion.
    for index, arg in enumerate(args):
        if isinstance(arg.value, ast.DictExpr) and (len(results) != 1 or fixed[index]):
            arg.value.expected_type = utils.get_stdlib_type(
                ctx,
                ast.types.Stdlib.FixedDict if results and fixed[index] else ast.types.Stdlib.Dict,
            )
    return results


def get_partial_arg_types(
    fn: ast.types.Function, partial: ast.types.Class | None
) -> list[ast.types.Type | None]:
    """
    Types captured by a partial, indexed by AST parameter (including generics).
    The trailing *args tuple is separate from the fixed captured arguments.
    """
    result: list[ast.types.Type | None] = [None for _ in range(len(fn.ast.items))]
    if partial:
        captured = iter(partial[1].require_cls)
        for idx, flag in enumerate(partial.partial_mask):
            if fn.ast.items[idx].is_value() and flag in {
                ast.types.Class.Flag.Included,
                ast.types.Class.Flag.Default,
            }:
                result[idx] = next(captured)
    return result


def get_call_default(ctx, param):
    """An unannotated None default participates in optional inference at calls."""
    from . import TypeVisitor

    assert param.default is not None
    node: ast.Expr = (
        ast.CallExpr(
            ast.InstantiateExpr(
                ast.IdExpr(ast.types.Stdlib.Optional),
                [cast(ast.Expr, ast.IdExpr(ast.types.Stdlib.NoneType))],
            )
        )
        if isinstance(param.default, ast.NoneExpr) and not param.type
        else param.default.clone(clean=True)
    )
    return TypeVisitor(ctx).visit_expr(node)


def get_call_arg_type(ctx, fn, param_idx, value_idx, actual):
    expected = fn[value_idx]
    # Calls and callable constraints must select the same concrete union member.
    if (union := expected.union) and union.can_realize():
        signature = utils.get_function(ctx, fn.func_name).type
        from ..scope import Bindings

        # Check if there is a binding for this name to safeguard against cases
        # where specialized arg is being reassigned to another type within union
        bindings = fn.ast.get(ast.Attr.Bindings, Bindings)
        binding = (
            bindings.bindings.get(
                utils.get_unmangled_name(ctx, fn.ast.items[param_idx].get_name_with_stars()[1])
            )
            if bindings
            else None
        )
        # Handle union specialization
        if (
            actual.can_realize()
            and signature[value_idx].union
            and (not binding or (binding.count == 1 and not binding.is_nonlocal))
            and not fn.ast.has(ast.Attr.LLVM)
            and not fn.ast.has(ast.Attr.C)
        ):
            for member in union.get_realization_types():
                if member.unify(actual, None) >= 0:
                    return actual
    return expected


_callable_probes: list[ast.types.Type.UnifyContext] = []


def can_call(
    ctx: TypeContext,
    fn: ast.types.Type,
    args: list[ast.CallExpr.Arg],
    partial: ast.types.Class | None = None,
    preserve_unions: list[bool] | None = None,
    undo: ast.types.Type.UnifyContext | None = None,
    probing: bool = False,
    fixed_dict_args: list[bool] | None = None,
) -> int:
    """
    Match the same slots, coercions and defaults as a real call.

    Match the same parameter slots as callReorderArguments(), applying the same
    argument coercions as typecheckCallArgs().
    Probes avoid transformations/instantiations.
    preserveUnions is indexed by supplied arguments, not reordered parameters.
    """
    from . import TypeVisitor

    if undo is None:
        return match_callable(
            ctx,
            fn,
            args,
            captured=partial,
            preserve_unions=preserve_unions,
            fixed_literals=fixed_dict_args,
        )
    if fixed_dict_args is not None:
        fixed_dict_args[:] = [False] * len(args)

    fn_u = fn.require_func

    def argument_type(index, expected):
        value = args[index].value
        if isinstance(value, ast.DictExpr):
            literal_type = value.expected_type or expected
            fixed = literal_type == ast.types.Stdlib.FixedDict
            if fixed_dict_args is not None:
                fixed_dict_args[index] = fixed
            return utils.instantiate(
                ctx,
                utils.get_stdlib_type(
                    ctx, ast.types.Stdlib.FixedDict if fixed else ast.types.Stdlib.Dict
                ),
            )
        return value.type

    if preserve_unions is not None:
        preserve_unions[:] = [False] * len(args)
    captured = get_partial_arg_types(fn_u, partial)
    known = partial.partial_mask if partial else []
    non_inferrable = fn_u.ast.get_non_inferrable_generics()
    try:
        score, (star, kwstar, slots, is_partial) = reorder_named_args(ctx, fn_u, args, known)
    except ReorderError:
        return -1
    except TypecheckError:
        return -1

    visitor = TypeVisitor(ctx)
    with utils.with_class_generics(ctx, fn_u, func=True):
        provided = vi = gi = 0
        replacements: list[ast.types.Type | None] = [None for _ in range(len(fn_u))]

        def wrap(actual, expected):
            _, wrapped, _, has_wrapper = coerce.can_wrap_expr(ctx, actual, expected, fn_u)
            if not has_wrapper and expected.is_runtime:
                # special case: @no_argument_wrap prevents needed static wrapping
                wrapped = utils.get_underlying_static_type(ctx, actual)
            wrapped = wrapped or actual
            if wrapped.unify(expected, undo) < 0:
                return None
            return expected if expected.cls else wrapped

        for si, slot in enumerate(slots):
            param = fn_u.ast.items[si]
            if param.is_generic():
                expected = utils.extract_func_generic(fn_u, gi)
                gi += 1
                if slot:
                    value = args[slot[0]].value
                    if (expected.is_runtime and not utils.is_type_expr(value)) or (
                        not expected.is_runtime and value.type.is_runtime
                    ):
                        return -1
                    if utils.extract_type(ctx, value).unify(expected, undo) < 0:
                        return -1
                    provided += 1
                elif (
                    not is_partial
                    and expected.unbound
                    and param.name in non_inferrable
                    and not param.default
                ):
                    return -1
                continue
            expected = fn_u[vi]
            vi += 1
            actual: ast.types.Type | None = None
            if si in {star, kwstar}:
                values: list[ast.types.Type] = []
                names: list[str] = []
                supplied = {args[index].name for index in slot}
                if partial and si == star:
                    values.extend(partial[1].require_cls.generics[-1].type.require_cls)
                elif partial and si == kwstar:
                    kwargs = partial[2].require_cls
                    keys = ctx.cache.generated_tuple_names[kwargs[0].require_int]
                    for key, value in zip(keys, kwargs[1].require_cls):
                        if key not in supplied:
                            names.append(key)
                            values.append(value)
                literal_tuple = si == star and utils.is_literal_tuple_param(ctx, param)
                annotation = (
                    utils.extract_type(ctx, visitor.visit_expr(param.type.clone()))
                    if param.type and not literal_tuple
                    else None
                )
                for index in slot:
                    arg_t = argument_type(index, annotation)
                    assert arg_t is not None
                    values.append(arg_t)
                    if si == kwstar:
                        names.append(args[index].name)
                if annotation is not None:
                    # Typed variadics coerce each element before building their tuple.
                    for index, value in enumerate(values):
                        converted = wrap(value, annotation)
                        if converted is None:
                            return -1
                        values[index] = converted
                actual = (
                    utils.make_literal_tuple_type(ctx, values)
                    if literal_tuple
                    else utils.instantiate(ctx, generate_tuple(ctx, len(values)), values)
                )
                if si == kwstar:
                    from .classes import generate_kw_id

                    identifier = ast.types.IntLiteral(
                        generate_kw_id(visitor, names), cache=ctx.cache
                    )
                    actual = utils.instantiate(
                        ctx,
                        utils.get_stdlib_type(ctx, ast.types.Stdlib.FixedDict),
                        [identifier, actual],
                    )
            elif slot:
                index = slot[0]
                actual = argument_type(index, expected)
                if (
                    preserve_unions is not None
                    and actual is not None
                    and actual.union
                    and expected.union
                    and actual.unify(expected, None) >= 0
                ):
                    preserve_unions[index] = True
            elif captured[si]:
                actual = captured[si]
            elif not probing and param.default:
                actual = get_call_default(ctx, param).type
            elif not probing and param.name.startswith("$"):
                actual = visitor.visit_expr(
                    ast.IdExpr(utils.get_unmangled_name(ctx, param.name)[1:])
                ).type
            if actual is None:
                continue
            selected = get_call_arg_type(
                ctx, fn_u, si, vi - 1, utils.get_underlying_static_type(ctx, actual)
            )
            if not wrap(actual, selected):
                return -1
            if not probing and selected is not expected:
                # The signature is private; preserve the call's union specialization.
                replacements[vi - 1] = selected
                if not fn_u.ast.ret and fn_u.ret_type.can_realize():
                    fn_u.generics[1].type = utils.instantiate(
                        ctx, utils.get_function(ctx, fn_u.func_name).type.ret_type
                    )
        if any(replacements):
            fn_u.replace_arg_types(replacements)
        # Defaults are applied after argument inference, just as at real calls.
        if not probing and not is_partial:
            gi = 0
            for si, slot in enumerate(slots):
                param = fn_u.ast.items[si]
                if param.is_generic():
                    expected = utils.extract_func_generic(fn_u, gi)
                    gi += 1
                    if expected.unbound and param.default:
                        default = visitor.visit_expr(param.default.clone(clean=True))
                        if utils.extract_type(ctx, default).unify(expected, undo) < 0:
                            return -1
        return score + int(provided == len(fn_u.func_generics))


def match_callable(
    ctx: TypeContext,
    typ: ast.types.Type,
    args: list[ast.CallExpr.Arg],
    return_type: ast.types.Type | None = None,
    undo: ast.types.Type.UnifyContext | None = None,
    captured: ast.types.Class | None = None,
    preserve_unions: list[bool] | None = None,
    instantiated: bool = False,
    fixed_literals: list[bool] | None = None,
) -> int:
    """
    Shared entry for CallableTrait, Callable adapters, and static call probes.
    """
    changes = undo if undo is not None else ast.types.Type.UnifyContext()
    if undo is None:
        _callable_probes.append(changes)
    # Nested CallableTrait::unify calls carry the journal, but no matching options.
    # Keep their probe mode here, without adding state to Unification or the context.
    probing = undo is None or any(journal is changes for journal in _callable_probes)
    # Overload candidates are already private instantiations with receiver
    # generics bound. The probe journal still undoes any argument bindings.
    try:
        cls = typ.cls
        if not cls or (
            cls != ast.types.Stdlib.Function
            and not cls.partial
            and cls != ast.types.Stdlib.TypeWrap
        ):
            return -1
        part = captured or cls.partial
        fn = None
        if cls.partial:
            fn = utils.instantiate(ctx, cls.partial_func.generalize(0)).func
        elif cls == ast.types.Stdlib.TypeWrap:
            methods = utils.find_method(ctx, cls, "__call_no_self__")
            if not methods:
                return -1
            fn = utils.instantiate(ctx, methods[0], cls).func
        elif cls.func:
            fn = cls.func if instantiated else utils.instantiate(ctx, cls).func
        if fn is not None:
            score = can_call(
                ctx, fn, args, part, preserve_unions, changes, probing, fixed_literals
            )
            if score < 0:
                return -1
            if not probing and return_type and fn.can_realize():
                realized = infer.realize(ctx, fn)
                if not realized or fn.ret_type.unify(realized.require_func.ret_type, changes) < 0:
                    return -1
            return score if not return_type or return_type.unify(fn.ret_type, changes) >= 0 else -1
        parameters = cls[0].require_cls
        # Function pointers have a fixed ABI and no AST parameters/defaults to reorder.
        if len(parameters) != len(args):
            return -1
        for arg, expected in zip(args, parameters):
            if arg.name or arg.value.type.unify(expected, changes) < 0:
                return -1
        return 1 if not return_type or return_type.unify(cls[1], changes) >= 0 else -1
    finally:
        if undo is None:
            _callable_probes.pop()
            changes.undo()


class ReorderError(ast.NodeError):
    pass


def reorder_named_args(
    ctx: TypeContext,
    fn: ast.types.Function,
    args: list[ast.CallExpr.Arg],
    known: list[ast.types.Class.Flag],
):
    """
    Reorders a given vector or named args (consisting of names and the
        corresponding types) according to the signature of a given function.
        Returns the reordered vector and an associated reordering score (missing
        default args' score is half of the present args).
        Score is -1 if the given args cannot be reordered.
        @param known Bitmask that indicated if an arg is already provided
        (partial function) or not.

        See https://docs.python.org/3.6/reference/expressions.html#calls for details.
        Final score:
        - +1 for each matched arg
        -  0 for *args/**kwargs/default args
        - -1 for failed match
        0. Find *args and **kwargs
        True if there is a trailing ellipsis (full partial: fn(all_args, ...))
        1. Assign positional args to slots
            Each slot contains a list of arg's indices
            keep the map---we need it sorted!
        2. Assign named args to slots
        3. Fill in *args, if present
        4. Fill in **kwargs, if present
        5. Fill in the default args
    """

    score = 0
    # Preserve argument ordering/scoring for ordinary calls and partials. Probe
    # callers leave onError empty, avoiding diagnostic construction on rejection.
    last_val = args[-1].value if args else None
    partial = bool(
        args
        and (not args[-1].name)
        and isinstance(last_val, ast.EllipsisExpr)
        and last_val.is_partial()
    )

    layout = fn.ast.call_layout
    assert layout, "function call layout was not initialized"
    star_idx, keyword_star_idx = layout.star, layout.kwstar
    score = layout.variadic_penalty

    slots: list[list[int]] = [[] for _ in fn.ast.items]
    extra: list[int] = []
    named_args: dict[str, int] = {}
    extra_named_args: dict[str, int] = {}
    slot_idx = 0
    assert not known or len(fn.ast.items) == len(known), "bad 'known' string"
    positional_args = args[:-1] if partial else args
    for arg_idx, arg in enumerate(positional_args):
        if not arg.name:
            while (
                known and slot_idx < len(slots) and known[slot_idx] == ast.types.Class.Flag.Included
            ):
                slot_idx += 1
            if slot_idx < layout.positional_limit:
                slots[slot_idx] = [arg_idx]
                slot_idx += 1
            else:
                extra.append(arg_idx)
        else:
            # same last-value behavior as the original map
            named_args[arg.name] = arg_idx
    score += 2 * (len(slots) - len(fn.func_generics))
    for variadic_idx in [
        max(star_idx, keyword_star_idx),
        min(star_idx, keyword_star_idx),
    ]:
        if variadic_idx != -1 and slots[variadic_idx]:
            extra.insert(0, variadic_idx)
            slots[variadic_idx].clear()
    if named_args:
        slot_names: dict[str, int] = {}
        for name, idx in layout.keywords:
            if not known or known[idx] != ast.types.Class.Flag.Included:
                slot_names[name] = idx
        for name, arg_idx in named_args.items():
            if name not in slot_names:
                extra_named_args[name] = arg_idx
            elif not slots[slot_names[name]]:
                slots[slot_names[name]].append(arg_idx)
            else:
                value = args[arg_idx].value
                raise ReorderError(
                    value.info if value else ctx.info, f"keyword argument '{name}' repeated"
                )
    if extra and star_idx == -1:
        raise ReorderError(
            ctx.info,
            f"{utils.get_user_facing_name(ctx, fn.func_name)}() takes {layout.positional_limit} arguments "
            f"({len(args) - int(partial)} given)",
        )
    if star_idx != -1:
        slots[star_idx] = extra
    if extra_named_args and keyword_star_idx == -1:
        invalid_name = next(iter(extra_named_args))
        value = args[extra_named_args[invalid_name]].value
        raise ReorderError(
            value.info if value else ctx.info,
            f"'{next(iter(extra_named_args))}' is an invalid keyword argument for {utils.get_user_facing_name(ctx, fn.func_name)}()",
        )
    if keyword_star_idx != -1:
        for name in extra_named_args:
            slots[keyword_star_idx].append(extra_named_args[name])
    for idx, param in enumerate(fn.ast.items):
        if not slots[idx] and idx not in (star_idx, keyword_star_idx):
            if layout.optional[idx] or (
                param.is_value() and known and known[idx] == ast.types.Class.Flag.Included
            ):
                score -= 2
            elif not partial and param.is_value():
                _, missing_name = param.get_name_with_stars()
                raise ReorderError(
                    ctx.info,
                    f"{utils.get_unmangled_name(ctx, fn.func_name)}() missing 1 required "
                    f"{'keyword-only' if param.kind is ast.Param.Kind.KeywordOnly else 'positional'} argument: "
                    f"'{utils.get_unmangled_name(ctx, missing_name)}'",
                )
    return score, (star_idx, keyword_star_idx, slots, partial)
    # done_score = on_done(star_idx, keyword_star_idx, slots, partial)
    # return score + done_score if done_score != -1 else -1


def accepts_call_shape(
    ctx: TypeContext, fn: ast.types.Function, args: list[ast.CallExpr.Arg]
) -> bool:
    """Reject impossible arities before allocating a speculative instantiation."""
    # Ellipsis/captured calls have additional slot rules. Leave them to the
    # existing full matcher, without making a speculative arity decision here.
    if any(isinstance(arg.value, ast.EllipsisExpr) for arg in args):
        return True
    layout = fn.ast.call_layout
    assert layout, "function call layout was not initialized"
    positional = sum(int(not arg.name) for arg in args)
    if positional > layout.positional_limit and layout.star == -1:
        return False
    named_slots: list[int] = []
    for arg in args:
        if not arg.name:
            continue
        slot = -1
        # TODO: replace with next as before
        for name, idx in reversed(layout.keywords):
            if name == arg.name:
                slot = idx
                break
        if slot == -1:
            if layout.kwstar == -1:
                return False
        else:
            if slot < min(positional, layout.positional_limit):
                return False
            named_slots.append(slot)
    return all(slot < positional or slot in named_slots for slot in layout.required_values)


