/*
 * run_shell_check.c - test driver for run_shell () in vm/modules/process
 *
 * Calls run_shell () the way the VM does: the address of the command string is
 * on the stack, the string is in the data memory. NOTHING IS EXECUTED: run.sh
 * compiles process.c with -Dsystem=l1vm_test_system, so the command line the
 * module builds arrives in the function below and is printed.
 *
 * Usage: run_shell_check <command>
 *        run_shell_check @<n>        command of n 'x' characters
 *        run_shell_check @q<n>       command of n single quotes
 *        run_shell_check @u<n>       n 'x' characters without a final '\0'
 * Prints "SYSTEM <length> [<command line>]" if system () was reached, then
 * "RET <n>" (the value run_shell () pushed on the stack) or "RET NULL".
 * The command does not start at address 0 of the data memory: a decoy string
 * stands in front of it, so a module that ignores the address is noticed.
 * L1VM_TEST_SYSTEM_RET sets the wait status the replaced system () returns.
 */
#include "../../../include/global.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

U1 *run_shell (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data);
// include/stack.h defines these functions; process.c already brings them in
U1 *stpushi (S8 data, U1 *sp, U1 *sp_bottom);
U1 *stpopi (U1 *data, U1 *sp, U1 *sp_top);

int l1vm_test_system (const char *command)
{
	printf ("SYSTEM %i [%s]\n", (int) strlen (command), command);
	if (getenv ("L1VM_TEST_SYSTEM_RET")) return (atoi (getenv ("L1VM_TEST_SYSTEM_RET")));
	return (0);
}

int main (int ac, char *av[])
{
	U1 stack[256];
	U1 *sp_bottom = stack;
	U1 *sp_top = stack + sizeof (stack) - 1;
	U1 *sp = sp_top;
	U1 *data;
	U1 *command;
	const char *decoy = "sudo decoy";		// 11 bytes with its '\0'
	S8 addr ALIGN = (S8) strlen (decoy) + 1;
	S8 n, ret ALIGN = -1;

	if (ac < 2) { printf ("usage: run_shell_check <command> | @<n> | @q<n> | @u<n>\n"); return (2); }

	if (av[1][0] == '@')
	{
		char fill = 'x';
		int terminated = 1;
		const char *num = av[1] + 1;

		if (*num == 'q') { fill = '\''; num++; }
		if (*num == 'u') { terminated = 0; num++; }
		n = atoll (num);
		// an unterminated string gets room behind it, so that the test shows
		// what run_shell () does with it and not where the buffer ends
		data = (U1 *) malloc (addr + (terminated ? n + 1 : n + 8192));
		if (data == NULL) return (2);
		command = data + addr;
		memset (command, fill, terminated ? n : n + 8192);
		if (terminated) command[n] = '\0';
	}
	else
	{
		data = (U1 *) malloc (addr + strlen (av[1]) + 1);
		if (data == NULL) return (2);
		command = data + addr;
		strcpy ((char *) command, av[1]);
	}
	memcpy (data, decoy, addr);

	sp = stpushi (addr, sp, sp_bottom);		// address of the command in data
	if (sp == NULL) return (2);

	sp = run_shell (sp, sp_top, sp_bottom, data);
	if (sp == NULL)
	{
		printf ("RET NULL\n");
		return (0);
	}
	if (stpopi ((U1 *) &ret, sp, sp_top) == NULL) return (2);
	printf ("RET %lli\n", ret);
	return (0);
}
