#!/usr/bin/env python3
"""Compare DeterministicBenchmark or OrderPathBenchmark runs and fail the build on a
latency regression.

Both sides are measured on the SAME CI runner inside the SAME job (see
.github/workflows/benchmark-gate.yml), so the delta reflects the code change and
not machine-to-machine variation. That is deliberately why there is no committed
baseline.json: Release builds use -march=native and GitHub's runner pool is
heterogeneous, so a stored baseline would be measured on different silicon than
the run it gates — which is exactly the failure mode that made the previous
version of this gate a permanent no-op.

Each side may be given several runs of the same binary. The MINIMUM is used: on a
shared runner the fastest sample is the one least contaminated by co-tenant
scheduler noise, so it is the stable statistic to compare. Comparing means or
single runs on shared hardware produces a gate that flakes and then gets disabled.

Usage:
    check_benchmark_regression.py --base base-*.json --head head-*.json
    check_benchmark_regression.py --selftest
"""
from __future__ import annotations

import argparse
import json
import math
import sys

# Per-metric thresholds, chosen from the measured noise floor rather than picked
# round. Method: 40 runs of one unchanged binary, reduced to eight disjoint
# min-of-5 groups (what this gate actually compares), then the worst delta
# between any two groups — i.e. the largest regression this gate could report
# for two builds that are byte-identical:
#
#     raw spread over 40 runs   p50 +24.6%    p99 +102.0%
#     min-of-5 false-delta      p50  +0.0%    p99  +18.5%
#
# So p50 after the min-of-N reduction is exact, and 10% there is a real, tight
# gate. p99 cannot be gated below ~20% without flaking no matter how the runs are
# reduced; 25% still catches a tail blowup, which is worth having since tail
# latency is the point of this engine.
#
# Do NOT tighten p99 toward p50's threshold without re-measuring. A gate that
# fails on unchanged code gets switched off, which is how the previous version of
# this gate ended up a no-op.
#
# CROSS-REFERENCE: these numbers are only valid for min-of-5. The sample count
# lives in .github/workflows/benchmark-gate.yml as the job-level env var
# BENCH_RUNS, which feeds both the run loop and the completeness assertion after
# it. The two files have no way to check each other, so the coupling is stated
# in both: reducing BENCH_RUNS raises the noise floor these thresholds were
# measured against, and at min-of-3 the p99 floor plausibly exceeds its own 25%
# limit. Re-measure before changing either, and change both together.
DEFAULT_GATES = {
    "p50": 10.0,
    "p99": 25.0,
}

# The other workloads, measured on 2026-12-30 on three hosted runners, 40 runs
# each: the worst false delta between min-of-5 groups, and in brackets between
# interleaved ones, which is how the gate runs.
#
#                     p50              p99
#     add-only        +9.5% (+4.6%)    +7.8% (+11.1%)
#     cancel-heavy    +9.5% (+4.8%)   +18.5% (+18.5%)
#     itch-listener   +6.2% (+3.1%)    +9.2%  (+8.3%)
#     deep-level      +3.5% (+3.5%)   +45.1% (+27.6%)
#
# deep-level's p99 is the one that 25% would fail on unchanged code. Its limit
# is set for what that workload is there to catch: a removal that walks the
# queue moved it by +6400%, and no other workload past its limit.
#
# journaled, measured the same way on the same day (its file is in memory there),
# on an EPYC 9V45, a Xeon 6975P-C and a Xeon 8573C:
#
#                     p50              p99              mean
#     journaled       +2.3% (+1.3%)    +3.2% (+2.2%)    +3.4% (+3.3%)
#
# Its mean is gated as well, because committing batches of 8 records instead of 64
# is not seen otherwise: it moved p50 by at most +9%, p99 by -28% to -40% (each
# write is smaller) and the mean by +28% to +93%. A commit per record moved p50 by
# +346% or more, a copy of the batch at each append by +48% or more. One more
# checksum per record (p50 +3% to +9%) passes.
#
# order-port and order-port-async time the OrderEngine binary from a client
# (benchmarks/OrderPathBenchmark.cpp), and are compared by min-of-10
# (ORDER_PATH_RUNS in the workflow). Measured on 2026-12-31 on 24 hosted runners,
# 12 each, 40 interleaved pairs of two separate builds of one commit: the worst
# false delta over every ten consecutive pairs, either side as the base.
#
#                            p50       p90       p99
#     order-port    AMD      +7.2%     +4.6%     +6.2%
#                   Intel    +8.8%    +19.9%    +19.9%
#     order-port-   AMD      +3.8%     +3.2%     +8.0%
#       async       Intel   +33.4%     +3.8%     +8.9%
#
# The Intel rows are a Xeon 6975P-C (and one Platinum 8573C), on which a run is now
# and then much faster than its neighbours; min-of-5 there was off by up to +33%
# and +52%. order-port-async's p50 cannot be gated even at min-of-10, so it is
# reported and its p90 is gated instead.
#
# What these limits see: a spin added to each order in the worker, on 6 runners. 20 us
# moved order-port's p50 by +26% or more and order-port-async's p90 by +13% or
# more, so it fails on each of them. 5 us or less can pass, and 10 us on some machines.
#
# The journal on the runner's real disk was measured too (4 runners) and is not a
# workload: min-of-5 was off by up to +31% at p50 and +29% at p99.
#
# A limit of None is printed and never fails.
WORKLOAD_GATES = {
    "deep-level": {"p50": 10.0, "p99": 100.0},
    "journaled": {"p50": 10.0, "p99": 25.0, "mean": 15.0},
    "order-port": {"p50": 15.0, "p99": 30.0},
    "order-port-async": {"p50": None, "p90": 10.0, "p99": 25.0},
}

