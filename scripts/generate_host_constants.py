#!/usr/bin/env python3
# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

"""Generate a C probe program that emits `stdlib/internal/generated/const.codon`.

Each entry in `HEADERS` becomes a class in `static.const` populated with the
build target's integer constants from the corresponding system C header(s).
Constants prefixed with `_` on some platforms (e.g. Windows `_O_RDONLY`,
`_S_IFDIR`) are normalized to their standard unprefixed names (`O_RDONLY`,
`S_IFDIR`).
"""

import argparse
from pathlib import Path

# (class_name, headers, constants)
HEADERS = [
    (
        "errno",
        ["errno.h"],
        [
            "E2BIG",
            "EACCES",
            "EADDRINUSE",
            "EADDRNOTAVAIL",
            "EAFNOSUPPORT",
            "EAGAIN",
            "EALREADY",
            "EBADF",
            "EBUSY",
            "ECANCELED",
            "ECHILD",
            "ECONNABORTED",
            "ECONNREFUSED",
            "ECONNRESET",
            "EDEADLK",
            "EDESTADDRREQ",
            "EDOM",
            "EEXIST",
            "EFAULT",
            "EFBIG",
            "EHOSTDOWN",
            "EHOSTUNREACH",
            "EIDRM",
            "EILSEQ",
            "EINPROGRESS",
            "EINTR",
            "EINVAL",
            "EIO",
            "EISCONN",
            "EISDIR",
            "ELOOP",
            "EMFILE",
            "EMLINK",
            "EMSGSIZE",
            "ENAMETOOLONG",
            "ENETDOWN",
            "ENETRESET",
            "ENETUNREACH",
            "ENFILE",
            "ENOBUFS",
            "ENODEV",
            "ENOENT",
            "ENOEXEC",
            "ENOLCK",
            "ENOMEM",
            "ENOMSG",
            "ENOPROTOOPT",
            "ENOSPC",
            "ENOSYS",
            "ENOTCAPABLE",
            "ENOTCONN",
            "ENOTDIR",
            "ENOTEMPTY",
            "ENOTSOCK",
            "ENOTSUP",
            "ENOTTY",
            "ENXIO",
            "EOPNOTSUPP",
            "EOVERFLOW",
            "EPERM",
            "EPIPE",
            "EPROTO",
            "EPROTONOSUPPORT",
            "EPROTOTYPE",
            "ERANGE",
            "EROFS",
            "ESHUTDOWN",
            "ESPIPE",
            "ESRCH",
            "ETIMEDOUT",
            "ETXTBSY",
            "EWOULDBLOCK",
            "EXDEV",
        ],
    ),
    (
        "fcntl",
        ["fcntl.h"],
        [
            "AT_EACCESS",
            "AT_FDCWD",
            "AT_REMOVEDIR",
            "AT_SYMLINK_FOLLOW",
            "AT_SYMLINK_NOFOLLOW",
            "FD_CLOEXEC",
            "F_DUPFD",
            "F_DUPFD_CLOEXEC",
            "F_GETFD",
            "F_GETFL",
            "F_SETFD",
            "F_SETFL",
            "O_APPEND",
            "O_BINARY",
            "O_CLOEXEC",
            "O_CREAT",
            "O_DIRECTORY",
            "O_DSYNC",
            "O_EXCL",
            "O_NDELAY",
            "O_NOCTTY",
            "O_NOFOLLOW",
            "O_NOINHERIT",
            "O_NONBLOCK",
            "O_RANDOM",
            "O_RDONLY",
            "O_RDWR",
            "O_SEQUENTIAL",
            "O_SHORT_LIVED",
            "O_SYNC",
            "O_TEMPORARY",
            "O_TEXT",
            "O_TMPFILE",
            "O_TRUNC",
            "O_WRONLY",
        ],
    ),
    (
        "stdio",
        ["stdio.h"],
        [
            "BUFSIZ",
            "EOF",
            "FILENAME_MAX",
            "SEEK_CUR",
            "SEEK_END",
            "SEEK_SET",
        ],
    ),
    (
        "unistd",
        ["unistd.h", "io.h"],
        [
            "F_OK",
            "R_OK",
            "STDERR_FILENO",
            "STDIN_FILENO",
            "STDOUT_FILENO",
            "W_OK",
            "X_OK",
        ],
    ),
    (
        "stat",
        ["sys/stat.h"],
        [
            "S_IFBLK",
            "S_IFCHR",
            "S_IFDIR",
            "S_IFIFO",
            "S_IFLNK",
            "S_IFMT",
            "S_IFREG",
            "S_IFSOCK",
            "S_IEXEC",
            "S_IREAD",
            "S_IRGRP",
            "S_IROTH",
            "S_IRUSR",
            "S_ISGID",
            "S_ISUID",
            "S_ISVTX",
            "S_IWGRP",
            "S_IWOTH",
            "S_IWRITE",
            "S_IWUSR",
            "S_IXGRP",
            "S_IXOTH",
            "S_IXUSR",
        ],
    ),
    (
        "dlfcn",
        ["dlfcn.h"],
        [
            "RTLD_FIRST",
            "RTLD_GLOBAL",
            "RTLD_LAZY",
            "RTLD_LOCAL",
            "RTLD_NODELETE",
            "RTLD_NOLOAD",
            "RTLD_NOW",
        ],
    ),
    (
        "ioctl",
        ["sys/ioctl.h"],
        [
            "TIOCGWINSZ",
        ],
    ),
    (
        "signal",
        ["signal.h"],
        [
            "SIGABRT",
            "SIGALRM",
            "SIGBUS",
            "SIGCHLD",
            "SIGCONT",
            "SIGFPE",
            "SIGHUP",
            "SIGILL",
            "SIGINT",
            "SIGKILL",
            "SIGPIPE",
            "SIGQUIT",
            "SIGSEGV",
            "SIGSTOP",
            "SIGTERM",
            "SIGTRAP",
            "SIGTSTP",
            "SIGUSR1",
            "SIGUSR2",
        ],
    ),
]


