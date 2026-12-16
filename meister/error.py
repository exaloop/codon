# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

from dataclasses import dataclass

from . import ast
from .bridge import Codon


@dataclass(init=False)
class ErrorMessage:
    message: str = ""
    info: ast.Node.SrcInfo
    error_code: int = -1

    def __init__(
        self,
        message: str = "",
        info=None,
        error_code: int = -1,
    ):
        self.message = message
        self.info = ast.Node.SrcInfo()
        self.error_code = error_code
        if info is not None:
            info = Codon.unwrap(info)
            if isinstance(info, ast.Node):
                self.info = info.info
            elif isinstance(info, ast.Node.SrcInfo):
                self.info = info

    @property
    def file(self) -> str:
        return self.info.file

    @property
    def line(self) -> int:
        return self.info.line

    @property
    def column(self) -> int:
        return self.info.col

    def __str__(self):
        if self.file:
            return f"{self.file}:{self.line}:{self.column}: {self.message}"
        else:
            return self.message

    def __eq__(self, other):
        return self.message == other.message and self.info == other.info

    def __ne__(self, other):
        return not (self == other)


@dataclass(init=False)
class Backtrace:
    trace: list[ErrorMessage]

    def __init__(self, trace: list[ErrorMessage] | None = None):
        self.trace = [] if trace is None else trace

    def __iter__(self):
        yield from self.trace

    def __eq__(self, other):
        return self.trace == other.trace

    def __ne__(self, other):
        return not (self == other)

    def add(self, message: str, info: ast.Node.SrcInfo | None = None):
        self.trace.append(ErrorMessage(message, info or ast.Node.SrcInfo()))


@dataclass(init=False)
class ParserErrors:
    errors: list[Backtrace]

    def __init__(
        self,
        messages=None,
        errors: list[Backtrace] | None = None,
    ):
        self.errors = []
        if isinstance(messages, ErrorMessage):
            self.errors.append(Backtrace([messages]))
        elif isinstance(messages, list):
            for msg in messages:
                self.errors.append(Backtrace([msg]))
        if errors:
            self.errors += errors

    def __iter__(self):
        yield from self.errors

    def __bool__(self) -> bool:
        return bool(self.errors)

    def append(self, other: ParserErrors):
        for trace in other:
            self.add_error(trace)

    def add_error(self, trace):
        """Add an error message to the current backtrace"""
        bt = trace if isinstance(trace, Backtrace) else Backtrace([trace])
        if not self.errors or self.errors[-1] != bt:
            self.errors.append(bt)

    @property
    def message(self) -> str:
        return "" if not self.errors else self.errors[0].trace[0].message


@dataclass(init=False)
class ParserError(Exception):
    """Used for parsing, transformation and type-checking errors."""

    # These vectors (stacks) store an error stack-trace.
    errors: ParserErrors

    def __init__(self, errors: ParserErrors | None = None):
        self.errors = ParserErrors() if errors is None else errors
        Exception.__init__(self, self.errors.message)


class ScopeError(ast.NodeError):
    pass


@dataclass(init=False)
class TypecheckError(ParserError):
    def __init__(
        self,
        info=None,
        msg="",
        trace: ParserErrors | None = None,
    ):
        if isinstance(msg, str):
            super().__init__(
                errors=ParserErrors()
                if trace and not msg and info is None
                else ParserErrors(ErrorMessage(msg, info))
            )
        else:
            super().__init__(msg)
        if trace:
            for e in trace:
                self.errors.add_error(e)
            Exception.__init__(self, self.errors.message)
