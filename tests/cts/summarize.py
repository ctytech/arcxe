#!/usr/bin/env python3
"""summarize.py: the table of a conformance run, and the cases that did not pass.

usage: summarize.py <results dir> [--fails <file>] [--markdown]

Reads <results dir>/lists/<group>.txt (what was to run) and <results dir>/<group>/results.csv (what
run_cts.py recorded). One row per group: cases, passed, failed, not supported, crashed, timed out, other.

  passed          Pass, and QualityWarning / CompatibilityWarning (counted, and shown in the last column)
  failed          Fail, ResourceError, InternalError, DeviceLost
  not supported   NotSupported
  crashed         the deqp-vk process died with the case open
  timed out       the watchdog killed the process with the case open
  other           Waiver, NoStart, and Missing: a case of the list that has no result

--fails writes every case that is not passed or not supported, with its status and what deqp-vk said, one per
line, tab-separated: the input of the classification.

--reasons <status> prints, per group, what deqp-vk said about the cases with that status (for example
NotSupported), with the numbers in the text taken out, and how many cases each reason has: whether what is
"not supported" here is what should be.

--notsupported sorts the cases that are not supported into three kinds, per group:
  by design   what passes a file descriptor or needs DRM: left out of this port on purpose
              (external memory, semaphores and fences as descriptors, dma-buf, DRM format modifiers, DRM nodes)
  queues      the case wants a queue this stack does not offer: a compute-only queue, or a second queue that
              can do the operation. On Linux ANV makes compute queues out of the card's compute engines, which
              ArcXe.kext does not set up yet (video queues likewise)
  other       everything else: what ANV does not have on a DG2 on any system, what the hardware lacks, other
              platforms' handle types, features the suite tests for other vendors

Python 3.9, standard library only.
"""
import collections
import csv
import os
import sys

PASS = ("Pass", "QualityWarning", "CompatibilityWarning")
FAIL = ("Fail", "ResourceError", "InternalError", "DeviceLost")


def reasons(res, want):
    import re
    for g in sorted(os.listdir(res)):
        rpath = os.path.join(res, g, "results.csv")
        if not os.path.exists(rpath):
            continue
        c = collections.Counter()
        with open(rpath, newline="") as f:
            for row in csv.reader(f):
                if len(row) >= 5 and row[1] == want:
                    text = re.sub(r" at [A-Za-z0-9_]+\.[ch]pp:\d+", "", row[4])
                    text = re.sub(r"0x[0-9a-fA-F]+|\d+", "N", text)
                    c[text[:150]] += 1
        if c:
            print("== %s: %d %s" % (g, sum(c.values()), want))
            for text, n in c.most_common(40):
                print("%7d  %s" % (n, text))


# what deqp-vk says, or the case is called, when it needs something this port leaves out on purpose
BY_DESIGN_TEXT = (r"external_(memory|semaphore|fence)_fd|external_memory_dma_buf|image_drm_format_modifier|physical_device_drm|"
                  r"external_memory_acquire_unmodified|queue_family_foreign|map_memory_placed|dma_heap|"
                  r"doesn't support dup|sending file descriptors|doesn't support (exporting|importing) in external type")
BY_DESIGN_NAME = r"[._](opaque_fd|sync_fd|dma_buf)([._]|$)"
# ... unless it is another system's kind of handle, which Linux does not have either
OTHER_OS = r"win32|zircon|fuchsia|android|_ahb|d3d|keyed_mutex"
QUEUES_TEXT = (r"Exclusive compute queue not supported|No queue supporting (read|write) operation|No suitable queue pairs found|"
               r"No matching queue found: findQueueFamilyIndexWithCaps\(requiredCaps=0x(2|20)\b")


