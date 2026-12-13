# raylib module test suite

L1VM programs (`.l1com`) that exercise the raylib module
(`vm/modules/raylib`).  Everything here is a real L1VM test program — there is
no C harness.  A runner builds and executes them, a static checker verifies
full API coverage, and asset generation keeps the suite self-contained on a
headless CI machine.

## Quick start

```sh
./run-tests.sh              # repo mode (default)
./run-tests.sh --installed  # build against $L1VM_ROOT (default $HOME/l1vm)
```

Exit status is 0 when no test **FAILed**; **SKIP**ped tests (no display, no
ALSA, opt-in) do not fail the run.  Build and run logs land in `build/`.

## Tests

| test | tier | what it does |
|------|------|--------------|
| `raylib_test_cpu.l1com` | deterministic | pure-CPU raylib math/text/color APIs; stdout diffed against `.expected` (24 checks) |
| `raylib_test_files.l1com` | deterministic | file module ops inside the sandbox; diffed (25 checks, self-contained/idempotent) |
| `raylib_test_callbacks.l1com` | deterministic | trace/log + load/save/audio-stream callbacks; diffed (16 checks) |
| `raylib_test_audio.l1com` | marker | audio device, `load_sound`/`play_sound`/`stop_sound`, volume/pitch; needs ALSA |
| `raylib_test_window.l1com` | marker | window lifecycle: init → query → title → poll → close; needs X + GL |
| `raylib_test_graphics.l1com` | marker | one render frame (rect/circle/text/fps, swap, poll); needs X + GL |
| `raylib_test_api.l1com` | marker | smoke test calling **every** wrapped function once; needs X + GL + font/GLB assets |
| `raylib_test_open_url.l1com` | opt-in | isolates `raylib_open_url` (it spawns a browser); run with `RUN_OPEN_URL=1` |

Deterministic tests compare full stdout with the checked-in `.expected` file.
The marker tests check for fixed marker lines (e.g. `AUDIO_OK`, `API_DONE`)
plus exit status, because GPU/audio output can carry driver noise.

### Gating

The runner detects capabilities and skips gracefully:

* **no X display** (and no socket in `/tmp/.X11-unix`) → window/graphics/api SKIP.
* **`glxinfo` fails or times out** (5 s probe) → window/graphics/api SKIP.  A
  wedged GLX makes windowed programs block inside the driver; any test that
  times out is reported as SKIP, never FAIL (`RUN_TIMEOUT`, default 180 s).
* **no `/dev/snd`** → audio SKIP.
* **missing `test.ttf`/`test_anim.glb`** → api SKIP (see *Sandbox and assets*).
* `SKIP_GL=1` forces the GL tier to skip even when GL looks healthy.

`raylib_open_url` opens a real browser, so it never runs unless you set
`RUN_OPEN_URL=1`.

## Sandbox and assets

The file module sandboxes every path under `$HOME/l1vm/`
(`vm/modules/file/file-sandbox.c`), so the runner executes each program with a
fresh sandbox HOME (`build/home`) and `LD_LIBRARY_PATH` pointed at the module
directory.  `gen_assets.py` provisions the assets the tests reference:

* generated from scratch: `test.png`, `test.wav`, `test.obj`, `test.vs`,
  `test.fs`, `test.txt`;
* installed as `test.ttf` / `test_anim.glb` from `assets/` (bundled:
  `Go-Regular.ttf`, `greenman.glb`), overridable with `RAYLIB_TEST_FONT` /
  `RAYLIB_TEST_GLB`, with system probes (`/usr/share/fonts`, …) as fallback.

**The font and GLB assets are required for the API smoke test.**  The module's
invalid-handle error paths are inconsistent: some push `-1` and continue (e.g.
`get_clipboard_image`), but the handle-validated ones (`get_model_animation_count`,
`get_glyph_index`, …) print an ERROR and `return NULL` — and the VM exits(1) on
a NULL module return.  A missing asset therefore kills the API test, so the
runner SKIPs it (not FAILs) when either asset is absent.  Other tests tolerate
missing assets.

### Running a test directly (outside the runner)

The programs resolve relative paths under `$HOME/l1vm/`, so a direct run needs
the assets in the real HOME.  Provision them once:

