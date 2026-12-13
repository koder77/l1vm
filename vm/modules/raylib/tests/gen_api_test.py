#!/usr/bin/env python3
"""Generate an L1VM program that calls every raylib module function once.

The generated program is a *smoke test*: it verifies that every wrapper in
raylib.l1h can be resolved and invoked with well-formed arguments.  It does
not try to validate return values (many calls intentionally fail without a
window, audio device, or asset file).  Return values are not popped because
an error path in the module may return without pushing a value; leaving the
values on the VM stack is safe for this short program.

The curated tests (raylib_test_cpu.l1com etc.) check actual semantics.

Usage:
    ./gen_api_test.py [--source ../raylib.c] [--header ...] [--output ...]

The default header is the copy in the L1VM source tree:
    ../../../../l1vm/include/raylib.l1h
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_SOURCE = HERE.parent / "raylib.c"
DEFAULT_HEADER = HERE.parent.parent.parent.parent / "l1vm" / "include" / "raylib.l1h"

# Functions handled explicitly in the generated setup/cleanup or in the
# separate open-url test.  They are still counted as covered by the
# coverage checker.
SETUP_FUNCS = {
    "raylib_init",
    "raylib_set_config_flags",
    "raylib_set_trace_log_level",
    "raylib_init_window",
    "raylib_init_audio_device",
}
MODE_FUNCS = {
    "raylib_begin_drawing",
    "raylib_end_drawing",
    "raylib_begin_mode_2d",
    "raylib_end_mode_2d",
    "raylib_begin_mode_3d",
    "raylib_end_mode_3d",
    "raylib_begin_texture_mode",
    "raylib_end_texture_mode",
    "raylib_begin_shader_mode",
    "raylib_end_shader_mode",
    "raylib_begin_blend_mode",
    "raylib_end_blend_mode",
    "raylib_begin_scissor_mode",
    "raylib_end_scissor_mode",
    "raylib_begin_vr_stereo_mode",
    "raylib_end_vr_stereo_mode",
}
OPT_IN_FUNCS = {"raylib_open_url"}

# Per-function handle overrides (function -> argument -> variable).
HANDLES_OVERRIDES = {
    "raylib_unload_dropped_files": {"files_handle": "t_h_dropped"},
}

# Safe ordering for resource destruction.
CLEANUP_ORDER = [
    "raylib_unload_dropped_files",
    "raylib_unload_automation_event_list",
    "raylib_unload_model_animations",
    "raylib_unload_sound_alias",
    "raylib_unload_sound",
    "raylib_unload_music_stream",
    "raylib_unload_audio_stream",
    "raylib_unload_wave",
    "raylib_unload_shader",
    "raylib_unload_render_texture",
    "raylib_unload_material",
    "raylib_unload_model",
    "raylib_unload_mesh",
    "raylib_unload_font",
    "raylib_unload_texture",
    "raylib_unload_image",
    "raylib_unload_vr_stereo_config",
    "raylib_unload_directory_files",
    "raylib_close_audio_device",
    "raylib_close_window",
]

# Arguments that are handles.  The generated setup creates a valid (or at
# least safe) value for each one.
HANDLES = {
    "texture_handle": "t_h_tex",
    "image_handle": "t_h_img",
    "font_handle": "t_h_font",
    "model_handle": "t_h_model",
    "mesh_handle": "t_h_mesh",
    "material_handle": "t_h_mat",
    "shader_handle": "t_h_shader",
    "sound_handle": "t_h_sound",
    "music_handle": "t_h_music",
    "stream_handle": "t_h_stream",
    "target_handle": "t_h_rt",
    "config_handle": "t_h_vr",
    "wave_handle": "t_h_wave",
    "files_handle": "t_h_files",
    "animation_handle": "t_h_anim",
    "alias_handle": "t_h_alias",
    "source_handle": "t_h_sound",
    "src_handle": "t_h_img",
    "dst_handle": "t_h_img",
    "alpha_mask_handle": "t_h_img",
    "anim_a_handle": "t_h_anim",
    "anim_b_handle": "t_h_anim",
    "list_handle": "t_h_auto",
}

# Values that keep the smoke test in safe territory.
INT_VALUES = {
    "log_level": 7,
    "enable": 1,
    "max_samples": 1,
    "sample_count": 1,
    "codepoint_count": 1,
    "data_size": 1,
    "size": 1,
    "point_count": 1,
    "instances": 1,
    "segments": 1,
    "sides": 3,
    "slices": 3,
    "rings": 3,
    "radseg": 3,
    "checks_x": 2,
    "checks_y": 2,
    "tile_size": 1,
    "new_width": 2,
    "new_height": 2,
    "width": 2,
    "height": 2,
    "font_size": 10,
    "spacing": 1,
    "thick": 1,
    "radius": 1,
    "length": 1,
    "position": 0,
    "frame": 0,
    "contrast": 0,
    "threshold": 0,
    "value": 0,
    "min": 0,
    "max": 1,
    "seed": 1,
    "init_frame": 0,
    "final_frame": 1,
    "msg_index": 0,
    "key": 0,
    "cursor": 0,
    "button": 0,
    "axis": 0,
    "gamepad": 0,
    "monitor": 0,
    "fps": 60,
    "flags": 0,
    "flag": 0,
    "mode": 0,
    "layout": 0,
    "format": 0,
    "filter": 0,
    "wrap": 0,
    "offset": 0,
    "index": 0,
    "map_index": 0,
    "material_id": 0,
    "mesh_id": 0,
    "loc": 0,
    "hex_value": 0,
    "codepoint": 65,
    "first_char": 32,
    "new_format": 0,
    "x": 0,
    "y": 0,
    "z": 0,
    "x1": 0,
    "y1": 0,
    "x2": 1,
    "y2": 1,
    "center_x": 0,
    "center_y": 0,
    "pos_x": 0,
    "pos_y": 0,
    "start_pos_x": 0,
    "start_pos_y": 0,
    "end_pos_x": 1,
    "end_pos_y": 1,
    "offset_x": 0,
    "offset_y": 0,
    "blur_size": 1,
    "brightness": 0,
    "direction": 0,
}

DOUBLE_VALUES = {
    "alpha": 1.0,
    "angle": 0.0,
    "blend": 0.5,
    "brightness": 0.0,
    "contrast": 0.0,
    "density": 1.0,
    "duration": 0.1,
    "end_angle": 6.28,
    "end_radius": 1.0,
    "factor": 1.0,
    "font_size": 10.0,
    "frame": 0.0,
    "frame_a": 0.0,
    "frame_b": 0.0,
    "height": 2.0,
    "hue": 0.0,
    "inner_radius": 0.5,
    "left_motor": 0.0,
    "length": 1.0,
    "opacity": 1.0,
    "outer_radius": 1.0,
    "pan": 0.0,
    "pitch": 0.0,
    "position": 0.0,
    "radius": 1.0,
    "radius1": 1.0,
    "radius2": 1.0,
    "radius_bottom": 1.0,
    "radius_h": 1.0,
    "radius_top": 1.0,
    "radius_v": 1.0,
    "rh": 1.0,
    "right_motor": 0.0,
    "ring_size": 1.0,
    "rot_angle": 0.0,
    "rotation": 0.0,
    "roundness": 0.5,
    "rv": 1.0,
    "saturation": 0.0,
    "scale": 1.0,
    "scale_x": 1.0,
    "scale_y": 1.0,
    "seconds": 0.1,
    "spacing": 1.0,
    "start_angle": 0.0,
    "start_radius": 0.0,
    "t": 0.5,
    "thick": 1.0,
    "threshold": 0.0,
    "value": 0.0,
    "volume": 1.0,
    "width": 2.0,
    "x": 0.0,
    "y": 0.0,
    "z": 0.0,
    "zoom": 1.0,
}

# Draw calls that require BeginMode3D.
DRAW_3D = {
    "raylib_draw_billboard",
    "raylib_draw_billboard_pro",
    "raylib_draw_billboard_rec",
    "raylib_draw_bounding_box",
    "raylib_draw_capsule",
    "raylib_draw_capsule_wires",
    "raylib_draw_circle_3d",
    "raylib_draw_cube",
    "raylib_draw_cube_v",
    "raylib_draw_cube_wires",
    "raylib_draw_cube_wires_v",
    "raylib_draw_cylinder",
    "raylib_draw_cylinder_ex",
    "raylib_draw_cylinder_wires",
    "raylib_draw_cylinder_wires_ex",
    "raylib_draw_grid",
    "raylib_draw_line_3d",
    "raylib_draw_mesh",
    "raylib_draw_mesh_instanced",
    "raylib_draw_model",
    "raylib_draw_model_ex",
    "raylib_draw_model_wires",
    "raylib_draw_model_wires_ex",
    "raylib_draw_plane",
    "raylib_draw_point_3d",
    "raylib_draw_ray",
    "raylib_draw_sphere",
    "raylib_draw_sphere_ex",
    "raylib_draw_sphere_wires",
    "raylib_draw_triangle_3d",
    "raylib_draw_triangle_strip_3d",
}


def parse_source(path: Path):
    src = path.read_text(encoding="utf-8", errors="replace")
    pat = re.compile(
        r"^U1 \*(raylib_[A-Za-z0-9_]+) "
        r"\(U1 \*sp, U1 \*sp_top, U1 \*sp_bottom, U1 \*data\)\n\{(.*?)\n\}",
        re.S | re.M,
    )
    funcs = {}
    for m in pat.finditer(src):
        name = m.group(1)
        body = m.group(2)
        args = []
        started = False
        for line in body.split("\n"):
            s = line.strip()
            pm = re.search(
                r"sp = st(pop[ibd]) \(\(U1 \*\) &([A-Za-z0-9_]+), sp, sp_top\);",
                s,
            )
            if pm and (not started or s.startswith("sp = stpop")):
                args.append((pm.group(1), pm.group(2)))
                started = True
            elif (
                s.startswith("if (sp == NULL)")
                or s == ""
                or s.startswith("//")
                or s.startswith("/*")
                or s.startswith("*")
            ):
                continue
            elif started:
                break
        args.reverse()
        pushes = re.findall(r"sp = stpush([id])", body)
        if pushes:
            ret = "int" if pushes[-1] == "i" else "double"
        else:
            ret = "none"
        funcs[name] = {"args": args, "ret": ret}
    return funcs


def parse_header(path: Path):
    text = path.read_text(encoding="utf-8", errors="replace")
    return set(re.findall(r"^\(raylib_([A-Za-z0-9_]+) func\)$", text, re.M))


def is_addr(name: str) -> bool:
    return name.endswith("_addr")


def arg_expr(t: str, name: str, func: str | None = None) -> str:
    if t == "popd":
        return f"t_d_{name}"
    override = HANDLES_OVERRIDES.get(func, {}).get(name)
    if override:
        return override
    if name in HANDLES:
        return HANDLES[name]
    if is_addr(name):
        return f"P_{name}"
    return f"t_i_{name}"


def fmt_int(value: int) -> str:
    return str(value)


def fmt_double(value: float) -> str:
    text = repr(float(value))
    if "e" in text or "E" in text:
        # L1VM accepts plain decimal notation more reliably.
        text = f"{value:.6f}"
    if "." not in text:
        text += ".0"
    return text


def call(name: str, info: dict) -> str:
    exprs = [arg_expr(t, n, name) for t, n in info["args"]]
    return "(" + " ".join(exprs + [f":{name} !"]) + ")" if exprs else f"(:{name} !)"


def print_name(name: str, fn_ids: dict) -> str:
    # Use our own string variable.  The header's <name>strraylib variables
    # are not usable for names beginning with "set_": the compiler treats
    # that prefix as the "set" instruction in some positions.
    return f"(t_fn_{fn_ids[name]:04d} :l1t_print_s !)\n    (:l1t_print_n !)\n    (:l1t_nop !)"


def collect_symbols(funcs, header_funcs):
    int_names, double_names, addr_names = set(), set(), set()
    for name, info in funcs.items():
        if name not in header_funcs or name in OPT_IN_FUNCS:
            continue
        for t, n in info["args"]:
            if t == "popd":
                double_names.add(n)
            elif t == "popi":
                if n in HANDLES:
                    continue
                if is_addr(n):
                    addr_names.add(n)
                else:
                    int_names.add(n)
    return sorted(int_names), sorted(double_names), sorted(addr_names)


def gen(source: Path, header: Path, out: Path) -> int:
    funcs = parse_source(source)
    header_funcs = parse_header(header)
    header_names = {f"raylib_{n}" for n in header_funcs}
    missing_in_header = sorted(set(funcs) - header_names)
    missing_in_source = sorted(header_names - set(funcs))

    int_names, double_names, addr_names = collect_symbols(funcs, header_names)

    # Header-only functions are init chunks (raylib_init_mid*) plus
    # raylib_init itself.  The API test calls raylib_init, which invokes the
    # mid chunks.  All other header entries must have a source definition.
    init_chunks = {
        n for n in header_names if n == "raylib_init" or n.startswith("raylib_init_mid")
    }

    fn_ids = {name: i + 1 for i, name in enumerate(sorted(funcs))}
    lines = []
    add = lines.append
    add("// Generated by gen_api_test.py - do not edit by hand.")
    add("// Exhaustive raylib wrapper smoke test.")
    add("//")
    add("// Every API function is called once with well-formed arguments.  Return")
    add("// values are intentionally left on the stack: an error path in the")
    add("// module may return without pushing, and this test is about wrapper")
    add("// resolution and argument marshalling, not return-value checking.")
    add("(:main jmp)")
    add("(set int64 1 zero 0)")
    add("#include <raylib.l1h>")
    add("#include <raylib_test_macros.l1h>")
    add("")
    add("// ----- generated data -----")
    for name in sorted(funcs):
        add(f'(set string s t_fn_{fn_ids[name]:04d} "{name}")')
    for n in int_names:
        add(f"(set int64 1 t_i_{n} {fmt_int(INT_VALUES.get(n, 1))})")
    for n in double_names:
        add(f"(set double 1 t_d_{n} {fmt_double(DOUBLE_VALUES.get(n, 0.0))})")
    # Generic string/path/struct argument buffers, as raw bytes.
    #
    # These buffers are read both as NUL-terminated strings (file paths, text)
    # AND as packed little-endian doubles (Rectangle/Vector2/Color structs):
    # rlib_read_rect() etc. just reinterpret the first 32 bytes as doubles.
    # Two constraints therefore apply:
    #
    #  * as a path: the parent directory must not exist, otherwise raylib's
    #    LoadAutomationEventList()/fgets() can spin forever on a directory fd
    #    (e.g. "test" resolved to $HOME/l1vm/test, which is a directory on
    #    many real HOMEs);
    #  * as a double: bytes 6..7 must be zero, so the value is a denormal
    #    that truncates to 0 (a long ASCII string like
    #    "raylib_no_such_dir/asset" has a huge exponent and makes
    #    ImageDrawImagePro() raise SIGFPE).
    #
    # "no/dir" satisfies both: $HOME/l1vm/no/dir never exists (parent "no"
    # is absent), and its first 8 bytes (6e 6f 2f 64 69 72 00 00) are a
    # denormal double ~0.0.
    missing_path = [ord(c) for c in "no/dir"] + [0]
    missing_bytes = " ".join(str(b) for b in missing_path)
    for n in addr_names:
        add(f"(set byte 4096 t_b_{n} {missing_bytes})")
        add(f"(set int64 1 P_{n} 0)")
    for h in sorted(set(HANDLES.values())):
        add(f"(set int64 1 {h} -1)")
    add("(set int64 1 t_h_img2 -1)")
    add("(set int64 1 t_h_mesh_model -1)")
    add("(set int64 1 t_h_dropped -1)")
    add("(set int64 1 t_sentinel -1)")
    for value in (0, 1, 2, 7, 8, 10, 16, 128, 200, 255, 320, 44100):
        add(f"(set int64 1 t_si_{value} {value})")
    for value in (0.0, 1.0, 16.0):
        text = f"{value:.1f}"
        name = str(value).replace(".0", "")
        add(f"(set double 1 t_sd_{name} {text})")
    add("")
    add("// ----- setup assets -----")
    add('(set string s t_title "L1VM raylib API test")')
    add('(set string s t_msg_setup "SETUP")')
    add('(set string s t_msg_misc "MISC")')
    add('(set string s t_msg_draw "DRAW")')
    add('(set string s t_msg_cleanup "CLEANUP")')
    add('(set string s t_msg_done "API_DONE")')
    add('(set string s t_asset_png "test.png")')
    add('(set string s t_asset_ttf "test.ttf")')
    add('(set string s t_asset_wav "test.wav")')
    add('(set string s t_asset_obj "test.obj")')
    add('(set string s t_asset_vs "test.vs")')
    add('(set string s t_asset_fs "test.fs")')
    add('(set string s t_asset_anim "test_anim.glb")')
    add('(set string s t_asset_missing "raylib_missing_asset")')
    add('(set string s t_dot ".")')
    add("(set int64 1 P_title 0)")
    add("(set int64 1 P_png 0)")
    add("(set int64 1 P_ttf 0)")
    add("(set int64 1 P_wav 0)")
    add("(set int64 1 P_obj 0)")
    add("(set int64 1 P_vs 0)")
    add("(set int64 1 P_fs 0)")
    add("(set int64 1 P_anim 0)")
    add("(set int64 1 P_missing 0)")
    add("(set int64 1 P_dot 0)")
    add("(set byte 4 t_color 255 128 0 255)")
    add("(set int64 1 P_color 0)")
    add("(set double 11 t_cam3d 0.0 0.0 10.0 0.0 0.0 0.0 0.0 1.0 0.0 45.0 0.0)")
    add("(set int64 1 P_cam3d 0)")
    add("(set double 6 t_cam2d 0.0 0.0 0.0 0.0 0.0 1.0)")
    add("(set int64 1 P_cam2d 0)")
    add("(set double 15 t_device 640.0 480.0 0.1 0.1 0.05 0.06 0.06 1.0 0.0 0.0 0.0 1.0 0.0 0.0 0.0)")
    add("(set int64 1 P_device 0)")
    add("(set double 4 t_white 1.0 1.0 1.0 1.0)")
    add("(set int64 1 P_white 0)")
    add("")
    add("(main func)")
    add("    // Pointers to generated argument blocks.")
    for n in addr_names:
        add(f"    (t_b_{n} P_{n} pointer)")
    add("    (t_title P_title pointer)")
    add("    (t_asset_png P_png pointer)")
    add("    (t_asset_ttf P_ttf pointer)")
    add("    (t_asset_wav P_wav pointer)")
    add("    (t_asset_obj P_obj pointer)")
    add("    (t_asset_vs P_vs pointer)")
    add("    (t_asset_fs P_fs pointer)")
    add("    (t_asset_anim P_anim pointer)")
    add("    (t_asset_missing P_missing pointer)")
    add("    (t_dot P_dot pointer)")
    add("    (t_color P_color pointer)")
    add("    (t_cam3d P_cam3d pointer)")
    add("    (t_cam2d P_cam2d pointer)")
    add("    (t_device P_device pointer)")
    add("    (t_white P_white pointer)")
    add("")
    add("    // ----- module load and raylib setup -----")
    add("    (t_msg_setup :l1t_print_s !)")
    add("    (:l1t_print_n !)")
    add("    (zero :raylib_init !)")
    add("    (t_si_1 :raylib_set_trace_log_callback !)")
    add("    (t_si_0 :raylib_set_trace_log_level !)")
    add("    (t_si_128 :raylib_set_config_flags !)")
    add("    (t_si_320 t_si_200 P_title :raylib_init_window !)")
    add("    (:raylib_init_audio_device !)")
    add("")
    add("    // Load a small set of valid resources so the drawing and unload")
    add("    // paths get real handles.  Sentinel pushes guard against early")
    add("    // returns (which would otherwise leave a pop with no value).")
    add("    (t_si_8 t_si_8 P_color :raylib_gen_image_color !)")
    add("    (t_h_img stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_h_img :raylib_load_texture_from_image !)")
    add("    (t_h_tex stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_ttf :raylib_load_font !)")
    add("    (t_h_font stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_sd_1 t_sd_1 t_sd_1 :raylib_gen_mesh_cube !)")
    add("    (t_h_mesh stpopi)")
    add("    // The model takes ownership of its mesh; use a second mesh so the")
    add("    // standalone mesh can still be unloaded without a double free.")
    add("    (t_sentinel stpushi)")
    add("    (t_sd_1 t_sd_1 t_sd_1 :raylib_gen_mesh_cube !)")
    add("    (t_h_mesh_model stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_h_mesh_model :raylib_load_model_from_mesh !)")
    add("    (t_h_model stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (:raylib_load_material_default !)")
    add("    (t_h_mat stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_si_16 t_si_16 :raylib_load_render_texture !)")
    add("    (t_h_rt stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_wav :raylib_load_wave !)")
    add("    (t_h_wave stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_h_wave :raylib_load_sound_from_wave !)")
    add("    (t_h_sound stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_wav :raylib_load_music_stream !)")
    add("    (t_h_music stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_si_44100 t_si_16 t_si_2 :raylib_load_audio_stream !)")
    add("    (t_h_stream stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_dot :raylib_load_directory_files !)")
    add("    (t_h_files stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_dot :raylib_load_directory_files !)")
    add("    (t_h_dropped stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_vs P_fs :raylib_load_shader !)")
    add("    (t_h_shader stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_device :raylib_load_vr_stereo_config !)")
    add("    (t_h_vr stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_anim :raylib_load_model_animations !)")
    add("    (t_h_anim stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_missing :raylib_load_automation_event_list !)")
    add("    (t_h_auto stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (P_png :raylib_load_image !)")
    add("    (t_h_img2 stpopi)")
    add("    (t_sentinel stpushi)")
    add("    (t_h_sound :raylib_load_sound_alias !)")
    add("    (t_h_alias stpopi)")
    add("")
    add("    // Set a sane camera for the 3D drawing block below.")
    add("    (P_cam3d :raylib_set_camera !)")
    add("")

    # Split API calls into phases.
    misc, draw2d, draw3d, cleanup = [], [], [], []
    for name in sorted(funcs):
        if name not in header_names:
            continue
        if name in OPT_IN_FUNCS or name in SETUP_FUNCS or name in MODE_FUNCS:
            continue
        if name in CLEANUP_ORDER:
            # Added below in CLEANUP_ORDER order, not alphabetical order.
            continue
        elif name == "raylib_clear_trace_log":
            # Deferred to cleanup so queued trace messages survive the getters.
            pass
        elif name in DRAW_3D:
            draw3d.append(name)
        elif name.startswith("raylib_draw_") or name == "raylib_clear_background":
            draw2d.append(name)
        else:
            misc.append(name)

    # Cleanup must run in a safe order: resources first, then the audio
    # device, then the window (destroying the GL context invalidates
    # textures/models/shaders).
    for name in CLEANUP_ORDER:
        if name in funcs and name in header_names:
            cleanup.append(name)
    # Add any cleanup functions that are not in CLEANUP_ORDER (future API).
    for name in sorted(funcs):
        if name in header_names and name.startswith("raylib_unload_") and name not in cleanup:
            cleanup.append(name)
    cleanup.append("raylib_clear_trace_log")
    for name in ("raylib_close_audio_device", "raylib_close_window"):
        if name in header_names and name not in cleanup:
            cleanup.append(name)

    add("    // ----- non-drawing API functions -----")
    add("    (t_msg_misc :l1t_print_s !)")
    add("    (:l1t_print_n !)")
    for name in misc:
        add("    " + print_name(name, fn_ids))
        add("    " + call(name, funcs[name]))
    add("")
    add("    // ----- drawing -----")
    add("    (t_msg_draw :l1t_print_s !)")
    add("    (:l1t_print_n !)")
    add("    (:raylib_begin_drawing !)")
    add("    (t_si_0 t_si_0 t_si_0 t_si_255 :raylib_clear_background !)")
    add("    (P_cam2d :raylib_begin_mode_2d !)")
    for name in draw2d:
        if name == "raylib_clear_background":
            continue
        add("    " + print_name(name, fn_ids))
        add("    " + call(name, funcs[name]))
    add("    (:raylib_end_mode_2d !)")
    add("    (P_cam3d :raylib_set_camera !)")
    add("    (:raylib_begin_mode_3d !)")
    for name in draw3d:
        add("    " + print_name(name, fn_ids))
        add("    " + call(name, funcs[name]))
    add("    (:raylib_end_mode_3d !)")
    add("")
    add("    // Mode wrappers, each paired with its end call.")
    add("    (t_h_shader :raylib_begin_shader_mode !)")
    add("    (:raylib_end_shader_mode !)")
    add("    (t_h_rt :raylib_begin_texture_mode !)")
    add("    (:raylib_end_texture_mode !)")
    add("    (t_si_0 :raylib_begin_blend_mode !)")
    add("    (:raylib_end_blend_mode !)")
    add("    (t_si_0 t_si_0 t_si_10 t_si_10 :raylib_begin_scissor_mode !)")
    add("    (:raylib_end_scissor_mode !)")
    add("    (t_h_vr :raylib_begin_vr_stereo_mode !)")
    add("    (:raylib_end_vr_stereo_mode !)")
    add("    (:raylib_end_drawing !)")
    add("")
    add("    // ----- cleanup -----")
    add("    (t_msg_cleanup :l1t_print_s !)")
    add("    (:l1t_print_n !)")
    for name in cleanup:
        if name not in funcs:
            continue
        add("    " + print_name(name, fn_ids))
        add("    " + call(name, funcs[name]))
    add("    (zero :l1t_free_mod !)")
    add("    (t_msg_done :l1t_print_s !)")
    add("    (:l1t_print_n !)")
    add("    (zero :l1t_exit !)")
    add("(funcend)")

    out.write_text("\n".join(lines) + "\n", encoding="utf-8")

    covered = {n for n in header_names if n in funcs}
    print(f"source functions: {len(funcs)}")
    print(f"header functions: {len(header_names)}")
    print(f"wrappers in generated test: {len(covered)}")
    if missing_in_header:
        print("WARNING: source functions missing from header:", ", ".join(missing_in_header))
    if missing_in_source:
        non_init = [n for n in missing_in_source if n not in init_chunks]
        if non_init:
            print("WARNING: header functions missing from source:", ", ".join(non_init))
    print(f"wrote {out} ({out.stat().st_size} bytes)")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source", type=Path, default=DEFAULT_SOURCE)
    ap.add_argument("--header", type=Path, default=DEFAULT_HEADER)
    ap.add_argument("--output", type=Path, default=HERE / "raylib_test_api.l1com")
    args = ap.parse_args(argv)
    if not args.source.is_file():
        ap.error(f"source file not found: {args.source}")
    if not args.header.is_file():
        ap.error(f"header file not found: {args.header}")
    return gen(args.source, args.header, args.output)


if __name__ == "__main__":
    sys.exit(main())