# The workload identity of a run. Both sides must agree on all five, or the
# comparison is between two different benchmarks and means nothing.
#
# This is not hypothetical bookkeeping. The base side is built from an arbitrary
# historical merge base, so its binary may not run what head asked for. Today's
# DeterministicBenchmark rejects an unknown flag, but an old base that predates
# a flag may not, or may default it differently: `workload` (the order-flow
# shape) was left out of this tuple while a base and head disagreeing on it
# still compared equal on everything else (BENCH-13).
#
# `count` is the load-bearing one for size: `orders` is not in the JSON, but
# count is iterations x orders, so checking count catches a divergence in either.
WORKLOAD_KEYS = ("seed", "iterations", "mode", "workload", "count")

# Each benchmark process calibrates the timestamp counter against wall time over
# a single 100 ms sleep, and the resulting ratio multiplies every latency it
# reports. Head and base are separate processes, so they carry two independent
# calibrations: a 3% error in one is indistinguishable from a 3% code regression
# and is enough on its own to move p50 a third of the way to its limit. min-of-N
# cannot cancel it, because it is a per-process systematic multiplier rather
# than per-sample noise.
#
# Both sides run on one runner within seconds of each other, so their
# calibrations should agree closely. 1% is loose enough not to flake on a
# frequency-scaling shared runner, and tight enough that a drift large enough to
# masquerade as a code change is refused instead of reported as one.
TSC_TOLERANCE = 0.01


def load_runs(paths: list[str], side: str) -> list[tuple[str, dict]]:
    """Parse every benchmark JSON on one side exactly once.

    compare() needs three different things out of these files — the workload
    identity, the TSC calibration, and one minimum per gated metric. Asking each
    question separately meant re-opening and re-parsing all ten files once per
    question, and left the answers free to come from different reads of a file
    that changed in between.
    """
    runs = []
    for path in paths:
        try:
            with open(path) as handle:
                runs.append((path, json.load(handle)))
        except (OSError, json.JSONDecodeError) as exc:
            raise SystemExit(f"{path}: cannot read benchmark JSON ({exc})")
    if not runs:
        raise SystemExit(f"no benchmark runs supplied for {side}")
    return runs


def min_metric(runs: list[tuple[str, dict]], metric: str) -> float:
    """Return the minimum `latency_ns.<metric>` across already-parsed `runs`.

    Any malformed or nonsensical value raises — a comparison that cannot be made
    must fail the build, never silently pass.
    """
    values = []
    for path, data in runs:
        try:
            value = float(data["latency_ns"][metric])
        except (KeyError, TypeError, ValueError) as exc:
            raise SystemExit(f"{path}: no numeric latency_ns.{metric} ({exc})")
        # NaN and inf must be rejected explicitly: every comparison against NaN
        # is False, so `value <= 0` lets it through, `delta_pct` becomes NaN, and
        # `delta_pct > threshold` is False — the gate reports "ok" on unusable
        # data. That silent pass is the exact failure mode this file exists to
        # prevent, so the finiteness check comes first.
        if not math.isfinite(value) or value <= 0:
            raise SystemExit(f"{path}: latency_ns.{metric} is {value}; "
                             "expected a finite value > 0")
        values.append(value)
    return min(values)


def read_metric(paths: list[str], metric: str) -> float:
    """Minimum `latency_ns.<metric>` across `paths`, for callers holding paths
    rather than already-parsed runs."""
    return min_metric(load_runs(paths, metric), metric)


