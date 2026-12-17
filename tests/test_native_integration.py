"""Integration tests for the native C + Assembly core (measure-core & libmeasure_core.so)."""
import contextlib
import ctypes
import io
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "skills", "measure", "scripts"))

import measure  # noqa: E402

TEST_KERNELS = os.path.join(ROOT, "native", "tests", "test_kernels.so")
SHLIB = os.path.join(ROOT, "native", "libmeasure_core.so")


def run_main(argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = measure.main(argv)
    return code, out.getvalue(), err.getvalue()


@unittest.skipUnless(measure.find_native_core() is not None, "native measure-core not built")
class NativeCoreIntegrationTests(unittest.TestCase):
    def test_doctor_includes_native_probe(self):
        code, out, _ = run_main(["doctor", "--json"])
        self.assertEqual(code, measure.EXIT_OK)
        rep = json.loads(out)
        self.assertIsNotNone(rep["tools"]["measure-core"])
        probe = rep["native_probe"]
        self.assertIsNotNone(probe)
        self.assertIn(probe["arch"], ("x86_64", "arm64"))
        self.assertGreater(probe["tsc_mhz"], 100.0)
        self.assertIsInstance(probe["tsc_overhead_cycles"], int)
        self.assertIsInstance(probe["rdpmc_ok"], bool)

    @unittest.skipUnless(os.path.exists(SHLIB), "libmeasure_core.so not built")
    def test_c_vs_python_stats_exact_parity(self):
        lib = ctypes.CDLL(SHLIB)
        lib.measure_median_ci_rank.argtypes = [ctypes.c_int, ctypes.c_double]
        lib.measure_median_ci_rank.restype = ctypes.c_int
        lib.measure_min_pairs.argtypes = [ctypes.c_double]
        lib.measure_min_pairs.restype = ctypes.c_int
        lib.measure_null_exclusion_rate.argtypes = [
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int), ctypes.c_size_t
        ]
        lib.measure_null_exclusion_rate.restype = ctypes.c_double
        lib.measure_look_ranks.argtypes = [
            ctypes.POINTER(ctypes.c_int), ctypes.c_size_t, ctypes.POINTER(ctypes.c_int)
        ]

        for n in (5, 6, 10, 15, 25, 32, 60, 100):
            for level in (0.95, 1.0 - 0.05 / 6):
                self.assertEqual(
                    lib.measure_median_ci_rank(n, level),
                    measure.median_ci_rank(n, level),
                    f"rank mismatch at n={n}, level={level}",
                )

        for runs, max_runs in ((15, 60), (8, 58), (10, 50), (20, 80)):
            looks = measure.look_schedule(runs, max_runs, True)
            py_ranks = measure.look_ranks(looks)
            c_looks = (ctypes.c_int * len(looks))(*looks)
            c_ranks = (ctypes.c_int * len(looks))()
            lib.measure_look_ranks(c_looks, len(looks), c_ranks)
            self.assertEqual(list(c_ranks), py_ranks, f"ranks mismatch for {looks}")
            c_fp = lib.measure_null_exclusion_rate(c_looks, c_ranks, len(looks))
            py_fp = measure.null_exclusion_rate(looks, py_ranks)
            self.assertAlmostEqual(c_fp, py_fp, places=12)

    @unittest.skipUnless(os.path.exists(TEST_KERNELS), "test_kernels.so not built")
    def test_micro_alignment_sweep_json(self):
        code, out, err = run_main([
            "micro", "--lib", TEST_KERNELS, "--sym", "kernel_stack_align_check",
            "--arg", "13", "--iters", "200", "--runs", "32", "--warmup", "2",
            "--metric", "tsc", "--pin-cpu", "0", "--seed", "7", "--json",
        ])
        self.assertEqual(code, measure.EXIT_OK, err)
        data = json.loads(out)
        r = data["result"]
        self.assertEqual(len(r["slot_medians"]), 8)
        self.assertEqual(len(r["stack_medians"]), 4)
        self.assertTrue(all(v is not None and v > 0 for v in r["slot_medians"]))
        self.assertTrue(all(v is not None and v > 0 for v in r["stack_medians"]))
        self.assertGreaterEqual(r["alignment_spread_pct"], 0.0)

    @unittest.skipUnless(os.path.exists(TEST_KERNELS), "test_kernels.so not built")
    def test_micro_compare_improved_and_no_effect(self):
        code, out, err = run_main([
            "micro-compare", "--lib", TEST_KERNELS,
            "--sym-a", "kernel_hash_slow", "--sym-b", "kernel_hash_fast",
            "--arg", "128", "--iters", "100", "--runs", "16", "--warmup", "2",
            "--metric", "tsc", "--pin-cpu", "0", "--seed", "11",
        ])
        self.assertEqual(code, measure.EXIT_OK, err)
        self.assertIn("VERDICT IMPROVED", out)

        probe = measure.run_native_probe()
        if probe and probe.get("perf_open_ok"):
            # Identical kernels compared on HW instructions (deterministic, zero turbo drift)
            code2, out2, err2 = run_main([
                "micro-compare", "--lib", TEST_KERNELS,
                "--sym-a", "kernel_identical_a", "--sym-b", "kernel_identical_b",
                "--arg", "128", "--iters", "100", "--runs", "16", "--warmup", "2",
                "--metric", "instructions", "--pin-cpu", "0", "--seed", "12",
            ])
            self.assertEqual(code2, measure.EXIT_NO_EFFECT, err2)
            self.assertIn("VERDICT NO_EFFECT", out2)

            # Branchy vs branchless on IPC (higher is better automatically)
            code3, out3, err3 = run_main([
                "micro-compare", "--lib", TEST_KERNELS,
                "--sym-a", "kernel_branchy", "--sym-b", "kernel_branchless",
                "--arg", "256", "--iters", "100", "--runs", "16", "--warmup", "2",
                "--metric", "ipc", "--pin-cpu", "0", "--seed", "13", "--json",
            ])
            self.assertEqual(code3, measure.EXIT_OK, err3)
            d3 = json.loads(out3)
            self.assertTrue(d3["higher_better"])
            self.assertEqual(d3["verdict"], measure.IMPROVED)
            self.assertGreater(d3["gain"], 1.5)

    def test_normalize_env_equalizes_different_cwd_lengths(self):
        with tempfile.TemporaryDirectory() as base:
            short_dir = os.path.join(base, "a")
            long_dir = os.path.join(base, "very_long_directory_name_for_mytkowicz_bias_test_123456")
            os.makedirs(short_dir)
            os.makedirs(long_dir)

            # Print total byte length of (PWD + MEASURE_ALIGN_PAD + cwd)
            cmd = (
                "python3 -c 'import os; "
                "print(len(os.getcwd()) + len(os.environ.get(\"PWD\", \"\")) "
                "+ len(os.environ.get(\"MEASURE_ALIGN_PAD\", \"\")))'"
            )
            r_short = measure.run_workload(cmd, cwd=short_dir, normalize_env=True, pin_cpu=0)
            r_long = measure.run_workload(cmd, cwd=long_dir, normalize_env=True, pin_cpu=0)
            self.assertEqual(r_short.returncode, 0)
            self.assertEqual(r_long.returncode, 0)
            self.assertGreater(r_short.env_pad_bytes, r_long.env_pad_bytes)
            self.assertEqual(int(r_short.stdout.strip()), int(r_long.stdout.strip()))

    def test_compare_pmu_instructions_metric_and_no_native_fallback(self):
        probe = measure.run_native_probe()
        if probe and probe.get("perf_open_ok"):
            code, out, err = run_main([
                "compare", "--metric", "instructions", "--pin-cpu", "0", "--normalize-env",
                "--runs", "6", "--warmup", "1", "--seed", "5", "--json",
                "--a", "python3 -c 'sum(range(80000))'",
                "--b", "python3 -c 'sum(range(10000))'",
            ])
            self.assertEqual(code, measure.EXIT_OK, err)
            data = json.loads(out)
            self.assertEqual(data["verdict"], measure.IMPROVED)
            self.assertEqual(data["metric"], "hw_instructions")
            self.assertIsNotNone(data["a"]["pmu_summary"])
            self.assertGreater(data["a"]["pmu_summary"]["instructions_median"],
                               data["b"]["pmu_summary"]["instructions_median"])

        # Pure-Python zero-compile fallback supports --no-native with --pin-cpu,
        # --normalize-env, --randomize-env, AND ctypes perf_event_open on Linux!
        code_fb, out_fb, err_fb = run_main([
            "bench", "--no-native", "--pin-cpu", "0", "--normalize-env", "--randomize-env",
            "--seed", "9", "--runs", "3", "--warmup", "0",
            "--parse", r"x=(\d+)", "--json", "--", "echo x=42",
        ])
        self.assertEqual(code_fb, measure.EXIT_OK, err_fb)
        fb = json.loads(out_fb)
        self.assertEqual(fb["samples"], [42.0, 42.0, 42.0])
        self.assertTrue(fb["randomize_env"])
        if probe and probe.get("perf_open_ok"):
            self.assertIsNotNone(fb["pmu_summary"])
            self.assertGreater(fb["pmu_summary"]["instructions_median"], 0)

    def test_randomize_env_varies_pad_per_run_and_is_seed_reproducible(self):
        args = [
            "compare", "--randomize-env", "--runs", "6", "--warmup", "0", "--seed", "77",
            "--parse", r"v=(\d+)", "--json",
            "--a", "echo v=10", "--b", "echo v=10",
        ]
        c1, out1, err1 = run_main(args)
        c2, out2, err2 = run_main(args)
        self.assertEqual(c1, measure.EXIT_NO_EFFECT, err1)
        self.assertEqual(c2, measure.EXIT_NO_EFFECT, err2)
        d1, d2 = json.loads(out1), json.loads(out2)
        pads1 = [s.get("env_pad_bytes", 0) for s in d1["samples"]]
        pads2 = [s.get("env_pad_bytes", 0) for s in d2["samples"]]
        self.assertEqual(pads1, pads2)
        self.assertGreater(len(set(pads1)), 1)


