#!/usr/bin/env python3
"""run_cts.py: run a list of dEQP-VK cases on the card, a chunk of them per deqp-vk process, under a watchdog.

A case that crashes the process or hangs it costs that one case: the runner reads the suite's own result log
(the .qpa file deqp-vk writes and flushes case by case) while the process runs, so it knows which case was
open when the process died or stopped moving. That case is recorded as Crash or Timeout, and a new process
goes on with the cases after it. Nothing is filtered: every case of the list ends up in results.csv with what
deqp-vk said about it, or with what happened to its process.

usage: run_cts.py --deqp <deqp-vk> --lib <Vulkan library> --cases <case list> --out <directory> [options]

  --cases <file>         case names, one per line (the format of the suite's mustpass lists)
  --archive <dir>        where deqp-vk's data directory "vulkan" is (default: the directory deqp-vk is in)
  --chunk <n>            cases per process (default 500)
  --jobs <n>             processes at once (default 1)
  --case-timeout <s>     a case that has been open this long is killed with its process (default 120)
  --start-timeout <s>    a process that has had no case open this long, before its first case or since a case
                         ended, is killed (default 120)
  --event-cmd <command>  run through sh after every crash, timeout or lost device; its output goes into
                         events.log (for example: the tail of the driver's trace)
  --resume               keep what results.csv already has and run only the cases that are not in it
  --env K=V              environment for deqp-vk (repeatable)
  --deqp-arg <arg>       one more argument for deqp-vk (repeatable)

Written to <directory>: results.csv (case, status, seconds, process, detail), events.log, summary.txt, and
per process NNNNN.cases, NNNNN.qpa (the suite's log) and NNNNN.out (what deqp-vk printed).

Status is deqp-vk's own word (Pass, Fail, NotSupported, QualityWarning, CompatibilityWarning, ResourceError,
InternalError, Waiver, DeviceLost, ...) or one of the runner's: Crash (the process died with the case open),
Timeout (the watchdog killed it with the case open), NoStart (three processes in a row died or hung before
their first case; the run stops, the case they were to begin with says so and the rest stay Missing).

Python 3.9, standard library only: it runs on the machine with the card.
"""
import argparse
import collections
import csv
import os
import re
import signal
import subprocess
import sys
import threading
import time

BEGIN = "#beginTestCaseResult "
END = "#endTestCaseResult"
TERMINATE = "#terminateTestCaseResult"
SESSION_END = "#endSession"               # written when deqp-vk closes its log, after it has printed its totals
RESULT_RE = re.compile(r'<Result\s+StatusCode="([^"]+)"\s*>(.*?)</Result>', re.S)
RUNNER_STATUSES = ("Crash", "Timeout", "NoStart", "Missing")


def unxml(s):
    for a, b in (("&lt;", "<"), ("&gt;", ">"), ("&quot;", '"'), ("&apos;", "'"), ("&amp;", "&")):
        s = s.replace(a, b)
    return " ".join(s.split())


class LogReader:
    """Follows a .qpa file as deqp-vk writes it. finished: (case, status, seconds, detail) in order."""

    def __init__(self, path):
        self.path = path
        self.pos = 0
        self.tail = b""
        self.open_case = None
        self.open_since = None
        self.block = []
        self.finished = []
        self.last_end = None              # when the last finished case ended
        self.session_ended = False        # the log's #endSession has been read

    def poll(self):
        try:
            with open(self.path, "rb") as f:
                f.seek(self.pos)
                data = f.read()
        except OSError:
            return
        if not data:
            return
        self.pos += len(data)
        data = self.tail + data
        lines = data.split(b"\n")
        self.tail = lines.pop()
        now = time.monotonic()
        for raw in lines:
            line = raw.decode("utf-8", "replace")
            if line.startswith(BEGIN):
                self.open_case = line[len(BEGIN):].strip()
                self.open_since = now
                self.block = []
            elif self.open_case is not None and (line.startswith(END) or line.startswith(TERMINATE)):
                text = "\n".join(self.block)
                m = RESULT_RE.search(text)
                if m:
                    status, detail = m.group(1), unxml(m.group(2))
                elif line.startswith(TERMINATE):
                    status, detail = "Crash", "deqp-vk: " + line[len(TERMINATE):].strip()
                else:
                    status, detail = "InternalError", "no result in the log"
                self.finished.append((self.open_case, status, now - self.open_since, detail))
                self.last_end = now
                self.open_case = None
                self.block = []
            elif line.startswith(SESSION_END):
                self.session_ended = True
            elif self.open_case is not None:
                self.block.append(line)


