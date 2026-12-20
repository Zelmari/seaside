#!/usr/bin/env python3
"""Exercise discovery, statistics, verdicts and failure handling of tools/bench."""

import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest


sys.dont_write_bytecode = True  # loading tools/bench must not leave tools/__pycache__
ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/bench"
loader = importlib.machinery.SourceFileLoader("seaside_bench_tool", str(TOOL))
spec = importlib.util.spec_from_loader(loader.name, loader)
bench = importlib.util.module_from_spec(spec)
sys.modules[loader.name] = bench  # dataclasses resolve annotations through sys.modules
loader.exec_module(bench)

PRELUDE = """\
#!{python}
import json, os, sys
from pathlib import Path
HERE = Path(__file__).resolve().parent
LABEL = HERE.name
counter = HERE / (Path(__file__).name + ".round")
ROUND = int(counter.read_text()) if counter.exists() else 0
counter.write_text(str(ROUND + 1))
with open({order!r}, "a") as order:
    order.write(f"{{LABEL}} {{Path(__file__).name}} {{ROUND}}\\n")
def emit(metric, value, unit="us", better="lower", bench={topic!r}):
    print(json.dumps({{"bench": bench, "metric": metric, "value": value,
                      "unit": unit, "better": better}}))
"""


class BenchToolTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="seaside-bench-test-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.order = self.root / "order.log"
        self.base = self.root / "base"
        self.cand = self.root / "cand"
        self.base.mkdir()
        self.cand.mkdir()

    def make(self, directory, topic, body, name=None):
        path = directory / (name or f"seaside-bench-{topic}")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(PRELUDE.format(python=sys.executable, order=str(self.order), topic=topic)
                        + textwrap.dedent(body))
        path.chmod(0o755)
        return path

    def tool(self, *args, timeout=60, cwd=None):
        return subprocess.run([sys.executable, str(TOOL), *map(str, args)],
                              capture_output=True, text=True, timeout=timeout, cwd=cwd)

    def compare(self, *args):
        return self.tool("--baseline", self.base, "--candidate", self.cand,
                         "--format", "json", *args)

    def rows(self, result):
        return {(row["bench"], row["metric"]): row for row in json.loads(result.stdout)["rows"]}

    # Pure logic.

    def test_verdict_counts_any_change_against_direction_is_worse(self):
        self.assertEqual(bench.verdict("count", "lower", 100, 101, 5), "worse")
        self.assertEqual(bench.verdict("count", "lower", 100, 99, 5), "better")
        self.assertEqual(bench.verdict("count", "lower", 100, 100, 5), "same")
        self.assertEqual(bench.verdict("count", "higher", 100, 99, 5), "worse")
        self.assertEqual(bench.verdict("count", "higher", 100, 101, 5), "better")
        self.assertEqual(bench.verdict("count", "lower", 0, 1, 5), "worse")

    def test_verdict_timings_respect_noise_and_direction(self):
        self.assertEqual(bench.verdict("us", "lower", 100, 104.9, 5), "same")
        self.assertEqual(bench.verdict("us", "lower", 100, 105, 5), "same")
        self.assertEqual(bench.verdict("us", "lower", 100, 105.1, 5), "worse")
        self.assertEqual(bench.verdict("us", "lower", 100, 94.9, 5), "better")
        self.assertEqual(bench.verdict("us", "higher", 100, 94.9, 5), "worse")
        self.assertEqual(bench.verdict("us", "higher", 100, 105.1, 5), "better")
        self.assertEqual(bench.verdict("us", "higher", 100, 96, 5), "same")
        self.assertEqual(bench.verdict("ns", "lower", 100, 101, 0), "worse")
        self.assertEqual(bench.verdict("ns", "lower", 0, 0, 5), "same")
        self.assertEqual(bench.verdict("ns", "lower", 0, 2, 5), "incomparable")
        self.assertEqual(bench.verdict("ns", "higher", 0, 2, 5), "incomparable")

    def test_verdict_none_direction_is_info(self):
        for unit in ("count", "us"):
            for baseline, candidate in ((1, 1), (1, 99), (0, 5)):
                self.assertEqual(bench.verdict(unit, "none", baseline, candidate, 5), "info")

    def test_verdict_varied_count_uses_noise_rule(self):
        self.assertEqual(bench.verdict("count", "lower", 100, 101, 5), "worse")
        self.assertEqual(bench.verdict("count", "lower", 100, 101, 5, varied=True), "same")
        self.assertEqual(bench.verdict("count", "lower", 100, 110, 5, varied=True), "worse")
        self.assertEqual(bench.verdict("count", "higher", 100, 110, 5, varied=True), "better")

    def test_change_percent_and_formatting(self):
        self.assertAlmostEqual(bench.change_percent(200, 150), -25.0)
        self.assertAlmostEqual(bench.change_percent(-200, -100), 50.0)
        self.assertIsNone(bench.change_percent(0, 3))
        self.assertEqual(bench.percent(-25.0), "-25.0%")
        self.assertEqual(bench.percent(None), "n/a")
        self.assertEqual(bench.number(12.0), "12")
        self.assertEqual(bench.number(1.23456), "1.235")

    def test_parse_output_rejects_contract_violations(self):
        good = '{"bench":"x","metric":"a_b","value":1.5,"unit":"us","better":"lower"}'
        self.assertEqual(bench.parse_output("x", good), {"a_b": (1.5, "us", "lower")})
        self.assertEqual(bench.parse_output("x", good.replace("lower", "none")),
                         {"a_b": (1.5, "us", "none")})
        cases = {
            "not json": "hello",
            "blank line": good + "\n\n",
            "extra key": good[:-1] + ',"x":1}',
            "wrong bench": good.replace('"x"', '"y"'),
            "camel case": good.replace("a_b", "aB"),
            "bad direction": good.replace("lower", "down"),
            "string value": good.replace("1.5", '"1.5"'),
            "bool value": good.replace("1.5", "true"),
            "nan": good.replace("1.5", "NaN"),
            "fractional count": good.replace('"us"', '"count"'),
            "duplicate": good + "\n" + good,
            "empty": "",
        }
        for label, text in cases.items():
            with self.subTest(label), self.assertRaises(bench.BenchError):
                bench.parse_output("x", text)

    # End to end through the command line.

    def test_discovery_finds_nested_executables_and_skips_others(self):
        self.make(self.base, "alpha", "emit('a', 1)")
        self.make(self.base, "beta", "emit('b', 1)", name="tests/bench/seaside-bench-beta")
        (self.base / "seaside-bench-notexec").write_text("")
        (self.base / "seaside-bench-dir.p").mkdir()
        self.make(self.base, "gamma", "emit('c', 1)", name="subprojects/x/seaside-bench-gamma")
        self.make(self.base, "delta", "emit('d', 1)", name="seaside-other-delta")
        self.assertEqual(sorted(bench.discover(self.base)), ["alpha", "beta"])

    def test_single_mode_reports_median_min_max_and_pins_cpu(self):
        cpu = min(os.sched_getaffinity(0))
        self.make(self.base, "alpha", """\
            emit('latency', [30, 10, 20, 50, 40][ROUND])
            emit('events', 7, unit='count')
            emit('cpu', sorted(os.sched_getaffinity(0))[0], unit='count')
            emit('cpus', len(os.sched_getaffinity(0)), unit='count')
            """)
        result = self.tool("--build-dir", self.base, "--rounds", 5, "--cpu", cpu, "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = self.rows(result)
        latency = rows[("alpha", "latency")]
        self.assertEqual((latency["median"], latency["min"], latency["max"], latency["rounds"]),
                         (30, 10, 50, 5))
        self.assertEqual(rows[("alpha", "events")]["median"], 7)
        self.assertEqual(rows[("alpha", "cpu")]["median"], cpu)
        self.assertEqual(rows[("alpha", "cpus")]["median"], 1)

    def test_default_cpu_is_last_allowed(self):
        self.make(self.base, "alpha", "emit('cpu', sorted(os.sched_getaffinity(0))[0], unit='count')")
        result = self.tool("--build-dir", self.base, "--rounds", 1, "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.rows(result)[("alpha", "cpu")]["median"], max(os.sched_getaffinity(0)))

    def test_compare_alternates_build_order_each_round(self):
        for directory in (self.base, self.cand):
            self.make(directory, "alpha", "emit('a', 1)")
            self.make(directory, "beta", "emit('b', 1)")
        result = self.compare("--rounds", 4)
        self.assertEqual(result.returncode, 0, result.stderr)
        runs = [line.split() for line in self.order.read_text().splitlines()]
        expected = []
        for round_index in range(4):
            sides = ["base", "cand"] if round_index % 2 == 0 else ["cand", "base"]
            for topic in ("alpha", "beta"):
                expected += [[side, f"seaside-bench-{topic}", str(round_index)] for side in sides]
        self.assertEqual(runs, expected)

    def test_compare_verdicts_follow_direction(self):
        self.make(self.base, "alpha", """\
            emit('latency', [100, 101, 99][ROUND % 3])
            emit('throughput', 100, better='higher')
            emit('jitter', 100)
            emit('events', 10, unit='count')
            emit('frames', 10, unit='count', better='higher')
            emit('allocs', 10, unit='count')
            """)
        self.make(self.cand, "alpha", """\
            emit('latency', [80, 81, 79][ROUND % 3])
            emit('throughput', 90, better='higher')
            emit('jitter', 103)
            emit('events', 11, unit='count')
            emit('frames', 11, unit='count', better='higher')
            emit('allocs', 10, unit='count')
            """)
        result = self.compare("--rounds", 3)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = self.rows(result)
        verdicts = {metric: row["verdict"] for (_, metric), row in rows.items()}
        self.assertEqual(verdicts, {"latency": "better", "throughput": "worse", "jitter": "same",
                                    "events": "worse", "frames": "better", "allocs": "same"})
        self.assertAlmostEqual(rows[("alpha", "latency")]["change_percent"], -20.0)
        self.assertEqual(rows[("alpha", "latency")]["baseline"], 100)

        failing = self.compare("--rounds", 1, "--fail-on-worse")
        self.assertEqual(failing.returncode, 1, failing.stderr)
        tolerant = self.compare("--rounds", 1, "--noise", 15)
        self.assertEqual(self.rows(tolerant)[("alpha", "throughput")]["verdict"], "same")

    def test_fail_on_worse_passes_without_regressions(self):
        self.make(self.base, "alpha", "emit('latency', 100)")
        self.make(self.cand, "alpha", "emit('latency', 50)")
        result = self.compare("--rounds", 1, "--fail-on-worse")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_benches_and_metrics_in_one_build_only_are_listed(self):
        self.make(self.base, "old", "emit('a', 1)")
        self.make(self.cand, "both", "emit('kept', 1)\nemit('added', 1)\nemit('unit', 1, unit='ns')")
        self.make(self.base, "both", "emit('kept', 1)\nemit('dropped', 1)\nemit('unit', 1)")
        self.make(self.cand, "new", "emit('b', 1)")
        result = self.compare("--rounds", 1, "--fail-on-worse")
        self.assertEqual(result.returncode, 0, result.stderr)
        verdicts = {key: row["verdict"] for key, row in self.rows(result).items()}
        self.assertEqual(verdicts, {
            ("old", "a"): "baseline only", ("new", "b"): "candidate only",
            ("both", "kept"): "same", ("both", "dropped"): "baseline only",
            ("both", "added"): "candidate only", ("both", "unit"): "incomparable",
        })

    def test_crash_malformed_and_inconsistent_runs_are_reported_and_others_continue(self):
        self.make(self.base, "crash", "import signal\nemit('a', 1)\nos.kill(os.getpid(), signal.SIGSEGV)")
        self.make(self.base, "status", "sys.stderr.write('boom\\n')\nsys.exit(3)")
        self.make(self.base, "garbage", "print('loading...')\nemit('a', 1)")
        self.make(self.base, "flaky", "emit('a', 1)\nif ROUND == 0: emit('b', 1)")
        self.make(self.base, "good", "emit('a', 5)")
        result = self.tool("--build-dir", self.base, "--rounds", 2, "--format", "json")
        self.assertEqual(result.returncode, 2)
        report = json.loads(result.stdout)
        errors = "\n".join(report["errors"])
        self.assertIn("crash: round 1: was killed by SIGSEGV", errors)
        self.assertIn("status: round 2: exited with status 3: boom", errors)
        self.assertIn("garbage: round 1: stdout line 1 is not JSON", errors)
        self.assertIn("flaky: b missing from 1 successful round(s)", errors)
        self.assertIn("bench: error: crash", result.stderr)
        self.assertEqual(self.rows(result)[("good", "a")]["median"], 5)

    def test_timeout_kills_the_bench_and_continues(self):
        self.make(self.base, "slow", "import time\ntime.sleep(30)")
        self.make(self.base, "good", "emit('a', 5)")
        started = time.monotonic()
        result = self.tool("--build-dir", self.base, "--rounds", 1, "--timeout", 0.5,
                           "--format", "json")
        self.assertLess(time.monotonic() - started, 10)
        self.assertEqual(result.returncode, 2)
        self.assertIn("slow: round 1: timed out after 0.5 s", json.loads(result.stdout)["errors"])
        self.assertIn(("good", "a"), self.rows(result))

    def test_timeout_is_bounded_when_an_escaped_child_holds_stdout(self):
        pid_file = self.root / "escaped.pid"
        self.make(self.base, "escape", f"""\
            import subprocess
            child = subprocess.Popen(["setsid", "sleep", "30"])
            Path({str(pid_file)!r}).write_text(str(child.pid))
            emit('a', 1)
            """)

        def kill_escaped():
            try:
                os.kill(int(pid_file.read_text()), 9)
            except (OSError, ValueError):
                pass
        self.addCleanup(kill_escaped)
        started = time.monotonic()
        result = self.tool("--build-dir", self.base, "--rounds", 1, "--timeout", 1,
                           "--format", "json")
        self.assertLess(time.monotonic() - started, 1 + bench.PIPE_GRACE + 4)
        self.assertEqual(result.returncode, 2)
        self.assertIn("escape: round 1: timed out after 1 s (it exited, but a child process"
                      " kept its output open)", json.loads(result.stdout)["errors"])

    def test_relative_build_directories_resolve_against_the_caller(self):
        self.make(self.base, "alpha", "emit('a', 1)")
        self.make(self.cand, "alpha", "emit('a', 1)")
        single = self.tool("--build-dir", "base", "--rounds", 1, cwd=self.root)
        self.assertEqual(single.returncode, 0, single.stderr)
        self.assertRegex(single.stdout, r"(?m)^alpha\s+a\s+us\s+1\s+1\s+1\s+lower$")
        compare = self.tool("--baseline", "base", "--candidate", "./cand", "--rounds", 1,
                            "--format", "json", cwd=self.root)
        self.assertEqual(compare.returncode, 0, compare.stderr)
        self.assertEqual(self.rows(compare)[("alpha", "a")]["verdict"], "same")

    def test_none_metrics_are_info_and_never_fail(self):
        self.make(self.base, "rt", """\
            emit('policy', 0, unit='count', better='none')
            emit('priority', ROUND, unit='count', better='none')
            emit('latency', 100)
            """)
        self.make(self.cand, "rt", """\
            emit('policy', 1, unit='count', better='none')
            emit('priority', 99 - ROUND, unit='count', better='none')
            emit('latency', 100)
            """)
        result = self.compare("--rounds", 3, "--fail-on-worse")
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report["warnings"], [])
        rows = self.rows(result)
        self.assertEqual(rows[("rt", "policy")]["verdict"], "info")
        self.assertEqual(rows[("rt", "priority")]["verdict"], "info")
        self.assertEqual(rows[("rt", "latency")]["verdict"], "same")
        single = self.tool("--build-dir", self.base, "--rounds", 2)
        self.assertEqual(single.returncode, 0, single.stderr)
        self.assertRegex(single.stdout, r"(?m)^rt\s+policy\s+count\s+0\s+0\s+0\s+info$")

    def test_varying_count_warns_and_is_judged_like_a_timing(self):
        self.make(self.base, "load", """\
            emit('wakeups', [100, 103, 100][ROUND % 3], unit='count')
            emit('steady', 100, unit='count')
            emit('drift', 10, unit='count')
            """)
        self.make(self.cand, "load", """\
            emit('wakeups', [101, 100, 101][ROUND % 3], unit='count')
            emit('steady', 101, unit='count')
            emit('drift', [12, 13, 12][ROUND % 3], unit='count')
            """)
        result = self.compare("--rounds", 3)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        verdicts = {metric: row["verdict"] for (_, metric), row in self.rows(result).items()}
        self.assertEqual(verdicts, {"wakeups": "same", "steady": "worse", "drift": "worse"})
        self.assertEqual(report["warnings"], [
            "load (baseline): count metric wakeups varied between rounds (100 to 103);"
            " judged like a timing",
            "load (candidate): count metric drift varied between rounds (12 to 13);"
            " judged like a timing",
            "load (candidate): count metric wakeups varied between rounds (100 to 101);"
            " judged like a timing",
        ])
        self.assertIn("bench: warning: load (baseline): count metric wakeups", result.stderr)
        markdown = self.tool("--baseline", self.base, "--candidate", self.cand, "--rounds", 3,
                             "--format", "markdown", "--fail-on-worse")
        self.assertEqual(markdown.returncode, 1, markdown.stderr)
        self.assertIn("Warning: load (baseline): count metric wakeups varied between rounds"
                      " (100 to 103); judged like a timing.", markdown.stdout)

    def test_zero_baseline_timing_is_incomparable(self):
        self.make(self.base, "zero", "emit('stall', 0)\nemit('idle', 0)\nemit('drops', 0, unit='count')")
        self.make(self.cand, "zero", "emit('stall', 4)\nemit('idle', 0)\nemit('drops', 1, unit='count')")
        result = self.compare("--rounds", 1)
        self.assertEqual(result.returncode, 0, result.stderr)
        verdicts = {metric: row["verdict"] for (_, metric), row in self.rows(result).items()}
        self.assertEqual(verdicts, {"stall": "incomparable", "idle": "same", "drops": "worse"})

    def test_markdown_and_table_output(self):
        self.make(self.base, "alpha", "emit('latency', 100)\nemit('events', 3, unit='count')")
        self.make(self.cand, "alpha", "emit('latency', 90)\nemit('events', 3, unit='count')")
        markdown = self.tool("--baseline", self.base, "--candidate", self.cand,
                             "--rounds", 1, "--format", "markdown")
        self.assertEqual(markdown.returncode, 0, markdown.stderr)
        lines = markdown.stdout.splitlines()
        self.assertEqual(lines[0], "| bench | metric | unit | baseline | candidate | change | verdict |")
        self.assertEqual(lines[1], "|---|---|---|---|---|---|---|")
        self.assertIn("| alpha | latency | us | 100 | 90 | -10.0% | better |", lines)
        self.assertIn("| alpha | events | count | 3 | 3 | +0.0% | same |", lines)
        table = self.tool("--build-dir", self.base, "--rounds", 1)
        self.assertEqual(table.returncode, 0, table.stderr)
        self.assertRegex(table.stdout, r"(?m)^alpha\s+latency\s+us\s+100\s+100\s+100\s+lower$")
        self.assertIn("Median, min and max of 1 round, pinned", table.stdout)
        self.assertIn("Median of 1 round in alternating order", markdown.stdout)
        self.assertIn("are `same`.", markdown.stdout)
        compare_table = self.tool("--baseline", self.base, "--candidate", self.cand, "--rounds", 1)
        self.assertIn("are same.", compare_table.stdout)
        self.assertNotIn("`", compare_table.stdout)

    def test_usage_errors(self):
        self.assertEqual(self.tool("--baseline", self.base).returncode, 2)
        empty = self.tool("--build-dir", self.base)
        self.assertEqual(empty.returncode, 2)
        self.assertIn("no seaside-bench-* executables", empty.stderr)
        self.assertEqual(self.tool("--build-dir", self.root / "missing").returncode, 2)
        self.assertEqual(self.tool("--build-dir", self.base, "--cpu", 100000).returncode, 2)


if __name__ == "__main__":
    unittest.main()
