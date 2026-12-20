# L1VM Linter (`l1vm-linter`)

Static linter for L1VM assembly (`.l1com`) programs.

It checks a program **before execution/code generation** using:
- a per-line safety/abstract-interpretation pass (path-sensitive),
- structural/type parsing,
- optional interprocedural analysis,
- an optional Z3 bounded model-checking pass (when built with Z3).

Warnings/diagnostics are treated as errors by the linter run.

## Build

From the `linter/` directory:

```bash
CC=gcc bash make.sh
```

or with ZeroBuild:

```bash
CC=clang CCPP=clang++ zerobuild force
```

If Z3 development files are available, the build enables the optional solver pass (`-DHAVE_Z3`) automatically in `make.sh`.

## Usage

```bash
l1vm-linter [-strict] [-bmc [-k N] [--unwinding-assertions[=fatal]] [--trace] [--sarif] [--timeout-ms N] [--unknown-exit=N]] <program.l1com>
```

Every diagnostic prints the source filename and line number, followed by the
offending source line:

```
linter error: solver: division by zero on every feasible path!
file: 'program.l1com' line: 42
 >     (ten divisor / result :=)
```

### Source attribution with `FILE:` markers

Preprocessed L1VM programs embed include regions marked by `FILE: <name>` and
`FILE END` lines. All reports (interval pass, solver pass, traces and SARIF)
attribute locations to the file that actually contains the code:

- Inside a `FILE: <name>` region a diagnostic reports `<name>` with a
  per-file line number that restarts at 1 after every `FILE:` marker
  (nested includes are tracked with a stack).
- Outside any region — including the `main` function part — a diagnostic
  reports the program filename with the global line number (lines inside
  include regions are not counted).
- The raw `FILE: ...` marker line is never printed; only the clean file name
  appears in `file: '...' line: N` reports and SARIF `uri` fields.

```
FILE: intr-func.l1h
...
(linter error: solver: division by zero on every feasible path!
file: 'intr-func.l1h' line: 8
 >     (div_ten div_d / div_q :=))
FILE END
```

### CLI flags

- `-strict`, `--strict`  
  Enable stricter checks. This also enables:
  - `func-strict` (function prototype/call strictness)
  - `logic-strict` (range-based dead-branch/logic checks)
  - `assert-strict` (assertions must be proven)

- `-h`, `--help`  
  Show version and usage.

- `-bmc`, `--bmc`  
  Enable the CBMC-style bounded model checker: named verification conditions
  (VCs), unwinding assertions and a VC summary.

- `-k N`, `--unwind N`  
  Loop unwinding bound (1..64, default 8).

- `--depth N`  
  Call graph bound (1..16, default 4). Limits how many call levels the
  thread-race analysis follows below a thread entry: a thread context is
  the entry plus its callees up to this depth.

- `--timeout-ms N`  
  Z3 timeout per check in milliseconds. `0` disables the timeout.

- `--unwinding-assertions[=fatal]`  
  Report an exhausted unwinding bound. Without `=fatal` this is an `UNKNOWN`
  VC; with `=fatal` it becomes a `FAIL` diagnostic.

- `--trace`  
  Print a counterexample trace for each `FAIL` VC and for `UNKNOWN` VCs
  that have a witness (e.g. an exhausted unwinding bound). Solver-proved
  VCs (memory bounds, unwinding) list the concrete assignments of the
  modelled variables that witness the finding; VCs found by the structural
  pass (division by zero, shifts, dead branches, races, contracts) report
  their location without model steps. `UNKNOWN` VCs without a witness stay
  silent.

- `--sarif`  
  Write `<program>.sarif` with all findings as named VCs, statuses and source
  locations. Plain interval/logic diagnostics are promoted to VCs such as
  `linter.dead_branch.31`; they are no longer separate `linter.diag.N` results.
  Each result uses a stable `L1VMxxx` `ruleId` and carries `properties.vc`,
  `confidence` and `reason`.

- `--no-ip-cache`  
  Disable Infer-style function-summary reuse: every call re-runs the
  interprocedural sandbox walk instead of re-applying a cached summary.
  Diagnostics are identical either way (the regression suite diffs both
  modes); the flag exists for A/B checks and bisecting cache bugs.

