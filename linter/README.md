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
l1vm-linter [-strict] <program.l1com>
```

### CLI flags

- `-strict`, `--strict`  
  Enable stricter checks. This also enables:
  - `func-strict` (function prototype/call strictness)
  - `logic-strict` (range-based dead-branch/logic checks)
  - `assert-strict` (assertions must be proven)

- `-h`, `--help`  
  Show version and usage.

### Exit / status file

The linter writes a status file next to the input:

- `<program>.l1lint`

It contains `linter run` / `linter fail` / `linter OK` style status information for the run.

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

### 6. Optional Z3 bounded model checking (`HAVE_Z3`)

When built with Z3, an additional path-sensitive solver pass can prove/find:

- Assertions always false on all feasible paths
- Assumptions that can never hold
- Dead/taken branches under path constraints
- Dead `for` loops (condition false before first iteration)
- Forced division/modulo by zero
- Forced shift amounts outside `0..63`

The solver keeps exact 64-bit bitvector constraints (relations), so it can catch cases interval analysis cannot.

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
- The linter prints diagnostics with source context and (for most diagnostics) the current file/line location.
