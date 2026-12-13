# math-vect OpenCL module test suite

L1VM programs (`.l1com`) that exercise the math-vect OpenCL module
(`vm/modules/math-vect-opencl`).  Everything here is a real L1VM test
program — there is no C harness.  A runner builds and executes them and
compares deterministic stdout against checked-in `.expected` files.

## Quick start

```sh
./run-tests.sh              # repo mode (default)
./run-tests.sh --installed  # build against $L1VM_ROOT (default $HOME/l1vm)
```

Exit status is 0 when no test **FAILed**; **SKIP**ped tests (no OpenCL GPU,
timeouts) do not fail the run.  Build and run logs land in `build/`.

Repo mode uses the header from `l1vm/include/` and the module library
`../libl1vmmathvect-opencl.so`.  If that library has not been built yet, use
`--installed` (the installed module library normally lives next to `l1vm` in
`<prefix>/bin`).

## Tests

| test | tier | what it does |
|------|------|--------------|
| `math_vect_ocl_test_probe.l1com` | probe | loads the module, runs one int64 add on the GPU and verifies all results; exit 0 means a usable device |
| `math_vect_ocl_test_cpu.l1com` | deterministic | CPU-only `sort_int_inc/dec` and `sort_double_inc/dec`, including a partial sort; diffed (17 output lines) |
| `math_vect_ocl_test_int.l1com` | deterministic (GPU) | int64 scalar add/sub/mul/div, min/max/average (full and sub-range), single element fast path, sort inc/dec, search (found/missing/range), byte-array copy/clear, `init_int64`/`init_byte`, slot push/pull, int slot array add/sub/mul/div; diffed |
| `math_vect_ocl_test_double.l1com` | deterministic (GPU) | the same coverage for doubles (scalar ops, min/max/average, sorts, search, slots, double slot array ops); diffed |
| `math_vect_ocl_test_slots.l1com` | deterministic (GPU) | GPU slot semantics: partial push/pull, growing and shrinking a reused slot, single-element round trip; diffed |

The probe program runs first.  When it fails (no OpenCL platform, no GPU
device, module not loadable) the GPU tests are reported as **SKIP**, not
**FAIL**.  Any test that hits `RUN_TIMEOUT` (default 120 s) is also SKIPped,
because a broken OpenCL driver can block inside a device call.

Environment switches:

* `SKIP_GPU=1` — skip the GPU tests even when a device exists.
* `RUN_TIMEOUT=N` — per-test timeout in seconds.
* `PROBE_TIMEOUT=N` — OpenCL probe timeout in seconds.

## Sandbox

Like the other module suites, every program runs with a fresh sandbox `HOME`
(`build/home`) and with `L1VM_ROOT` unset, so no user configuration or
installed `.l1vm` data is touched.  `LD_LIBRARY_PATH` points at the module
library directory so the module name resolves to the library under test.

## Notes for test authors

These L1VM/compiler details shaped the tests; keep them in mind when adding
more:

* **Include order.**  The private macros come from
  `math_vect_ocl_test_macros.l1h`, included **before** `(main func)` so `l1pre`
  expands the `#func` macros.  The module header
  `math-lib-vect-opencl.l1h` is included **after** `(funcend)`; its module
  variables must be declared before the wrapper functions that reference
  them.
* **First function is the entry point.**  Do not put helper `(func)`s in the
  macros header: the first function compiled becomes the program entry, and
  `main` would never run.  Helper functions (if needed) belong after `main`.
* **Missing double sort wrappers.**  The shipped
  `math-lib-vect-opencl.l1h` registers `mvect_sort_double_inc/dec` (functions
  22/23) but has no `oclvmath_sort_double_*` wrappers.  The CPU and double
  tests define those two wrappers themselves, after including the module
  header.
* **`oclvmath_array_search_double` returns a double.**  It pushes the index
  with `stpushd`, so pop it into a `double` variable (an int64 `stpop` raises
  `stack element not int64`).
* **Byte ranges for copy/clear.**  `array_copy`/`array_clear` take an element
  size as the last argument and copy `(end - start) * offset + 1` bytes.  With
  int64 (`offset = 8`) that is one byte short of a whole number of elements, so
  the tests use byte arrays with `offset = 1`, where the range is exact.
* **`init_int64`/`init_byte` with `start = 0`.**  The kernels index the
  uploaded buffer as if it started at zero, so only `start = 0` is exact.
  `init_int64` also uses `end` exclusively and uploads `(end - start)` bytes;
  the test passes `end = 8` to fill elements 0, 2, 4, 6 of an 8-element array.
* **Module calls need typed variables.**  `l1com` rejects numeric immediates
  as module-call arguments, hence the `c3`, `c5`, `c8`, ... constants.
* **No redefinition.**  A variable cannot be declared twice; use separate
  arrays instead of re-`set`ting one.
* **CPU test diagnostics.**  Without a GPU the module still loads if an
  OpenCL ICD library exists, but initialisation prints
  `ocl_init: ERROR` / `ocl_double_init: ERROR` lines.  The runner filters
  exactly those lines for the CPU test before diffing.
