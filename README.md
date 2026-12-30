# hwstrain

**A free and open-source CPU, cache, interconnect and memory stability test for Linux.**

hwstrain runs heavy, fully deterministic workloads and checks every result **bit for bit**
against a known-good reference. It does not just heat up the machine and wait for a crash: a
single wrong bit computed by a core, lost on the way through the cache hierarchy, the inter-CCD
fabric or the memory controller is detected, attributed to a CPU, and reported.

It is meant for the same job as OCCT, y-cruncher or Prime95 torture tests: validating
overclocks, undervolts (e.g. Curve Optimizer), memory tuning (EXPO/XMP, timings, FCLK/UCLK,
VSOC) and new builds. It is a single static binary with no dependencies, licensed under GPL-2.0-or-later.

```
[ 9/39] fpu    mt  avx512 ws=l2  (256K/thread)  32 threads  46s
     12s    1152.2 GFLOP/s err 0    Tctl  84.1C  DIMM 46.0C   3.84 GHz   200 W
  => PASS  1150.7 GFLOP/s avg, 3301 work units, 0 error(s)
```

---

## ⚠️ Warning: read this before you run it

hwstrain deliberately drives the CPU, the memory and the voltage regulators to their maximum
sustained load, typically **far beyond any normal workload**. Running it on inadequate hardware
**can damage components or cause data loss**:

- **Cooling.** The CPU will reach its thermal limit. A poorly mounted, undersized or failing
  cooler, dried-out thermal paste or a clogged case can overheat the CPU, the VRMs and the
  memory modules. Laptops and small form-factor systems are especially at risk.
- **Power supply.** Full AVX-512 / AVX2 load across all cores draws the maximum power the
  platform allows. An undersized, old or low-quality PSU can shut down, become unstable or fail.
  Weak motherboard VRMs can overheat.
- **Overclocked / overvolted systems.** Excessive voltages combined with sustained full load
  accelerate degradation. Instability can cause **crashes, freezes, file-system corruption and
  data loss**. Save your work and do not run hwstrain on production machines or with
  important unsaved data.
- **Memory.** DIMMs without heat spreaders or with tight overclocks can overheat under the
  memory tests.

hwstrain aborts when the CPU reaches `--max-temp` (100 °C by default), but it **cannot see every
component** (VRMs, PSU, chipset) and cannot protect against a failing cooler or power supply.
**Watch your system during the first run.** The software is provided **without any
warranty**; see [LICENSE](LICENSE). You use it at your own risk.

---

## Features

