#!/usr/bin/env python3
"""Unit tests for the storage half of rv32_syscall_report.py.

The report turns benchmark rows into fitted per-key costs and a proposal, and
a mistake in that arithmetic looks exactly like a measurement. These tests
feed it synthetic rows with known slopes and check that what comes out is
what went in -- and that the rows the schedule must not price stay out of it.
"""

import io
import tempfile
import os
import unittest
from contextlib import redirect_stdout

import rv32_syscall_report as report


def row(name, real_time, aggregate="median", **extra):
    entry = {"run_name": name, "name": name, "real_time": real_time,
             "aggregate_name": aggregate, "time_unit": "ns"}
    entry.update(extra)
    return entry


def synthetic_run(push_ns=300.0, first_touch_ns=120.0, walk_ns=15.0,
                  noload_ns=60.0, set_add_ns=90.0, merge_item_ns=40.0,
                  cold_ns=25000.0):
    """A run whose storage rows lie exactly on known lines.

    frame/Push/D           = push_ns * D
    FirstTouch/D/K         = push_ns * D + K * (first_touch_ns + walk_ns * (D - 1))
    NoLoad/1/K             = push_ns + K * noload_ns
    SetAddFirstTouch/1/K   = push_ns + K * set_add_ns
    Discard/K              = 2 * push_ns + K * set_add_ns
    Merge/K                = Discard/K + K * merge_item_ns
    """
    depths = (1, 16, 254)
    keys = (1, 16, 256, 4096)
    benchmarks = [
        row("entry/GetBlockHeight", 70.0, gas=51),
        row("vm/GetBlockHeight", 100.0, items_per_second=5.12e9),
        row("entry/NNIntGet", 110.0, gas=51),
        row("entry/NNIntGetNoLoad", 40.0, gas=51),
        row("entry/NNIntSetAdd", 70.0, gas=51),
        row("cold/NNIntGet/iterations:20000", cold_ns, gas=51),
        row("cold/NNIntGet/iterations:20000", 12.5, aggregate="stddev"),
    ]
    for depth in depths:
        benchmarks.append(row(f"frame/Push/{depth}", push_ns * depth))
        for k in keys:
            per_key = first_touch_ns + walk_ns * (depth - 1)
            benchmarks.append(row(f"frame/NNIntGetFirstTouch/{depth}/{k}",
                                  push_ns * depth + k * per_key))
    for k in keys:
        benchmarks.append(row(f"frame/NNIntGetFirstTouchNoLoad/1/{k}",
                              push_ns + k * noload_ns))
        benchmarks.append(row(f"frame/NNIntSetAddFirstTouch/1/{k}",
                              push_ns + k * set_add_ns))
        discard = 2 * push_ns + k * set_add_ns
        benchmarks.append(row(f"frame/NNIntSetAddDiscard/{k}", discard))
        benchmarks.append(row(f"frame/NNIntSetAddMerge/{k}",
                              discard + k * merge_item_ns))
    return {"context": {"hogd_host": "test", "engine_fingerprint": "fp",
                        "hogd_production_build": "true"},
            "benchmarks": benchmarks}


BYTESTRING_SIZES = (0, 32, 256, 1024, 4096, 16384, 32768)


def synthetic_bytestring_run(set_base=180.0, set_per_byte=0.05,
                             get_base=150.0, get_per_byte=0.03,
                             get_len_base=110.0):
    """A run whose bytestring sweeps lie exactly on known lines.

    GetLen is deliberately flat: it reads the item's length and copies none of
    it, so a slope there is a finding rather than a shape to fit around.
    """
    benchmarks = [row("entry/GetBlockHeight", 100.0),
                  row("entry/GetMsgSender", 105.0),
                  row("entry/GetCurrentAddress", 110.0)]
    for size in BYTESTRING_SIZES:
        # gas is the flat kSyscallBaseCost every syscall pays: none of the
        # three has a schedule entry, so the charge does not move with length
        # even though the cost does.
        benchmarks.append(row(f"entry/BytestringSet/{size}",
                              set_base + size * set_per_byte, gas=50))
        benchmarks.append(row(f"entry/BytestringGet/{size}",
                              get_base + size * get_per_byte, gas=50))
        benchmarks.append(row(f"entry/BytestringGetLen/{size}",
                              get_len_base, gas=50))
    return {"context": {"hogd_host": "test", "engine_fingerprint": "fp",
                        "hogd_production_build": "true"},
            "benchmarks": benchmarks}


def stepped_bytestring_run(base=142.0, step=23.0, per_byte=0.037):
    """A sweep with the shape the real rows have, not a clean line.

    base + a fixed step for any nonzero length + a per-byte term. This is what
    a bytestring write actually costs, and it is exactly the shape a single
    least-squares line describes badly while reporting R2 near 1: the step
    lands in the intercept, and the top point carries so much of the
    x-variance that nothing about the fit says so.
    """
    benchmarks = [row("entry/GetBlockHeight", 70.0, gas=50),
                  row("entry/GetCalldataLen", 72.0, gas=50),
                  row("entry/GetMsgSender", 71.0, gas=50)]
    for size in BYTESTRING_SIZES:
        ns = base + (step + per_byte * size if size else 0.0)
        benchmarks.append(row(f"entry/BytestringSet/{size}", ns, gas=50))
    for entry in list(benchmarks):
        benchmarks.append(row(entry["name"], entry["real_time"] * 0.002,
                              aggregate="stddev"))
    return {"context": {"hogd_host": "test", "engine_fingerprint": "fp"},
            "benchmarks": benchmarks}


def rising_bytestring_run(base=142.0, step=23.0, rates=(0.020, 0.020, 0.031,
                                                          0.038, 0.039)):
    """A sweep whose per-byte cost grows with length, as the real one does.

    On hog10 a BytestringSet costs 0.0203 ns/byte between 256 and 1024 bytes
    and 0.0388 between 16384 and 32768 -- it nearly doubles as the item stops
    fitting in cache. No single slope describes that, and a least-squares line
    through it still scores R2 above 0.999.
    """
    benchmarks = [row("entry/GetBlockHeight", 70.0, gas=50),
                  row("entry/GetCalldataLen", 72.0, gas=50),
                  row("entry/GetMsgSender", 71.0, gas=50)]
    ns = base
    benchmarks.append(row("entry/BytestringSet/0", ns, gas=50))
    ns += step
    benchmarks.append(row(f"entry/BytestringSet/{BYTESTRING_SIZES[1]}", ns,
                          gas=50))
    for (lo, hi), rate in zip(zip(BYTESTRING_SIZES[1:], BYTESTRING_SIZES[2:]),
                              rates):
        ns += rate * (hi - lo)
        benchmarks.append(row(f"entry/BytestringSet/{hi}", ns, gas=50))
    for entry in list(benchmarks):
        benchmarks.append(row(entry["name"], entry["real_time"] * 0.002,
                              aggregate="stddev"))
    return {"context": {"hogd_host": "test", "engine_fingerprint": "fp"},
            "benchmarks": benchmarks}