def workload_of(runs: list[tuple[str, dict]], side: str) -> dict:
    """Return the workload parameters shared by every run on one side.

    Every run on one side must describe the same workload; runs that disagree
    are not repeats of one measurement and cannot be reduced to one minimum.
    A missing key raises rather than being treated as "unknown" — an unverified
    workload is the thing this check exists to refuse.
    """
    seen: dict[tuple, list[str]] = {}
    for path, data in runs:
        try:
            params = tuple(data[key] for key in WORKLOAD_KEYS)
        except (KeyError, TypeError) as exc:
            raise SystemExit(f"{path}: missing workload key {exc}; "
                             f"expected all of {', '.join(WORKLOAD_KEYS)}")
        seen.setdefault(params, []).append(path)
    if len(seen) > 1:
        detail = "; ".join(f"{dict(zip(WORKLOAD_KEYS, params))} in {', '.join(files)}"
                           for params, files in seen.items())
        raise ValueError(f"Workload mismatch within {side}: {detail}. "
                         "Comparison is meaningless.")
    return dict(zip(WORKLOAD_KEYS, next(iter(seen))))


def tsc_ratio_of(runs: list[tuple[str, dict]], side: str) -> float:
    """Return the mean `tsc_ns_ratio` across already-parsed `runs`.

    A missing, null, or non-finite calibration is refused outright rather than
    skipped. The field scales every latency in its file, so a run that did not
    record it did not write a complete result — treating that as "no check to
    make" is the same silent pass as letting a NaN through the latency guard.
    """
    ratios = []
    for path, data in runs:
        if data.get("tsc_ns_ratio") is None:
            raise ValueError(f"{path}: tsc_ns_ratio is missing or null. The "
                             "benchmark did not write a complete result, so "
                             "every latency in this file is unverifiable.")
        try:
            ratio = float(data["tsc_ns_ratio"])
        except (TypeError, ValueError):
            raise ValueError(f"{path}: tsc_ns_ratio is not numeric "
                             f"({data['tsc_ns_ratio']!r}).")
        if not math.isfinite(ratio) or ratio <= 0:
            raise ValueError(f"{path}: tsc_ns_ratio is {ratio}; expected a "
                             "finite value > 0.")
        ratios.append(ratio)
    return sum(ratios) / len(ratios)


def compare(base_paths: list[str], head_paths: list[str],
            gates: dict[str, float | None] | None = None) -> int:
    """Print a per-metric comparison. Return 0 if all pass, 1 if any regressed."""
    # Parse each file once, up front. Every question below is answered from
    # these two lists rather than by re-reading the files per question.
    base_runs = load_runs(base_paths, "base")
    head_runs = load_runs(head_paths, "head")

    # Establish that both sides ran the same benchmark before comparing any
    # numbers from them. A delta between two different workloads is not a
    # regression signal in either direction.
    base_params = workload_of(base_runs, "base")
    head_params = workload_of(head_runs, "head")
    if base_params != head_params:
        raise ValueError(f"Workload mismatch: base ran {base_params}, "
                         f"head ran {head_params}. Comparison is meaningless.")
    if gates is None:
        gates = WORKLOAD_GATES.get(base_params["workload"], DEFAULT_GATES)

    # ...and that both sides converted cycles to nanoseconds with the same
    # constant, since that constant multiplies every number compared below.
    base_ratio = tsc_ratio_of(base_runs, "base")
    head_ratio = tsc_ratio_of(head_runs, "head")
    if abs(head_ratio - base_ratio) / base_ratio > TSC_TOLERANCE:
        raise ValueError(f"TSC calibration drift too large: base={base_ratio}, "
                         f"head={head_ratio}. Rerun.")

    regressed = []
    for metric, threshold_pct in gates.items():
        base = min_metric(base_runs, metric)
        head = min_metric(head_runs, metric)
        delta_pct = ((head - base) / base) * 100.0
        if threshold_pct is None:
            print(f"{metric:>6}: base {base:9.1f} ns -> head {head:9.1f} ns "
                  f"({delta_pct:+6.1f}%)  [no limit: too noisy to gate]  reported")
            continue
        verdict = "REGRESSED" if delta_pct > threshold_pct else "ok"
        print(f"{metric:>6}: base {base:9.1f} ns -> head {head:9.1f} ns "
              f"({delta_pct:+6.1f}%)  [limit +{threshold_pct:.0f}%]  {verdict}")
        if delta_pct > threshold_pct:
            regressed.append(f"{metric} +{delta_pct:.1f}% (limit +{threshold_pct:.0f}%)")

    if regressed:
        print("\nFAILED: " + ", ".join(regressed))
        return 1
    print("\nPASSED: every gated metric is within its threshold of the merge base.")
    return 0