- `--ip-stats`  
  Print how often the function-summary cache was used (`hit(s)` answered
  from a cached summary, `stored` summaries cached). Opt-in on purpose:
  the counters differ between cached and `--no-ip-cache` runs, and the
  regression suite requires those runs to be byte-identical.

- `--unknown-exit=N`  
  Return exit code `N` (0..127) when at least one VC is `UNKNOWN` and no
  failure was found. Default `0`.

### Exit / status file

The linter writes a status file next to the input:

- `<program>.l1lint`

It contains `linter OK!` on success or `linter fail` on failure. The file is
written at the end of the run, after the solver pass, so CI consumers see the
final verification verdict.

Exit codes:

- `0`: no errors (and no `UNKNOWN` VC unless `--unknown-exit=N` is set)
- `1`: at least one linter error, or a fatal unwinding assertion
- `N`: `--unknown-exit=N` was set and an `UNKNOWN` VC was found

## What the linter checks

### 1. Control flow / structure

- Function not closed by `(funcend)` before next function / EOF
- `(funcend)` without an open function
- Unclosed `if` / `switch` / `for` / `do` blocks
- `(else)` / `(endif)` without an open `if`
- `(switchend)` without an open `switch`
- `(break)` outside a `switch`
- `(next)` without an open `for`
- `while` without an open `do`
- Missing return value on at least one path (for functions declaring return args)
- No exit call (`(255 ... intr0)`) in the program
- Invalid exit call syntax / undefined or non-integer exit variable
- Logical-flow bugs (dead branches, unreachable code, duplicate switch cases, missing return paths, etc.)

### 2. Function signatures / contracts

Using annotations:

- `// (func args ...)`
- `// (return args ...)`

Checks:

- Wrong number of call arguments
- Argument type mismatch
- Return-value type mismatch
- Wrong number of return values
- Calling an undefined function when `// (func-strict)` is active
- Invalid type names in prototypes
- Strict function-arg mode (`S` / strict arg handling): disallows reused strict variables after strict calls
- `// (func args stpop)` mode: checks order/types of values popped with `stpop`
- `// (remove var)`: use-after-remove for marked variables
- Function-call syntax errors

### 3. Variables and types

- Invalid variable type in `(set ...)`
- Undefined variable used in a function call
- Duplicate variable declaration
- `(set ...)` without a variable name
- Pointer declared without uppercase `P` in strict pointer mode
- Pointer not `const-int64` in strict pointer mode

### 4. Safety checks (path-sensitive abstract interpretation)

The safety pass tracks value ranges, initialization, pointer/heap state, string lengths and stack balance through branches, loops, switches and labels.

#### 4.1 Path-sensitive control flow

- Handles `if/else/endif`, `for/next`, `do/while`, `switch/case/break/switchend`, labels, `jmp`/`jmpi`, and function boundaries
- Refines integer ranges from comparisons (`== != < <= > >=`)
- Merges path state at joins (definite init = intersection, ranges = union/hull, may-flags merged conservatively)
- Treats code after unconditional `return`/jump/exit as unreachable until a reachable label
- Uses widening for loops

#### 4.2 Integer safety

- Uninitialized variable use (definitely uninitialized on a reachable path)
- Integer overflow in constant expressions, assignments, indices, divisor/range expressions
- Type narrowing (value/range does not fit target `byte`/`word`/`doubleword`)
- Division/modulo by compile-time zero, by a range containing zero, or by a path-may-be-zero value
- `INT64_MIN / -1` and `INT64_MIN % -1`
- Shift amounts outside `0..63`

#### 4.3 Memory safety

- Array indexing: constant index, interval index, and actual byte offsets (negative / out-of-bounds / may-be-out-of-bounds)
- String indexing bounds (including may-be-out-of-bounds)
- Heap indexing bounds (pointer offset + allocation size)
- Pointer checks:
  - missing/undefined source or destination
  - destination not int64
  - strict mode destination naming (`P<source>`)
  - pointer used before being set by `pointer`
  - dereference of known-null pointer
  - use after `dealloc` / `dealloc_vect` / `free_obj_memobj`
  - double free
  - invalid free of static arrays/objects
  - value used as pointer/array base without pointer setup
  - strict pointer mode requires `:check_pointer !` / `pointer_type` after pointer set