def synthetic_calibration(baseline_ns=1.6):
    return {"provenance": {"host": "test", "engine_fingerprint": "fp",
                           "production_build": True},
            "opcodes": [{"usable": True, "ns_saturated": baseline_ns}]}


class StorageParsingTest(unittest.TestCase):
    def test_experimental_msm_does_not_set_shared_crossing_price(self):
        measured = report.rows({"benchmarks": [
            row("entry/GetBlockHeight", 70.0),
            row("entry/Ristretto255Msm/dense/2", 26000.0),
            row("entry/Ristretto255Msm/over_limit/257", 42.0),
        ]})
        self.assertEqual(report.syscall_names(measured), ["GetBlockHeight"])

    def test_cold_rows_are_not_syscalls(self):
        measured = report.rows(synthetic_run())
        names = report.syscall_names(measured)
        self.assertIn("NNIntGet", names)
        self.assertNotIn("NNIntGet/cold", names)
        self.assertFalse(any(n.startswith("cold") for n in names))
        self.assertFalse(any(n.startswith("frame") for n in names))

    def test_sweeps_are_grouped_and_sorted(self):
        sweeps = report.storage_sweeps(report.rows(synthetic_run()))
        self.assertEqual(sorted(sweeps), ["NNIntGetFirstTouch",
                                          "NNIntGetFirstTouchNoLoad",
                                          "NNIntSetAddFirstTouch"])
        self.assertEqual(sorted(sweeps["NNIntGetFirstTouch"]), [1, 16, 254])
        keys = [k for k, _ in sweeps["NNIntGetFirstTouch"][16]]
        self.assertEqual(keys, [1, 16, 256, 4096])

    def test_commit_pairs_match_merge_to_discard(self):
        pairs = report.storage_commit_pairs(report.rows(synthetic_run()))
        self.assertEqual(list(pairs), ["NNIntSetAdd"])
        self.assertEqual([k for k, _, _ in pairs["NNIntSetAdd"]],
                         [1, 16, 256, 4096])


class BytestringTest(unittest.TestCase):
    def setUp(self):
        self.run = synthetic_bytestring_run()
        self.measured = report.rows(self.run)

    def test_sweep_rows_are_not_syscall_table_rows(self):
        names = report.syscall_names(self.measured)
        self.assertIn("GetBlockHeight", names)
        self.assertFalse([n for n in names if n.startswith("Bytestring")])

    def test_sweep_rows_do_not_move_the_gating_baseline(self):
        # The baseline is the median of the cheapest crossing rows. GetLen at
        # 110 ns is cheaper than two of the three stateless rows, so a
        # bytestring row that leaked into syscall_names would pull it down and
        # every committed guard ratio with it.
        sd = report.stddevs(self.run)
        self.assertEqual(report.guard_baseline(self.measured, sd), 105.0)

    def test_points_are_grouped_by_family_and_sorted(self):
        points = report.bytestring_points(self.measured, "BytestringSet")
        self.assertEqual([size for size, _ in points], list(BYTESTRING_SIZES))
        self.assertNotEqual(points,
                            report.bytestring_points(self.measured,
                                                     "BytestringGet"))

    def test_fit_recovers_the_base_and_the_per_byte_term(self):
        summary = report.bytestring_summary(self.measured)
        self.assertEqual(sorted(summary), ["BytestringGet",
                                           "BytestringGetLen",
                                           "BytestringSet"])
        base, per_byte, r_squared = summary["BytestringSet"]["fit"]
        self.assertAlmostEqual(base, 180.0, places=6)
        self.assertAlmostEqual(per_byte, 0.05, places=9)
        self.assertAlmostEqual(r_squared, 1.0, places=9)

    def test_a_flat_family_fits_a_zero_slope(self):
        summary = report.bytestring_summary(self.measured)
        base, per_byte, _ = summary["BytestringGetLen"]["fit"]
        self.assertAlmostEqual(base, 110.0, places=6)
        self.assertAlmostEqual(per_byte, 0.0, places=12)

    def test_a_run_without_the_rows_has_no_section(self):
        self.assertEqual(report.bytestring_summary(report.rows(
            synthetic_run())), {})

    def test_report_names_the_copy_and_says_the_calls_are_unpriced(self):
        buffer = io.StringIO()
        with redirect_stdout(buffer):
            report.print_table(self.run)
        text = buffer.getvalue()
        # 0.03 - 0.00: the copy is the whole of Get's slope here.
        self.assertIn("BytestringGet reaches 0.0300 ns/byte", text)
        self.assertIn("copies none of it, is flat", text)
        self.assertIn("BytestringSet: base 180.0 ns", text)
        # 180 ns at zero length against 1818.4 ns at 32768, both for 50 gas.
        self.assertIn("BytestringSet: charged 50 gas at every length", text)
        self.assertIn("10x spread within one syscall", text)
        self.assertIn("BytestringGetLen: charged 50 gas at every length",
                      text)


class BytestringShapeTest(unittest.TestCase):
    """The checks that bite on a sweep spanning three decades.

    R2 does not. The longest length sits so far from the mean that the fit is
    very nearly a line through it, so R2 reports whether that one point landed
    near the line -- which it does by construction -- while saying nothing
    about the six that carry the pricing. These pin the quantities that do say
    something, on data whose true shape is known.
    """

    def setUp(self):
        self.run = stepped_bytestring_run()
        self.measured = report.rows(self.run)
        self.summary = report.bytestring_summary(self.measured,
                                                 report.stddevs(self.run))
        self.entry = self.summary["BytestringSet"]

    def test_the_longest_point_carries_most_of_the_variance(self):
        self.assertGreater(report.top_leverage(self.entry["points"]), 0.6)

    def test_r_squared_is_near_one_even_though_the_line_is_wrong(self):
        # The premise of every other assertion here. A fit that misplaces the
        # per-call base by 23 ns still scores above 0.999, which is why
        # nothing is derived from it and why it is never printed unqualified.
        self.assertGreater(self.entry["fit"][2], 0.999)

    def test_the_base_is_the_measured_row_not_the_intercept(self):
        self.assertAlmostEqual(self.entry["base_ns"], 142.0, places=6)
        self.assertNotAlmostEqual(self.entry["fit"][0], 142.0, places=1)

    def test_the_intercept_error_catches_what_r_squared_misses(self):
        # The fixed step lands in the intercept, so the fit puts the base well
        # above a directly measured number. That gap is the check R2 cannot
        # make, and it is the one that fires here.
        self.assertGreater(self.entry["intercept_error"], 5.0)

    def test_the_first_band_is_reported_as_a_cost_not_a_rate(self):
        # 23 ns of step plus 32 bytes of real work reads as 0.76 ns/byte,
        # twenty times the true rate. Calling it a rate is how a step gets
        # priced as a per-byte term.
        self.assertEqual(self.entry["first_jump_bytes"], 32)
        self.assertAlmostEqual(self.entry["first_jump_ns"],
                               23.0 + 0.037 * 32, places=6)

    def test_the_per_byte_cost_excludes_the_first_band(self):
        self.assertAlmostEqual(self.entry["per_byte_hi"], 0.037, places=6)
        self.assertAlmostEqual(self.entry["growth"], 1.0, places=6)

    def test_a_run_without_repetitions_is_not_called_flat(self):
        # Every stddev absent reads as a zero error bar, which would make any
        # sweep "within noise of the base". The 1%-of-base fallback is what
        # stops a single-repetition run from reporting no per-byte cost.
        no_sd = report.bytestring_summary(self.measured, {})
        self.assertFalse(no_sd["BytestringSet"]["flat"])

    def test_the_report_shows_its_working(self):
        buffer = io.StringIO()
        with redirect_stdout(buffer):
            report.print_table(self.run)
        text = buffer.getvalue()
        self.assertIn("base 142.0 ns, measured at zero length", text)
        self.assertIn("not a rate", text)
        self.assertIn("% of the x-variance", text)
        self.assertIn("against the measured base", text)


