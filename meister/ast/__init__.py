from ..bridge import CODON
from . import types
from .nodes import *

if not CODON:
    from . import ir