- Heap leaks: allocations still live at final exit (reported per variable)
- Heap leaks on early return paths (main allocations, strict-mode leak reporting)
- Array initializer count greater than declared array size
- Compile-time range checks (`(value min max range)`)

#### 4.4 Allocation and string buffers

- Allocation size known zero/negative
- Allocation size overflow (element count * element size)
- Known allocation sizes propagated to `stpop` for later bounds checks
- String buffer capacity checks for:
  - `string_copy`, `string_cat`
  - `string_left`, `string_right`
  - `string_int64tostring`, `string_doubletostring`
  - `string_bytetohexstring`, `string_bytenumtostring`
  - `file_get_string`, `socket_read_string`
- String length propagation for copy/concat/substring/formatting calls
- `string_len` / `string_search` modeled as ranges

#### 4.5 Stack safety

- Stack underflow (`stpop` needs more values than known stack depth)
- Stack type mismatch (`stpopi`/`stpopd`/`stpopb` vs variable type)
- `stpush*`/`stpop*` tracked stack depth
- Calls through `jsr`/`jsrind` and unknown library functions make stack depth unknown (conservative)
- In `-strict` mode:
  - stack depth mismatch across control-flow path merges / label joins
  - return stack balance vs declared return argument count
  - leftover stack values on `return` when no return values are declared (possible unchecked return value)
  - leftover stack on reachable fallthrough to `funcend`

#### 4.6 Logical bugs

- Contradictory branch (constant condition makes a branch impossible)
- Dead branch from ranges (`// (logic-strict)` / `-strict`)
- Unreachable code after unconditional `jmp`, `(return)`, or program exit (until a reachable label)
- Self-comparison tautology/contradiction (`(x x ==)`, `(x x !=)`, excluding float NaN cases)
- Duplicate switch case (same subject/value)
- Assignment to a constant
- Self-assignment no-op (`(x x =)` / `(x x :=)`)
- Missing return path for functions with declared return args
- `// (assert (condition))` checks
- `// (assume (condition))` checks

### 5. Interprocedural analysis

A pre-pass collects function bodies and annotations. For known user functions, calls can be analyzed with caller argument ranges:

- Argument-dependent findings reported at call site (with callee/source context)
- Return-value ranges propagated back to caller `stpop`
- Effects on caller-visible variables/globals propagated conservatively
- Nested calls analyzed recursively (bounded)
- Recursive calls are not followed; depth/line budgets limit analysis size
- Infer-style summary reuse: each top-level call caches a summary keyed by
  callee, argument ranges, the full caller variable table and the mode
  signature. An identical later call re-applies the cached effects on caller
  variables, pushes the cached return ranges and re-emits the captured callee
  diagnostics at the new call site instead of re-walking the body. The
  comparison is byte-exact, so any doubt (a sticky variable flag, a changed
  argument range, a different mode) is a safe miss and the body is re-walked.
  `--no-ip-cache` disables reuse entirely.

### 6. Optional Z3 bounded model checking (`HAVE_Z3`)

When built with Z3, an additional path-sensitive solver pass can prove/find:

- Assertions always false on all feasible paths
- Assumptions that can never hold
- Dead/taken branches under path constraints
- Dead `for` loops (condition false before first iteration)
- Forced division/modulo by zero
- Forced shift amounts outside `0..63`
- Unwinding assertions at the last unrolled copy of a `for`/`do` loop
- Contract violations in `(precondition)`/`(postcondition)` regions
- Unaudited `(unsafe)` regions (audit obligations)
- Memory bounds of `base [ idx ]` accesses: negative, out-of-range or
  misaligned byte offsets (named `bounds.neg` / `bounds.range` /
  `bounds.align` VCs, see below)
- Shared-state and data-race hazards between threads

CBMC-style path constraints can be written directly as statements:

```l1com
(assume (x 0 >))     ; the condition holds from this point on
(assert (y 0 !=))    ; the condition must hold at this program point
(nondet n :=)        ; n receives an unconstrained value of its type
```