class BytestringGrowthTest(unittest.TestCase):
    def setUp(self):
        self.run = rising_bytestring_run()
        self.summary = report.bytestring_summary(report.rows(self.run),
                                                 report.stddevs(self.run))
        self.entry = self.summary["BytestringSet"]

    def test_a_growing_per_byte_cost_is_reported_as_a_range(self):
        self.assertAlmostEqual(self.entry["per_byte_lo"], 0.020, places=6)
        self.assertAlmostEqual(self.entry["per_byte_hi"], 0.039, places=6)
        self.assertAlmostEqual(self.entry["growth"], 0.039 / 0.020, places=6)

    def test_the_direction_is_named(self):
        self.assertEqual(report.bytestring_trend(self.entry),
                         "RISING with length")

    def test_the_price_covers_the_dearest_band(self):
        # Not the average of the bands, and not the whole-sweep slope. The
        # storage schedule builds from the dearest point for the same reason.
        buffer = io.StringIO()
        with redirect_stdout(buffer):
            report.print_table(self.run)
        text = buffer.getvalue()
        self.assertIn("a price has to cover the dearest band: 0.0390", text)
        self.assertIn("RISING with length", text)

    def test_one_slope_would_still_score_well(self):
        # The whole point: R2 near 1 on data that is visibly not a line.
        self.assertGreater(self.entry["fit"][2], 0.99)


class StorageFitTest(unittest.TestCase):
    def setUp(self):
        run = synthetic_run()
        self.summary = report.storage_summary(report.rows(run),
                                              report.stddevs(run))

    def test_per_key_cost_recovers_the_input_at_every_k(self):
        first = self.summary["sweeps"]["NNIntGetFirstTouch"]
        for keys, cost in first[1]["per_key"]:
            self.assertAlmostEqual(cost, 120.0, places=6, msg=f"K={keys}")
        for keys, cost in first[16]["per_key"]:
            self.assertAlmostEqual(cost, 120.0 + 15.0 * 15, places=6,
                                   msg=f"K={keys}")
        noload = self.summary["sweeps"]["NNIntGetFirstTouchNoLoad"][1]
        self.assertAlmostEqual(noload["worst_ns"], 60.0, places=6)

    def test_baseline_is_the_push_row(self):
        for depth, entry in self.summary["sweeps"]["NNIntGetFirstTouch"].items():
            self.assertEqual(entry["baseline_ns"], 300.0 * depth)

    def test_exact_lines_are_flat(self):
        for entry in self.summary["sweeps"]["NNIntSetAddFirstTouch"].values():
            self.assertAlmostEqual(entry["spread"], 1.0, places=9)
            self.assertTrue(entry["flat"])

    def test_rising_per_key_cost_is_not_flat(self):
        run = synthetic_run()
        for entry in run["benchmarks"]:
            # Make each first touch at depth 1 cost 120 + K/20 ns: 1.7x from
            # K=1 to K=4096, roughly what the first real run showed.
            match = report.FRAME_SWEEP_ROW.match(entry["name"])
            if match and match.group(1) == "NNIntGetFirstTouch" \
                    and match.group(2) == "1":
                k = int(match.group(3))
                entry["real_time"] = 300.0 + k * (120.0 + k / 20.0)
        summary = report.storage_summary(report.rows(run), report.stddevs(run))
        entry = summary["sweeps"]["NNIntGetFirstTouch"][1]
        self.assertFalse(entry["flat"])
        self.assertEqual(entry["worst_at"], 4096)
        self.assertAlmostEqual(entry["worst_ns"], 120.0 + 4096 / 20.0,
                               places=6)

    def test_parent_walk_from_depth_sweep(self):
        per_frame, shallow, deep, keys = report.parent_walk_ns(self.summary)
        self.assertEqual((shallow, deep, keys), (1, 254, 4096))
        self.assertAlmostEqual(per_frame, 15.0, places=6)

    def test_sweep_without_baseline_is_reported_not_fitted(self):
        run = synthetic_run()
        run["benchmarks"] = [e for e in run["benchmarks"]
                             if e["name"] != "frame/Push/16"]
        summary = report.storage_summary(report.rows(run), report.stddevs(run))
        entry = summary["sweeps"]["NNIntGetFirstTouch"][16]
        self.assertIsNone(entry["baseline_ns"])
        self.assertNotIn("per_key", entry)
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_table(run)
        self.assertIn("no frame/Push/16 baseline", out.getvalue())

    def test_commit_cost_per_item(self):
        for _, _, _, per_item in self.summary["commits"]["NNIntSetAdd"]:
            self.assertAlmostEqual(per_item, 40.0, places=6)

    def test_surcharge_subtracts_the_matching_warm_row(self):
        # per-key at depth 1 is 120 and the warm entry/NNIntGet is 110, so the
        # first touch itself is the 10 ns difference -- charging 120 on top of
        # a table that already prices the warm call bills it twice.
        first = self.summary["sweeps"]["NNIntGetFirstTouch"][1]
        self.assertAlmostEqual(first["worst_ns"], 120.0, places=6)
        self.assertAlmostEqual(first["warm_ns"], 110.0, places=6)
        self.assertAlmostEqual(first["surcharge_ns"], 10.0, places=6)

    def test_warm_row_mapping_covers_every_family(self):
        self.assertEqual(report.warm_syscall_for("NNIntGetFirstTouch"),
                         "NNIntGet")
        self.assertEqual(report.warm_syscall_for("NNIntGetFirstTouchNoLoad"),
                         "NNIntGetNoLoad")
        self.assertEqual(report.warm_syscall_for("NNIntSetAddFirstTouch"),
                         "NNIntSetAdd")
        noload = self.summary["sweeps"]["NNIntGetFirstTouchNoLoad"][1]
        self.assertAlmostEqual(noload["surcharge_ns"], 60.0 - 40.0, places=6)
        write = self.summary["sweeps"]["NNIntSetAddFirstTouch"][1]
        self.assertAlmostEqual(write["surcharge_ns"], 90.0 - 70.0, places=6)

    def test_surcharge_floors_at_zero(self):
        # A warm row dearer than the swept one is noise, not a negative cost.
        run = synthetic_run()
        for entry in run["benchmarks"]:
            if entry["name"] == "entry/NNIntGet":
                entry["real_time"] = 500.0
        summary = report.storage_summary(report.rows(run), report.stddevs(run))
        self.assertEqual(
            summary["sweeps"]["NNIntGetFirstTouch"][1]["surcharge_ns"], 0.0)

    def test_missing_warm_row_leaves_no_surcharge(self):
        run = synthetic_run()
        run["benchmarks"] = [e for e in run["benchmarks"]
                             if e["name"] != "entry/NNIntGet"]
        summary = report.storage_summary(report.rows(run), report.stddevs(run))
        entry = summary["sweeps"]["NNIntGetFirstTouch"][1]
        self.assertIn("worst_ns", entry)
        self.assertNotIn("surcharge_ns", entry)
        proposal = report.build_schedule(run, synthetic_calibration(1.6),
                                         resolution=1)
        self.assertNotIn("storage_first_touch_gas", proposal)

    def test_ragged_sweeps_align_under_their_own_columns(self):
        # Depth 1 sweeps further than the others; the table's columns are the
        # union and a missing point is blank rather than shifting the row.
        run = synthetic_run()
        for k in (16384, 65536):
            run["benchmarks"].append(
                row(f"frame/NNIntGetFirstTouch/1/{k}", 300.0 + k * 120.0))
        summary = report.storage_summary(report.rows(run), report.stddevs(run))
        self.assertEqual([k for k, _ in
                          summary["sweeps"]["NNIntGetFirstTouch"][1]["per_key"]],
                         [1, 16, 256, 4096, 16384, 65536])
        self.assertEqual([k for k, _ in
                          summary["sweeps"]["NNIntGetFirstTouch"][16]["per_key"]],
                         [1, 16, 256, 4096])
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_table(run)
        text = out.getvalue()
        header = [ln for ln in text.split("\n")
                  if ln.startswith("NNIntGetFirstTouch ")][0]
        self.assertIn("65536", header)
        # The depth-16 row still ends at its own worst, not under a K it
        # never measured.
        depth16 = [ln for ln in text.split("\n")
                   if ln.strip().startswith("16 ") and "345.0" in ln]
        self.assertTrue(depth16, "depth 16 row missing from the table")

    def test_cold_rows_drop_the_iteration_suffix_and_keep_stddev(self):
        self.assertEqual(list(self.summary["cold"]), ["NNIntGet"])
        self.assertEqual(self.summary["cold"]["NNIntGet"], (25000.0, 12.5))

    def test_no_storage_rows_means_none(self):
        run = {"benchmarks": [row("entry/GetBlockHeight", 70.0, gas=51)]}
        self.assertIsNone(report.storage_summary(report.rows(run),
                                                 report.stddevs(run)))


