#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Mutation testing without dependencies.

Applies one source mutation at a time (relational and logical operators,
arithmetic, boolean returns, negations, constants, deleted calls), rebuilds
the unit tests and runs them. A mutant that no test notices "survives" and
points at code the tests do not pin down.

Each worker gets its own copy of the tree and build directory, so mutants
build and run in parallel.

usage: tools/mutate.py [--jobs N] [--max N] [--seed S] [--filter REGEX]
                       [--out FILE] [FILES...]
FILES default to the protocol core: src/proto/*.cpp src/client/rdp_client.cpp
"""
import argparse
import concurrent.futures as cf
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# (name, pattern, replacement). Binary operators are matched with spaces
# around them, the project style, which keeps templates, shifts and
# pointers out of the way.
OPERATORS = [
    ("eq->ne", r" == ", " != "),
    ("ne->eq", r" != ", " == "),
    ("lt->le", r" < ", " <= "),
    ("le->lt", r" <= ", " < "),
    ("gt->ge", r" > ", " >= "),
    ("ge->gt", r" >= ", " > "),
    ("and->or", r" && ", " || "),
    ("or->and", r" \|\| ", " && "),
    ("add->sub", r" \+ ", " - "),
    ("sub->add", r" - ", " + "),
    ("mul->div", r" \* ", " / "),
    ("bitand->bitor", r" & ", " | "),
    ("bitor->bitand", r" \| ", " & "),
    ("shl->shr", r" << ", " >> "),
    ("shr->shl", r" >> ", " << "),
    ("true->false", r"\breturn true;", "return false;"),
    ("false->true", r"\breturn false;", "return true;"),
    ("drop-not", r"\(!(?=[A-Za-z_(])", "("),
    ("inc->dec", r"\+\+", "--"),
    ("const+1", r"(?<![\w.])(0x[0-9A-Fa-f]+|\d+)(?![\w.'])", None),
    ("delete-call", r"^(\s+)([A-Za-z_][\w.\->]*\(.*\);)\s*$", None),
]

SKIP_LINE = re.compile(r"^\s*(#|//|\*|/\*)|static_assert|constexpr .*=.*;\s*//")


def strip_strings(line):
    """Masks string and char literals and trailing comments so operators
    inside them are not mutated."""
    out = []
    i = 0
    q = None
    while i < len(line):
        c = line[i]
        if q:
            out.append(" ")
            if c == "\\":
                out.append(" ")
                i += 1
            elif c == q:
                q = None
        elif c in "\"'":
            # digit separators (1'000) are not char literals
            if c == "'" and i > 0 and line[i - 1].isdigit():
                out.append(c)
            else:
                q = c
                out.append(" ")
        elif line.startswith("//", i):
            break
        else:
            out.append(c)
        i += 1
    return "".join(out).ljust(len(line))


def mutants_for(path):
    rel = os.path.relpath(path, ROOT)
    with open(path) as f:
        lines = f.read().split("\n")
    result = []
    for n, line in enumerate(lines):
        if SKIP_LINE.search(line) or not line.strip():
            continue
        masked = strip_strings(line)
        for name, pat, rep in OPERATORS:
            for m in re.finditer(pat, masked, re.M):
                s, e = m.span()
                if name == "const+1":
                    lit = line[s:e]
                    if lit.lower().startswith("0x"):
                        new = hex(int(lit, 16) + 1)
                    elif len(lit) > 1 and lit.startswith("0"):  # octal, as in 0600
                        new = "0" + format(int(lit, 8) + 1, "o")
                    else:
                        new = str(int(lit) + 1)
                    mutated = line[:s] + new + line[e:]
                elif name == "delete-call":
                    if re.match(r"\s*(return|if|for|while|case|else)\b", line):
                        continue
                    mutated = m.group(1) + "(void)0;  // deleted"
                else:
                    mutated = line[:s] + rep + line[e:]
                if mutated != line:
                    result.append((rel, n, name, line, mutated))
    return result


