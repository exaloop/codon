import time
from sys import intern

from .. import ast
from ..bridge import Codon, Literal
from . import parser, pegen, tokenize

TIMES: dict[str, float] = {}


def parse(
    file: str | None = None,
    code: str | None = None,
    verbose=False,
    rule: Literal[str] = "start",
    line_offset=0,
) -> ast.Node:
    assert file is not None or code is not None, "bad arguments"

    def offset_tokens(tokens):
        for token in tokens:
            token.start = (token.start[0] + line_offset, token.start[1])
            token.end = (token.end[0] + line_offset, token.end[1])
            yield token

    def helper(gen):
        if line_offset:
            gen = offset_tokens(gen)
        tokenizer = pegen.Tokenizer(gen, verbose=verbose)
        filename = intern(file) if file else ""
        engine = parser.CodonParser(tokenizer, verbose=verbose, filename=filename or "<unknown>")
        try:
            tree = engine.parse(rule)
        except ast.NodeError as error:
            # AST validation can fail before there is a tree to walk.
            if filename and error.info and not error.info.file:
                error.info.file = filename
            raise
        tree = Codon.unwrap(tree)
        if filename:  # Update filenames
            pending = [tree]
            while pending:
                node = pending.pop()
                if not node.info.file:
                    node.info.file = filename
                pending.extend(ast.iter_child_nodes(node))
        return tree

    TIMES.setdefault("P", 0.0)
    t = time.time()
    try:
        if code is None:
            with open(file) as f:
                gen = tokenize.generate_tokens(f)
                return helper(gen)
        else:
            gen = tokenize.generate_tokens([l + "\n" for l in code.split("\n")])
            return helper(gen)
    finally:
        TIMES["P"] += time.time() - t
