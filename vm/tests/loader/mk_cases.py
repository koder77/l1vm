#!/usr/bin/env python3
"""mk_cases.py - generate object files for the loader tests.

Usage: mk_cases.py <out dir>

Writes one directory per group and <out>/expect.tsv, which run.sh reads:

  group <TAB> name <TAB> expected result <TAB> text the output must contain

  reject         load_object () must return 1 with the given error message
  accept         load_object () must return 0
  reject_packed  the same for <name>.l1obj.bz3
  accept_packed
  exec           the VM runs the program; expected result is its exit code,
                 or "-" if only the message counts
  limit          helper files for the checks with size limits in run.sh

Every reject case is a complete, loadable object file with ONE field changed,
and run.sh checks the error message, so a case can only pass if the loader
refuses it for the reason its name states. Where a case needs a file that can
not be complete (a variable of 2^40 bytes), the message still tells the checks
apart.

Object file layout (all quadwords big-endian):
  header, code_size, opcodes..., "info", {type, size}..., "data", data_size, data
code_size counts the 16 header bytes: the first opcode sits at offset 16.
"""
import os, struct, sys

HDR = struct.pack('>Q', 0xC0DEBABE00002019)
q = lambda n: struct.pack('>q', n)
BYTE, WORD, DWORD, QWORD, DOUBLE = 8, 9, 10, 11, 12
PUSHB, JMP, JMPI, LOADA, INTR0, INTR1 = 0, 38, 39, 46, 48, 49
INCLSIJMPI, DECGRIJMPI, MOVI, LOADL, JMPA, JSR, JSRA, RTS, LOAD = 50, 51, 52, 54, 55, 56, 57, 58, 59

rts = bytes([RTS])
movi = bytes([MOVI, 1, 2])                          # 3 bytes
exit0 = bytes([INTR0, 255, 0, 0, 0])                # exit with the value of register 0 (= 0)

def obj(code, vars_=(), data=b'', code_size=None, data_size=None):
    """vars_: list of (type, size-in-bytes)."""
    cs = 16 + len(code) if code_size is None else code_size
    out = HDR + q(cs) + code + b'info'
    for t, s in vars_:
        out += bytes([t]) + q(s)
    return out + b'data' + q(len(data) if data_size is None else data_size) + data

def loada(addr, reg):
    """load the quadword variable at data address addr into a register"""
    return bytes([LOADA]) + q(addr) + q(0) + bytes([reg])

def load(addr, reg):
    """load the data address addr itself into a register"""
    return bytes([LOAD]) + q(addr) + q(0) + bytes([reg])

# --- bzip3 frame, as the loader reads it: "BZ3v1", block size, then per block
#     compressed size, original size, data. All sizes little-endian 32 bit.
le = lambda n: struct.pack('<I', n & 0xffffffff)
BS = 65 * 1024

def crc32c(data):
    """the checksum libbz3 stores in a block: CRC-32C, start value 1, not inverted"""
    crc = 1
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return crc

def stored(data):
    """one bzip3 block that holds up to 63 bytes verbatim: crc, index -1, data"""
    assert len(data) < 64
    return le(crc32c(data)) + le(0xffffffff) + data

def frame(blocks, block_size=BS):
    """blocks: list of (block bytes, original size)"""
    out = b'BZ3v1' + le(block_size)
    for blk, orig in blocks:
        out += le(len(blk)) + le(orig) + blk
    return out

