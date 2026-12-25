/*
 * embed_check.c - host program for the embedded VM (L1VM_EMBEDDED 1)
 *
 * Runs a program twice in the same process, with a cleanup after each run and
 * one more at the end, the way a host of the embedded VM does. Checks that the
 * second run loads and that the data size the VM reports never exceeds the
 * buffer it hands out. Prints "RUN <n> <return code>", "SIZE <n> ok|TOO BIG"
 * and, after the last cleanup, "AFTER ok|LEFT OVER".
 * Usage: embed_check <program> [second program]
 *
 * With a second program: runs the first one, then the second one WITHOUT a
 * cleanup in between. A host may do that, and a second program the loader
 * refuses must not leave sizes behind that belong to no buffer: the cleanup
 * after the refusal clears code and data by these sizes.
 */
#include <stdio.h>
#include <stdlib.h>

int l1vm_run_program (char *program_name, int ac, char *av[]);
long long int l1vm_get_global_data_size (void);
unsigned char *l1vm_get_global_data (void);
void l1vm_cleanup (void);

// size of the buffer behind l1vm_get_global_data (), from the VM
extern long long int data_mem_size;
// the table of instruction starts: freed with the code. Weak, so that this
// host also links against a VM that has no such table yet.
extern unsigned char *code_insn_start __attribute__ ((weak));

int main (int ac, char *av[])
{
	char *args[2] = { "l1vm", "-q" };
	int run, ret;
	long long int size;

	if (ac < 2) { printf ("usage: embed_check <program> [second program]\n"); return (2); }

	if (ac > 2)
	{
		ret = l1vm_run_program (av[1], 2, args);
		printf ("RUN 1 %i\n", ret);
		fflush (stdout);
		ret = l1vm_run_program (av[2], 2, args);		// exits if the load fails
		printf ("RUN 2 %i\n", ret);
		l1vm_cleanup ();
		printf ("DONE\n");
		return (0);
	}

	for (run = 1; run <= 2; run++)
	{
		ret = l1vm_run_program (av[1], 2, args);
		printf ("RUN %i %i\n", run, ret);

		size = l1vm_get_global_data_size ();
		printf ("SIZE %i %s\n", run, (size >= 0 && size <= data_mem_size && l1vm_get_global_data () != NULL) ? "ok" : "TOO BIG");
		l1vm_cleanup ();
	}
	// a second cleanup must find nothing left to free
	l1vm_cleanup ();
	// and after it nothing of the program is left: no data, no size, no table
	printf ("AFTER %s\n", (l1vm_get_global_data () == NULL && l1vm_get_global_data_size () == 0 && (&code_insn_start == NULL || code_insn_start == NULL)) ? "ok" : "LEFT OVER");
	printf ("DONE\n");
	return (0);
}