Bare `(assume ...)` / `(assert ...)` lines are opaque to the interval pass
and are turned into Z3 path constraints by the solver, exactly like the
`// (assume ...)` / `// (assert ...)` comment annotations: a contradicting
assumption is reported ("assumption can never hold") and prunes the
infeasible path, an assertion that contradicts the path constraint is
reported ("assertion is always false"), and a satisfiable assumption
extends the constraint for every following check — including `(nondet ...)`
inputs, so an assumption over a nondet can make a later division provably
unsafe. The interval pass does not model constraints; it keeps reporting
its own concrete findings independently.

The solver keeps exact 64-bit bitvector constraints (relations) over every
integer type and IEEE floating-point constraints over `double`, so it can
catch cases interval analysis cannot.

### Variable type modelling

Every variable type is modelled, so a type declaration never degrades a
proof:

- `byte`, `int16`, `int32`, `int64` and `bool` are modelled as 64-bit
  bitvectors. Fresh inputs of a typed variable carry the type's value
  range as a path constraint — `byte` is `0..255`, `int16` is
  `-32768..32767`, `int32` is `-2^31..2^31-1`, `bool` is `0..1`,
  `int64` spans the full `bv64` domain — mirroring the interval pass's
  type domains.
- `double` variables are modelled as IEEE 754 `fp64` values: literals
  with a fractional part become fp numerals, `+ - * /` round to nearest
  (ties to even), comparisons follow IEEE semantics (NaN is unordered),
  and division by zero yields an infinity or a NaN, so it is never
  reported as a hard error.
- `true`/`false` evaluate to `1`/`0` (the compiler only accepts them as
  values of `bool` variables).
- Storing an integer value into a `double` variable converts with C
  semantics (round to nearest, ties to even). Mixed fp/integer
  operations have no defined model and degrade the path to imprecise
  instead of guessing a conversion; storing a floating value into an
  integer variable is likewise left unmodelled.
- `string` arrays stay unmodelled (element values unknown), so the
  bounds VCs below remain the governing checks for them.

### Contracts and unsafe regions

Functions may guard their entry and exit with L1VM contract blocks:

```
(precondition)
(((num~ int64-max~ ==) f~ :=) f~ if)
    (error_str :print_s !) (zero~ one~ stpush) (return)
(endif)
(precondition-end)
...
(postcondition)
...
(postcondition-end)
```

By convention the `if` inside a contract block detects the violation and its
then branch aborts via `(return)`. The solver turns provable outcomes into
named VCs:

- `func.contract.pre.<line>` / `func.contract.post.<line>`
  - `FAIL`: the guard fires on every feasible path — the contract can never
    be met (`precondition violated on every feasible path`)
  - `PASS`: the guard can never fire — the contract holds on every feasible
    path (e.g. a postcondition that recomputes `num + 1 - 1 == num` is
    proven by the bitvector theory)

`(unsafe)` ... `(unsafe-end)` regions disable the runtime memory bounds
checks (`:memory_bounds_off !` / `:memory_bounds_on !`), so they are treated
as trust boundaries and produce one audit VC each:

- `func.unsafe.<line>` with status `UNKNOWN` and message
  `unsafe region disables memory bounds checks (audit required)`
- A `// unsafe-audit: <justification>` comment anywhere inside the region
  upgrades the VC to `PASS` (audited)

`UNKNOWN` VCs do not fail the default run; use `--unknown-exit=N` in CI to
require an audit justification for every unsafe region.

### Memory bounds verification conditions

The index inside a `base [ idx ]` access is a **byte offset**, not an element
index — exactly the value the runtime `memory_bounds()` validates. The solver
checks the same three properties the runtime does, one named VC per access
and property:

- `func.bounds.neg.<line>` — `byte offset of array 'X' may be negative`
- `func.bounds.range.<line>` — `byte offset of array 'X' may exceed its N
  bytes` (the last valid offset of an N-byte array is `N - element_size`)
- `func.bounds.align.<line>` — `byte offset of array 'X' may not be aligned
  to its N byte element`

`FAIL` means the solver found a concrete offset violating the property; with
`--trace` the counterexample prints the modelled assignments that witness
it:

```
bmc: counterexample for bmc_bounds_range.bounds.range.40
file: 'bmc-bounds.l1com' line: 40
    #0 bmc_bounds_range.rg_a = 0 (bmc-bounds.l1com:40, unwind -1)
    #1 bmc_bounds_range.rg_off = 80 (bmc-bounds.l1com:40, unwind -1)
```

Notes:

