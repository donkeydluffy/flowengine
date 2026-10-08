#!/usr/bin/env python3
"""Fail if a public header under include/ includes anything other than C++ standard
library headers or other flowengine/ headers (PRD §19, NFR-MAINT-001).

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

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]')


def check_file(path: pathlib.Path, include_root: pathlib.Path) -> list[str]:
    errors = []
    rel = path.relative_to(include_root.parent)
    for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        match = INCLUDE_RE.match(line)
        if not match:
            continue
        delimiter, header = match.groups()
        if delimiter == "<" and header in STANDARD_HEADERS:
            continue
        if delimiter == '"' and header.startswith("flowengine/"):
            if not (include_root / header).is_file():
                errors.append(f"{rel}:{lineno}: missing flowengine header '{header}'")
            continue
        errors.append(
            f"{rel}:{lineno}: {delimiter}{header}{'>' if delimiter == '<' else delimiter} is not a C++ standard header or a "
            '"flowengine/..." header'
        )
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