class Worker:
    def __init__(self, idx, base, sanitize=False):
        self.dir = os.path.join(base, "w%d" % idx)
        os.makedirs(self.dir)
        for d in ("src", "tests", "tools", "fuzz"):
            shutil.copytree(os.path.join(ROOT, d), os.path.join(self.dir, d))
        shutil.copy(os.path.join(ROOT, "CMakeLists.txt"), self.dir)
        os.symlink(os.path.join(ROOT, "3rdparty"), os.path.join(self.dir, "3rdparty"))
        self.build = os.path.join(self.dir, "build")
        self.timeout = 120 if sanitize else 20  # seconds per test binary
        gen = ["-G", "Ninja"] if shutil.which("ninja") else []
        subprocess.run(["cmake", "-S", self.dir, "-B", self.build, "-DCMAKE_BUILD_TYPE=Release",
                        "-DURDPC_BUILD_TOOLS=OFF", "-DURDPC_BUILD_APP=OFF", "-DURDPC_SANITIZE=" + ("ON" if sanitize else "OFF")] + gen, check=True, stdout=subprocess.DEVNULL)
        # the whole clean tree first: ctest knows a test's binary only once it is built
        if subprocess.run(["cmake", "--build", self.build, "-j", "2"], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode != 0:
            raise RuntimeError("clean tree does not build in " + self.dir)
        self.tests = self._test_names()
        if self._run_tests() is not None:
            raise RuntimeError("tests fail on the clean tree")

    def _test_names(self):
        """Every unit test binary ctest runs in this configuration, not only the protocol ones."""
        out = subprocess.run(["ctest", "--show-only=json-v1"], cwd=self.build, check=True,
                             capture_output=True, text=True).stdout
        names = []
        for t in json.loads(out)["tests"]:
            cmd = t.get("command") or []
            if len(cmd) == 1 and os.path.dirname(os.path.abspath(cmd[0])) == os.path.abspath(self.build):
                names.append(os.path.basename(cmd[0]))
        if not names:
            raise RuntimeError("no unit tests found in " + self.build)
        return names

    def _build(self):
        r = subprocess.run(["cmake", "--build", self.build, "-j", "2", "--target"] + self.tests,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return r.returncode == 0

    def _run_tests(self):
        """None if every test passes, else the name of the first failing one."""
        for t in self.tests:
            try:
                r = subprocess.run([os.path.join(self.build, t)], stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, timeout=self.timeout)
                if r.returncode != 0:
                    return t
            except subprocess.TimeoutExpired:
                return t + " (timeout)"
        return None

    def run(self, mutant):
        rel, n, name, old, new = mutant
        path = os.path.join(self.dir, rel)
        with open(path) as f:
            original = f.read()
        lines = original.split("\n")
        lines[n] = new
        try:
            with open(path, "w") as f:
                f.write("\n".join(lines))
            if not self._build():
                return "invalid", None
            failed = self._run_tests()
            return ("killed", failed) if failed else ("survived", None)
        finally:
            with open(path, "w") as f:
                f.write(original)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    ap.add_argument("--max", type=int, default=0, help="sample at most N mutants (0 = all)")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--filter", default="", help="only operators matching this regex")
    ap.add_argument("--out", default="", help="write the survivor report here")
    ap.add_argument("--sanitize", action="store_true",
                    help="build with ASan/UBSan, so mutants that only read out of bounds are killed too (slower)")
    args = ap.parse_args()

    files = args.files or sorted(
        [os.path.join(ROOT, "src/proto", f) for f in os.listdir(os.path.join(ROOT, "src/proto"))
         if f.endswith(".cpp")] + [os.path.join(ROOT, "src/client/rdp_client.cpp")])
    mutants = []
    for f in files:
        mutants += mutants_for(os.path.abspath(f))
    if args.filter:
        mutants = [m for m in mutants if re.search(args.filter, m[2])]
    random.Random(args.seed).shuffle(mutants)
    if args.max:
        mutants = mutants[:args.max]
    print("%d mutants, %d workers" % (len(mutants), args.jobs), flush=True)

    base = tempfile.mkdtemp(prefix="urdpc-mutate-")
    try:
        # each worker configures and builds a clean tree first: in parallel, not one by one
        with cf.ThreadPoolExecutor(args.jobs) as ex:
            workers = list(ex.map(lambda i: Worker(i, base, args.sanitize), range(args.jobs)))
        print("workers ready, tests: " + " ".join(workers[0].tests), flush=True)
        free = list(workers)
        lock = threading.Lock()
        counts = {"killed": 0, "survived": 0, "invalid": 0}
        survivors = []
        done = [0]
        start = time.time()

        def task(m):
            with lock:
                w = free.pop()
            try:
                status, _ = w.run(m)
            finally:
                with lock:
                    free.append(w)
            with lock:
                counts[status] += 1
                done[0] += 1
                if status == "survived":
                    survivors.append(m)
                if done[0] % 25 == 0 or done[0] == len(mutants):
                    valid = counts["killed"] + counts["survived"]
                    print("%d/%d  killed %d  survived %d  invalid %d  score %.1f%%  %.0fs" % (
                        done[0], len(mutants), counts["killed"], counts["survived"], counts["invalid"],
                        100.0 * counts["killed"] / valid if valid else 0, time.time() - start), flush=True)

        with cf.ThreadPoolExecutor(args.jobs) as ex:
            list(ex.map(task, mutants))

        survivors.sort()
        report = []
        for rel, n, name, old, new in survivors:
            report.append("%s:%d [%s]\n  - %s\n  + %s" % (rel, n + 1, name, old.strip(), new.strip()))
        valid = counts["killed"] + counts["survived"]
        summary = "mutation score %.1f%% (%d killed, %d survived, %d did not build)" % (
            100.0 * counts["killed"] / valid if valid else 0, counts["killed"], counts["survived"],
            counts["invalid"])
        text = summary + "\n\n" + "\n".join(report) + "\n"
        if args.out:
            with open(args.out, "w") as f:
                f.write(text)
        print(text)
        return 0
    finally:
        shutil.rmtree(base, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
