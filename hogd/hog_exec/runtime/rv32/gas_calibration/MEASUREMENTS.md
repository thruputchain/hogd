# Retained calibration evidence

These are historical measurements behind the instruction and syscall schedules,
condensed from the former `docs/rv32/rv32-gas-calibration.md`. They were not rerun
for the documentation cleanup. Run IDs identify the recorded bench jobs; the
source record did not provide a revision or raw JSON for every table. Use fresh
JSON with full provenance for a new pricing decision.

The bench host was `hog10`, an AMD EPYC 9554, using Release builds. Nanoseconds
and relative costs are specific to those builds and that host. The committed
constants remain defined in [`program.h`](../program.h) and
[`gas_cost_table.h`](../../gas_cost_table.h).

## Instructions

Two consecutive saturated, fusion-disabled runs using gcc measured 95 common
cells. Relative differences after median normalization were 0.12% median,
1.22% at p90, and 2.90% maximum. The record did not retain their run IDs.
Representative ratios to the run's median cell were:

| Case | Run 1 | Run 2 |
|---|---:|---:|
| LH pointer chase | 2.648 | 2.651 |
| LW pointer chase | 2.491 | 2.496 |
| DIV chain | 1.979 | 1.980 |
| REM chain | 1.648 | 1.651 |
| BNE taken | 1.416 | 1.416 |

These supported the wide-load tier of 3 gas and branch/division tier of 2 gas.
The original sequential JALR case, reported at 2.607/2.610, did not establish a
changing-target dependency and is superseded by dedicated jump graphs. It must
not be used to validate current jump coverage. The current direct-jump price
has a separate measurement recorded beside `kDirectJumpGas` in `program.h`.

