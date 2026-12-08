#!/usr/bin/env python3
"""Summarise logs/stacks.log, the PS5 title's thread samples (runtime/platform/ps5_title.c sampler_main).

Each sample block starts with "---- <seconds> s" and holds one line per thread of ours, "name: addr addr ...", the
innermost frame first. "+0x..." addresses are offsets in the title's image and are symbolised with llvm-symbolizer
against the symbols ELF the build kept; bare addresses are in system libraries (libkernel's waits among them).

Threads share names (every guest thread is "guest"), and the sampler walks the live thread list in the same order
each time, so a thread is told apart by its name and its position among the threads of that name: guest#0, guest#1...

The report says, per thread, where its samples fell (the innermost three frames, symbolised), which game functions
the guest threads were in or waiting from, and a timeline with one letter per thread and sample:
  W  waiting (a libkernel frame on top, called from our wait functions)
  R  running our code or game code
  K  in another libkernel call
  -  not sampled (thread gone, or did not answer)
A freeze shows as rows where the game threads stay W while one letter stays R: that thread is what the rest wait on.

Usage: stack_profile.py stacks.log symbols.elf [--symbolizer PATH] > profile.txt
"""

import argparse
import collections
import json
import os
import re
import subprocess
import sys

WAIT_FUNCS = ("word_wait", "word_wait_bounded", "plat_cond_wait", "plat_cond_wait_ns", "plat_event_wait", "lk_sleep",
              "nap_ns", "plat_sleep_ms", "plat_wait_ns", "block", "block_inner", "plat_mutex_lock", "sleep_until",
              "wait_until", "plat_thread_join_ns")


