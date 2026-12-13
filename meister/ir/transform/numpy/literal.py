# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

from ....ast.types import mangle
from ... import BoolConst, Const, FlowInstr, SeriesFlow, StringConst, VarValue, cast
from ...attribute import ListLiteralAttribute
from ...util.irtools import alloc, call, get_func, make_tuple, make_var
from ..pass_ import OperatorPass
from .types import NumPyPrimitiveTypes, NumPyType


class ArrayLiteral:
    def __init__(self):
        self.shape = []
        self.elements = []

    def match(self, value, axis, rank, dtype):
        if axis == rank:
            if not value.type.is_type(dtype):
                return False
            self.elements.append(value)
            return True

        literal = value.get_attribute(ListLiteralAttribute)
        if not literal or not literal.elements:
            return False
        length = len(literal.elements)
        if axis == len(self.shape):
            self.shape.append(length)
        elif self.shape[axis] != length:
            return False

        # The literal records source expressions before coercion to the list's item type.
        generics = value.type.get_generics()
        if len(generics) != 1 or not generics[0].is_type():
            return False
        item_type = generics[0].get_type_value()
        return all(
            not item.star and item.value.type.is_type(item_type)
            and self.match(item.value, axis + 1, rank, dtype)
            for item in literal.elements
        )


class NumPyArrayLiteralPass(OperatorPass):
    KEY = "core-numpy-array-literal"

    def handle_CallInstr(self, value):
        if len(value.args) != 3 or not value.front().get_attribute(ListLiteralAttribute):
            return
        callee = get_func(value.callee)
        if not callee or not callee.name.startswith(mangle("std.numpy.routines", func="array") + "["):
            return

        # dtype and ndmin are static. A rank-changing ndmin cannot match the tree.
        # copy has no effect on list inputs, but its evaluation must be preserved.
        order = cast(StringConst, value.back())
        if not cast(BoolConst, value.args[1]) or not order or order.val not in ("K", "C", "A"):
            return
        module = value.module
        types = NumPyPrimitiveTypes(module)
        result = NumPyType.get(value.type, types)
        if not result.is_array() or result.ndim == 0:
            return
        dtype = result.get_ir_base_type(types)
        literal = ArrayLiteral()
        if not literal.match(value.front(), 0, result.ndim, dtype):
            return

        parent = self.get_parent_func()
        flow = module.nr(SeriesFlow)
        # Capture reads as well as calls, since a later element may change an earlier variable.
        for i, element in enumerate(literal.elements):
            if not cast(Const, element):
                literal.elements[i] = module.nr(VarValue, make_var(element, flow, parent))
        data = make_var(alloc(dtype, len(literal.elements)), flow, parent)
        ptr_type = data.type
        store = module.get_or_realize_method(ptr_type, "__setitem__", [ptr_type, module.get_int_type(), dtype])
        assert store, "could not realize pointer setitem for array literal"
        for i, element in enumerate(literal.elements):
            flow.series.append(call(store, [module.nr(VarValue, data), module.get_int(i), element]))

        shape = make_tuple([module.get_int(length) for length in literal.shape])
        wrap = module.get_or_realize_func("_array_from_data", [shape.type, ptr_type], (), "std.numpy.routines")
        assert wrap, "could not realize ndarray constructor for array literal"
        value.replace_all(module.n(FlowInstr, value, flow, call(wrap, [shape, module.nr(VarValue, data)])))
