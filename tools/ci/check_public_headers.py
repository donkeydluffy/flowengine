#!/usr/bin/env python3
"""Fail if a public header under include/ includes anything other than C++ standard
library headers or other flowengine/ headers (PRD §19, NFR-MAINT-001), or if a core header
(include/flowengine/*.h) includes a header of an optional module (flowengine/<module>/...):
the core must build without them (FR-DEP-001).

Headers under include/flowengine/plugin/ form the dynamic plugin C ABI (FR-PLUGIN-010):
they may include only the C headers in C_ABI_HEADERS and other flowengine/plugin/
headers, never a C++ header. The plugin module's own C++ headers (MODULE_ROOT_HEADERS) sit
next to the core headers but are not core headers: they may include the C ABI. (Whether they compile as C is checked by building the C test
plugin, tests/plugins/c_plugin.c.)

Usage: check_public_headers.py [include_dir]   (default: <repo>/include)
Requires only the Python 3 standard library.
"""

import pathlib
import re
import sys

# C++17 standard library headers, including the <cxxx> C compatibility headers.
STANDARD_HEADERS = frozenset(
    """
    algorithm any array atomic bitset cassert ccomplex cctype cerrno cfenv cfloat charconv
    chrono cinttypes ciso646 climits clocale cmath codecvt complex condition_variable csetjmp
    csignal cstdalign cstdarg cstdbool cstddef cstdint cstdio cstdlib cstring ctgmath ctime
    cuchar cwchar cwctype deque exception execution filesystem forward_list fstream functional
    future initializer_list iomanip ios iosfwd iostream istream iterator limits list locale
    map memory memory_resource mutex new numeric optional ostream queue random ratio regex
    scoped_allocator set shared_mutex sstream stack stdexcept streambuf string string_view
    strstream system_error thread tuple type_traits typeindex typeinfo unordered_map
    unordered_set utility valarray variant vector
    """.split()
)

# C standard headers allowed in the plugin C ABI: fixed-width integers and size_t only.
C_ABI_HEADERS = frozenset({"stddef.h", "stdint.h"})

# Headers directly under include/flowengine/ that belong to an optional module, not the core.
MODULE_ROOT_HEADERS = frozenset({"plugin_loader.h", "plugin_sdk.h", "process_plugin.h"})

# The only accepted include form: one literal header per line, optional trailing comment.
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*(<([^<>"]+)>|"([^<>"]+)")\s*(//.*)?$')
# Anything that looks like an include directive (including #include_next, macro includes,
# comments before the directive, or line continuations) must match INCLUDE_RE exactly.
INCLUDE_LIKE_RE = re.compile(r'#\s*include')


def check_file(path: pathlib.Path, include_root: pathlib.Path) -> list[str]:
    errors = []
    rel = path.relative_to(include_root.parent)
    flowengine_root = (include_root / "flowengine").resolve()
    c_abi_root = (flowengine_root / "plugin").resolve()
    c_abi = path.resolve().is_relative_to(c_abi_root)
    for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not INCLUDE_LIKE_RE.search(line):
            continue
        match = INCLUDE_RE.match(line)
        if not match:
            errors.append(f"{rel}:{lineno}: unsupported include form: {line.strip()}")
            continue
        _, system_header, quoted_header = match.groups()[:3]
        if system_header is not None:
            if c_abi:
                if system_header not in C_ABI_HEADERS:
                    errors.append(f"{rel}:{lineno}: <{system_header}> is not allowed in the "
                                  f"plugin C ABI (allowed: {', '.join(sorted(C_ABI_HEADERS))})")
            elif system_header not in STANDARD_HEADERS:
                errors.append(f"{rel}:{lineno}: <{system_header}> is not a C++ standard header")
            continue
        if (
            path.parent.resolve() == flowengine_root
            and path.name not in MODULE_ROOT_HEADERS
            and quoted_header.startswith("flowengine/")
            and quoted_header.count("/") > 1
        ):
            errors.append(
                f'{rel}:{lineno}: core header includes optional module header "{quoted_header}"'
            )
            continue
        target = (include_root / quoted_header).resolve()
        if not quoted_header.startswith("flowengine/") or not target.is_relative_to(
            flowengine_root
        ):
            errors.append(f'{rel}:{lineno}: "{quoted_header}" is not a "flowengine/..." header')
        elif not target.is_file():
            errors.append(f'{rel}:{lineno}: missing flowengine header "{quoted_header}"')
        elif c_abi and not target.is_relative_to(c_abi_root):
            errors.append(f'{rel}:{lineno}: the plugin C ABI may only include '
                          f'"flowengine/plugin/..." headers, not "{quoted_header}"')
    return errors


def main() -> int:
    repo = pathlib.Path(__file__).resolve().parents[2]
    include_root = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else repo / "include"
    headers = sorted(
        p for p in include_root.rglob("*") if p.suffix in {".h", ".hpp", ".hh", ".hxx", ".inl"}
    )
    if not headers:
        print(f"error: no public headers found under {include_root}", file=sys.stderr)
        return 1
    errors = [e for header in headers for e in check_file(header, include_root)]
    for error in errors:
        print(error, file=sys.stderr)
    if errors:
        print(f"public header check FAILED: {len(errors)} violation(s)", file=sys.stderr)
        return 1
    print(f"public header check passed: {len(headers)} header(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
