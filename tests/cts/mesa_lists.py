#!/usr/bin/env python3
"""mesa_lists.py: which of the cases that did not pass here does Mesa's own CI expect not to pass on Linux?

usage: mesa_lists.py <mesa tree> <fails.tsv from summarize.py --fails>

Mesa keeps, per platform it tests ANV on (at mesa-26.3.0-rc3: ADL, TGL, RPL, JSL; no DG2), the cases it expects
to fail (anv-<platform>-fails.txt: name,status), the ones that pass or fail from run to run (-flakes.txt,
regular expressions) and the ones it does not run (anv-skips.txt, anv-<platform>-skips.txt, regular
expressions), under src/intel/ci/; and the cases no driver's CI runs (.gitlab-ci/all-skips.txt). A case found
there is not this port's doing; one not found there proves nothing either way.

Prints every case of fails.tsv with what Mesa's lists say about it, and a count.

Python 3.9, standard library only.
"""
import collections
import glob
import os
import re
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    mesa, fails = sys.argv[1:]
    exact = collections.defaultdict(list)       # case -> ["adl: Fail", ...]
    patterns = []                               # (regex, "adl flakes")
    lists = sorted(glob.glob(os.path.join(mesa, "src", "intel", "ci", "anv-*.txt")))
    if not lists:
        sys.exit("mesa_lists: no src/intel/ci/anv-*.txt under %s" % mesa)
    for path in lists + [os.path.join(mesa, ".gitlab-ci", "all-skips.txt")]:
        name = os.path.basename(path)[:-4]      # anv-adl-fails, anv-skips, all-skips ...
        kind = name.rsplit("-", 1)[-1]
        with open(path) as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                if kind == "fails":
                    case, _, status = line.partition(",")
                    exact[case].append("%s: %s" % (name, status))
                else:
                    try:
                        patterns.append((re.compile(line), name))
                    except re.error:
                        pass
    count = collections.Counter()
    with open(fails) as f:
        for line in f:
            w = line.rstrip("\n").split("\t")
            if len(w) < 3:
                continue
            group, case, status = w[0], w[1], w[2]
            said = list(exact.get(case, []))
            said += [name for rx, name in patterns if rx.search(case)]
            count["in Mesa's lists" if said else "not in Mesa's lists"] += 1
            print("%s\t%s\t%s" % (case, status, "; ".join(said) if said else "-"))
    for k, v in count.items():
        print("# %s: %d" % (k, v))


if __name__ == "__main__":
    main()