def parse(path):
    samples = []           # [(seconds, [(slot, [addr...] or None)])]
    cur = None
    with open(path, errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\n")
            m = re.match(r"---- ([0-9.]+) s", line)
            if m:
                cur = (float(m.group(1)), [])
                samples.append(cur)
                continue
            if cur is None or ":" not in line:
                continue
            name, rest = line.split(":", 1)
            rest = rest.strip()
            addrs = None if ("not signalled" in rest or "did not answer" in rest) else rest.split()
            cur[1].append((name.strip(), addrs))
    # Number threads of one name in order of appearance within each sample
    out = []
    for t, threads in samples:
        seen = collections.Counter()
        named = []
        for name, addrs in threads:
            named.append((f"{name}#{seen[name]}", addrs))
            seen[name] += 1
        out.append((t, named))
    return out


def symbolize(addrs, elf, tool):
    """Map '+0x..' strings to (function, file:line), innermost inline frame first, outermost function last."""
    want = sorted({a for a in addrs if a.startswith("+")})
    names = {}
    if not want:
        return names
    p = subprocess.run([tool, "--obj", elf, "--output-style=JSON", "-f", "-C"],
                       input="\n".join(a[1:] for a in want) + "\n", capture_output=True, text=True, check=False)
    lines = [l for l in p.stdout.splitlines() if l.strip()]
    if len(lines) != len(want):
        sys.exit(f"stack_profile: {tool} answered {len(lines)} lines for {len(want)} addresses: {p.stderr.strip()}")
    for a, l in zip(want, lines):
        j = json.loads(l)
        syms = j.get("Symbol") or []
        chain = []
        for s in syms:
            fn = s.get("FunctionName") or "??"
            fl = os.path.basename(s.get("FileName") or "")
            ln = s.get("Line") or 0
            chain.append(f"{fn} ({fl}:{ln})" if fl else fn)
        names[a] = chain or [a]
    return names


def frame_name(a, names):
    if a.startswith("+"):
        return names.get(a, [a])[0]
    return f"lib {a}"


def func_of(a, names):
    """The innermost function name alone, without file and line."""
    return frame_name(a, names).split(" (")[0]


def state(addrs, names):
    if addrs is None:
        return "-"
    if not addrs:
        return "?"
    if addrs[0].startswith("+"):
        return "R"
    # A libkernel frame on top: a wait when our caller is one of the wait functions
    for a in addrs[1:4]:
        if a.startswith("+") and func_of(a, names) in WAIT_FUNCS:
            return "W"
    return "K"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("stacks")
    ap.add_argument("elf")
    ap.add_argument("--symbolizer", default=os.path.expanduser(
        "~/xc2-ps5/toolchain/LLVM-22.1.8-Linux-X64/bin/llvm-symbolizer"))
    ap.add_argument("--top", type=int, default=6, help="stacks listed per thread (default 6)")
    ap.add_argument("--thread", action="append", default=[],
                    help="a thread to look into (e.g. 'guest main#0'): the share of its samples each function appears "
                         "in, and its most common whole stacks; may be given more than once")
    args = ap.parse_args()

    samples = parse(args.stacks)
    if not samples:
        sys.exit("stack_profile: no samples (lines starting with '---- ') in " + args.stacks)
    every = [a for _, th in samples for _, ad in th if ad for a in ad]
    names = symbolize(every, args.elf, args.symbolizer)

    slots = []
    for _, th in samples:
        for s, _ in th:
            if s not in slots:
                slots.append(s)

    print(f"{len(samples)} samples from {samples[0][0]:.1f} s to {samples[-1][0]:.1f} s, {len(slots)} threads\n")

    # Per thread: share of samples by state, then its most common innermost three frames
    print("==== threads: where their samples fell")
    for s in slots:
        stacks = [ad for _, th in samples for n, ad in th if n == s]
        st = collections.Counter(state(ad, names) for ad in stacks)
        total = len(stacks)
        summary = ", ".join(f"{k} {100 * v / total:.0f}%" for k, v in st.most_common())
        print(f"\n{s}: {total} samples; {summary}")
        sig = collections.Counter()
        for ad in stacks:
            if ad:
                sig[" <- ".join(frame_name(a, names) for a in ad[:3])] += 1
        for k, v in sig.most_common(args.top):
            print(f"  {100 * v / total:5.1f}%  {k}")

    # Guest threads: the game function each sample was in (running) or waiting from (the first lifted frame)
    print("\n==== game functions on the guest threads (the innermost game frame of each sample)")
    for want, title in (("R", "running"), ("W", "waiting from")):
        c = collections.Counter()
        n = 0
        for _, th in samples:
            for s, ad in th:
                if not s.startswith("guest#") or not ad or state(ad, names) != want:
                    continue
                n += 1
                for a in ad:
                    f = func_of(a, names)
                    if f.startswith("f_"):
                        c[f] += 1
                        break
        print(f"\n{title}: {n} samples")
        for k, v in c.most_common(15):
            print(f"  {100 * v / max(n, 1):5.1f}%  {k}")

    # Threads looked into: inclusive shares, then whole stacks
    for want in args.thread:
        stacks = [ad for _, th in samples for n, ad in th if n == want and ad]
        print(f"\n==== {want}: {len(stacks)} sampled stacks")
        if not stacks:
            continue
        inc = collections.Counter()
        for ad in stacks:
            for f in {func_of(a, names) for a in ad}:
                inc[f] += 1
        print("\nfunctions by the share of samples they appear in (anywhere in the stack):")
        for k, v in inc.most_common(40):
            print(f"  {100 * v / len(stacks):5.1f}%  {k}")
        whole = collections.Counter(" <- ".join(func_of(a, names) for a in ad) for ad in stacks)
        print("\nmost common whole stacks (innermost first):")
        for k, v in whole.most_common(15):
            print(f"  {100 * v / len(stacks):5.1f}%  {k}")

    # Timeline
    print("\n==== timeline (W waiting, R running, K other kernel call, - not sampled)")
    for i, s in enumerate(slots):
        print(f"  col {i:2d}: {s}")
    print()
    for t, th in samples:
        by = dict(th)
        row = "".join(state(by[s], names) if s in by else "-" for s in slots)
        print(f"{t:8.1f}  {row}")


if __name__ == "__main__":
    main()
