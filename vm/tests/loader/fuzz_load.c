/*
 * fuzz_load.c - libFuzzer harness for vm/load-object.c
 *
 * Each input is written to a file and loaded through load_object (), the same
 * way the VM loads a program, and then once more the way a code hot reload
 * does (load_code_only). Build with -DFUZZ_BZ3 to feed the input as a packed
 * "<name>.l1obj.bz3" file instead, which exercises bzip3_uncompress_file ()
 * and the RAM stream.
 *
 * After a successful load the harness checks, with its own code, what the VM
 * relies on: every variable lies inside the data memory, the code is a row of
 * complete instructions, every label is the start of one of them or the end of
 * the code, the rts guard is behind the code, and the table of instruction
 * starts the loader leaves for the VM is right. A violated check calls
 * abort (), which libFuzzer reports like a crash.
 *
 * The harness sets size limits of 1 MiB, as an operator does with
 * MAX_CODE_SIZE and MAX_DATA_SIZE. Without limits an input may ask for a
 * terabyte of code: the loader handles the refused allocation, but libFuzzer
 * counts it as out of memory and stops.
 *
 * clang -g -O1 -fsanitize=fuzzer,address,undefined fuzz_load.c ../../load-object.c \
 *   ../../../lib-func/string.c ../../../lib-func/code_datasize.c \
 *   ../../../lib-func/memory_bounds.c -o fuzz_load -lm -lbzip3
 * mkdir corpus && ./fuzz_load -max_len=8192 corpus/ <dir with seed files>
 * Seeds: the files mk_cases.py writes (accept/, reject/; for -DFUZZ_BZ3:
 * accept_packed/, reject_packed/).
 */
#include "../../../include/global.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include "../../../include/opcodes-types.h"

#define FUZZ_SIZE_LIMIT 1048576		// 1 MiB, see above

U1 *code = NULL;
U1 *data_global = NULL;
struct data_info data_info[MAXDATAINFO];
S8 data_info_ind ALIGN = -1;
S8 data_size ALIGN = 0;
S8 code_size ALIGN = 0;
S8 data_mem_size ALIGN = 0;
S8 stack_size ALIGN = STACKSIZE;
S8 max_code_size ALIGN = FUZZ_SIZE_LIMIT;
S8 max_data_size ALIGN = FUZZ_SIZE_LIMIT;
S8 max_cpu = 1;
U1 silent_run = 1;

S2 load_object (U1 *name, S2 load_code_only);

// the opcode table, defined in include/opcodes.h, which the loader includes
extern struct opcode opcode[];
extern U1 *code_insn_start;

static void reset (void)
{
	if (code) { free (code); code = NULL; }
	free (code_insn_start); code_insn_start = NULL;
	if (data_global) { free (data_global); data_global = NULL; }
	data_info_ind = -1; code_size = 0; data_size = 0; data_mem_size = 0;
}

// Walk the loaded code on our own: the loader's verify_code () is the code
// under test and can not be its own witness.
static void check_code (void)
{
	U1 *start;
	S8 i, pos, label;
	S4 j, pass;
	U1 op;

	if (code_size < 17 || code_size > FUZZ_SIZE_LIMIT) abort ();
	start = (U1 *) calloc (code_size + 1, 1);
	if (start == NULL) abort ();

	// pass 0 marks the instruction starts, pass 1 checks the labels
	for (pass = 0; pass < 2; pass++)
	{
		i = 16;
		while (i < code_size)
		{
			op = code[i];
			if (op >= MAXOPCODES) abort ();
			start[i] = 1;
			pos = i + 1;
			for (j = 0; j < opcode[op].args; j++)
			{
				if (opcode[op].type[j] == DATA || opcode[op].type[j] == DATA_OFFS || opcode[op].type[j] == LABEL)
				{
					if (pass == 1 && opcode[op].type[j] == LABEL)
					{
						memcpy (&label, &code[pos], sizeof (S8));
						if (label < 16 || label > code_size || start[label] == 0) abort ();
					}
					pos = pos + 8;
				}
				else
				{
					pos = pos + 1;
				}
			}
			i = pos;
		}
		// the last instruction ends exactly at the end of the code
		if (i != code_size) abort ();
		start[code_size] = 1;
	}
	// the table the loader leaves for the VM's run-time checks is the same
	if (code_insn_start == NULL || memcmp (code_insn_start, start, code_size + 1) != 0) abort ();
	free (start);

	// the rts opcodes behind the code
	for (i = 0; i < LOADER_CODE_GUARD; i++)
	{
		if (code[code_size + i] != RTS) abort ();
	}
}

int LLVMFuzzerTestOneInput (const uint8_t *d, size_t n)
{
	char name[64], file[96];
	FILE *f;
	S8 i;

	// one file per process: fork mode runs several fuzzers in one directory
	snprintf (name, sizeof (name), "fuzz-%i", (int) getpid ());
	#ifdef FUZZ_BZ3
	snprintf (file, sizeof (file), "%s.l1obj.bz3", name);
	#else
	snprintf (file, sizeof (file), "%s.l1obj", name);
	#endif
	// the current directory must be writable: without the file nothing would
	// be tested, and the run would still end as a clean one
	f = fopen (file, "wb");
	if (f == NULL || fwrite (d, 1, n, f) != n || fclose (f) != 0)
	{
		fprintf (stderr, "fuzz_load: can't write '%s' in the current directory!\n", file);
		abort ();
	}

	reset ();
	if (load_object ((U1 *) name, 0) == 0)
	{
		check_code ();
		if (data_mem_size < 0 || data_mem_size > FUZZ_SIZE_LIMIT || data_size < 0) abort ();
		for (i = 0; i <= data_info_ind; i++)
		{
			if (data_info[i].offset < 0 || data_info[i].end >= data_mem_size) abort ();
			if (data_info[i].end - data_info[i].offset + 1 != data_info[i].size) abort ();
		}
	}
	reset ();

	// the same file as a code hot reload reads it
	if (load_object ((U1 *) name, 1) == 0)
	{
		check_code ();
	}
	reset ();
	return (0);
}