- Only accesses with a *symbolic* index reach the solver. A raw literal
  index is illegal L1VM syntax that the fast interval pass rejects first;
  the solver's concrete check is defence in depth.
- When the index cannot be tracked (unmodelled value, imprecise
  environment) the VC is an honest `UNKNOWN` named `func.bounds.<line>`
  (`bounds of the 'X' access cannot be proven`) — never a false PASS.
- Array *declarations* no longer reduce solver precision; reading or
  writing array *elements* still does (element values are unmodelled), so
  typically only the first access of a function reaches the query path.
- `(unsafe)` regions skip bounds VCs — they are covered by the region's
  audit VC instead.
- Because the index is a byte offset, an `idx * element_size` overflow
  check would be meaningless; the alignment check replaces it.

### Concurrency: threads and shared state

The linter recognises the L1VM thread model:

- a function is a *thread entry* when its label is loaded with
  `(:func label loadl)` and the label is spawned with
  `(label :thread !)`, `(label, vcpu :vcpu_RUN !)` or the old
  `thread (label)` form;
- names ending in `~` are the thread-local variables of `#var ~ func`;
  every other name is *shared state*;
- `:globallock !` / `:globalunlock !` bracket synchronized access.

Accesses are grouped by *thread context*: a thread entry plus the functions
it calls (both call syntaxes, followed transitively up to the `--depth`
call graph bound) form one sequential context; only accesses of different
contexts can race. Accesses inside the same context are sequential by
definition and never flagged. Three structural rules produce `FAIL` VCs
(no Z3 query needed, but they run in the solver pass):

- `func.race.<line>` — write/write hazard: a shared variable written
  without lock from the contexts of two or more thread entries:
  `data race hazard: shared variable 'x' is written by thread functions
  'a', 'b' without synchronization` (one VC per racing context, at its
  first unlocked write)
- `func.race.<line>` — read/write hazard: a shared variable written
  without lock in one context and read without lock in another:
  `data race hazard: shared variable 'x' is written by 'a' and read by
  'b' without synchronization`
- `func.race.<line>` in `main` — main writes a variable that thread
  contexts also write while threads may still run (after a spawn,
  before the next `:join !` / `:vcpu_JOIN !`, and without the lock):
  `shared variable 'x' is written in main while threads may still run
  (data race hazard)`. Writes before the first spawn (initialisation) or
  after a join are safe.

The `--depth` bound matters for nested hazards: a write inside a callee
reached from two thread entries only races when the callee is within the
depth bound of both entries (`--depth 1` analyses thread bodies only, so
deeper races stay silent).

Limitations: array element accesses (lines with `[`) are skipped for reads
and writes, main reads while threads run are not flagged (legitimate
polling), and the call graph follows direct calls only. Lock-bracketed
access is trusted (the lock is not modelled per variable). The real
threading examples (`thread/pthread*.l1com`, `thread/hello-sched*.l1com`,
`thread/webserver-thread-local*.l1com`) pass without findings.

### Named verification conditions

Every finding — solver VC or plain interval/logic diagnostic — is a named VC,
for example `main.unwinding.12#2` (function, kind, source line, unrolling
index) or `linter.dead_branch.31` (interval pass). Plain diagnostics keep their
original console format, but they now share the VC table with solver findings,
so the `-bmc` summary and SARIF report cover all findings. Each VC has a
status:

- `PASS`: property proven under the path constraint
- `FAIL`: a concrete counterexample exists (or a definite linter bug was found)
- `UNKNOWN`: the bound was exhausted or Z3 returned `unknown`

With `-bmc` a summary line is printed:

```
bmc: 3 named verification condition(s): 1 PASS, 1 FAIL, 1 UNKNOWN (k=8)
```

#### Linter rule catalog

SARIF result `ruleId` values are stable catalog IDs; the VC instance name is
in `properties.vc`:

