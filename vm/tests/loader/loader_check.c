/*
 * loader_check.c - test driver for vm/load-object.c
 *
 * Loads ONE object file through load_object () and prints "LOAD <ret>".
 * On success it also prints a checksum over the loaded code, data and
 * data_info table, so two loader builds can be compared for identical results
 * on valid programs. It links the loader alone: the globals the loader expects
 * from vm/main.c are defined here. Build it with -fsanitize=address,undefined;
 * a sanitizer report is a test failure (see run.sh).
 *
 * Environment:
 *   L1VM_TEST_MAX_CODE, L1VM_TEST_MAX_DATA  size limits, as MAX_CODE_SIZE and
 *                                           MAX_DATA_SIZE in settings.h set them
 *   L1VM_TEST_CODE_ONLY=1   load as the code hot reload does (load_code_only)
 *   L1VM_TEST_TWICE=1       load the object a second time in the same process,
 *                           as the embedded VM does, and print "LOAD2 <ret>"
 *   L1VM_TEST_STACK         stack size, as the -S option sets it
 *   L1VM_TEST_CPU           number of CPU cores, as the -C option sets it
 */
#include "../../../include/global.h"
#include <stdio.h>
#include <stdlib.h>

U1 *code = NULL;
U1 *data_global = NULL;
struct data_info data_info[MAXDATAINFO];
S8 data_info_ind ALIGN = -1;
S8 data_size ALIGN = 0;
S8 code_size ALIGN = 0;
S8 data_mem_size ALIGN = 0;
S8 stack_size ALIGN = STACKSIZE;
S8 max_code_size ALIGN = 0;
S8 max_data_size ALIGN = 0;
S8 max_cpu = 1;
U1 silent_run = 1;

S2 load_object (U1 *name, S2 load_code_only);

static unsigned long long fnv (unsigned long long h, const U1 *p, S8 n)
{
	S8 i;
	for (i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
	return (h);
}

// everything load_object () hands to the VM
static unsigned long long checksum (void)
{
	S8 i;
	unsigned long long h = 1469598103934665603ULL;

	h = fnv (h, code, code_size);
	h = fnv (h, data_global, data_mem_size);
	for (i = 0; i <= data_info_ind; i++)
	{
		h = fnv (h, (U1 *) &data_info[i].offset, sizeof (S8));
		h = fnv (h, (U1 *) &data_info[i].size, sizeof (S8));
		h = fnv (h, (U1 *) &data_info[i].end, sizeof (S8));
		h = fnv (h, (U1 *) &data_info[i].type_size, sizeof (S8));
		h = fnv (h, &data_info[i].type, 1);
	}
	return (h);
}

int main (int ac, char *av[])
{
	S2 ret;
	S2 code_only = 0;
	unsigned long long h = 0;

	if (ac < 2) { printf ("usage: loader_check <object name without .l1obj>\n"); return (2); }

	// size limits as an operator sets them with MAX_CODE_SIZE / MAX_DATA_SIZE
	if (getenv ("L1VM_TEST_MAX_CODE")) max_code_size = atoll (getenv ("L1VM_TEST_MAX_CODE"));
	if (getenv ("L1VM_TEST_MAX_DATA")) max_data_size = atoll (getenv ("L1VM_TEST_MAX_DATA"));

	if (getenv ("L1VM_TEST_STACK")) stack_size = atoll (getenv ("L1VM_TEST_STACK"));
	if (getenv ("L1VM_TEST_CPU")) max_cpu = atoll (getenv ("L1VM_TEST_CPU"));
	if (getenv ("L1VM_TEST_CODE_ONLY")) code_only = 1;

	ret = load_object ((U1 *) av[1], code_only);
	printf ("LOAD %i\n", ret);
	if (ret == 0 && code_only == 0)
	{
		h = checksum ();
		printf ("SUM %llx code_size %lli data_mem_size %lli data_size %lli vars %lli\n", h, code_size, data_mem_size, data_size, data_info_ind + 1);
	}

	if (getenv ("L1VM_TEST_TWICE"))
	{
		free (code); code = NULL;
		free (data_global); data_global = NULL;

		ret = load_object ((U1 *) av[1], 0);
		printf ("LOAD2 %i\n", ret);
		if (ret == 0)
		{
			// the second load must give exactly what the first one gave
			printf ("SUM2 %s\n", checksum () == h ? "same" : "DIFFERENT");
		}
	}
	return (0);
}
