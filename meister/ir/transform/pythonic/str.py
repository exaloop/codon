# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

from dataclasses import dataclass, field

from ... import (
    AssignInstr, AwaitInstr, BodiedFunc, CallInstr, ForFlow, ImperativeForFlow,
    PipelineFlow, ReturnInstr, TryCatchFlow, Value, Var, VarValue, WhileFlow,
    YieldInInstr, YieldInstr, cast,
)
from ...attribute import KeyValueAttribute
from ...dsl import CustomFlow, CustomInstr
from ...util.cloning import CloneVisitor
from ...util.irtools import call, get_func, get_return_type, make_tuple
from ...util.operator import Operator
from ..pass_ import OperatorPass, Pass


def inspect_addition(value, accepts, args):
    if not accepts(value):
        return False
    if inner := cast(CallInstr, value):
        fn = get_func(inner.callee)
        if (
            fn and fn.unmangled_name == "__add__" and len(inner.args) == 2
            and all(accepts(arg) for arg in inner)
        ):
            return all(inspect_addition(arg, accepts, args) for arg in inner)
    args.append(value)
    return True


class StrAdditionOptimization(OperatorPass):
    """C++: codon/cir/transform/pythonic/str.cpp."""

    KEY = "core-pythonic-str-addition-opt"

    def handle_CallInstr(self, value):
        fn = get_func(value.callee)
        if not fn or fn.unmangled_name != "__add__":
            return
        module = value.module
        string = module.get_string_type()
        args = []
        if inspect_addition(value, lambda operand: operand.type.is_type(string), args) and len(args) > 2:
            clone = CloneVisitor(module)
            pieces = make_tuple([clone.clone(arg) for arg in args], module)
            replacement = module.get_or_realize_method(string, "cat", [pieces.type])
            assert replacement, f"could not find cat function [{value.info}]"
            value.replace_all(call(replacement, [pieces]))


def get_append(assignment, string_module):
    """Match a local accumulator update using the builtin string addition."""
    var = assignment.lhs
    string = assignment.module.get_string_type()
    if var.global_ or not var.type.is_type(string):
        return None
    addition = cast(CallInstr, assignment.rhs)
    fn = get_func(addition.callee) if addition else None
    if (
        not fn or len(addition.args) != 2 or fn.unmangled_name != "__add__"
        or not fn.parent_type or not fn.parent_type.is_type(string)
        or not addition.back().type.is_type(string)
    ):
        return None
    attrs = fn.get_attribute(KeyValueAttribute)
    if not string_module or not attrs or attrs.get(".module") != string_module:
        return None
    left = cast(VarValue, addition.front())
    return addition if left and left.var is var else None


class AppendDiscovery(Operator):
    """Find repeated concatenation before auditing the entire containing function."""

    string_module: str
    candidates: dict[BodiedFunc, set[Var]]

    def __init__(self, module):
        super().__init__()
        origin = module.cache.get_import_file("internal/types/str", "", True) if module.cache else None
        self.string_module = origin.path if origin else ""
        self.candidates = {}

    def handle_AssignInstr(self, assignment):
        fn = cast(BodiedFunc, self.get_parent_func())
        if (
            fn and not fn.async_ and get_append(assignment, self.string_module)
            and (
                self.find_last(ForFlow) or self.find_last(ImperativeForFlow)
                or self.find_last(WhileFlow)
            )
        ):
            self.candidates.setdefault(fn, set()).add(assignment.lhs)


@dataclass
class AppendPlan:
    seed: AssignInstr | None = None
    updates: list[AssignInstr] = field(default_factory=list)
    returns: list[ReturnInstr] = field(default_factory=list)
    reads: list[Value] = field(default_factory=list)
    valid: bool = True