class StorageScheduleTest(unittest.TestCase):
    def test_proposal_carries_storage_gas(self):
        proposal = report.build_schedule(synthetic_run(),
                                         synthetic_calibration(1.6),
                                         resolution=1)
        # The first touch is charged as its surcharge over the warm call:
        # ceil((120 - 110) / 1.6) = 7, not ceil(120 / 1.6) = 75.
        self.assertEqual(proposal["storage_first_touch_gas"], 7)
        self.assertEqual(proposal["storage_first_touch_from"], "NNIntGet")
        # ceil(40 / 1.6) = 25.
        self.assertEqual(proposal["storage_commit_item_gas"], 25)

    def test_parent_walk_is_measured_but_not_proposed(self):
        proposal = report.build_schedule(synthetic_run(),
                                         synthetic_calibration(1.6),
                                         resolution=1)
        # Reported as nanoseconds, with what it leaves unpriced at the deepest
        # depth, and never as a constant: a gas-schedule entry is a consensus
        # price, so one is not added for a term this small.
        self.assertNotIn("storage_parent_frame_gas", proposal)
        self.assertAlmostEqual(proposal["storage_parent_frame_ns"], 15.0,
                               places=6)
        # 15 ns/frame over 254 frames at a 1.6 ns unit.
        self.assertAlmostEqual(proposal["storage_parent_frame_unpriced_gas"],
                               15.0 * 254 / 1.6, places=4)
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_schedule(synthetic_run(), synthetic_calibration(1.6),
                                  resolution=1)
        text = out.getvalue()
        self.assertNotIn("kStorageParentFrameCost", text)
        self.assertIn("parent walk is not proposed", text)
        # Still measured and shown in the tables.
        self.assertIn("parent walk: a first touch costs", text)

    def test_cold_row_never_reaches_the_syscall_table(self):
        proposal = report.build_schedule(synthetic_run(),
                                         synthetic_calibration(1.6),
                                         resolution=1)
        self.assertNotIn("NNIntGet/cold", proposal["syscalls"])
        self.assertNotIn("cold/NNIntGet", proposal["syscalls"])
        self.assertTrue(all("cold" not in n for n in proposal["heavy"]))

    def test_cold_table_names_the_backend_the_run_recorded(self):
        # cold/ row names did not change when the backend did, so the label has
        # to come from the run. A JSON recorded before the stamp existed makes
        # no claim, and the report must not make one for it.
        run = synthetic_run()
        run.setdefault("context", {})["syscall_bench_item_backend"] = "hog_db"
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_table(run)
        self.assertIn("cold (hog_db)", out.getvalue())

    def test_printers_run(self):
        out = io.StringIO()
        with redirect_stdout(out):
            status = report.print_table(synthetic_run())
        self.assertEqual(status, 0)
        text = out.getvalue()
        self.assertIn("parent walk", text)
        # No backend stamped in this synthetic run, so the table must not
        # claim one.
        self.assertIn("cold (backend unrecorded)", text)
        self.assertNotIn("<- NOT FLAT", text)
        out = io.StringIO()
        with redirect_stdout(out):
            status = report.print_schedule(synthetic_run(),
                                           synthetic_calibration(1.6),
                                           resolution=1)
        self.assertEqual(status, 0)
        self.assertIn("kStorageFirstTouchCost = 7;", out.getvalue())
        self.assertIn("surcharge over a warm NNIntGet", out.getvalue())

    def test_not_flat_is_flagged(self):
        run = synthetic_run()
        for entry in run["benchmarks"]:
            if entry["name"] == "frame/NNIntSetAddFirstTouch/1/4096":
                entry["real_time"] *= 2.0
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_table(run)
        self.assertIn("<- NOT FLAT", out.getvalue())


