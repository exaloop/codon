if not hasattr(str, "from_ptr"):
    from typing import Literal
__codon__: Literal[bool] = hasattr(str, "from_ptr")

if __codon__:
    # TODO: needed to avoid bug when one-branch-dominated type becomes non-type here due to dangling declaration

    class SyntaxError(Exception):
        def __init__(self, message: str = ""):
            super().__init__(message)

    class _NoUnwrapType:
        pass

    class Codon:
        def unwrap(x, T: type = _NoUnwrapType):
            if T is _NoUnwrapType:
                return unwrap(x)
            return unwrap(x, T)

        def return_type(fn, *args) -> type:
            return type(fn(*args))

        @noinline
        def any_members(self: Any):
            yield from self.members

        def shallow_copy(obj):
            result = __magic__.new(type(obj))
            for key, value in static.vars(obj):
                setattr(result, key, value)
            return result

        def is_exact_type(obj, T: type) -> bool:
            if static.has_rtti(obj):
                return RTTIType._typeinfo(obj).id == T.__id__
            return type(obj) is T

    CODON: Literal[bool] = True

    def class_name(o):
        if isinstance(o, Any):
            return o._real_typeinfo().nice_name
        elif static.has_rtti(o):
            return RTTIType._typeinfo(o).nice_name
        return o.__class__.__name__

    @extend
    class Any:
        def is_tuple(self):
            return isinstance(self, List[Any]) and class_name(self).startswith("Tuple")
        def is_list(self):
            return isinstance(self, List[Any])
        def is_optional(self):
            return isinstance(self, Optional[Any])
else:
    from .shim import *
