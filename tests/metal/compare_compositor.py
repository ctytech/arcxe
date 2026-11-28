#!/usr/bin/env python3
# The part "compositor" of tools/arcxe-metal, the card's record against Apple's device's: Core Animation's renderer
# drew the same layer trees on both, 2560 x 1440 each. Per case: whether the two pictures are equal, within the
# case's tolerance, or apart, how many values are apart and by how much, and where in the picture.
#
# Usage: tests/metal/compare_compositor.py <reference record> <card record> [--known <text>]... [--width n]
#   the records are what `arcxe-metal --only compositor --record <file>` writes: on a Mac with --ref, on the card
#   through tests/metal/run_compositor.sh
#   --known <text>   cases whose name contains the text are listed and counted apart (a difference that is written
#                    down and is not the card's)
#
# The rule is tests/metal/compare.py's for a picture (kind 'P'): each byte within twice the case's tolerance of its
# counterpart (the tolerance is what one machine may be from the truth, and two machines may be on either side),
# but for at most 1 in 100 of them, the pixels on the edge of a shape. A case that needs that allowance is said
# ("edges"). Rows that are equal are passed over whole, so a comparison of 350 MB takes seconds, not minutes.
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compare  # noqa: E402


def picture(a, b, limit, width, bpp):
    """(values apart beyond the limit, largest difference, values that differ at all, box of those beyond the limit)."""
    row = width * bpp
    bad = worst = any_ = 0
    x0 = y0 = 1 << 30
    x1 = y1 = -1
    for y in range(len(a) // row):
        ra, rb = a[y * row:(y + 1) * row], b[y * row:(y + 1) * row]
        if ra == rb:
            continue
        for i, (p, q) in enumerate(zip(ra, rb)):
            if p != q:
                d = p - q if p > q else q - p
                any_ += 1
                if d > worst:
                    worst = d
                if d > limit:
                    bad += 1
                    x = i // bpp
                    x0, x1, y0, y1 = min(x0, x), max(x1, x), min(y0, y), max(y1, y)
    return bad, worst, any_, (x0, y0, x1, y1) if bad else None


def main():
    args = sys.argv[1:]
    known, files, width = [], [], 2560
    i = 0
    while i < len(args):
        if args[i] == "--known" and i + 1 < len(args):
            known.append(args[i + 1])
            i += 2
        elif args[i] == "--width" and i + 1 < len(args):
            width = int(args[i + 1])
            i += 2
        else:
            files.append(args[i])
            i += 1
    if len(files) != 2:
        sys.exit("usage: compare_compositor.py <reference record> <card record> [--known <text>]... [--width n]")
    ref, card = compare.read(files[0]), compare.read(files[1])
    equal = within = edges = failed = excused = 0
    for name in sorted(set(ref) & set(card)):
        (ka, ta, a), (kb, tb, b) = ref[name], card[name]
        if ka != kb or ta != tb or len(a) != len(b):
            print(f"  FAIL  {name}: recorded differently ({ka} {ta:g} {len(a)} bytes against {kb} {tb:g} {len(b)} bytes)")
            failed += 1
            continue
        if a == b:
            equal += 1
            print(f"  equal {name}: {len(a)} bytes")
            continue
        if ka == "P" and len(a) % width == 0:
            bpp = 4 if len(a) % (width * 4) == 0 else 3
            bad, worst, any_, box = picture(a, b, 2 * ta, width, bpp)
            n = len(a)
        else:
            bad, worst, n = compare.differ(ka, ta, a, b)
            any_, box = None, None
        allowed = n // 100 if ka == "P" else 0
        where = f", in pixels {box[0]},{box[1]} to {box[2]},{box[3]}" if box else ""
        differ = f"{any_} of {n} values differ at all, " if any_ is not None else ""
        if bad <= allowed:
            within += 1
            edges += bad > 0
            print(f"  ok    {name}: {differ}the largest by {worst:g} (allowed {2 * ta:g}); {bad} beyond that"
                  + (f" (edges: up to {allowed} may be){where}" if bad else ""))
            continue
        line = f"{name}: {bad} of {n} values are more than {2 * ta:g} apart (the largest by {worst:g}; {allowed} may be){where}"
        if any(k in name for k in known):
            excused += 1
            print(f"  known {line}")
        else:
            failed += 1
            print(f"  FAIL  {line}")
    only_ref, only_card = sorted(set(ref) - set(card)), sorted(set(card) - set(ref))
    for name in only_ref:
        print(f"  only on Apple's device: {name}")
    for name in only_card:
        print(f"  only on the card: {name}")
    print(f"{len(set(ref) & set(card))} cases on both machines: {equal} equal byte for byte, {within} within their tolerance "
          f"({edges} of them with pixels on edges further apart), {excused} known to differ, {failed} failed; "
          f"{len(only_ref)} only on Apple's device, {len(only_card)} only on the card")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