```sh
python3 gen_assets.py "$HOME/l1vm"      # writes test.png, test.wav, …, test.ttf, test_anim.glb
l1vm raylib_test_api -q                 # from the tests/ directory
```

Beware: `$HOME/l1vm/` also holds your own files.  A direct run reproduces your
real HOME and can therefore behave differently from the sandboxed runner — the
runner is still the reference (it starts from a clean HOME).

### Generator constraint: argument buffers are raw bytes

`gen_api_test.py` initializes every generic `*_addr` argument buffer with the
same bytes, because the wrappers read them both as NUL-terminated strings **and**
as packed little-endian doubles (`rlib_read_rect`, `rlib_read_vec2`,
`rlib_read_color` reinterpret the first 32 bytes).  The initializer must satisfy
both views: a path whose parent directory never exists (`no/dir`, so raylib's
`fgets` loaders fail fast instead of spinning on a directory fd) **and** a
denormal double ≈ 0 in the first 8 bytes (bytes 6–7 zero).  A longer ASCII
string such as `raylib_no_such_dir/asset` has a huge double exponent and makes
`ImageDrawImagePro()` raise SIGFPE.

## Build pipeline

```sh
l1pre <test>.l1com <out>.pre.l1com <include-dir>/ <tests-dir>/   # trailing slashes required!
l1com <out>.pre.l1com                                            # -> <out>.pre.l1obj (+ aux)
l1vm ./<test>.pre -q                                             # run from the build dir
```

`l1vm` resolves `<name>.pre` to `<name>.pre.l1obj` (do **not** pass the
`.l1obj` suffix).  Tests include the wrapper header `raylib.l1h` and the
private `raylib_test_macros.l1h` (`l1t_*` macros; deliberately *not*
`intr-func.l1h`, because l1pre matches macro names as substrings).

Default (repo) mode uses `../../../l1vm/include/raylib.l1h` and
`../libl1vmraylib.so`.  Note: `l1vm-build.sh` and `--installed` mode build
against the *installed* header (`$L1VM_ROOT/include/raylib.l1h`) — keep it in
sync with the repo header (it lagged behind the raylib 6.2 callback wrappers
once, which made `l1vm-build.sh raylib_test_api` fail with 23 "label not
defined" errors; both the header and `libl1vmraylib.so` in the installed tree
were refreshed from the repo on 2026-12-13).

## Coverage

`check_coverage.py` statically parses `../raylib.c` (the 605
`U1 *raylib_*(...)` C wrappers) intersected with the header declarations and
verifies that the union of `raylib_test_api.l1com` (604 calls) and
`raylib_test_open_url.l1com` (1 call) references every one of them:
**605/605**.  It runs as part of `run-tests.sh`.

Regenerate the generated tests with `gen_api_test.py` and
`gen_callbacks_test.py` (both parse `../raylib.c` / the header; see their
`--help`).

## Compiler quirks encoded in the tests

These L1VM toolchain behaviours are worked around in the test sources — keep
them in mind when editing:

1. **print → call**: a print followed by a module *call* needs a
   `(:l1t_nop !)` between them (the auto `stpushi 1`/`stpopi 1` after a print
   otherwise interrupts aborts in double-returning wrappers).  print → print
   sequences need no nop.  The window/graphics/audio/open-url tests dodge the
   bug entirely by keeping operations and the report section apart.
2. **identifiers must not end in `call`**: `l1com` mis-parses any name ending
   in the reserved token `call` (`lbl_call` fails, `callme`/`lbl_calx` are
   fine).  Use e.g. `lbl_open`.
3. **numeric call arguments must be variables whose type matches the
   wrapper's pop** (`// args:` order, wrapper pops in reverse): `stpopi`
   args need `int64` variables, `stpopd` args need `double` variables —
   immediates are rejected and a type mismatch is a fatal `stpopd/stpopi`
   error at runtime (e.g. `draw_circle`'s radius is popped as double).
4. `(set byte N ...)` accepts at most ~60 values; declare large, supply few
   (the rest are zero-filled).
5. Do not install a trace callback / `set_trace_log_level` before
   `init_window` — it interferes with window init (the audio test, which has
   no window, does use it safely).