def guardable_run(**kwargs):
    """A run the gate can actually guard: several cheap syscalls, and a
    stddev for every row.

    The gate needs both. Ratios are relative to the median of the syscalls
    that only cross the boundary, which needs at least three of them, and a
    row with no stddev cannot be shown to reproduce well enough to guard.
    """
    run = synthetic_run(**kwargs)
    # Three more crossing-only syscalls, close to GetBlockHeight's 70 ns, so a
    # median over them means something.
    for name, cost in (("GetCalldataLen", 72.0), ("GetCurrentAddress", 68.0),
                       ("GetMsgSender", 71.0)):
        run["benchmarks"].append(row(f"entry/{name}", cost, gas=51))
    for entry in list(run["benchmarks"]):
        if entry.get("aggregate_name") != "median":
            continue
        run["benchmarks"].append(
            row(entry["name"], entry["real_time"] * 0.002,
                aggregate="stddev"))
    run["context"] = {"engine_fingerprint": "abc123", "hogd_host": "test"}
    return run


def reference_text(run):
    out = io.StringIO()
    with redirect_stdout(out):
        report.emit_reference(run)
    return out.getvalue()


def write_reference(case, text):
    path = os.path.join(case.tmp, "syscall_reference.txt")
    with open(path, "w") as handle:
        handle.write(text)
    return path