def selftest() -> int:
    """Run the built-in assertions. Every file this creates lives inside one
    TemporaryDirectory and is removed on the way out, including when an
    assertion fails — mkstemp left a dozen orphans in $TMPDIR per invocation,
    which is invisible on a throwaway runner and cumulative for anyone
    iterating on the comparator locally."""
    import os
    import tempfile

    with tempfile.TemporaryDirectory(prefix="benchgate-selftest-") as tmpdir:
        written: list[str] = []

        def write(p99: float, p50: float = 100.0, drop: tuple = (),
                  mean: float = 100.0, p90: float = 100.0, **fields) -> str:
            """A benchmark JSON. Defaults describe one consistent, calibrated
            run; pass any top-level field as a kwarg to make this run disagree
            with the others, or name it in `drop` to omit it entirely."""
            path = os.path.join(tmpdir, f"run-{len(written)}.json")
            written.append(path)
            doc = {"seed": 42, "iterations": 20, "mode": "full",
                   "workload": "add-only", "count": 100000, "tsc_ns_ratio": 0.3125}
            doc.update(fields)
            for key in drop:
                doc.pop(key, None)
            doc["latency_ns"] = {"p50": p50, "p90": p90, "p99": p99, "mean": mean}
            with open(path, "w") as handle:
                json.dump(doc, handle)
            return path

        return _assertions(write)