| ID | Name | Finding |
| --- | --- | --- |
| `L1VM001` | `UNINIT_READ` | variable read before initialization |
| `L1VM002` | `DEAD_BRANCH` | constant condition / dead branch |
| `L1VM003` | `UNREACHABLE_CODE` | unreachable line |
| `L1VM004` | `STRICT_CALL` | strict function call or return contract |
| `L1VM005` | `DIV_ZERO` | division by zero |
| `L1VM006` | `BOUNDS` | memory bounds or alignment |
| `L1VM007` | `DATA_RACE` | thread/shared-state race |
| `L1VM008` | `PRECONDITION` | precondition / assume obligation |
| `L1VM009` | `POSTCONDITION` | postcondition / return obligation |
| `L1VM010` | `ASSERTION` | assertion obligation |
| `L1VM011` | `UNWIND` | loop unwinding bound |
| `L1VM012` | `SHIFT` | shift amount out of range |
| `L1VM013` | `CONST_WRITE` | assignment to a constant |
| `L1VM014` | `ADDRESS` | pointer/address use |
| `L1VM015` | `STACK` | stack depth mismatch |
| `L1VM016` | `DUP_DECL` | variable declared more than once |
| `L1VM099` | `OTHER` | unclassified diagnostic |

`--sarif` writes the VCs to `<program>.sarif` (SARIF 2.1.0). `rules[]`
contains only the IDs used in the run, with `name`, `shortDescription`,
`defaultConfiguration.level`, `helpUri` and `tags`. A result looks like:

```json
{"ruleId": "L1VM002",
 "level": "error",
 "message": {"text": "linter error: logical bug: condition is always false!"},
 "locations": [...],
 "properties": {"vc": "linter.dead_branch.31", "status": "FAIL",
                "function": "", "confidence": "high", "reason": "interval",
                "bound": -1}}
```

`confidence` is `high` for solver proofs and definite interval/logic findings,
`medium` for strict/heuristic/bounds checks and `low` for unmodelled or
`UNKNOWN` results. `reason` says how the finding was proved:

- `z3-proof`: proved by a Z3 query (div0, shifts, dead branches/loops,
  assertions, symbolic bounds, contracts, unwinding)
- `interval`: proved by the fast interval/logic pass
- `structural`: deterministic structural rules without a solver query
  (data races, concrete bounds, unsafe-region audits, duplicate declarations)
- `strict-call` / `contract`: strict-call or contract checks
- `heuristic`: conservative heuristic check
- `unmodelled`: `UNKNOWN` result — the property could not be proved

`codeFlows` are included when `--trace` is active; they carry the same
concrete assignments the `--trace` output prints.

## Linter directives / comments

Common directives:

- `// (func args ...)` — declare function argument types
- `// (return args ...)` — declare return value types
- `// (func-strict)` — require function prototypes / stricter function-call checking
- `// (logic-strict)` — enable range-based dead-branch logic checks
- `// (assert-strict)` — require assertions to be proven
- `// (assert (condition))` — assertion
- `// (assume (condition))` — assumption
- `// (func args stpop)` — check stpop argument order/types
- `// (remove var)` — mark variable as removed/invalid
- `// (pointer strict on|off)` — strict pointer mode
- `// lint-on` / `// lint-off` — enable/disable linting for sections

## Notes

- `-strict` is recommended for CI / stronger safety checks.
- Some checks are conservative by design (they may report “may be …” or become unknown when control-flow/calls lose precision).
- All diagnostics include the source filename and line number, followed by the source context.
- Solver internals: Z3 solver (and model/func_interp) objects are
  reference-counted by the caller. The main solver and each per-query trace
  solver must be kept alive with `Z3_solver_inc_ref`/`Z3_solver_dec_ref`;
  without `inc_ref` Z3 may free a solver internally while it is still in use
  (which can corrupt other live solvers and crash on the next
  `Z3_solver_push`/`check`). The `--trace` path runs every witness query on a
  fresh solver and releases it after the query.

### Regression tests

```bash
CC=gcc bash make.sh
bash run-solver-test.sh   # existing solver findings (must stay byte-identical)
bash run-logic-test.sh    # logical bug findings, "!"-form calls and
                          # per-function "~" thread-local declarations
bash run-bmc-test.sh      # named VCs, unwinding, SARIF, exit codes,
                          # FILE: marker source attribution, contract VCs,
                          # unsafe region audits, memory bounds VCs
                          # (neg/range/align), --trace witnesses, thread
                          # data-race VCs incl. callee races and --depth,
                          # variable type modelling (byte/int16/int32/bool
                          # div0 proofs, double precision and IEEE
                          # division-by-zero silence)
```