class Runner:
    def __init__(self, args, cases, done):
        self.args = args
        self.lock = threading.Lock()
        self.queue = collections.deque()
        for i in range(0, len(cases), args.chunk):
            self.queue.append(cases[i:i + args.chunk])
        self.results = dict(done)           # case -> (status, seconds, process, detail)
        self.order = list(cases)
        self.nproc = 0
        self.no_start = 0
        self.stop = False
        self.t0 = time.monotonic()
        self.csv_file = open(os.path.join(args.out, "results.csv"), "a", newline="")
        self.csv = csv.writer(self.csv_file)
        self.events = open(os.path.join(args.out, "events.log"), "a")
        self.total = len(cases)
        self.last_note = 0.0

    def record(self, case, status, seconds, proc, detail):
        with self.lock:
            self.results[case] = (status, seconds, proc, detail)
            self.csv.writerow([case, status, "%.3f" % seconds, proc, detail[:2000]])
            self.csv_file.flush()

    def event(self, text):
        stamp = time.strftime("%Y-%m-%d %H:%M:%S")
        with self.lock:
            self.events.write("[%s] %s\n" % (stamp, text))
            self.events.flush()
        if self.args.event_cmd:
            try:
                out = subprocess.run(self.args.event_cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     timeout=60).stdout.decode("utf-8", "replace")
            except Exception as e:  # the command is evidence, not part of the run
                out = "event command failed: %r\n" % (e,)
            with self.lock:
                for l in out.splitlines():
                    self.events.write("    | %s\n" % l)
                self.events.flush()

    def progress(self, force=False):
        now = time.monotonic()
        if not force and now - self.last_note < self.args.note_every:
            return
        self.last_note = now
        with self.lock:
            c = collections.Counter(v[0] for v in self.results.values())
            n = len(self.results)
        parts = " ".join("%s=%d" % kv for kv in sorted(c.items()))
        print("[%6.0f s] %d of %d  %s" % (now - self.t0, n, self.total, parts), flush=True)

    def worker(self):
        while True:
            with self.lock:
                if self.stop or not self.queue:
                    return
                chunk = self.queue.popleft()
                self.nproc += 1
                proc_no = self.nproc
            rest = self.run_process(proc_no, chunk)
            if rest:
                with self.lock:
                    self.queue.appendleft(rest)

    def run_process(self, proc_no, chunk):
        """Runs one deqp-vk over chunk. Returns the cases that still have to run (after a death), or []."""
        a = self.args
        base = os.path.join(a.out, "%05d" % proc_no)
        with open(base + ".cases", "w") as f:
            f.write("\n".join(chunk) + "\n")
        cmd = [a.deqp, "--deqp-caselist-file=" + base + ".cases", "--deqp-log-filename=" + base + ".qpa",
               "--deqp-vk-library-path=" + a.lib, "--deqp-archive-dir=" + a.archive,
               "--deqp-log-images=disable", "--deqp-log-shader-sources=disable", "--deqp-shadercache=disable",
               "--deqp-log-flush=enable", "--deqp-terminate-on-device-lost=enable"] + a.deqp_arg
        env = dict(os.environ)
        for kv in a.env:
            k, _, v = kv.partition("=")
            env[k] = v
        out = open(base + ".out", "wb")
        started = time.monotonic()
        p = subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, cwd=a.archive, env=env,
                             start_new_session=True)
        log = LogReader(base + ".qpa")
        taken = 0
        killed = None
        while True:
            rc = p.poll()
            log.poll()
            for case, status, secs, detail in log.finished[taken:]:
                self.record(case, status, secs, proc_no, detail)
            taken = len(log.finished)
            self.progress()
            if rc is not None:
                break
            now = time.monotonic()
            if log.open_case is not None and now - log.open_since > a.case_timeout:
                killed = "case open for %.0f s" % (now - log.open_since)
            elif log.open_case is None and not log.finished and now - started > a.start_timeout:
                killed = "no case opened after %.0f s" % (now - started)
            elif log.open_case is None and log.finished and now - log.last_end > a.start_timeout:
                # (after a case: the suite's teardown of its device, or of a lost one, can wait for good)
                killed = "no case open for %.0f s after %s" % (now - log.last_end, log.finished[-1][0])
            if killed:
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                p.wait()
                rc = p.returncode
                log.poll()
                for case, status, secs, detail in log.finished[taken:]:
                    self.record(case, status, secs, proc_no, detail)
                taken = len(log.finished)
                break
            time.sleep(0.05)
        out.close()

        ran = [c for c, _, _, _ in log.finished]
        ran_set = set(ran)
        left = [c for c in chunk if c not in ran_set]
        if not left:
            # deqp-vk ends with status 1 when a case of its list failed; only a death or a kill after the last case is
            # an event
            if rc < 0 or killed:
                self.event("process %d: every case has a result, then: %s" % (proc_no, killed or describe_rc(rc)))
            with self.lock:
                self.no_start = 0
            return []

        tail = last_lines(base + ".out", 12)
        victim = log.open_case
        if victim is not None:
            secs = time.monotonic() - log.open_since
            if killed:
                self.record(victim, "Timeout", secs, proc_no, "killed by the watchdog: " + killed)
                self.event("process %d: TIMEOUT in %s (%s)\n%s" % (proc_no, victim, killed, indent(tail)))
            else:
                self.record(victim, "Crash", secs, proc_no, "deqp-vk died: %s; last output: %s" % (describe_rc(rc), tail[-1] if tail else ""))
                self.event("process %d: CRASH in %s (%s)\n%s" % (proc_no, victim, describe_rc(rc), indent(tail)))
            with self.lock:
                self.no_start = 0
            return [c for c in left if c != victim]

        if (ran and rc == 0) or (log.session_ended and said_done(base + ".out")):
            # deqp-vk ended in good order and did not run everything it was given: names it does not know. Good order
            # is exit status 0 after a case, or the end of its log's session after it printed that it was done and
            # not aborted: it exits with 1 when a case of the list failed, and runs nothing from a list of names it
            # does not know.
            for c in left:
                self.record(c, "Missing", 0.0, proc_no, "deqp-vk ended without running it (not in this build's case tree?)")
            self.event("process %d: %d case(s) not run by deqp-vk, first %s (%s)" % (proc_no, len(left), left[0], killed or describe_rc(rc)))
            return []
        if ran:
            # died between two cases (for example while ending one after a lost device): nobody to blame
            self.event("process %d: died between cases after %s (%s)\n%s" % (proc_no, ran[-1], killed or describe_rc(rc), indent(tail)))
            with self.lock:
                self.no_start = 0
            return left

        # nothing ran at all
        with self.lock:
            self.no_start += 1
            n = self.no_start
        self.event("process %d: no case ran (%s), attempt %d\n%s" % (proc_no, killed or describe_rc(rc), n, indent(tail)))
        if n >= 3:
            self.record(left[0], "NoStart", 0.0, proc_no, "three processes in a row ran nothing: %s; %s" % (killed or describe_rc(rc), tail[-1] if tail else ""))
            with self.lock:
                self.stop = True
            return []
        return left

    def run(self):
        threads = [threading.Thread(target=self.worker) for _ in range(self.args.jobs)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.progress(force=True)


def describe_rc(rc):
    if rc is None:
        return "still running"
    if rc < 0:
        try:
            return "signal %s" % signal.Signals(-rc).name
        except ValueError:
            return "signal %d" % -rc
    return "exit status %d" % rc


def last_lines(path, n):
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - 8192))
            return [l for l in f.read().decode("utf-8", "replace").splitlines() if l.strip()][-n:]
    except OSError:
        return []