def _assertions(write) -> int:
    """The selftest body. Split out so the temp-directory scope above stays a
    single `with`; `write` creates every file inside it."""
    base = write(100.0)
    only99 = {"p99": 10.0}

    # Under / over the threshold.
    assert compare([base], [write(109.0)], only99) == 0
    assert compare([base], [write(111.0)], only99) == 1
    # An improvement is never a failure.
    assert compare([base], [write(80.0)], only99) == 0
    # min-of-N: the clean run wins, so head is 80 and not 111.
    assert compare([base], [write(111.0), write(80.0)], only99) == 0
    # ...and it applies to the base side too: base becomes 100, not 130.
    assert compare([base, write(130.0)], [write(111.0)], only99) == 1
    # A regression in ANY gated metric fails, even when the other is flat.
    assert compare([base], [write(100.0, p50=130.0)]) == 1
    # Per-metric thresholds are independent: +18% is a pass on p99 (limit 25)
    # and would be a failure on p50 (limit 10). This is the measured noise-floor
    # split; a single shared threshold cannot express it.
    assert compare([base], [write(118.0, p50=100.0)]) == 0
    assert compare([base], [write(100.0, p50=118.0)]) == 1

    # A workload with limits of its own is held to those, and to both of them.
    deep = {"workload": "deep-level"}
    deep_base = write(100.0, **deep)
    assert compare([deep_base], [write(190.0, **deep)]) == 0
    assert compare([deep_base], [write(210.0, **deep)]) == 1
    assert compare([deep_base], [write(100.0, p50=118.0, **deep)]) == 1

    # The journal's mean too: smaller batches lower its p99.
    wal = {"workload": "journaled"}
    wal_base = write(100.0, **wal)
    assert compare([wal_base], [write(70.0, mean=110.0, **wal)]) == 0
    assert compare([wal_base], [write(70.0, mean=128.0, **wal)]) == 1
    assert compare([base], [write(100.0, mean=128.0)]) == 0   # nobody else's

    # The order port: a p50 with no limit is reported, whatever it did, and the
    # p90 that stands in for it is held to its own.
    port = {"workload": "order-port"}
    port_base = write(100.0, **port)
    assert compare([port_base], [write(125.0, p50=112.0, **port)]) == 0
    assert compare([port_base], [write(100.0, p50=118.0, **port)]) == 1
    assert compare([port_base], [write(135.0, **port)]) == 1
    queued = {"workload": "order-port-async"}
    queued_base = write(100.0, **queued)
    assert compare([queued_base], [write(100.0, p50=150.0, **queued)]) == 0
    assert compare([queued_base], [write(100.0, p90=112.0, **queued)]) == 1
    assert compare([queued_base], [write(130.0, **queued)]) == 1

    # Unusable input fails the build rather than passing it. NaN and inf are in
    # this list because they are the quiet ones: json.load accepts the bare NaN
    # and Infinity tokens, every comparison against NaN is False, and a gate that
    # only checks `value <= 0` therefore prints "ok" and exits 0 on garbage.
    nan, inf = float("nan"), float("inf")
    for bad in ("/nonexistent/benchmark.json", write(0.0), write(nan), write(inf)):
        try:
            read_metric([bad], "p99")
        except SystemExit:
            pass
        else:
            raise AssertionError(f"{bad} should have raised SystemExit")

    # ...and the same through the full compare() path, which is how it would
    # actually reach the gate: every gated metric non-finite must fail the build.
    try:
        compare([base], [write(nan, p50=nan)])
    except SystemExit:
        pass
    else:
        raise AssertionError("all-NaN head should have raised SystemExit")

    # Two sides that ran different workloads are not comparable, in any of the
    # five ways they can diverge — including the order-flow shape, which
    # changes what is measured while leaving seed, iterations and count equal.
    for divergence in ({"seed": 7}, {"iterations": 100}, {"mode": "warm"},
                       {"workload": "cancel-heavy"}, {"count": 1000000}):
        try:
            compare([base], [write(100.0, **divergence)], only99)
        except ValueError:
            pass
        else:
            raise AssertionError(f"head diverging by {divergence} should have raised")

    # Runs within one side must agree too — otherwise the minimum is taken
    # across a set that is not repeats of a single measurement.
    for side in ("base", "head"):
        mixed = [write(100.0), write(100.0, iterations=99)]
        args = ([base], mixed) if side == "head" else (mixed, [base])
        try:
            compare(*args, only99)
        except ValueError:
            pass
        else:
            raise AssertionError(f"inconsistent {side} runs should have raised")

    # The TSC calibration scales every latency in its file, so an absent or
    # unusable one is refused rather than skipped — a run that did not record it
    # did not write a complete result, and "no field, no check" is the same
    # silent pass as the NaN bypass above.
    for broken, label in ((dict(drop=("tsc_ns_ratio",)), "missing"),
                          (dict(tsc_ns_ratio=None), "null"),
                          (dict(tsc_ns_ratio=nan), "NaN"),
                          (dict(tsc_ns_ratio=inf), "inf"),
                          (dict(tsc_ns_ratio=0.0), "zero"),
                          (dict(tsc_ns_ratio="fast"), "non-numeric")):
        try:
            compare([base], [write(100.0, **broken)], only99)
        except ValueError:
            pass
        else:
            raise AssertionError(f"{label} tsc_ns_ratio should have raised")

    # Two sides calibrated to measurably different clocks are not comparable;
    # a drift inside the tolerance still is.
    assert compare([base], [write(100.0, tsc_ns_ratio=0.3125 * 1.005)], only99) == 0
    try:
        compare([base], [write(100.0, tsc_ns_ratio=0.3125 * 1.02)], only99)
    except ValueError:
        pass
    else:
        raise AssertionError("2% TSC drift should have raised")

    # A matching workload still compares normally; the new checks must not have
    # made every comparison fail.
    assert compare([base], [write(109.0)], only99) == 0

    print("selftest OK")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base", nargs="+", default=[],
                        help="benchmark JSON from the merge base (repeatable)")
    parser.add_argument("--head", nargs="+", default=[],
                        help="benchmark JSON from the PR head (repeatable)")
    parser.add_argument("--metric", action="append", dest="metrics",
                        help="restrict to this latency_ns key (repeatable; "
                             f"default: {', '.join(DEFAULT_GATES)})")
    parser.add_argument("--threshold", type=float, default=None,
                        help="override the per-metric thresholds with one value, "
                             "percent. Read the noise-floor note above before "
                             "tightening anything.")
    parser.add_argument("--selftest", action="store_true",
                        help="run the built-in assertions and exit")
    args = parser.parse_args()

    if args.selftest:
        return selftest()
    if not args.base or not args.head:
        parser.error("--base and --head are both required")

    metrics = args.metrics or list(DEFAULT_GATES)
    unknown = [m for m in metrics if m not in DEFAULT_GATES and args.threshold is None]
    if unknown:
        parser.error(f"no default threshold for {', '.join(unknown)}; pass --threshold")
    gates = {m: (args.threshold if args.threshold is not None else DEFAULT_GATES[m])
             for m in metrics}
    if args.metrics is None and args.threshold is None:
        gates = None   # the workload's own (WORKLOAD_GATES)
    try:
        return compare(args.base, args.head, gates)
    except ValueError as exc:
        # Fail the build with the reason on one line rather than a traceback: a
        # workload mismatch is an operator-actionable error, not a crash. Still
        # a non-zero exit — an unmakeable comparison never passes.
        print(f"FAILED: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
