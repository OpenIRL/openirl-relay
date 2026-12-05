#!/usr/bin/env python3
"""Markdown line-coverage summary per source directory from a gcovr --json-summary file."""
import collections
import json
import sys


def pct(covered, total):
    return 100.0 * covered / total if total else 100.0


def main(path):
    data = json.load(open(path))
    dirs = collections.OrderedDict()
    for f in sorted(data["files"], key=lambda f: f["filename"]):
        parts = f["filename"].split("/")
        key = "/".join(parts[:2]) if len(parts) > 2 else parts[0]
        total, covered = dirs.get(key, (0, 0))
        dirs[key] = (total + f["line_total"], covered + f["line_covered"])
    print("## Line coverage\n")
    print("| Directory | Lines | Covered | % |")
    print("|---|---:|---:|---:|")
    for key, (total, covered) in dirs.items():
        print("| `%s/` | %d | %d | %.1f |" % (key, total, covered, pct(covered, total)))
    print("| **total** | %d | %d | **%.1f** |\n" % (
        data["line_total"], data["line_covered"], pct(data["line_covered"], data["line_total"])))
    print("Per-file report: artifact `coverage-html`.")


if __name__ == "__main__":
    main(sys.argv[1])