def said_done(path):
    """True when deqp-vk printed "DONE!" and not "Test run was ABORTED!": it went through its whole list. (A run it
    ended early, after a lost device or a ResourceError, prints both; a platform failure prints "ABORTED!".)"""
    try:
        with open(path, "rb") as f:
            lines = set(l.strip() for l in f)
    except OSError:
        return False
    return b"DONE!" in lines and b"Test run was ABORTED!" not in lines


def indent(lines):
    return "\n".join("    > " + l for l in lines)


def summarize(out, order, results):
    c = collections.Counter()
    for case in order:
        c[results.get(case, ("Missing",))[0]] += 1
    with open(os.path.join(out, "summary.txt"), "w") as f:
        f.write("%d cases\n" % len(order))
        for k, v in sorted(c.items(), key=lambda kv: -kv[1]):
            f.write("%-22s %d\n" % (k, v))
    return c


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--deqp", required=True)
    ap.add_argument("--lib", required=True)
    ap.add_argument("--cases", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--archive")
    ap.add_argument("--chunk", type=int, default=500)
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--case-timeout", type=float, default=120.0)
    ap.add_argument("--start-timeout", type=float, default=120.0)
    ap.add_argument("--event-cmd")
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--deqp-arg", action="append", default=[])
    ap.add_argument("--note-every", type=float, default=30.0)
    args = ap.parse_args()

    args.deqp = os.path.abspath(args.deqp)
    args.lib = os.path.abspath(args.lib)
    args.out = os.path.abspath(args.out)
    args.archive = os.path.abspath(args.archive or os.path.dirname(args.deqp))
    for p in (args.deqp, args.lib, os.path.join(args.archive, "vulkan")):
        if not os.path.exists(p):
            sys.exit("run_cts: %s is not there" % p)
    with open(args.cases) as f:
        cases = [l.strip() for l in f if l.strip() and not l.startswith("#")]
    seen = set()
    cases = [c for c in cases if not (c in seen or seen.add(c))]
    os.makedirs(args.out, exist_ok=True)

    done = {}
    rpath = os.path.join(args.out, "results.csv")
    if os.path.exists(rpath):
        if not args.resume:
            sys.exit("run_cts: %s has results already (use --resume, or another --out)" % args.out)
        with open(rpath, newline="") as f:
            for row in csv.reader(f):
                if len(row) >= 5:
                    done[row[0]] = (row[1], float(row[2]), int(row[3]), row[4])
    todo = [c for c in cases if c not in done]

    r = Runner(args, todo, done)
    r.order = cases
    r.total = len(cases)
    if done:
        r.nproc = max(v[2] for v in done.values())
    print("run_cts: %d cases (%d already have a result), %d per process, %d process(es) at once, %s"
          % (len(cases), len(cases) - len(todo), args.chunk, args.jobs, args.out), flush=True)
    r.run()
    c = summarize(args.out, cases, r.results)
    print("run_cts: " + " ".join("%s=%d" % kv for kv in sorted(c.items())) + "  (%.0f s)" % (time.monotonic() - r.t0))
    return 0 if not r.stop else 3


if __name__ == "__main__":
    sys.exit(main())
