#!/usr/bin/env python3
# Generates tests/raylib_test_callbacks.l1com
import os

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "raylib_test_callbacks.l1com")

Z48 = " ".join(["0"] * 48)

strings = [
    ("in_txt", "hello cb world"),
    ("in_tracefile", "cb_trace.txt"),
    ("in_staged", "STAGED RESPONSE"),
    ("in_virt", "cb_virt.txt"),
    ("in_virt2", "cb_virt2.txt"),
    ("in_captured", "CAPTURED TEXT"),
    ("in_virt3", "cb_virt3.bin"),
]

labels = [
    ("lbl_trace_count", "trace_count_after_save="),
    ("lbl_trace_level", "trace_level="),
    ("lbl_trace_cleared", "trace_count_after_clear="),
    ("lbl_set_response", "set_load_response="),
    ("lbl_load_cb", "load_via_callback="),
    ("lbl_load_req1", "load_request_first="),
    ("lbl_load_req2", "load_request_second="),
    ("lbl_save_text_cb", "save_text_via_callback="),
    ("lbl_save_text_req", "save_text_request="),
    ("lbl_save_text_cap", "save_text_captured="),
    ("lbl_save_data_cb", "save_data_via_callback="),
    ("lbl_save_data_size", "save_data_request_size="),
    ("lbl_save_data_cap", "save_data_captured="),
    ("lbl_load_data_req", "load_data_request="),
    ("lbl_stage_acc", "stage_audio_accepted="),
    ("lbl_stage_cnt", "audio_stage_count="),
]

# (pin, source var)
pointers = [
    ("Pin_txt", "in_txt"),
    ("Pin_tracefile", "in_tracefile"),
    ("Pin_staged", "in_staged"),
    ("Pin_virt", "in_virt"),
    ("Pin_virt2", "in_virt2"),
    ("Pin_captured", "in_captured"),
    ("Pin_virt3", "in_virt3"),
    ("Pin_cb_data", "cb_data"),
    ("Pin_aud_data", "aud_data"),
    ("Pin_out1", "out1"),
    ("Pin_out_name", "out_name"),
    ("Pin_out_text", "out_text"),
    ("Pin_out_data", "out_data"),
]

L = []
A = L.append

A("// raylib_test_callbacks.l1com")
A("//")
A("// Deterministic tests for the raylib module callback API (see")
A("// vm/modules/raylib/raylib-callbacks.txt).  Every value below is fixed by")
A("// the module design, independent of display / audio hardware, so the whole")
A("// run is compared byte-for-byte against raylib_test_callbacks.expected.")
A("//")
A("// Covered mechanisms:")
A("//   trace log ring          - install, queue count, level, clear")
A("//   load  file text cb      - staged response returned to raylib")
A("//   save  file text cb      - name/text captured for inspection")
A("//   save  file data cb      - raw bytes captured for inspection")
A("//   load  file data request - recorded request flag (no LoadFileData trigger")
A("//                             is exported by the module, so only the flag is")
A("//                             observable here)")
A("//   audio sample stage      - stage_audio_data / get_audio_stage_count")
A("//")
A("// A trace log callback is installed right after raylib_init() so raylib's")
A("// FILEIO trace messages (which embed the sandbox path) are queued instead of")
A("// printed; that keeps stdout deterministic.  The trace section then measures")
A("// the ring after exactly one logging operation.")
A("//")
A("// Build:")
A("//     l1pre raylib_test_callbacks.l1com raylib_test_callbacks.pre.l1com \\")
A("//         <l1vm-include-dir> <this-dir>")
A("//     l1com raylib_test_callbacks.pre.l1com")
A("// Run:")
A("//     l1vm raylib_test_callbacks.pre.l1obj -q")
A("//")
A("(:main jmp)")
A("(set int64 1 zero 0)")
A("#include <raylib.l1h>")
A("#include <raylib_test_macros.l1h>")
A("")

A("// ----- input strings -----")
for name, val in strings:
    A('(set string s %s "%s")' % (name, val))
A("")

A("// ----- byte buffers -----")
A('// "HELLO\\0" = 72 69 76 76 79 0 (payload for save_file_data)')
A("(set byte 16 cb_data 72 69 76 76 79 0 0 0)")
A("// zero buffer read as interleaved float64 pairs by stage_audio_data")
A("(set byte 128 aud_data %s)" % Z48)
A("(set byte 256 out1 %s)" % Z48)
A("(set byte 256 out_name %s)" % Z48)
A("(set byte 256 out_text %s)" % Z48)
A("(set byte 256 out_data %s)" % Z48)
A("")

A("// ----- labels -----")
for name, val in labels:
    A('(set string s %s "%s")' % (name, val))
A("")

A("// ----- pointers -----")
for pin, _ in pointers:
    A("(set int64 1 %s 0)" % pin)
A("")

A("// ----- scalars -----")
A("(set int64 1 one 1)")
A("(set int64 1 six 6)")
A("(set int64 1 res_i 0)")
A("")

A("(main func)")
A("    (zero :raylib_init !)")
A("    (:l1t_nop !)")
A("    (one :raylib_set_trace_log_callback !)")
A("")
for pin, var in pointers:
    A("    (%s %s pointer)" % (var, pin))