def notsupported(res, md):
    import re
    design_text, design_name, queues = re.compile(BY_DESIGN_TEXT), re.compile(BY_DESIGN_NAME), re.compile(QUEUES_TEXT)
    other_os = re.compile(OTHER_OS, re.I)
    names = [g for g in sorted(os.listdir(res)) if os.path.exists(os.path.join(res, g, "results.csv"))]
    order = os.path.join(res, "lists.log")
    if os.path.exists(order):
        seen = []
        with open(order) as f:
            for line in f:
                w = line.split()
                if w and w[0] in names and w[0] not in seen:
                    seen.append(w[0])
        names = seen
    total = collections.Counter()
    rows = []
    for g in names:
        c = collections.Counter()
        with open(os.path.join(res, g, "results.csv"), newline="") as f:
            for row in csv.reader(f):
                if len(row) < 5 or row[1] != "NotSupported":
                    continue
                if queues.search(row[4]):
                    c["queues"] += 1
                elif (design_text.search(row[4]) or design_name.search(row[0])) and not other_os.search(row[0] + " " + row[4]):
                    c["design"] += 1
                else:
                    c["other"] += 1
                c["all"] += 1
        total.update(c)
        rows.append((g, c))
    cols = ("all", "design", "queues", "other")
    heads = ("not supported", "by design", "queues", "other")
    if md:
        print("| group | " + " | ".join(heads) + " |")
        print("|---|" + "---:|" * len(heads))
        for g, c in rows:
            print("| `%s` | " % g + " | ".join("%d" % c[k] for k in cols) + " |")
        print("| **all** | " + " | ".join("**%d**" % total[k] for k in cols) + " |")
    else:
        print("%-12s" % "group" + "".join("%15s" % h for h in heads))
        for g, c in rows:
            print("%-12s" % g + "".join("%15d" % c[k] for k in cols))
        print("%-12s" % "all" + "".join("%15d" % total[k] for k in cols))


def main():
    args = sys.argv[1:]
    md = "--markdown" in args
    fails_path = None
    if "--fails" in args:
        fails_path = args[args.index("--fails") + 1]
    res = args[0]
    if "--reasons" in args:
        return reasons(res, args[args.index("--reasons") + 1])
    if "--notsupported" in args:
        return notsupported(res, "--markdown" in args)
    lists = os.path.join(res, "lists")
    groups = []
    order = os.path.join(res, "lists.log")
    names = [f[:-4] for f in sorted(os.listdir(lists)) if f.endswith(".txt")]
    if os.path.exists(order):       # keep the subset's order
        seen = []
        with open(order) as f:
            for line in f:
                w = line.split()
                if w and w[0] in names and w[0] not in seen:
                    seen.append(w[0])
        names = seen + [n for n in names if n not in seen]
    fails = []
    total = collections.Counter()
    rows = []
    for g in names:
        with open(os.path.join(lists, g + ".txt")) as f:
            cases = [l.strip() for l in f if l.strip()]
        results = {}
        rpath = os.path.join(res, g, "results.csv")
        secs = 0.0
        if os.path.exists(rpath):
            with open(rpath, newline="") as f:
                for row in csv.reader(f):
                    if len(row) >= 5:
                        results[row[0]] = (row[1], row[4])
                        secs += float(row[2])
        elif not os.path.isdir(os.path.join(res, g)):
            continue
        c = collections.Counter()
        for case in cases:
            status, detail = results.get(case, ("Missing", ""))
            if status in PASS:
                c["pass"] += 1
                if status != "Pass":
                    c["warn"] += 1
            elif status in FAIL:
                c["fail"] += 1
            elif status == "NotSupported":
                c["notsup"] += 1
            elif status == "Crash":
                c["crash"] += 1
            elif status == "Timeout":
                c["timeout"] += 1
            else:
                c["other"] += 1
            if status not in PASS and status != "NotSupported":
                fails.append((g, case, status, detail))
        c["cases"] = len(cases)
        total.update(c)
        rows.append((g, c, secs))
    cols = ("cases", "pass", "fail", "notsup", "crash", "timeout", "other", "warn")
    heads = ("cases", "passed", "failed", "not supported", "crashed", "timed out", "other", "(warnings)")
    if md:
        print("| group | " + " | ".join(heads) + " |")
        print("|---|" + "---:|" * len(heads))
        for g, c, secs in rows:
            print("| `%s` | " % g + " | ".join("%d" % c[k] for k in cols) + " |")
        print("| **all** | " + " | ".join("**%d**" % total[k] for k in cols) + " |")
    else:
        print("%-12s" % "group" + "".join("%14s" % h for h in heads) + "%10s" % "seconds")
        for g, c, secs in rows:
            print("%-12s" % g + "".join("%14d" % c[k] for k in cols) + "%10.0f" % secs)
        print("%-12s" % "all" + "".join("%14d" % total[k] for k in cols))
    if fails_path:
        with open(fails_path, "w") as f:
            for g, case, status, detail in fails:
                f.write("%s\t%s\t%s\t%s\n" % (g, case, status, detail.replace("\t", " ")))
        print("%d cases neither passed nor not supported: %s" % (len(fails), fails_path))


if __name__ == "__main__":
    main()
