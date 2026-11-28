#!/usr/bin/env python3
"""make_lists.py: turn tests/cts/subset.txt into one case list per group, from the suite's own mustpass lists.

usage: make_lists.py <subset.txt> <mustpass dir (holds vk-default/)> <out dir>

Writes <out dir>/<group>.txt and prints how many cases each line of the subset gave. A line that selects
nothing is an error: a prefix that no longer exists in this release must not pass unnoticed. A case that two
lines select is taken once.

Python 3.9, standard library only.
"""
import collections
import os
import sys


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    subset, mustpass, out = sys.argv[1:]
    os.makedirs(out, exist_ok=True)
    files = {}
    groups = collections.OrderedDict()
    seen = set()
    bad = 0
    with open(subset) as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].split()
            if not line:
                continue
            if len(line) != 4:
                sys.exit("%s:%d: want: group file prefix step" % (subset, n))
            group, name, prefix, step = line[0], line[1], line[2], int(line[3])
            if name not in files:
                with open(os.path.join(mustpass, "vk-default", name)) as m:
                    files[name] = [l.strip() for l in m if l.strip()]
            match = [c for c in files[name] if c.startswith(prefix)]
            take = [c for c in match[::step] if c not in seen]
            seen.update(take)
            if not match:
                print("%s:%d: %s selects nothing in %s" % (subset, n, prefix, name))
                bad += 1
            groups.setdefault(group, []).extend(take)
            print("%-12s %-52s %7d of %7d" % (group, prefix + ("" if step == 1 else "  (every %d)" % step), len(take), len(match)))
    total = 0
    for group, cases in groups.items():
        with open(os.path.join(out, group + ".txt"), "w") as f:
            f.write("\n".join(cases) + "\n")
        total += len(cases)
    print("--")
    for group, cases in groups.items():
        print("%-12s %7d" % (group, len(cases)))
    print("%-12s %7d  in %d groups, from a mustpass of %d" % ("total", total, len(groups), sum(len(v) for v in files.values())))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