def main(out):
    R, A, P, PA, E, X, L, S = {}, {}, {}, {}, {}, {}, {}, {}
    ok = obj(rts)                                   # the smallest valid program: 33 bytes

    # ---------------------------------------------------------------- header
    R['header_wrong_magic'] = (b'\0' + ok[1:], 'wrong header')
    R['header_truncated'] = (ok[:5], "can't load header")
    # --------------------------------------------------------- code size field
    R['codesize_1'] = (obj(rts, code_size=1), 'illegal code_size')
    R['codesize_16'] = (obj(rts, code_size=16), 'illegal code_size')
    R['codesize_negative'] = (obj(rts, code_size=-5), 'illegal code_size')
    R['codesize_over_bound'] = (obj(rts, code_size=(1 << 40) + 1), 'illegal code_size')
    # ---------------------- an instruction does not fit into the code buffer
    R['instr_straddles_end_reg'] = (obj(bytes([PUSHB, 0, 0, 0]), code_size=16 + 2), 'code buffer overflow (reg arg)')
    R['instr_straddles_end_quad'] = (obj(bytes([JMP]) + q(16), code_size=16 + 5), 'code buffer overflow (quadword arg)')
    R['instr_straddles_end_all'] = (obj(exit0, code_size=16 + 3), 'code buffer overflow (all arg)')
    R['opcode_61'] = (obj(bytes([61])), 'illegal opcode')
    R['opcode_255'] = (obj(bytes([255])), 'illegal opcode')
    # -------- labels: must be the start of an instruction, or the end of code
    bad = 'not the start of an instruction'
    R['jmp_label_over_bound'] = (obj(bytes([JMP]) + q(1 << 40) + rts), bad)
    R['jmp_label_negative'] = (obj(bytes([JMP]) + q(-16) + rts), bad)
    R['jmp_label_min_s8'] = (obj(bytes([JMP]) + q(-(1 << 63)) + rts), bad)
    R['jmp_label_below_code'] = (obj(bytes([JMP]) + q(15) + rts), bad)
    R['jmp_label_mid_instruction'] = (obj(bytes([JMP]) + q(18) + rts), bad)
    R['jmp_label_behind_end'] = (obj(bytes([JMP]) + q(27) + rts), bad)          # code_size is 26
    R['jmpi_label_over_bound'] = (obj(bytes([JMPI, 1]) + q(1 << 40) + rts), bad)
    R['jmpi_label_mid_instruction'] = (obj(bytes([JMPI, 1]) + q(17) + rts), bad)
    R['jsr_label_mid_instruction'] = (obj(bytes([JSR]) + q(20) + rts), bad)
    R['inclsijmpi_label_over_bound'] = (obj(bytes([INCLSIJMPI, 1, 2]) + q(1 << 40) + rts), bad)
    R['inclsijmpi_label_mid_instruction'] = (obj(bytes([INCLSIJMPI, 1, 2]) + q(18) + rts), bad)
    R['decgrijmpi_label_over_bound'] = (obj(bytes([DECGRIJMPI, 1, 2]) + q(1 << 40) + rts), bad)
    R['decgrijmpi_label_mid_instruction'] = (obj(bytes([DECGRIJMPI, 1, 2]) + q(18) + rts), bad)
    R['loadl_label_over_bound'] = (obj(bytes([LOADL]) + q(1 << 40) + bytes([1]) + rts), bad)
    R['loadl_label_mid_instruction'] = (obj(bytes([LOADL]) + q(17) + bytes([1]) + rts), bad)
    # a label into the arguments of an instruction with DATA and with ALL arguments
    R['jmp_label_inside_loada'] = (obj(bytes([JMP]) + q(30) + loada(0, 1) + rts, [(QWORD, 8)], bytes(8)), bad)
    R['jmp_label_inside_intr0'] = (obj(bytes([JMP]) + q(27) + exit0 + rts), bad)
    # --------------------------------------------------------- data info table
    R['datainfo_size_over_bound'] = (obj(rts, [(BYTE, (1 << 40) + 1)]), 'illegal data info size')
    R['datainfo_sum_over_bound'] = (obj(rts, [(BYTE, 1 << 40), (BYTE, 1 << 40)]), 'illegal data info size')
    R['datainfo_sum_overflows_s8'] = (obj(rts, [(BYTE, (1 << 63) - 1)] * 2), 'illegal data info size')
    R['datainfo_negative_size'] = (obj(rts, [(BYTE, -8)]), 'illegal data info size')
    R['datainfo_too_many'] = (obj(rts, [(BYTE, 1)] * 8193, bytes(8193)), 'too many data info entries')
    R['datainfo_type_unknown_7'] = (obj(rts, [(7, 8)], bytes(8)), 'illegal data info type')
    R['datainfo_type_string_13'] = (obj(rts, [(13, 8)], bytes(8)), 'illegal data info type')
    R['datainfo_type_const_14'] = (obj(rts, [(14, 8)], bytes(8)), 'illegal data info type')
    R['datainfo_type_200'] = (obj(rts, [(200, 8)], bytes(8)), 'illegal data info type')
    R['datainfo_qword_size_5'] = (obj(rts, [(QWORD, 5)], bytes(5)), 'not a multiple of the type size')
    R['datainfo_dword_size_6'] = (obj(rts, [(DWORD, 6)], bytes(6)), 'not a multiple of the type size')
    R['datainfo_word_size_3'] = (obj(rts, [(WORD, 3)], bytes(3)), 'not a multiple of the type size')
    # ------------------------------------------------------------ data section
    R['data_truncated'] = (obj(rts, [(QWORD, 16)], bytes(8), data_size=16), "can't load data: QUADWORD")
    R['datasize_negative'] = (obj(rts, [(QWORD, 8)], bytes(8), data_size=-1), 'illegal data_size')
    R['datasize_over_bound'] = (obj(rts, [(QWORD, 8)], bytes(8), data_size=1 << 50), 'illegal data_size')

    # ---------------------------------------------------------------- must load
    A['min_rts'] = ok
    A['no_final_rts'] = obj(movi)                   # runs off the end: exec/no_final_rts
    A['jmp_to_next'] = obj(bytes([JMP]) + q(25) + rts)
    A['jmp_to_end_of_code'] = obj(bytes([JMP]) + q(26) + rts)                   # label == code_size
    A['loadl_to_end_of_code'] = obj(bytes([LOADL]) + q(27) + bytes([1]) + rts)
    A['decgrijmpi_to_start'] = obj(bytes([DECGRIJMPI, 1, 2]) + q(16) + rts)
    A['jmp_over_loada_and_intr0'] = obj(bytes([JMP]) + q(48) + loada(0, 1) + exit0 + rts, [(QWORD, 8)], bytes(8))
    A['vars_all_types'] = obj(rts, [(BYTE, 3), (WORD, 4), (DWORD, 8), (QWORD, 16), (DOUBLE, 8)], bytes(range(39)))
    A['var_size_zero'] = obj(rts, [(BYTE, 0), (QWORD, 8)], bytes(8))
    A['datainfo_8192_entries'] = obj(rts, [(BYTE, 1)] * 8192, bytes(8192))
    A['datasize_larger_than_vars'] = obj(rts, [(QWORD, 8)], bytes(24))          # as the assembler writes it

    # ------------------------------------------------------------ packed objects
    blk = stored(ok)
    good = frame([(blk, len(ok))])
    PA['packed_stored_min'] = good
    PA['packed_two_stored_blocks'] = frame([(stored(ok[:20]), 20), (stored(ok[20:]), len(ok) - 20)])
    PA['packed_block_size_511_mib'] = frame([(blk, len(ok))], 511 * 1024 * 1024)
    # sizes between the old bound (the block size the header names) and the
    # real one: a block larger than the block size, and a compressed form
    # larger than bz3_bound () of its original size
    P['packed_origsize_over_block_size'] = (frame([(blk, 70000)], 65 * 1024), 'invalid block sizes')
    big = stored(b'x' * 60)
    P['packed_compsize_over_bound'] = (frame([(big, 1)]), 'invalid block sizes')
    P['packed_bad_signature'] = (b'BZ2v1' + good[5:], 'no bzip3 signature')
    P['packed_too_short'] = (good[:9], 'file to small')
    P['packed_blocksize_high_bit'] = (frame([(blk, len(ok))], 0xff000000), 'invalid bzip3 block size')
    P['packed_blocksize_too_small'] = (frame([(blk, len(ok))], 16), 'invalid bzip3 block size')
    P['packed_blocksize_over_511_mib'] = (frame([(blk, len(ok))], 511 * 1024 * 1024 + 1), 'invalid bzip3 block size')
    P['packed_compsize_high_bit'] = (good[:9] + le(0x80000000 | len(blk)) + good[13:], 'invalid block sizes')
    P['packed_origsize_high_bit'] = (good[:13] + le(0xffffffff) + good[17:], 'invalid block sizes')
    P['packed_block_longer_than_file'] = (good[:9] + le(len(blk) + 1) + good[13:], 'truncated block data')
    P['packed_header_truncated'] = (good + bytes(3), 'truncated block header')
    P['packed_crc_wrong'] = (good[:17] + le(0) + good[21:], "can't decode block")
    P['packed_origsize_differs'] = (good[:13] + le(len(ok) - 1) + good[17:], "can't decode block")
    P['packed_garbage_block'] = (frame([(bytes(range(64)), 64)]), "can't decode block")
    P['packed_claims_3_tib'] = (frame([(b'', 500 * 1024 * 1024)] * 6500, 511 * 1024 * 1024), 'uncompressed size too big')
    # A block of 25 bytes that says "100 bytes of output", but whose inner
    # header claims 128 MiB (LZP, model 2) or 128 MiB (RLE, model 4) of work.
    # Must be refused without decoding, with and without size limits (run.sh
    # runs them a second time with limits).
    for name, model in (('lzp', 2), ('rle', 4)):
        inner = le(0) + le(0) + bytes([model]) + le(128 * 1024 * 1024) + bytes(12)
        P['packed_inner_%s_size_128_mib' % name] = (frame([(inner, 100)], 511 * 1024 * 1024), "can't decode block")

    # ----------------------------------------------------- checks with limits
    # found by the fuzzer: 33 bytes that claim 128 MiB of output
    L['packed_bomb_33_bytes.l1obj.bz3'] = bytes.fromhex('425a33763100040108100000000000000800425a33763100040108000000000000')
    # 3 MiB of data behind one instruction: a code hot reload ignores the data
    L['big_data.l1obj'] = obj(rts, [(BYTE, 3 * 1024 * 1024)], bytes(3 * 1024 * 1024))

    # ------------------------------------------- programs the VM really runs
    under = 'RTS on an empty jumpstack'
    E['no_final_rts'] = (obj(movi), '-', under)
    E['jmp_to_end_of_code'] = (obj(bytes([JMP]) + q(25)), '-', under)
    E['jsr_to_end_of_code_returns'] = (obj(bytes([JSR]) + q(30) + exit0), '0', '')
    E['jsr_as_last_instruction'] = (obj(bytes([JSR]) + q(16 + 9 + 5) + exit0 + bytes([JSR]) + q(16 + 9)), '0', '')
    # code hot reload (interrupt 1, 15) of a file the loader refuses: the VM
    # must report it and end, not touch the code buffer it has already freed
    def reload(target):
        name = target.encode() + b'\0'
        return obj(load(0, 1) + bytes([INTR1, 15, 1, 0, 0]) + exit0, [(BYTE, len(name))], name)
    X['t_codesize_5'] = obj(rts, code_size=5)
    X['t_codesize_negative'] = obj(rts, code_size=-5)
    X['t_codesize_over_bound'] = obj(rts, code_size=(1 << 40) + 1)
    X['t_bad_label'] = obj(bytes([JMP]) + q(18) + rts)
    X['t_exit'] = obj(exit0)
    for t in ('t_codesize_5', 't_codesize_negative', 't_codesize_over_bound', 't_bad_label', 't_missing'):
        E['reload_' + t[2:]] = (reload(t), '-', 'error loading bytecode')
    E['reload_valid'] = (reload('t_exit'), '0', '')
    # A jump target the program computes at run time: jmpa and jsra take it
    # from a register, a new thread (interrupt 1, 0) starts at it. The loader
    # can not see these; the VM must refuse a target that is not the start of
    # an instruction. Layout: loada 16..33, jmpa/jsra 34..35, rts 36, exit 37..41.
    # The rts behind the jump is reached only if the jump does nothing: it then
    # stops the VM with an error message, which a case that expects 0 must not show.
    def jump(op, target):
        return obj(loada(0, 1) + bytes([op, 1]) + rts + exit0, [(QWORD, 8)], q(target))
    for name, op in (('jmpa', JMPA), ('jsra', JSRA)):
        E[name + '_to_instruction'] = (jump(op, 37), '0', '')
        for what, target in (('mid_instruction', 20), ('inside_exit', 39), ('below_code', 8), ('end_of_code', 42),
                             ('over_bound', 1 << 40), ('negative', -4096)):
            E['%s_%s' % (name, what)] = (jump(op, target), '-', 'illegal label')
    # Layout: loada 16..33, start thread 34..38, join 39..43, exit 44..48,
    # thread code: exit 49..53.
    def thread(target):
        return obj(loada(0, 1) + bytes([INTR1, 0, 1, 0, 0]) + bytes([INTR1, 1, 0, 0, 0]) + exit0 + exit0, [(QWORD, 8)], q(target))
    E['thread_start_at_instruction'] = (thread(49), '0', '')
    for what, target in (('mid_instruction', 20), ('inside_exit', 51), ('below_code', 8), ('end_of_code', 54),
                         ('over_bound', 1 << 30), ('negative', -4096)):
        E['thread_start_' + what] = (thread(target), '-', 'illegal start address')
    # L1VMS only: start of a virtual CPU (interrupt 1, 19) at a register value.
    # loada 16..33, interrupt 34..38, exit 39..43, exit 44..48.
    def vcpu(target):
        return obj(loada(0, 1) + bytes([INTR1, 19, 1, 0, 0]) + exit0 + exit0, [(QWORD, 8)], q(target))
    S['vcpu_start_at_instruction'] = (vcpu(44), '0', '')
    for what, target in (('mid_instruction', 20), ('inside_exit', 46), ('below_code', 8), ('end_of_code', 49),
                         ('over_bound', 1 << 30), ('negative', -4096)):
        S['vcpu_start_' + what] = (vcpu(target), '-', 'illegal start address')
    # for embed_check.c: a program with a variable that ends at once. Its
    # data_size field claims 1 GiB, far more than the data buffer holds.
    X['p_embedded'] = obj(exit0, [(QWORD, 8)], bytes(8), data_size=1 << 30)

    n = 0
    lines = []
    for group, cases, ext in (('reject', R, '.l1obj'), ('reject_packed', P, '.l1obj.bz3')):
        os.makedirs(os.path.join(out, group), exist_ok=True)
        for name, (blob, msg) in cases.items():
            open(os.path.join(out, group, name + ext), 'wb').write(blob)
            lines.append('%s\t%s\t1\t%s' % (group, name, msg)); n += 1
    for group, cases, ext in (('accept', A, '.l1obj'), ('accept_packed', PA, '.l1obj.bz3')):
        os.makedirs(os.path.join(out, group), exist_ok=True)
        for name, blob in cases.items():
            open(os.path.join(out, group, name + ext), 'wb').write(blob)
            lines.append('%s\t%s\t0\t' % (group, name)); n += 1
    os.makedirs(os.path.join(out, 'exec'), exist_ok=True)
    for name, (blob, rc, msg) in E.items():
        open(os.path.join(out, 'exec', name + '.l1obj'), 'wb').write(blob)
        lines.append('exec\t%s\t%s\t%s' % (name, rc, msg)); n += 1
    for name, (blob, rc, msg) in S.items():
        open(os.path.join(out, 'exec', name + '.l1obj'), 'wb').write(blob)
        lines.append('exec_sched\t%s\t%s\t%s' % (name, rc, msg)); n += 1
    for name, blob in X.items():
        open(os.path.join(out, 'exec', name + '.l1obj'), 'wb').write(blob)
    os.makedirs(os.path.join(out, 'limit'), exist_ok=True)
    for name, blob in L.items():
        open(os.path.join(out, 'limit', name), 'wb').write(blob)
    open(os.path.join(out, 'expect.tsv'), 'w').write('\n'.join(lines) + '\n')
    print('wrote %d cases to %s' % (n, out))

if __name__ == '__main__':
    main(sys.argv[1])