def render_c_source() -> str:
    lines = [
        "/* Auto-generated by scripts/generate_host_constants.py. Do not edit. */",
        "#ifdef _WIN32",
        "#define _CRT_SECURE_NO_WARNINGS",
        "#else",
        "#ifndef _GNU_SOURCE",
        "#define _GNU_SOURCE",
        "#endif",
        "#ifndef _DEFAULT_SOURCE",
        "#define _DEFAULT_SOURCE",
        "#endif",
        "#endif",
        "",
        "#include <inttypes.h>",
        "#include <stdint.h>",
        "#include <stdio.h>",
        "#include <stdlib.h>",
        "",
    ]

    seen_headers = {"stdio.h"}
    for _, headers, _ in HEADERS:
        for hdr in headers:
            if hdr in seen_headers:
                continue
            seen_headers.add(hdr)
            lines.append("#if defined(__has_include)")
            lines.append(f"#if __has_include(<{hdr}>)")
            lines.append(f"#include <{hdr}>")
            lines.append("#endif")
            lines.append("#endif")
    lines.append("")

    lines.extend(
        [
            "static void emit_const(FILE *out, const char *name, int64_t value, int *count) {",
            '  fprintf(out, "    %s: ClassVar[Literal[int]] = %" PRId64 "\\n", name, value);',
            "  (*count)++;",
            "}",
            "",
            "int main(int argc, char **argv) {",
            "  if (argc != 2) {",
            '    fprintf(stderr, "usage: %s <output.codon>\\n", argv[0]);',
            "    return 1;",
            "  }",
            '  FILE *out = fopen(argv[1], "w");',
            "  if (!out) {",
            '    perror("fopen");',
            "    return 1;",
            "  }",
            '  fprintf(out, "# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>\\n");',
            '  fprintf(out, "# Auto-generated from host C headers by cmake/HostConstants.cmake. Do not edit.\\n");',
            "",
        ]
    )

    for cls_name, _, names in HEADERS:
        lines.append("  {")
        lines.append("    int count = 0;")
        lines.append(f'    fprintf(out, "\\nclass {cls_name}:\\n");')
        for name in sorted(set(names)):
            norm = name.lstrip("_")
            prefixed = f"_{norm}"
            lines.append(f"#ifdef {norm}")
            lines.append(f'    emit_const(out, "{norm}", (int64_t)({norm}), &count);')
            lines.append(f"#elif defined({prefixed})")
            lines.append(
                f'    emit_const(out, "{norm}", (int64_t)({prefixed}), &count);'
            )
            lines.append("#endif")
        lines.append("    if (count == 0) {")
        lines.append('      fprintf(out, "    pass\\n");')
        lines.append("    }")
        lines.append("  }")

    lines.extend(
        [
            "  if (fclose(out) != 0) {",
            '    perror("fclose");',
            "    return 1;",
            "  }",
            "  return 0;",
            "}",
            "",
        ]
    )
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(render_c_source(), encoding="utf-8")


if __name__ == "__main__":
    main()