class PmuDiagnosisTests(unittest.TestCase):
    def _pmu(self, cycles, inst, bm=1000, cm=1000):
        return {
            "available": True, "cycles": cycles, "instructions": inst,
            "ipc": inst / cycles, "branch_misses": bm, "cache_misses": cm,
            "cache_event": "l1d_read_misses",
        }

    def test_turbo_frequency_artifact_detected(self):
        pa = [self._pmu(100_000_000, 200_000_000) for _ in range(10)]
        pb = [self._pmu(100_000_000, 200_000_000) for _ in range(10)]
        d = measure.diagnose_pmu_compare(measure.IMPROVED, "time", 1.12, 0.02, pa, pb)
        self.assertEqual(d["kind"], "turbo_frequency_artifact")
        self.assertEqual(d["severity"], "warn")
        self.assertIn("turbo/frequency drift", d["message"])

    def test_layout_suspect_detected_when_inst_and_misses_flat(self):
        pa = [self._pmu(108_000_000, 200_000_000, bm=5000, cm=5000) for _ in range(10)]
        pb = [self._pmu(100_000_000, 200_000_000, bm=5000, cm=5000) for _ in range(10)]
        d = measure.diagnose_pmu_compare(measure.IMPROVED, "cycles", 1.08, 0.02, pa, pb)
        self.assertEqual(d["kind"], "layout_suspect")
        self.assertEqual(d["severity"], "warn")
        self.assertIn("identical instructions", d["message"])

    def test_microarch_efficiency_when_branch_misses_drop(self):
        pa = [self._pmu(150_000_000, 200_000_000, bm=500_000, cm=5000) for _ in range(10)]
        pb = [self._pmu(100_000_000, 200_000_000, bm=10_000, cm=5000) for _ in range(10)]
        d = measure.diagnose_pmu_compare(measure.IMPROVED, "cycles", 1.50, 0.02, pa, pb)
        self.assertEqual(d["kind"], "microarch_efficiency")
        self.assertEqual(d["severity"], "info")
        self.assertIn("branch misses", d["message"])

    def test_work_reduction_when_instructions_drop(self):
        pa = [self._pmu(150_000_000, 300_000_000) for _ in range(10)]
        pb = [self._pmu(100_000_000, 200_000_000) for _ in range(10)]
        d = measure.diagnose_pmu_compare(measure.IMPROVED, "time", 1.50, 0.02, pa, pb)
        self.assertEqual(d["kind"], "work_reduction")
        self.assertIn("retired instructions changed", d["message"])


if __name__ == "__main__":
    unittest.main()
