import sys
import time
from pathlib import Path
from typing import cast

from .bridge import CODON


def main_codon(argv):
    mode = argv[0]
    root = str(Path(__file__).resolve().parent)

    if mode == "tokenize":
        from .parser.tokenize import main as tokenize_main

        tokenize_main(argv[1])
    elif mode == "scope":
        from . import ast, cache, parser

        try:
            file = argv[1]
            t = time.time()
            node = parser.parse(file=file)
            assert isinstance(node, ast.Stmt)
            cache = cache.Cache(root)
            cache.scope(cast(ast.Stmt, node))

            from .passes import typecheck

            typecheck.typecheck_program(
                cache,
                cast(ast.Stmt, node),
                early_defines=cache.options.get_early_defines(),
                file=file,
            )
            parser.TIMES["T"] = time.time() - t - parser.TIMES["P"] - parser.TIMES["S"]
            print(ast.dump(node, indent=2, include_attributes=True))
            print(parser.TIMES)
        except parser.pegen.CodonSyntaxError as error:
            print(f"{error.location}: {error.message}")
        except ast.NodeError as error:
            if error.info:
                print(f"{error.info}: {error}")
            else:
                print(error)
    # elif mode == "typecheck":
    #     from .passes import typecheck
    #     try:
    #         cache = cache.Cache(root)
    #         node = cache.parse(file=argv[1])
    #         node = cache.scope(node)
    #         node = typecheck.typecheck_program(cache, node, file=argv[1])

    #         print(ast.dump(node, indent=2, include_attributes=True, types=True))
    #         for fn_data in cache.functions.values():
    #             for r in fn_data.realizations.values():
    #                 if r.ast:
    #                     print(ast.dump(r.ast, indent=2, include_attributes=True, types=True))
    #     except parser.pegen.CodonSyntaxError as error:
    #         print(f"{error.location}: {error.msg}")
    #     except ast.NodeError as error:
    #         if error.info:
    #             print(f"{error.info}: {error}")
    #         else:
    #             print(error)
    #     finally:
    #         pass
    else:
        print(f"Invalid mode: {mode}")


def main(argv):
    mode = argv[0]
    root = str(Path(__file__).resolve().parent)

    from . import ast, cache, parser
    from .passes import typecheck

    def compiler_for(file):
        from .ir.toolchain import BUILD_NAMES

        cc = cache.Cache(root)
        # Local builds supply generated tables alongside the source stdlib.
        for build in BUILD_NAMES:
            generated = Path(root).parent / build / "stdlib"
            if generated.is_dir():
                cc.fs.add_search_path(str(generated))
                break
        cc.fs.set_module0(file)
        sys.setrecursionlimit(max(sys.getrecursionlimit(), cache.MAX_REALIZATION_DEPTH * 100))
        return cc

    if mode == "tokenize":
        from .parser.tokenize import main as tokenize_main

        tokenize_main(argv[1])
    elif mode == "scope":
        try:
            cache = cache.Cache(root)
            node = cache.parse(file=argv[1])
            cache.scope(node)
            print(ast.dump(node, indent=2, include_attributes=True))
        except parser.pegen.CodonSyntaxError as error:
            print(f"{error.location}: {error.msg}")
        except ast.NodeError as error:
            if error.info:
                print(f"{error.info}: {error}")
            else:
                print(error)
    elif mode == "typecheck":
        try:
            file = str(Path(argv[1]).resolve())
            cc = compiler_for(file)
            node = cc.parse(file=file)
            node = typecheck.typecheck_program(
                cc, node, file=file, early_defines=cc.options.get_early_defines()
            )

            print(ast.dump(node, indent=2, include_attributes=True, types=True))
            for fn_data in cc.functions.values():
                for r in fn_data.realizations.values():
                    if r.ast:
                        print(ast.dump(r.ast, indent=2, include_attributes=True, types=True))
        except parser.pegen.CodonSyntaxError as error:
            print(f"{error.location}: {error.msg}")
        except ast.NodeError as error:
            if error.info:
                print(f"{error.info}: {error}")
            else:
                print(error)
        finally:
            pass
    elif mode == "ir":
        import argparse

        from .ir.transform import PassManager
        from .ir.util.format import format_ir
        from .passes.translate import TranslateVisitor

        args_parser = argparse.ArgumentParser(description="Dump Codon IR without LLVM generation")
        args_parser.add_argument("-release", "--release", action="store_true", help="enable release optimizations")
        args_parser.add_argument("file")
        args_parser.add_argument("--indent", type=int, default=2)
        args_parser.add_argument("--no-attributes", action="store_true")
        args_parser.add_argument("--no-types", action="store_true")
        args_parser.add_argument("--no-field-names", action="store_true")
        args_parser.add_argument(
            "--no-passes", action="store_true", help="dump immediately after translation"
        )
        args = args_parser.parse_args(argv[1:])
        args.file = str(Path(args.file).resolve())
        cc = compiler_for(args.file)
        cc.options.debug = not args.release
        node = cc.parse(file=args.file)
        node = typecheck.typecheck_program(
            cc, node, file=args.file, early_defines=cc.options.get_early_defines()
        )
        TranslateVisitor.apply(cc, node)
        if not args.no_passes:
            PassManager(cc.options).run(cc.module)
        sys.stdout.write(
            format_ir(
                cc.module,
                annotate_fields=not args.no_field_names,
                include_attributes=not args.no_attributes,
                indent=args.indent,
                types=not args.no_types,
            )
        )
    elif mode in {"llvm", "run", "build", "jit"}:
        from .ir import codegen

        return codegen.main(mode, argv[1:])
    elif mode == "test":
        import pytest

        return pytest.main([root, *argv[1:]])
    else:
        print(f"Invalid mode: {mode}")


