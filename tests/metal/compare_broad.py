#!/usr/bin/env python3
# The part "broad" of tools/arcxe-metal, the card's records against Apple's device's: per framework how many cases
# both machines ran, how many agree, and each that does not.
#
# Usage: tests/metal/compare_broad.py <reference base> <card base> [--software <reference> <card>] [--known <text>]...
#   <reference base>, <card base>   the records are <base>.ci, <base>.mps, <base>.scenekit, <base>.spritekit, as
#                                   tests/metal/run_broad.sh writes them on the card and
#                                   `arcxe-metal --ref --only broad --sub <group> --record <base>.<group>` on a Mac
#   --software <reference> <card>   Core Image's own software renderer on each machine (AMT_BROAD_SOFTWARE=1): the
#                                   records of the group "ci" made with it
#   --known <text>                  cases whose name contains the text are listed, and counted apart: a difference
#                                   that is written down and is not the card's
#
# A case agrees if tests/metal/compare.py's rule for its kind holds between the two machines. Core Image is two
# systems' Core Image as well as two devices (the Mac with Apple's device has a newer macOS than the test PC): a
# filter whose result on the card is not Apple's device's is also compared with what Core Image's software renderer
# gives on the card's own system, and counts as agreeing if it is that. What the software renderers of the two
# systems say of each other is printed beside each filter that agrees with neither, so that a filter whose result
# is not the same on two systems, whoever renders it, can be told from one the card gets wrong.
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compare  # noqa: E402


def agree(a, b):
    """None if the two results agree by their kind's rule, else (values apart, the largest difference, values)."""
    (ka, ta, da), (kb, tb, db) = a, b
    if ka != kb or ta != tb or len(da) != len(db):
        return (len(da), float("inf"), len(da))
    bad, worst, n = compare.differ(ka, ta, da, db)
    if bad == 0 or (ka == "P" and bad <= n // 100):
        return None
    return (bad, worst, n)


def main():
    args = sys.argv[1:]
    known, software, files = [], None, []
    i = 0
    while i < len(args):
        if args[i] == "--known" and i + 1 < len(args):
            known.append(args[i + 1])
            i += 2
        elif args[i] == "--software" and i + 2 < len(args):
            software = (args[i + 1], args[i + 2])
            i += 3
        else:
            files.append(args[i])
            i += 1
    if len(files) != 2:
        sys.exit("usage: compare_broad.py <reference base> <card base> [--software <reference> <card>] [--known <text>]...")
    failed = 0
    for group, title in (("ci", "Core Image"), ("mps", "Metal Performance Shaders"), ("scenekit", "SceneKit"), ("spritekit", "SpriteKit")):
        paths = (f"{files[0]}.{group}", f"{files[1]}.{group}")
        if not (os.path.exists(paths[0]) and os.path.exists(paths[1])):
            print(f"{title}: no records ({paths[0]}, {paths[1]})")
            continue
        ref, card = compare.read(paths[0]), compare.read(paths[1])
        sw_ref = compare.read(software[0]) if group == "ci" and software else {}
        sw_card = compare.read(software[1]) if group == "ci" and software else {}
        both = sorted(set(ref) & set(card))
        same = by_software = 0
        apart, excused = [], []
        for name in both:
            d = agree(ref[name], card[name])
            if d is None:
                same += 1
                continue
            line = f"{name}: {d[0]} of {d[2]} values apart from Apple's device's (the largest by {d[1]:g})"
            if name in sw_card:
                s = agree(sw_card[name], card[name])
                if s is None:
                    by_software += 1
                    continue
                line += f"; {s[0]} from the software renderer's on the card's system (by {s[1]:g})"
                if name in sw_ref:
                    r = agree(sw_ref[name], sw_card[name])
                    line += "; the two systems' software renderers " + ("agree" if r is None else f"are {r[0]} values apart (by {r[1]:g})")
                    m = agree(ref[name], sw_ref[name]) if name in ref else None
                    line += "; Apple's device and its system's software renderer " + ("agree" if m is None else f"are {m[0]} apart (by {m[1]:g})")
            (excused if any(k in name for k in known) else apart).append(line)
        print(f"{title}: {len(both)} cases on both machines, {same + by_software} agree"
              + (f" ({same} with Apple's device, {by_software} more with Core Image's software renderer on the card's system)" if sw_card else "")
              + f", {len(apart)} do not, {len(excused)} known to differ"
              + f"; {len(set(ref) - set(card))} only on Apple's device, {len(set(card) - set(ref))} only on the card")
        for line in apart:
            print(f"  differs: {line}")
        for line in excused:
            print(f"  known:   {line}")
        failed += len(apart)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