A("")
A("    // best-effort cleanup of a leftover from an earlier crashed run")
A("    (Pin_tracefile :raylib_file_remove !)")
A("")

def emit_int(label, call_lines):
    A("    (:l1t_nop !)")
    for cl in call_lines:
        A("    " + cl)
    A("    (res_i stpopi)")
    A("    (%s :l1t_print_s !)" % label)
    A("    (res_i :l1t_print_i !)")
    A("    (:l1t_print_n !)")

# --- trace log ring ---
A("    // ---- trace log ring ----")
A("    // exactly one logging operation (a real save) follows the install")
A("    (Pin_tracefile Pin_txt :raylib_save_file_text !)")
A("    (res_i stpopi)")
emit_int("lbl_trace_count", ["(zero :raylib_get_trace_log_count !)"])
emit_int("lbl_trace_level", ["(zero :raylib_get_trace_log_level !)"])
# exercise get_trace_log_message (content embeds the sandbox path -> not printed)
A("    (:l1t_nop !)")
A("    (zero Pin_out1 :raylib_get_trace_log_message !)")
A("    (:l1t_nop !)")
A("    (zero :raylib_clear_trace_log !)")
emit_int("lbl_trace_cleared", ["(zero :raylib_get_trace_log_count !)"])
A("")

# --- load file text callback ---
A("    // ---- load file text callback ----")
A("    (:l1t_nop !)")
A("    (one :raylib_set_load_file_text_callback !)")
emit_int("lbl_set_response", ["(Pin_staged :raylib_set_load_file_text_response !)"])
# load through the callback must return the staged text
A("    (:l1t_nop !)")
A("    (Pin_virt Pin_out1 :raylib_load_file_text !)")
A("    (lbl_load_cb :l1t_print_s !)")
A("    (Pin_out1 :l1t_print_p !)")
A("    (:l1t_print_n !)")
emit_int("lbl_load_req1", ["(Pin_out_name :raylib_get_load_file_text_request !)"])
emit_int("lbl_load_req2", ["(Pin_out_name :raylib_get_load_file_text_request !)"])
A("    (:l1t_nop !)")
A("    (zero :raylib_set_load_file_text_callback !)")
A("")

# --- save file text callback ---
A("    // ---- save file text callback ----")
A("    (:l1t_nop !)")
A("    (one :raylib_set_save_file_text_callback !)")
emit_int("lbl_save_text_cb", ["(Pin_virt2 Pin_captured :raylib_save_file_text !)"])
A("    (:l1t_nop !)")
A("    (Pin_out_name Pin_out_text :raylib_get_save_file_text_request !)")
A("    (res_i stpopi)")
A("    (lbl_save_text_req :l1t_print_s !)")
A("    (res_i :l1t_print_i !)")
A("    (:l1t_print_n !)")
A("    (lbl_save_text_cap :l1t_print_s !)")
A("    (Pin_out_text :l1t_print_p !)")
A("    (:l1t_print_n !)")
A("    (:l1t_nop !)")
A("    (zero :raylib_set_save_file_text_callback !)")
A("")

# --- save file data callback ---
A("    // ---- save file data callback ----")
A("    (:l1t_nop !)")
A("    (one :raylib_set_save_file_data_callback !)")
emit_int("lbl_save_data_cb", ["(Pin_virt3 Pin_cb_data six :raylib_save_file_data !)"])
A("    (:l1t_nop !)")
A("    (Pin_out_name Pin_out_data :raylib_get_save_file_data_request !)")
A("    (res_i stpopi)")
A("    (lbl_save_data_size :l1t_print_s !)")
A("    (res_i :l1t_print_i !)")
A("    (:l1t_print_n !)")
A("    (lbl_save_data_cap :l1t_print_s !)")
A("    (Pin_out_data :l1t_print_p !)")
A("    (:l1t_print_n !)")
A("    (:l1t_nop !)")
A("    (zero :raylib_set_save_file_data_callback !)")
A("")

# --- load file data request (no trigger) ---
A("    // ---- load file data request flag ----")
A("    // the module exports no LoadFileData trigger, so only the request flag")
A("    // (0 = nothing pending) is observable deterministically here")
A("    (:l1t_nop !)")
A("    (one :raylib_set_load_file_data_callback !)")
emit_int("lbl_load_data_req", ["(Pin_out_name :raylib_get_load_file_data_request !)"])
A("    (:l1t_nop !)")
A("    (zero :raylib_set_load_file_data_callback !)")
A("")

# --- audio sample stage ---
A("    // ---- audio sample stage ----")
A("    // nothing is played back, so the staged samples are not consumed")
emit_int("lbl_stage_acc", ["(Pin_aud_data six :raylib_stage_audio_data !)"])
emit_int("lbl_stage_cnt", ["(zero :raylib_get_audio_stage_count !)"])
A("")

A("    // cleanup")
A("    (:l1t_nop !)")
A("    (Pin_tracefile :raylib_file_remove !)")
A("    (zero :l1t_free_mod !)")
A("    (zero :l1t_exit !)")
A("(funcend)")

open(OUT, "w").write("\n".join(L) + "\n")
print("wrote", OUT, "lines:", len(L))
