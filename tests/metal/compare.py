#!/usr/bin/env python3
# Compares what tools/arcxe-metal read back on two machines (arcxe-metal ... --record <file> on each): the same
# program on Apple's own Metal device (--ref) and on the card.
#
# Usage: tests/metal/compare.py <reference record> <card record> [-v] [--known <name substring>]...
#
# A record holds, per result, a name, a kind and a tolerance, as the test that made it states them:
#   B  bytes that Metal defines exactly: must be equal
#   U  unsigned bytes: each within the tolerance of its counterpart
#   F  32-bit floats: each within the tolerance of its counterpart (absolute); NaN only where the other has NaN
#   P  the bytes of a picture one of Apple's frameworks drew from a scene: each within the tolerance of its
#      counterpart, but for at most 1 in 100 of them. Those are the pixels on the edge of a shape or of a texel:
#      which side such a pixel falls to turns on the last bit of a coordinate the framework's own shader computed,
#      and two cards need not agree in it. More than 1 in 100 is a difference.
# The tolerance of a result is for its distance from what the test computes on the CPU; two machines may each be
# that far from it, on either side, so two results may differ by twice the tolerance.
# A name that only one machine has is listed (a test that a device does not announce is skipped there).
# --known: results whose name contains the text are compared and listed, but do not make the run fail (for a limit
# of the driver that is written down).
import struct
import sys


def read(path):
    out = {}
    with open(path, "rb") as f:
        if f.readline() != b"AMTR1\n":
            sys.exit(f"{path}: not a record of arcxe-metal")
        while True:
            head = f.readline()
            if not head:
                break
            parts = head.decode().split()
            if len(parts) != 4:
                sys.exit(f"{path}: a line that is not 'name kind tolerance bytes': {head!r}")
            name, kind, tol, n = parts[0], parts[1], float(parts[2]), int(parts[3])
            data = f.read(n)
            if len(data) != n or f.read(1) != b"\n":
                sys.exit(f"{path}: {name} is cut short")
            if name in out:
                sys.exit(f"{path}: {name} is recorded twice")
            out[name] = (kind, tol, data)
    return out


def differ(kind, tol, a, b):
    """How many values differ by more than twice the tolerance, the largest difference, and how many values."""
    if kind == "F":
        n = len(a) // 4
        x, y = struct.unpack(f"<{n}f", a), struct.unpack(f"<{n}f", b)
        bad, worst = 0, 0.0
        for p, q in zip(x, y):
            if p != p or q != q:
                if (p != p) != (q != q):
                    bad, worst = bad + 1, float("inf")
                continue
            d = abs(p - q)
            worst = max(worst, d)
            bad += not d <= 2 * tol
        return bad, worst, n
    limit = 0 if kind == "B" else 2 * tol        # (U and P)
    bad, worst = 0, 0
    for p, q in zip(a, b):
        d = abs(p - q)
        worst = max(worst, d)
        bad += d > limit
    return bad, worst, len(a)


def main():
    args = sys.argv[1:]
    verbose = "-v" in args
    known = [args[i + 1] for i, a in enumerate(args) if a == "--known" and i + 1 < len(args)]
    files = [a for i, a in enumerate(args) if a != "-v" and a != "--known" and (i == 0 or args[i - 1] != "--known")]
    if len(files) != 2:
        sys.exit(__doc__ or "usage: compare.py <reference record> <card record> [-v] [--known <text>]...")
    ref, card = read(files[0]), read(files[1])
    same = within = failed = excused = edges = 0
    values = 0
    by_kind = {"B": [0, 0], "U": [0, 0], "F": [0, 0], "P": [0, 0]}
    for name in sorted(set(ref) & set(card)):
        (ka, ta, a), (kb, tb, b) = ref[name], card[name]
        if ka != kb or ta != tb or len(a) != len(b):
            print(f"  FAIL {name}: recorded differently ({ka} {ta:g} {len(a)} bytes against {kb} {tb:g} {len(b)} bytes)")
            failed += 1
            continue
        bad, worst, n = differ(ka, ta, a, b)
        values += n
        by_kind[ka][0] += 1
        if ka == "P" and 0 < bad <= n // 100:
            # a picture with a few pixels on edges: within its tolerance, and said
            edges += 1
            within += 1
            if verbose:
                print(f"  ok    {name}: P, {n} values, {bad} of them (edges) differ by more than {2 * ta:g}")
            continue
        if bad:
            is_known = any(k in name for k in known)
            print(f"  {'known' if is_known else 'FAIL '} {name}: {bad} of {n} values differ by more than "
                  f"{'nothing' if ka == 'B' else f'{2 * ta:g}'} (largest difference {worst:g})")
            if is_known:
                excused += 1
            else:
                failed += 1
            continue
        if a == b:
            same += 1
            by_kind[ka][1] += 1
        else:
            within += 1
        if verbose:
            print(f"  ok    {name}: {ka}, {n} values, " + ("equal" if a == b else f"largest difference {worst:g} (allowed {2 * ta:g})"))
    only_ref, only_card = sorted(set(ref) - set(card)), sorted(set(card) - set(ref))
    for name in only_ref:
        print(f"  only in the reference: {name}")
    for name in only_card:
        print(f"  only on the card: {name}")
    print(f"{len(set(ref) & set(card))} results on both machines, {values} values: {same} equal byte for byte "
          f"({by_kind['B'][1]} of {by_kind['B'][0]} exact ones, {by_kind['U'][1]} of {by_kind['U'][0]} of bytes with a tolerance, "
          f"{by_kind['F'][1]} of {by_kind['F'][0]} of floats, {by_kind['P'][1]} of {by_kind['P'][0]} of pictures), "
          f"{within} within their tolerance ({edges} of them pictures with pixels on edges apart), {excused} known to differ, "
          f"{failed} failed; {len(only_ref)} only in the reference, {len(only_card)} only on the card")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