class AppendUseAnalysis:
    """Allow one seed assignment, append updates, and direct returns."""

    def __init__(self, candidates, string_module):
        self.string_module = string_module
        self.plans = {variable: AppendPlan() for variable in candidates}
        self.seen = set()
        self.safe_flow = True

    def inspect(self, value):
        if value is None or value.id in self.seen:
            return
        self.seen.add(value.id)
        value = value.get_actual()
        # Restrict the proof to ordinary serial control flow.
        if isinstance(value, (
            TryCatchFlow, YieldInstr, YieldInInstr, AwaitInstr, PipelineFlow, CustomFlow, CustomInstr,
        )):
            self.safe_flow = False
            return
        if isinstance(value, (ForFlow, ImperativeForFlow)) and value.is_parallel():
            self.safe_flow = False
        if isinstance(value, ForFlow) and value.async_:
            self.safe_flow = False

        if isinstance(value, AssignInstr) and value.lhs in self.plans:
            plan = self.plans[value.lhs]
            if addition := get_append(value, self.string_module):
                plan.updates.append(value)
                plan.reads.append(addition.front())
                # Audit the RHS normally so it cannot observe the accumulator.
                self.inspect(addition.back())
            else:
                if plan.seed is not None:
                    plan.valid = False
                plan.seed = value
                self.inspect(value.rhs)
            return
        if isinstance(value, ReturnInstr):
            read = cast(VarValue, value.value)
            if read and read.var in self.plans:
                plan = self.plans[read.var]
                plan.returns.append(value)
                plan.reads.append(read)
                return
        # Other references can observe or retain the old immutable string.
        for variable in value.get_used_variables():
            if variable in self.plans:
                self.plans[variable].valid = False
        for child in value.get_used_values():
            self.inspect(child)


def prove_append_plan(variable, plan, graph, reaching, dominators):
    if (
        not plan.valid or not plan.seed or not plan.updates or not plan.returns
        or reaching.is_invalid(variable) or not graph.get_block(plan.seed)
    ):
        return False
    definitions = {plan.seed, *plan.updates}
    for read in plan.reads:
        # The seed must execute before every accumulator read.
        if not graph.get_block(read) or not dominators.is_dominated(read, plan.seed):
            return False
        incoming = reaching.get_reaching_definitions(variable, read)
        if not incoming or any(not d.known() or d.assignment not in definitions for d in incoming):
            return False
    return True


class StrAppendOptimization(Pass):
    KEY = "core-pythonic-str-append-opt"
    reaching_key: str
    dominator_key: str

    def __init__(self, reaching_key, dominator_key):
        super().__init__()
        self.reaching_key = reaching_key
        self.dominator_key = dominator_key

    def should_run(self, module):
        discovery = AppendDiscovery(module)
        discovery.process(module)
        return bool(discovery.candidates)

    def run(self, module):
        discovery = AppendDiscovery(module)
        discovery.process(module)
        reaching = self.get_analysis_result(self.reaching_key)
        dominators = self.get_analysis_result(self.dominator_key)
        # Prove every plan against the original IR before realizing helpers or rewriting.
        rewrites = []
        for fn, candidates in discovery.candidates.items():
            graph = reaching.cfg_result.graphs.get(fn.id)
            definitions = reaching.results.get(fn.id)
            domination = dominators.results.get(fn.id)
            if graph is None or definitions is None or domination is None:
                continue
            uses = AppendUseAnalysis(candidates, discovery.string_module)
            uses.inspect(fn.body)
            if uses.safe_flow:
                for variable, plan in uses.plans.items():
                    if prove_append_plan(variable, plan, graph, definitions, domination):
                        rewrites.append((fn, plan))
        if not rewrites:
            return

        # Use private helper functions so public strbuf overrides cannot intercept the rewrite.
        string = module.get_string_type()
        strbuf_module = "std.internal.types.strbuf"
        seed = module.get_or_realize_func("_str_append_seed", [string], (), strbuf_module)
        if not seed:
            return
        buffer_type = get_return_type(seed)
        append = module.get_or_realize_func("_str_append_private", [buffer_type, string], (), strbuf_module)
        finish = module.get_or_realize_func("_str_append_finish", [buffer_type], (), strbuf_module)
        if not append or not finish:
            return

        for fn, plan in rewrites:
            buffer = module.nr(Var, buffer_type)
            fn.push_back(buffer)
            plan.seed.replace_all(module.n(AssignInstr, plan.seed, buffer, call(seed, [plan.seed.rhs])))
            for update in plan.updates:
                # Evaluate the original RHS once before mutating the buffer.
                addition = cast(CallInstr, update.rhs)
                update.replace_all(call(append, [module.nr(VarValue, buffer), addition.back()]))
            for ret in plan.returns:
                ret.value = call(finish, [module.nr(VarValue, buffer)])