The committed `reference.txt` and, at the time, `syscall_reference.txt` were
regenerated from run `36165785461`, the nightly at `e2cc27c` (engine `df7566033138ebd2`, source
digest `5222e3822b4ccec7`; JSON in `metrics_history`). The previous references,
engine `d4697729c27d6dbd`, predate two changes: JAL from 1 to 3 gas (#4117) and
the default code limit from 64 to 256 KiB (#4136). Reverting both reproduces the
old fingerprint, so the fusion probe did not change. The old JALR shapes are
replaced by guards on the dedicated jump graphs. Across that run and runs
`35812028325`, `35894280482`, and `36032933141`, the dearest JAL context
measured 3.00–3.01x the baseline against its 3 gas, which `--schedule` would
round up to 4; `kDirectJumpGas` records why 3 was kept. The dearest JALR context
measured 2.69–2.76x against 3, and every changing-target sequence stayed within
budget.

The full-range memory pattern was subsequently corrected: the offset advances
after all eight banks, visiting 512 distinct cache lines over a complete cycle
(32 KiB), or 510 lines in the default saturated body. Previously it repeated
after 64 accesses. Old full-range timings do not measure the corrected workload.
Neither those runs nor the current default-size kernels establish a bound for
the runtime's larger configurable memory limit.

A finer gas unit was considered: across eleven workloads, resolution 1 gave a
4.59x time-per-gas spread, and resolutions 2, 4, 8, and 16 gave 4.03x. The
remaining spread included fused code charged at independent opcode worst cases.
Those results support retaining a simple unit; they are not an absolute runtime
budget or a demonstrated bound across all guest programs.

## Shared syscall base

The shared host base is 60 gas, raised from 50 on 2026-11-22 for headroom; it
was not re-measured. The 50 came from run `33469060485`, below. On hog10 (gas
unit ~1.623 ns) the syscalls that only cross the boundary have since taken 74
to 79 ns per call through the VM, 45 to 48 gas with the ECALL taken off, and
GetCalldataLen 84 to 86 ns, which is over 50. Single rows also move with the
bench process's memory layout, which the bench pins with `setarch -R`:
vm/GetBlockHeight measured 100 to 104 ns in every run that contains #4834, and
74.4 to 76.9 ns in reruns of the same binary started with a different stack or
row set (run `45015245614`). 60 covers the usual layouts with about 20% to spare
and does not cover that one.

Those are the coroutine wrapper's numbers. Syscalls whose bodies return a plain
result now run without a coroutine frame. Against run `45053917939`, main at
`cfa6fe0` on the same evening, run `45053887638` measured those rows a median
37.1 ns cheaper per call (51 rows under 3 us; 33 to 48 ns from the 10th to the
90th percentile, about 48 ns for SHA256Update, and two crossings' worth for the
Update+Finalize pairs): the stateless rows take 23.9 to 27.2 ns on the entry
path and 40.7 to 43.4 ns through the VM, about 25 gas with the ECALL taken off.
Rows whose bodies return a MaybeAsync, the bytestring, NNInt and frame rows, did
not move: median -0.1 ns over 39 rows, the cheap ones within 2 ns on the entry
path and vm/NNIntGet 5.6% dearer. The base was left at 60.

After that run, five of those bodies were found never to wait and now return a
plain result too: BytestringSet, NonnegativeIntSetAdd, DeleteObject,
ChangePublicKeyRegistration and WriteAddressRequiredWeight. Each only writes the
frame's tx-local item view. The BytestringSet and NNIntSetAdd rows (entry, vm
and frame) have not been measured on the direct path; they should come out
about one crossing's worth cheaper. The reads stay on the coroutine path, since
a cold key misses into a database RPC.

`syscall_reference.txt` was regenerated from run `45053887638` for that change.
Its guards are multiples of the crossing, which fell 2.4x, so against the old
file every row whose own work dominates read as a 2.4x regression while costing
the same nanoseconds or fewer: 58 guards failed, none of them on a row that got
dearer. The regeneration also adds the 14 frame-copy and 3 ML-DSA-65 rows that
were waiting for one, 94 guards in all.

The figures in the sections below are as recorded, at the base of their time:
50 gas for every run listed here. Each bill they quote is 10 gas higher now.

## Hashing and signatures

Run `33469060485` used a gas unit of 1.6241 ns. It informed the shared host base
of 50 gas, SHA-256 compression cost of 22 gas per block, and signature costs of
17750 gas plus 131 per SHA-512 block. The ECALL instruction charge is additional.

| Case | Measured ns | Charged gas, including ECALL |
|---|---:|---:|
| SHA256, 0 bytes | 117.4 | 73 |
| SHA256, 1024 bytes | 673.2 | 425 |
| SHA256, 32768 bytes | 17798.4 | 11337 |
| SHA256Update, 4096 bytes | 2286.0 | 1485 |
| SHA256Finalize | 114.0 | 73 |
| VerifySignature, 0 bytes | 28635.5 | 17932 |
| VerifySignature, 1024 bytes | 30631.7 | 18980 |
| GetBlockHeight | 69.9 | 51 |

SHA-256 measured 34.53 ns per compression block. No separate hashing intercept
was retained: even zero bytes require a padding block, and the residual after
the crossing and first block was about 2 ns, within the fit's residuals.
Billed-to-measured ratios across the size sweep were the useful check; a high
R-squared alone gave little evidence because the largest input dominated the fit.

Run `33557627276` measured direct `HashBuffers` slot creation: approximately
34.8 ns for Copy and 41.0 ns for Update, flat over tested occupancies 64 through
32768. Its gas unit was 1.6232 ns; `ceil(41.0 / 1.6232)` gave the 26-gas stream
charge. Warm syscall Copy reuses a destination and misses this allocation cost.
The occupancy sweep supports the tested range, not every possible configuration.

ML-DSA-65 verification has its own price: 46592 gas plus 160 per 136-byte
SHAKE256 block, on top of the shared syscall base. Run `39809791818` (hog10,
AMD EPYC 9554, gas unit 1.6219 ns, no margin) measured it:

| Case | Measured ns (entry) | Measured gas | Billed gas |
|---|---:|---:|---:|
| VerifySignatureMlDsa65, 0 bytes | 75891.6 | 46802 | 46802 |
| VerifySignatureMlDsa65, 64 bytes | 75879.8 | 46734 | 46802 |
| VerifySignatureMlDsa65, 1024 bytes | 77949.7 | 48071 | 48082 |

Measured and billed gas include the 50-gas shared base and exclude the ECALL
instruction. The sweep fit 75644.9 ns plus 258.0 ns per block (R-squared 1.0),
which is 46640 gas at zero blocks and 160 per block. Less the shared base that
leaves 46590; the base was raised to 46592 so that no measured length bills
below its measurement. Per gas billed under the ed25519 price the same run put
ML-DSA-65 at 2.53-2.63x the time of ed25519, which this price removes.

`rv32_syscall_report.py` keeps these rows out of the shared syscall numbers,
prints them beside the ed25519 row of the same length, and in `--schedule`
proposes the two ML-DSA constants from each run. Their guards entered
`syscall_reference.txt` when it was regenerated from run `45053887638`.

## Wide arithmetic

U256Sqrt costs 60 gas on top of the shared syscall base. Run `44953108898`
(hog10, AMD EPYC 9554, gas unit 1.6234 ns, hogd `e36ed56`, mode=reference)
measured its three rows, here as the medians of nine repetitions:

| Case | Entry ns | VM ns per call | Measured gas | Billed gas |
|---|---:|---:|---:|---:|
| U256SqrtSmall, the value 3 | 118.5 | 139.5 | 85 | 110 |
| U256SqrtOnes, the largest value | 109.9 | 130.1 | 80 | 110 |
| U256SqrtMixed, a SHA-256 digest | 120.7 | 142.8 | 87 | 110 |

Measured and billed gas include the 50-gas shared base and exclude the ECALL
instruction. Measured gas is the VM row, which has the crossing in it, rounded
up. In the same run the syscalls that only cross the boundary took 56.2 to
67.8 ns on the entry path. Through the VM three of them took 74.6 to 79.4 ns
per call, and GetBlockHeight and GetCalldataLen 100.4 and 114.6.

The dearest row leaves 37 above the base. Of the other 23, 15 are for what
these rows cannot show. Each repeats one value, and the routine has a few
branches that follow the value, which the branch predictor then learns. With
values that varied from call to call the arithmetic alone took 14 to 23 ns
longer, which is up to 15 gas at this unit. That figure is from a development
machine, not from hog10. The last 8 are margin on top of it, to be safe.

`syscall_reference.txt` guarded the three rows at 1.945, 1.803 and 1.981 times
the crossing baseline, the ratios this run measured, so the check failed when
one reached twice that; those three lines were added by hand. Regenerated from
run `45053887638`, it guards them at 3.356, 2.920 and 3.363: multiples of the
cheaper crossing described under "Shared syscall base".

U256MulDivRem costs 110 gas and U128MulDivRem 70 on top of the shared syscall
base. Run `45028088333` (hog10, AMD EPYC 9554, gas unit 1.6228 ns, hogd
`8264316`, mode=reference) measured their rows, here as the medians of nine
repetitions:

| Case | Entry ns | VM ns per call | Measured gas | Billed gas |
|---|---:|---:|---:|---:|
| U256MulDivRemLimbs1, a one-limb divisor | 165.5 | 193.0 | 118 | 160 |
| U256MulDivRemLimbs2, two limbs | 198.0 | 227.9 | 140 | 160 |
| U256MulDivRemLimbs3, three limbs | 204.2 | 233.2 | 143 | 160 |
| U256MulDivRemLimbs4, four limbs | 203.6 | 234.1 | 144 | 160 |
| U256MulDivRemAddBack, four limbs | 207.6 | 236.7 | 145 | 160 |
| U256MulDivRemMixed, four limbs | 197.1 | 227.9 | 140 | 160 |
| U128MulDivRemLimbs1, a one-limb divisor | 128.0 | 170.8 | 105 | 120 |
| U128MulDivRemLimbs2, two limbs | 139.7 | 178.9 | 110 | 120 |
| U128MulDivRemMixed, two limbs | 136.1 | 177.0 | 109 | 120 |

Measured and billed gas are counted as for U256Sqrt above. A limb is 64 bits.
The division works out the quotient a limb at a time, and both how many of
those digits there are and what each costs follow the divisor's length, so the
rows cover every length. Two branches in it follow the operands: a test that
takes one off a digit's estimate, up to twice, and an add-back when the
estimate was still one too large. From two limbs up the Limbs rows use
operands, found by search, that take one off the estimate twice for every
digit or all but one, and AddBack's add the divisor back for four digits of
five. The Limbs1 and Mixed operands are SHA-256 output. In the same run the
syscalls that only cross the boundary took 58.2 to 68.1 ns on the entry path
and 74.3 to 86.2 through the VM.

The dearest rows leave 95 and 60 above the base, which was 50 for this run.
Each row repeats one set of operands. With operands that varied from call to
call the 256-bit arithmetic alone took up to 6 ns longer, which is 4 gas at
this unit, and the 128-bit arithmetic no longer. That figure is from a
development machine, not from hog10. The last 11 and 10 are margin, to be
safe.

`syscall_reference.txt` guarded the nine rows at the ratios this run measured,
1.973 to 3.202 times its crossing baseline of 64.8 ns, added to that file by
hand like U256Sqrt's. The regeneration from run `45053887638` for the cheaper
crossing (see "Shared syscall base") predates these rows, so they are not gated
until the file is regenerated from a run that measures them: their old ratios
would fail against the new crossing without either syscall getting dearer.

## Warm Invoke calldata

On 2026-12-02 the reference EPYC cluster (AMD EPYC 9554, GCC 16.2.1,
Linux x86-64) ran the syscall benchmark and the opcode calibration sequentially
from Release build `4797e3f41`, on CPU 0 with ASLR disabled. The benchmark
interleaved nine repetitions of each size with a 0.5 s minimum. Each call used
a 68 KiB synthetic caller buffer and the same deployed 64 KiB RV32 child. The
child read its calldata length and returned that length in four bytes. Timings
include the warm nested call and its return.

| Calldata | Median thread CPU ns/call | Min–max | Parent gas/call | Extra time vs. empty, in calibrated gas units |
|---:|---:|---:|---:|---:|
| 0 B | 1858.1 | 1856.7–1859.5 | 191 | 0 |
| 32 B | 1873.6 | 1872.5–1876.1 | 191 | 11.3 |
| 32 KiB | 2549.6 | 2545.6–2553.4 | 191 | 503.8 |
| 64 KiB | 3087.8 | 3082.2–3100.5 | 191 | 895.8 |

The gas unit was 1.372612 ns, the median across 98 usable saturated single-opcode
cells (`rv32_gas_units.baseline_ns`). Both runs recorded engine fingerprint
`df7566033138ebd2` and source digest `f928f86d22675ecd`. The 64 KiB increment
was 1.230 µs, equivalent to about 7 gas per 512 bytes averaged from empty.
The corresponding average to 32 KiB was 7.87. A pricing decision should account
for the short-input cost and variation across lengths and hosts.

To repeat with the same Release build directory:

```sh
scripts/rv32_syscall_bench.sh "$B" --out invoke.json -- \
  --benchmark_filter='^invoke/Calldata/' --benchmark_enable_random_interleaving=true \
  --benchmark_report_aggregates_only=false
scripts/rv32_gas_calibrate.sh "$B" --out opcodes.json -- --no-syscalls
```

## Public-key registration

ChangePublicKeyRegistration with an ML-DSA-65 key costs 90 gas on top of the
shared syscall base (#4936). It copies the 1952-byte key out of the guest and
allocates the boxed key and its config. An Ed25519 key is 32 bytes, and the base
covers it. Run `46907514725` (hog10, AMD EPYC 9554, gas unit 1.3587 ns, hogd
`656790e`, mode=reference, nine repetitions) measured:

| Case | Entry ns | VM ns per call | Measured gas | Billed gas |
|---|---:|---:|---:|---:|
| ChangePublicKeyRegistrationMlDsa65 | 164 | 191.6 | 140 | 151 |
| GetBlockHeight | | 53.0 | 38 | 61 |

Measured gas has the ECALL's 1 gas taken off. That leaves 80 above the 60-gas
base. The report's 5% margin proposal was 88, and 90 rounds that up. Each row
repeats one signer index, so the replaced key's free is included. The run's
gas unit is lower than the 1.62 ns of the runs above, which makes this run's
gas figures higher for the same nanoseconds.

## Storage

Run `33725560215`, engine `d4697729c27d6dbd`, gas unit 1.6217 ns, recorded five
repetitions and reported means after changes #3771 and #3814:

| Case | ns |
|---|---:|
| Warm entry NNIntGet | 158.4 |
| Warm entry NNIntGetNoLoad | 156.2 |
| Warm entry NNIntSetAdd | 170.6 |
| Warm VM NNIntGet | 182.6 |
| One frame opened and discarded | 124.6 |
| First-touch read, depth 1, 4096 keys | 303.7 |
| First-touch read, depth 16, 4096 keys | 313.7 |
| First touch without load, depth 1, 4096 keys | 216.5 |
| First-touch write, depth 1, 4096 keys | 227.1 |
| Commit per staged item, 4096 items | 51.5 |
| Snapshot-cache miss through local database fixture | 55249 |

The 150-gas storage access charge folds warm access, an allowance for first
touch, and prepaid child commit into each call. Together with the 50-gas shared
host base of the time it billed 200 host gas, 210 at today's 60. This
overcharges repeated warm touches but does not cover the measured first-touch
tail at large frame occupancies:

| Keys at depth 1 | Loaded first touch, ns | No-load first touch, ns |
|---|---:|---:|
| 1 | 257 | 219 |
| 256 | 251 | 203 |
| 4096 | 304 | 217 |
| 16384 | 361 | 244 |
| 65536 | 539 | 271 |
| 262144 | 1017 | 386 |

The relevant limit is keys touched, including reads that create item views.
Whether a transaction can reach the expensive tail depends on its gas budget;
these measurements do not establish that the tail is unreachable.

The local database miss measured about 55.2 microseconds with a recorded spread
of 5.4 microseconds. The 37300-gas database charge includes that margin and
brought a loaded cold NNInt read to 37500 host gas with the 50-gas base, 37510
at 60. The fixture uses a local socket; a remote database adds work absent from
this measurement. Billing follows the
transaction's first load, independently of whether the shared snapshot cache
happens to contain the key.

## Bytestrings

Run `34001119814` used five repetitions of 0.5 seconds. Reported deviations were
0.03–1.7%. Entry times in nanoseconds were:

| Bytes | Set | Get | GetLen |
|---|---:|---:|---:|
| 0 | 142.2 | 149.4 | 132.2 |
| 32 | 166.4 | 153.4 | 132.5 |
| 256 | 171.2 | 154.1 | 131.9 |
| 1024 | 186.8 | 163.4 | 132.3 |
| 4096 | 282.6 | 202.7 | 132.1 |
| 16384 | 748.4 | 443.6 | 132.2 |
| 32768 | 1383.9 | 757.9 | 132.2 |

GetLen was flat over this range. Set and Get became more expensive per byte at
larger lengths; the largest adjacent band measured approximately 0.0388 and
0.0196 ns/byte respectively. Prices use the most expensive measured band:
13 gas per 512-byte write block and 7 per read block, on top of storage access.
The block size is a pricing constant listed in the gas schedule.

Reads charge bytes copied rather than the offered buffer capacity. This avoids
billing the SDK's reusable scratch capacity when it reads a small item. The
historical billed-to-measured ratios, including each call's measured VM crossing,
were 1.18x–1.87x for Set, 1.34x–1.82x for Get, and approximately 2.2x for GetLen.
These are observations over the measured lengths, not a bound for all inputs.