class BytestringScheduleTest(unittest.TestCase):
    """The proposal a bench-pool run turns into gas_cost_table.h constants."""

    def setUp(self):
        # hog10, seven repetitions. Kept as literals so this test says what
        # the committed constants were derived from.
        self.run = guardable_run()
        hog10 = {
            "BytestringSet": [(0, 142.2), (32, 166.4), (256, 171.2),
                              (1024, 186.8), (4096, 282.6), (16384, 748.4),
                              (32768, 1383.9)],
            "BytestringGet": [(0, 149.4), (32, 153.4), (256, 154.1),
                              (1024, 163.4), (4096, 202.7), (16384, 443.6),
                              (32768, 757.9)],
            "BytestringGetLen": [(0, 132.2), (32, 132.5), (256, 131.9),
                                 (1024, 132.3), (4096, 132.1), (16384, 132.2),
                                 (32768, 132.2)],
        }
        for family, points in hog10.items():
            for size, ns in points:
                name = f"entry/{family}/{size}"
                self.run["benchmarks"].append(row(name, ns, gas=50))
                self.run["benchmarks"].append(
                    row(name, ns * 0.002, aggregate="stddev"))
        self.calibration = synthetic_calibration(1.6222)
        self.calibration["provenance"]["engine_fingerprint"] = "abc123"
        self.calibration["provenance"]["host"] = "test"

    def proposal(self):
        return report.build_schedule(self.run, self.calibration, 1)

    def test_it_proposes_the_committed_constants(self):
        blocks = self.proposal()["bytestring_blocks"]
        self.assertEqual(blocks["BytestringSet"]["block_gas"], 13)
        self.assertEqual(blocks["BytestringGet"]["block_gas"], 7)
        self.assertEqual(blocks["BytestringSet"]["block_bytes"], 512)

    def test_a_flat_family_gets_no_block_term(self):
        self.assertNotIn("BytestringGetLen",
                         self.proposal()["bytestring_blocks"])

    def test_the_block_is_large_enough_that_rounding_is_cheap(self):
        # The reason not to reuse the hash's 64-byte block: at 64 bytes a
        # write's rate rounds up to 2 gas, a 31% overcharge on the rate alone.
        for block in self.proposal()["bytestring_blocks"].values():
            self.assertLess(block["rounding"], 1.20)

    def test_the_proposal_never_undercharges_the_sweep(self):
        # The property that matters in a gas schedule. Billed against measured
        # at every length, with the crossing and the storage access the
        # schedule already charges.
        proposal = self.proposal()
        unit = proposal["unit_ns"]
        seam = proposal["seam_ns"]
        blocks = proposal["bytestring_blocks"]
        for family, block in blocks.items():
            for size, ns in proposal["bytestrings"][family]["points"]:
                whole = -(-size // block["block_bytes"])
                gas = 50 + 150 + block["block_gas"] * whole
                self.assertGreaterEqual(gas * unit, ns + seam,
                                        msg=f"{family}/{size} undercharged")


class GateTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.tmp = self.dir.name
        self.addCleanup(self.dir.cleanup)

    def check(self, run, path):
        out = io.StringIO()
        with redirect_stdout(out):
            status = report.check_against_reference(run, path)
        return status, out.getvalue()

    def test_a_run_passes_its_own_reference(self):
        run = guardable_run()
        path = write_reference(self, reference_text(run))
        status, text = self.check(run, path)
        self.assertEqual(status, 0)
        self.assertIn("guard(s) hold", text)

    def test_the_bytestring_sweep_is_guarded_at_every_length(self):
        # Every length, not just the ends. The per-byte cost is not constant
        # across the sweep, so a regression confined to the long rows is
        # invisible in the short ones -- and the long end is where the block
        # term is priced from.
        run = guardable_run()
        for entry in stepped_bytestring_run()["benchmarks"]:
            if entry["name"].startswith("entry/Bytestring"):
                run["benchmarks"].append(entry)
                run["benchmarks"].append(
                    row(entry["name"], entry["real_time"] * 0.002,
                        aggregate="stddev"))
        text = reference_text(run)
        for size in BYTESTRING_SIZES:
            self.assertIn(f"guard bytestring/BytestringSet/{size} ", text)

    def test_the_sweep_does_not_disturb_the_gating_baseline(self):
        # The reason they can be gated at all. The baseline is the median of
        # the rows within GUARD_BASE_SPREAD of the cheapest, and a bytestring
        # call -- which reaches storage -- sits far above that, so adding the
        # sweep cannot drag the anchor and move every other guard with it.
        plain = guardable_run()
        with_sweep = guardable_run()
        for entry in stepped_bytestring_run()["benchmarks"]:
            if entry["name"].startswith("entry/Bytestring"):
                with_sweep["benchmarks"].append(entry)
                with_sweep["benchmarks"].append(
                    row(entry["name"], entry["real_time"] * 0.002,
                        aggregate="stddev"))
        before = report.guard_baseline(report.rows(plain),
                                       report.stddevs(plain))
        after = report.guard_baseline(report.rows(with_sweep),
                                      report.stddevs(with_sweep))
        self.assertEqual(before, after)

    def test_the_frame_copies_are_guarded_at_every_length(self):
        # Priced per block like the bytestring reads, so gated per length too,
        # and kept out of the syscall table and the gating baseline even though
        # their zero-length rows cost little more than the crossing.
        plain = guardable_run()
        run = guardable_run()
        for family in ("GetCalldata", "GetReturnedBuffer"):
            for size in BYTESTRING_SIZES:
                name = f"entry/{family}/{size}"
                ns = 70.0 + size * 0.05
                run["benchmarks"].append(row(name, ns))
                run["benchmarks"].append(row(name, ns * 0.002,
                                             aggregate="stddev"))
        text = reference_text(run)
        for size in BYTESTRING_SIZES:
            self.assertIn(f"guard copy/GetCalldata/{size} ", text)
            self.assertIn(f"guard copy/GetReturnedBuffer/{size} ", text)
        names = report.syscall_names(report.rows(run))
        self.assertFalse([n for n in names if n.startswith("Get") and "/" in n])
        self.assertEqual(
            report.guard_baseline(report.rows(plain), report.stddevs(plain)),
            report.guard_baseline(report.rows(run), report.stddevs(run)))

        # An older reference passes and names the rows it did not gate; once
        # they are in the reference, a doubled copy fails.
        status, text = self.check(run, write_reference(self,
                                                       reference_text(plain)))
        self.assertEqual(status, 0)
        self.assertIn(f"{2 * len(BYTESTRING_SIZES)} frame-copy row(s)", text)
        path = write_reference(self, reference_text(run))
        for entry in run["benchmarks"]:
            if entry["name"] == "entry/GetReturnedBuffer/32768":
                entry["real_time"] *= 2.5
        status, text = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("copy/GetReturnedBuffer/32768", text)

    def test_reference_guards_both_syscalls_and_storage(self):
        text = reference_text(guardable_run())
        self.assertIn("guard syscall/NNIntGet ", text)
        self.assertIn("guard storage/NNIntGetFirstTouch/1/4096 ", text)
        # Nothing charges for a cold read yet, so gating it
        # would gate the harness rather than hogd.
        self.assertNotIn("cold", text)

    def test_a_doubled_syscall_fails(self):
        path = write_reference(self, reference_text(guardable_run()))
        run = guardable_run()
        for entry in run["benchmarks"]:
            if entry["name"] == "entry/NNIntGet":
                entry["real_time"] *= 2.5
        status, text = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("syscall/NNIntGet", text)

    def test_a_small_rise_does_not_fire(self):
        """The tolerance is an alarm, not a budget: 20% must not fail."""
        path = write_reference(self, reference_text(guardable_run()))
        run = guardable_run()
        for entry in run["benchmarks"]:
            if entry["name"] == "entry/NNIntGet":
                entry["real_time"] *= 1.2
        status, _ = self.check(run, path)
        self.assertEqual(status, 0)

    def test_a_missing_row_fails_rather_than_passing(self):
        """A guard that was not measured was not checked."""
        path = write_reference(self, reference_text(guardable_run()))
        run = guardable_run()
        run["benchmarks"] = [e for e in run["benchmarks"]
                             if e["name"] != "entry/NNIntGet"]
        status, text = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("not measured in this run", text)

    def test_a_noisy_row_is_not_guarded(self):
        run = guardable_run()
        for entry in run["benchmarks"]:
            if (entry["name"] == "entry/NNIntGet"
                    and entry.get("aggregate_name") == "stddev"):
                entry["real_time"] *= 100
        self.assertNotIn("guard syscall/NNIntGet ", reference_text(run))

    def noisy(self, run, name, cv):
        """Set one row's stddev so its CV is `cv`, as one stalled repetition
        does without moving the median."""
        median = next(e["real_time"] for e in run["benchmarks"]
                      if e["name"] == name
                      and e.get("aggregate_name") == "median")
        for entry in run["benchmarks"]:
            if (entry["name"] == name
                    and entry.get("aggregate_name") == "stddev"):
                entry["real_time"] = median * cv
        return run

    def bytestring_run(self):
        run = guardable_run()
        for entry in stepped_bytestring_run()["benchmarks"]:
            if entry["name"].startswith("entry/Bytestring"):
                run["benchmarks"].append(entry)
                run["benchmarks"].append(
                    row(entry["name"], entry["real_time"] * 0.002,
                        aggregate="stddev"))
        return run

    def test_a_referenced_row_with_one_bad_repetition_is_still_checked(self):
        """hog10's BytestringGetLen/16384: median 136.5 ns, stddev 20.8 ns.

        A 15% CV from one outlier is too noisy to admit a new guard, but the
        median a committed guard checks did not move.
        """
        name = "entry/BytestringSet/16384"
        path = write_reference(self, reference_text(self.bytestring_run()))
        run = self.noisy(self.bytestring_run(), name, 0.15)
        self.assertNotIn("guard bytestring/BytestringSet/16384 ",
                         reference_text(run))
        status, out = self.check(run, path)
        self.assertEqual(status, 0, out)

    def test_a_referenced_syscall_with_one_bad_repetition_is_still_checked(
            self):
        path = write_reference(self, reference_text(guardable_run()))
        run = self.noisy(guardable_run(), "entry/NNIntGet", 0.15)
        status, out = self.check(run, path)
        self.assertEqual(status, 0, out)

    def test_a_referenced_row_past_the_keep_cv_still_fails(self):
        """The keep CV is looser, not absent."""
        path = write_reference(self, reference_text(guardable_run()))
        run = self.noisy(guardable_run(), "entry/NNIntGet",
                         report.GUARD_KEEP_MAX_CV * 2)
        status, out = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("syscall/NNIntGet: not measured", out)

    def test_a_noisy_referenced_row_that_regressed_still_fails(self):
        """Keeping a noisy row checked is what lets a regression in it show."""
        path = write_reference(self, reference_text(guardable_run()))
        run = self.noisy(guardable_run(), "entry/NNIntGet", 0.15)
        for entry in run["benchmarks"]:
            if entry["name"] == "entry/NNIntGet":
                entry["real_time"] *= 3
        status, out = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("syscall/NNIntGet: ", out)
        self.assertNotIn("syscall/NNIntGet: not measured", out)

    def test_an_ill_conditioned_cell_is_not_guarded(self):
        """A cell whose frames dominate its own measurement.

        At depth 254 with one key the per-key cost is the gap between two
        numbers that are almost equal, so its error is whatever theirs is,
        magnified. Guarding it gates on that subtraction rather than on the
        touch.
        """
        text = reference_text(guardable_run())
        self.assertNotIn("guard storage/NNIntGetFirstTouch/254/1 ", text)
        self.assertIn("guard storage/NNIntGetFirstTouch/254/4096 ", text)

    def share_run(self, share, cell="frame/NNIntGetFirstTouch/16/1"):
        """guardable_run() with one sweep cell set to a given signal share:
        the keys' part of the iteration, over and above its frames."""
        run = guardable_run()
        depth = int(cell.split("/")[2])
        push = next(e["real_time"] for e in run["benchmarks"]
                    if e["name"] == f"frame/Push/{depth}"
                    and e.get("aggregate_name") == "median")
        for entry in run["benchmarks"]:
            if entry["name"] != cell:
                continue
            iteration = push / (1.0 - share)
            entry["real_time"] = (iteration if entry.get("aggregate_name")
                                  == "median" else iteration * 0.002)
        return run

    def test_a_referenced_cell_just_under_the_floor_is_still_checked(self):
        """A referenced cell a hair under the admission floor is still checked."""
        key = "storage/NNIntGetFirstTouch/16/1"
        admitted = self.share_run(report.GUARD_MIN_SIGNAL_SHARE + 0.005)
        text = reference_text(admitted)
        self.assertIn(f"guard {key} ", text)
        path = write_reference(self, text)
        status, out = self.check(
            self.share_run(report.GUARD_MIN_SIGNAL_SHARE - 0.001), path)
        self.assertEqual(status, 0, out)

    def test_an_unreferenced_cell_under_the_floor_is_not_admitted(self):
        run = self.share_run(report.GUARD_MIN_SIGNAL_SHARE - 0.001)
        self.assertNotIn("guard storage/NNIntGetFirstTouch/16/1 ",
                         reference_text(run))

    def test_a_referenced_cell_that_collapses_still_fails(self):
        """The keep floor is looser, not absent."""
        path = write_reference(self, reference_text(
            self.share_run(report.GUARD_MIN_SIGNAL_SHARE + 0.005)))
        status, out = self.check(
            self.share_run(report.GUARD_KEEP_SIGNAL_SHARE / 2), path)
        self.assertEqual(status, 1)
        self.assertIn("storage/NNIntGetFirstTouch/16/1: not measured", out)

    def test_a_referenced_cell_with_one_bad_repetition_is_still_checked(self):
        """hog10's NNIntGetFirstTouch/1/65536: median 40.6 ms, CV 14.4%.

        Every other row in that run sat under 0.5%. The cell is nearly all
        keys, so its subtraction is no noisier than the row, and the median
        the committed guard checks did not move.
        """
        cell = "frame/NNIntGetFirstTouch/16/4096"
        key = "storage/NNIntGetFirstTouch/16/4096"
        path = write_reference(self, reference_text(guardable_run()))
        run = self.noisy(guardable_run(), cell, 0.144)
        self.assertNotIn(f"guard {key} ", reference_text(run))
        status, out = self.check(run, path)
        self.assertEqual(status, 0, out)

    def test_a_noisy_referenced_cell_that_regressed_still_fails(self):
        cell = "frame/NNIntGetFirstTouch/16/4096"
        path = write_reference(self, reference_text(guardable_run()))
        run = self.noisy(guardable_run(), cell, 0.144)
        for entry in run["benchmarks"]:
            if entry["name"] == cell:
                entry["real_time"] *= 4
        status, out = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("storage/NNIntGetFirstTouch/16/4096: ", out)
        self.assertNotIn("storage/NNIntGetFirstTouch/16/4096: not measured",
                         out)

    def test_a_noisy_referenced_cell_dominated_by_its_frames_fails(self):
        """The keep bound is on the subtraction's error, not the row's CV.

        At a 20% signal share an 8% CV is a 40% error in the per-key cost,
        past GUARD_KEEP_MAX_CV, though the row's own CV is under it.
        """
        cell = "frame/NNIntGetFirstTouch/16/1"
        text = reference_text(self.share_run(0.20))
        self.assertIn("guard storage/NNIntGetFirstTouch/16/1 ", text)
        path = write_reference(self, text)
        run = self.noisy(self.share_run(0.20), cell, 0.08)
        status, out = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("storage/NNIntGetFirstTouch/16/1: not measured", out)

    def test_a_noisy_baseline_counts_against_a_referenced_cell(self):
        """The subtraction's error includes the frames-only baseline's.

        At a 50% share the keys' cost equals the push row, so a quiet sweep
        row (0.4% error on its own) under a push row with a 30% CV is a 30%
        error in the per-key cost, past GUARD_KEEP_MAX_CV.
        """
        cell = "frame/NNIntGetFirstTouch/16/1"
        text = reference_text(self.share_run(0.50))
        self.assertIn("guard storage/NNIntGetFirstTouch/16/1 ", text)
        path = write_reference(self, text)
        status, out = self.check(self.share_run(0.50), path)
        self.assertEqual(status, 0, out)
        run = self.noisy(self.share_run(0.50), "frame/Push/16", 0.30)
        status, out = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("storage/NNIntGetFirstTouch/16/1: not measured", out)

    def test_a_moved_engine_fingerprint_fails(self):
        path = write_reference(self, reference_text(guardable_run()))
        run = guardable_run()
        run["context"]["engine_fingerprint"] = "moved99"
        status, text = self.check(run, path)
        self.assertEqual(status, 1)
        self.assertIn("engine fingerprint", text)

    def test_too_few_syscalls_gives_no_baseline(self):
        """One row carrying every ratio is one row whose noise is the gate."""
        run = guardable_run()
        keep = ("entry/GetBlockHeight", "entry/NNIntGet")
        run["benchmarks"] = [e for e in run["benchmarks"]
                             if not e["name"].startswith("entry/")
                             or e["name"] in keep]
        baseline, guards = report.guardable(report.rows(run),
                                            report.stddevs(run))
        self.assertIsNone(baseline)
        self.assertEqual(guards, {})

    def test_an_anomalously_cheap_row_does_not_move_the_baseline(self):
        """The anchor is a median of the cheapest few, not the single
        cheapest, so one fast outlier cannot exclude the crossing cluster."""
        run = guardable_run()
        with_outlier = guardable_run()
        for entry in with_outlier["benchmarks"]:
            if entry["name"] == "entry/NNIntGetNoLoad":
                entry["real_time"] = 1.0
        plain, _ = report.guardable(report.rows(run), report.stddevs(run))
        skewed, guards = report.guardable(report.rows(with_outlier),
                                          report.stddevs(with_outlier))
        self.assertEqual(plain, skewed)
        self.assertIn("syscall/NNIntGet", guards)



MLDSA_SIZES = (0, 64, 1024)


def with_verify_rows(run, ed25519_ns=39000.0, mldsa_ns=103000.0,
                     mldsa_per_block_ns=300.0, gas=17931, mldsa=True):
    """Add the VerifySignature sweep to a run: ed25519 at every length and,
    unless mldsa is False, ML-DSA-65 beside it at the same lengths and the
    same gas -- the syscall bills both GasCost::verify_signature."""
    for size in MLDSA_SIZES:
        name = f"entry/VerifySignature/{size}"
        run["benchmarks"].append(row(name, ed25519_ns, gas=gas))
        run["benchmarks"].append(row(name, ed25519_ns * 0.002,
                                     aggregate="stddev"))
        if not mldsa:
            continue
        blocks = report.mldsa_message_blocks(size)
        ns = mldsa_ns + mldsa_per_block_ns * (blocks - 1)
        name = f"entry/VerifySignatureMlDsa65/{size}"
        run["benchmarks"].append(row(name, ns, gas=gas))
        run["benchmarks"].append(row(name, ns * 0.002, aggregate="stddev"))
    if mldsa:
        # One vm row, at 64 bytes, as the benchmark registers it: 512 calls
        # per iteration.
        calls = 512
        ns = mldsa_ns + 500.0
        run["benchmarks"].append(
            row("vm/VerifySignatureMlDsa65/64", ns * calls,
                items_per_second=calls / (ns * calls) * 1e9))
    return run


class MlDsaVerifyTest(unittest.TestCase):
    """ML-DSA-65 verify is reported as its own family, priced on its own."""

    def calibration(self):
        calibration = synthetic_calibration(1.6)
        calibration["provenance"]["engine_fingerprint"] = "abc123"
        return calibration

    def test_shake256_block_geometry(self):
        # tr (64) + the 2-byte pure-ML-DSA prefix, padded at a 136-byte rate.
        self.assertEqual(report.mldsa_message_blocks(0), 1)
        self.assertEqual(report.mldsa_message_blocks(64), 1)
        self.assertEqual(report.mldsa_message_blocks(69), 1)
        # 66 + 70 = 136 fills a block exactly, so padding needs the next.
        self.assertEqual(report.mldsa_message_blocks(70), 2)
        self.assertEqual(report.mldsa_message_blocks(1024), 9)

    def test_rows_are_not_syscall_table_rows(self):
        names = report.syscall_names(report.rows(with_verify_rows(
            guardable_run())))
        self.assertIn("VerifySignature/0", names)
        self.assertFalse([n for n in names if "MlDsa65" in n])

    def test_shared_numbers_do_not_move(self):
        # Crossing group, shared base, heavy rows, seam: everything the
        # schedule already proposes is what it was without the ML-DSA rows.
        without = report.build_schedule(
            with_verify_rows(guardable_run(), mldsa=False),
            self.calibration(), 1)
        with_rows = report.build_schedule(
            with_verify_rows(guardable_run()), self.calibration(), 1)
        estimate = with_rows.pop("mldsa_verify_estimate")
        self.assertEqual(without, with_rows)
        self.assertEqual(len(estimate["points"]), len(MLDSA_SIZES))

    def test_guard_baseline_does_not_move(self):
        plain = with_verify_rows(guardable_run(), mldsa=False)
        mixed = with_verify_rows(guardable_run())
        base_plain, _ = report.guardable(report.rows(plain),
                                         report.stddevs(plain))
        base_mixed, _ = report.guardable(report.rows(mixed),
                                         report.stddevs(mixed))
        self.assertEqual(base_plain, base_mixed)

    def test_summary_pairs_each_length_with_ed25519(self):
        points = report.mldsa_verify_summary(
            report.rows(with_verify_rows(guardable_run())))
        self.assertEqual([p["bytes"] for p in points], list(MLDSA_SIZES))
        for point in points:
            self.assertEqual(point["ed25519_ns"], 39000.0)
            self.assertEqual(point["gas"], point["ed25519_gas"])
        self.assertIsNotNone(points[1]["vm_ns"])
        self.assertIsNone(points[0]["vm_ns"])

    def test_table_compares_time_per_gas_with_ed25519(self):
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_table(with_verify_rows(guardable_run()))
        text = out.getvalue()
        self.assertIn("billed GasCost::verify_signature_mldsa65", text)
        # The synthetic rows bill both schemes the same gas, so the time
        # ratio is the per-gas ratio: 103000 / 39000.
        self.assertIn("2.64x", text)
        self.assertIn("1.00x: priced at the same rate", text)

    def test_estimate_fits_the_blocks_and_covers_every_length(self):
        proposal = report.build_schedule(with_verify_rows(guardable_run()),
                                         self.calibration(), 1)
        estimate = proposal["mldsa_verify_estimate"]
        # The synthetic sweep is exactly 300 ns per SHAKE256 block.
        self.assertAlmostEqual(estimate["per_block_ns"], 300.0, places=6)
        for point in estimate["points"]:
            # Billed the ed25519 gas while costing ML-DSA's time.
            self.assertGreater(point["underpriced"], 1.0)
            billed = (proposal["base_gas"] + estimate["own_base_gas"]
                      + estimate["block_gas"] * point["blocks"])
            self.assertGreaterEqual(billed, point["measured_gas"])
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_schedule(with_verify_rows(guardable_run()),
                                  self.calibration(), 1)
        text = out.getvalue()
        self.assertIn("billed by its own constants", text)
        self.assertIn(f"kVerifySignatureMlDsa65BaseCost = "
                      f"{estimate['own_base_gas']}", text)
        constants = text.split("Proposed hogd/hog_exec/runtime/"
                               "gas_cost_table.h constants")[1]
        self.assertNotIn("MlDsa", constants)
        self.assertNotIn("ML-DSA", constants)

    def test_rows_are_guarded_under_syscall(self):
        text = reference_text(with_verify_rows(guardable_run()))
        for size in MLDSA_SIZES:
            self.assertIn(f"guard syscall/VerifySignatureMlDsa65/{size} ",
                          text)

    def test_an_older_reference_passes_and_says_what_it_did_not_gate(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name
        older = reference_text(with_verify_rows(guardable_run(),
                                                mldsa=False))
        path = write_reference(self, older)
        out = io.StringIO()
        with redirect_stdout(out):
            status = report.check_against_reference(
                with_verify_rows(guardable_run()), path)
        self.assertEqual(status, 0)
        self.assertIn("3 ML-DSA-65 row(s) measured but absent", out.getvalue())

    def test_a_doubled_mldsa_row_fails_its_guard(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name
        path = write_reference(self, reference_text(
            with_verify_rows(guardable_run())))
        slow = with_verify_rows(guardable_run(), mldsa_ns=250000.0)
        out = io.StringIO()
        with redirect_stdout(out):
            status = report.check_against_reference(slow, path)
        self.assertEqual(status, 1)
        self.assertIn("syscall/VerifySignatureMlDsa65/0", out.getvalue())

    def test_openssl_mldsa_line_is_parsed_by_name(self):
        speed = report.parse_openssl_speed({"raw": [
            "+F6:0:Ed25519:40000.0:15000.0",
            "+F14:0:ML-DSA-65:20000.0:9000.0:24000.0",
        ]})
        self.assertEqual(speed["mldsa65"], {"verify_per_second": 24000.0})
        self.assertEqual(speed["ed25519"]["verify_per_second"], 15000.0)

    def test_openssl_mldsa_line_is_parsed_under_any_spelling(self):
        for name in ("mldsa65", "ml-dsa-65"):
            speed = report.parse_openssl_speed({"raw": [
                f"+F14:0:{name}:20000.0:9000.0:24000.0"]})
            self.assertEqual(speed["mldsa65"],
                             {"verify_per_second": 24000.0}, name)

    def test_openssl_without_mldsa_skips_the_row(self):
        run = with_verify_rows(guardable_run())
        openssl = {"raw": ["+F6:0:Ed25519:40000.0:15000.0"]}
        out = io.StringIO()
        with redirect_stdout(out):
            status = report.print_crosscheck(run, openssl)
        self.assertEqual(status, 0)
        self.assertNotIn("ML-DSA-65 verify ns", out.getvalue())

    def test_openssl_with_mldsa_adds_a_crosscheck_row(self):
        run = with_verify_rows(guardable_run())
        openssl = {"raw": ["+F6:0:Ed25519:40000.0:15000.0",
                           "+F14:0:ML-DSA-65:20000.0:9000.0:24000.0"]}
        out = io.StringIO()
        with redirect_stdout(out):
            report.print_crosscheck(run, openssl)
        line = [l for l in out.getvalue().splitlines()
                if l.startswith("  ML-DSA-65 verify ns")]
        self.assertEqual(len(line), 1)
        self.assertIn("ok", line[0])


if __name__ == "__main__":
    unittest.main()