- **Bit-exact verification.** Every computation has a known result, so even a silent error is
  detected. Details are in [How it works](#how-it-works).
- **SIMD kernels in assembly:** SSE2, AVX2 + FMA3 and AVX-512F variants of every test. Instability often
  shows up in only one instruction set, and clocks and power differ per ISA, so each one is tested separately.
- **Four tests:**

  | test | stresses |
  |---|---|
  | `fpu` | FMA units, register file, L1/L2 load paths; in `ram` mode CPU and memory at the same time |
  | `int` | integer ALUs, multipliers, random dependent loads (AGU, TLB, load latency) |
  | `fabric` | data transfers between cores of different L3 domains / CCDs (Infinity Fabric, ring, mesh), cache coherency |
  | `mem` | memory controller and DRAM: mixed read/write streams, bus-toggling patterns, random block order, pulsed load |

- **Single- and multi-threaded modes.** The single-thread mode rotates through all physical cores,
  where boost clocks are highest and per-core instability (e.g. an over-aggressive Curve
  Optimizer offset) shows up.
- **Topology aware.** It detects the caches (L1/L2/L3 and which CPUs share them), L3 domains,
  SMT, hybrid P/E cores, NUMA nodes and their distances, and the instruction sets supported by
  both the CPU and the OS. Working-set presets `l1`, `l2`, `l3` and `ram` follow the detected cache sizes.
- **Memory calibration.** It measures how many threads saturate memory bandwidth. In the combined
  CPU+RAM step exactly that many threads stream from RAM while the rest load the FPU.
- **Monitoring.**
  - Sensors: CPU / CCD / core / DIMM temperatures, effective clocks (APERF/MPERF), package and
    per-core power (RAPL).
  - Hardware errors: machine-check exceptions from the kernel log and ECC errors (EDAC).
  - DIMM details from SMBIOS.
- **Reports.**
  - A self-contained HTML page: verdict, results, time charts with every step and error marked,
    an error map per CPU and the system description.
  - The complete data as JSON, plus optional CSV.
- **Desktop friendly.** Multi-threaded steps run at `nice 19` by default.
- **Self-checking.** It verifies its own kernels against the C reference and checks that
  injected faults are detected before every run. `--inject` demonstrates detection end to end.

## Quick start

Download the static binary from the [releases](../../releases) page. It runs on any x86-64 Linux
distribution and has no dependencies.

```sh
tar xzf hwstrain-*-linux-x86_64.tar.gz
cd hwstrain-*/
sudo modprobe msr                         # optional: effective clocks and core power
sudo ./hwstrain --note "EXPO 6000, PBO, CO -20"
```

The default run takes **30 minutes**: all four tests in single- and multi-threaded mode, with
cache- and RAM-sized working sets, in every supported instruction set. At the end it writes
`hwstrain-<host>-<date>.html` and `.json` to the current directory. Open the HTML file in a browser.

Press **Ctrl+C** to stop at any time. A report is still written.

## Root or not?

hwstrain works **without root**. Root (`sudo`) only adds monitoring and detail:

| | without root | with root |
|---|:-:|:-:|
| all tests and error detection | ✓ | ✓ |
| CPU, CCD/core and DIMM¹ temperatures, temperature limit | ✓ | ✓ |
| clock frequency | cpufreq (approximate) | effective clock, APERF/MPERF² |
| package power (RAPL) | – | ✓ |
| per-core power (AMD) | – | ✓² |
| machine-check (MCE) monitoring from the kernel log | – | ✓ |
| ECC error counters (EDAC) | ✓ | ✓ |
| DIMM details (SMBIOS: speed, part number, voltage) | – | ✓ |
| physical address of a memory error | – | ✓ |

¹ needs the `spd5118` (DDR5) or `jc42` (DDR4) driver, e.g. `sudo modprobe spd5118`
² needs the `msr` kernel module: `sudo modprobe msr`

Running as root through `sudo` is safe for the output files: reports are handed over to the user
who invoked `sudo`.

## Recommended usage

| goal | command |
|---|---|
| general stability check / new build | `sudo ./hwstrain` (30 min) or `--duration 2h` for more confidence |
| quick sanity check | `./hwstrain --duration 10m` |
| CPU undervolt / Curve Optimizer / per-core boost | `sudo ./hwstrain --test fpu,int --mode st --duration 1h` |
| all-core CPU overclock | `sudo ./hwstrain --test fpu,int --mode mt --ws l1,l2 --duration 1h` |
| memory overclock: timings, FCLK/UCLK, VSOC | `sudo ./hwstrain --test mem,fabric,fpu --mode mt --ws ram --duration 1h` |
| one instruction set only, e.g. AVX-512 offset | `sudo ./hwstrain --isa avx512 --duration 30m` |
| long burn-in | `sudo ./hwstrain --duration 8h --stop-on-error` |
| prove detection works | `./hwstrain --duration 1m --inject 20` (must FAIL) |

A **PASS** means no error was found in the tested time, not that the system is guaranteed stable.
Longer runs find rarer errors. hwstrain does **not** replace a full memory-cell test such as
memtest86. It focuses on *instability under load*, not on scanning every byte of RAM. If it
reports repeated errors at the same address, run memtest86.

## Usage

```
hwstrain [run|info|selftest|calibrate] [options]
```

| command | |
|---|---|
| `run` | run the test plan (default) |
| `info` | show detected hardware, sensors and what is missing |
| `selftest` | check the assembly kernels against the C reference and error-detection sensitivity |
| `calibrate` | memory bandwidth vs. number of threads for every instruction set |

The test plan is the cartesian product **test × mode × working set × ISA**. `mem` runs in `mt`
mode only and ignores the working set.

### Test plan

| option | default | meaning |
|---|---|---|
| `--test LIST` | `fpu,int,fabric,mem` | tests to run |
| `--mode LIST` | `st,mt` | `st` = one thread rotating over all cores (fabric: one core pair), `mt` = all logical CPUs |
| `--isa LIST` | `all` | `sse`, `avx2`, `avx512`; unsupported ones are skipped |
| `--ws LIST` | `l2,ram` | working set per thread: `l1`, `l2`, `l3`, `ram` (derived from the detected caches) or a size such as `64K`, `8M` (refused if all threads together would not fit in free RAM) |
| `--duration T` | `30m` | **total** run time, split evenly across the steps; e.g. `90s`, `45m`, `2h` |
| `--step-duration T` | | fixed time per step instead of `--duration` |
| `--cycle T` | step / cores | single-thread mode: time per core (or core pair); by default every core is visited once per step |
| `--threads N` | all CPUs | limit the threads in `mt` mode (`fabric` uses pairs, so an odd N is rounded down, at least 2) |
| `--mem-size SIZE` | max(16 × L3, 2G) | total size of the `mem` test, e.g. `8G` or `25%` of free memory; capped at 50 % of free memory |
| `--mem-threads N` | calibrated | `fpu mt ram`: N threads stream from RAM, the rest compute in L2 |
| `--no-calibrate` | | skip calibration; `fpu mt ram` then uses all threads for memory |
| `--priority P` | `auto` | `normal`, `low` (nice 19), `idle` (SCHED_IDLE); `auto` = `low` for `mt` steps |

### Safety and errors

| option | default | meaning |
|---|---|---|
| `--max-temp C` | `100` | abort when the CPU temperature (Tctl / package) reaches C |
| `--watchdog T` | `10s` | report a hang when a thread makes no progress for T of its own CPU time |
| `--stop-on-error` | | stop at the first error |
| `--inject N` | | fault injection: corrupt every N-th work unit of thread 0 to demonstrate detection |

### Output

| option | default | meaning |
|---|---|---|
| `--report-dir DIR` | `.` | where `hwstrain-<host>-<date>.html/.json` are written |
| `--html FILE`, `--json FILE` | | explicit report paths |
| `--csv PREFIX` | | additionally `PREFIX_summary.csv`, `PREFIX_timeseries.csv`, `PREFIX_errors.csv` |
| `--note TEXT` | | free text stored in the report, e.g. BIOS settings |
| `--no-report` | | do not write HTML/JSON |

### Exit codes

| code | meaning |
|---|---|
| 0 | PASS |
| 1 | computation or data errors detected: the system is **not** stable |
| 2 | hardware errors reported by the kernel (machine check, ECC) |
| 3 | aborted at the temperature limit |
| 4 | invalid usage, setup error, or nothing could be verified (no step can run, or a step was too short) |
| 130 | interrupted (Ctrl+C / SIGTERM) |

## How it works

**fpu**: every SIMD lane iterates the chaotic map `x ← x² − c` with fused multiply-subtract.
`c` streams from the working set. The map stays inside a fixed interval, and in its chaotic
regime any perturbation grows exponentially. A small error can still vanish when the next
rounding absorbs it, so the raw bits of every intermediate result are also summed into a
64-bit integer checksum: once a wrong value has existed, the checksum keeps the trace. Lanes are
independent and IEEE-754 is deterministic, so every result can be reproduced bit for bit by a
scalar C reference. The SSE variant uses separate multiply and subtract (two roundings) and has
its own reference.

**int**: multiply-with-carry + xorshift in all vector lanes, plus a scalar chain whose next
load address depends on the previous result.

**fabric**: threads are paired across L3 domains. Each one fills chunks with keyed patterns
and its partner on the other die verifies them, in both directions at once, through lock-free
rings. With a single L3 domain it pairs distant cores and tests coherency instead.

**mem**: each thread fills 4 KiB blocks with keyed patterns and verifies each block a quarter
of the buffer later, after it has left the caches. Every pass uses new keys. It rotates through
sequential order, signal-integrity patterns (all data lines toggling), random block order and
a pulsed load (5–500 ms on/off), which provokes current transients on the memory controller supply.

Golden results are computed by the C reference **twice** before every step. If the two runs
disagree, the machine is reported unstable before the test even starts. Before every run, a
self-test checks every kernel against the reference and confirms that faults injected into
single results, including the lowest mantissa bit, change the final state.

## Building from source

Requirements: `gcc` (or `clang`), `nasm`, `make`.

```sh
make            # ./hwstrain
make check      # self-test + instruction-encoding check of the kernels
make static     # fully static ./hwstrain-static
make dist       # dist/hwstrain-<version>-linux-x86_64.tar.gz
```

The C code is built for baseline x86-64. All SIMD code is in `src/kernels.asm` and is selected at
run time, so one binary runs on every x86-64 CPU. `tools/check-encodings.sh` makes sure that the
SSE variants contain no AVX instructions and the AVX2 variants no AVX-512 (EVEX) encodings,
which would otherwise crash older CPUs.

### Source layout

| file | |
|---|---|
| `src/kernels.asm` | SIMD kernels (one macro per kernel, instantiated per ISA) |
| `src/reference.c` | bit-exact C reference of every kernel |
| `src/engine.c` | runs one plan step: threads, golden results, monitoring loop, watchdog |
| `src/workers.c` | worker threads of the four tests, crash recovery |
| `src/calibrate.c`, `src/selftest.c` | memory calibration, self-test |
| `src/detect.c`, `src/monitor.c` | hardware detection, sensors and error sources |
| `src/report.c`, `src/main.c` | HTML/JSON/CSV reports, command line |

## Limitations

- x86-64 Linux only (SSE2 / AVX2 / AVX-512 kernels).
- Linux has no equivalent of the AMD SMU telemetry that Windows tools show (per-core
  temperatures, SoC voltage). Mainline drivers provide Tctl/Tccd only. Monitoring is
  best-effort, and missing sensors are listed by `hwstrain info` and in the report.
- Hybrid CPUs: cache-size presets use the first CPU's (P-core) cache sizes.
- A user-space program cannot test the memory used by the kernel or other processes.

## Contributing

Bug reports, results from different hardware and pull requests are welcome. Comparisons are
especially useful: a **known-unstable setting**, how long hwstrain needs to find the error, and
how long other tools need. Please attach the JSON report.

## License

hwstrain is free software, licensed under the **GNU General Public License v2.0 or later**.
See [LICENSE](LICENSE).