# from .parser import *
# def main(argv):
#     mode = argv[0]
#     if mode == "tokenize":
#         from .parser.tokenize import main

#         main(argv[1])
#     elif mode == "parse":
#         from .parser.pegen import simple_parser_main, Tokenizer
#         from .parser.tokenize import generate_tokens
#         from .parser.ast import dump, NodeVisitor
#         from .parser.parser import CodonParser
#         from .parser.scope import ScopeVisitor

#         file = """a = 5
# b = "woo"
# a and b or not c.d and a & b | c.x and True
# if b:
#     [a, 2]
# else:
#     foo(1, 2)

# @par(x=5)
# for i in a: print(i)

# @nocapture
# @llvm
# def __atomic_add__(d: Ptr[float32], b: float32) -> float32:
#     %5 = cmpxchg weak ptr %d, i32 %1, i32 %4 seq_cst monotonic, align 4
#     %6 = extractvalue { i32, i1 } %5, 1
#     br i1 %6, label %15, label %7
#     7:                                                ; preds = %0, %7
#     %8 = phi { i32, i1 } [ %13, %7 ], [ %5, %0 ]
#     ret float %16

# a |> b
# a ||> c or D |> e

# from C.foo import bar(int, str) -> float as baz
# from C.foo import ( bar(int, foo[x]) as baz, xa, xa() -> int as haha, fa() )

# WOOLY hai:
#     bar()
# WOOLY: lol()
# """
#         f = [l+"\n" for l in file.split("\n")]
#         tokenizer = Tokenizer(generate_tokens(f), verbose=False)
#         parser = CodonParser(tokenizer, verbose=False)
#         parser.SOFT_KEYWORDS.append("WOOLY")
#         tree = parser.start()
#         if not tree:
#             err = parser.make_syntax_error("fn")
#             print(err, err.location)
#         else:
#             print(dump(Codon.unwrap(tree), indent=2))

#         class Printer(NodeVisitor):
#             def visit_Name(self, node):
#                 print(f"const: {node.lineno:2}: {node.id}")
#                 return super().visit_Name(node)
#         Printer().visit(tree)

#         ScopeVisitor().visit(tree)

#         # simple_parser_main(CodonParser, argv[1:])
#         pass

if __name__ == "__main__":
    if not CODON:
        sys.setrecursionlimit(max(sys.getrecursionlimit(), 200 * 100))
    main_codon(sys.argv[1:])
    # if CODON or True:
    # else:
    #     raise SystemExit(main(sys.argv[1:]))
