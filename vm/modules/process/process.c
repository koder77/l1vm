/*
 * This file process.c is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (info@midnight-coding.de), 2017
 *
 * L1vm is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * L1vm is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with L1vm.  If not, see <http://www.gnu.org/licenses/>.
 */

// You have to create a new user "l1vm" with no "sudo" or "su" rights, to make this safe!

#include "../../../include/global.h"
#include "../../../include/stack.h"

// proto
S2 searchstr (U1 *str, U1 *srchstr, S2 start, S2 end, U1 case_sens);

S2 init_memory_bounds (struct data_info *data_info_orig, S8 data_info_ind_orig)
{
	return (0);
}

#if PROCESS_MODULE

#define COMMAND_STR_LEN 4097		// the command line for system (), with '\0'

// Build the command line for system () in out (out_size bytes) from the
// command of command_len characters.
// With PROCESS_L1VM_USER the command is handed to one shell that runs as user
// l1vm, as ONE single quoted argument: sudo -u l1vm sh -c -- '<command>'.
// (The "--" ends the options of sh: without it a command that starts with
// "-" or "+" would be read as one.)
// This needs a sudoers rule that lets the user of the VM run "sh" as l1vm
// without a password, for example:  vmuser ALL=(l1vm) NOPASSWD: /usr/bin/sh   (the path sudo finds "sh" at)
// A plain "sudo -u l1vm <command>" covers only the first command of the line:
// in "a; b", "a && b" or "a | b" the shell of system () runs b as the user of
// the VM. Inside single quotes the shell takes every character as it is, so
// only a single quote in the command needs care: it is written as '\''
// (end the quotes, an escaped quote, open them again).
// returns 0 if the command line fits, 1 if not: out is not usable then
static S2 build_command_str (U1 *out, S8 out_size, const U1 *command, S8 command_len)
{
	#if PROCESS_L1VM_USER
	const char *prefix = "sudo -u l1vm sh -c -- '";
	const char *quote = "'\\''";
	S8 prefix_len ALIGN = (S8) strlen (prefix);
	S8 i ALIGN;
	S8 pos ALIGN;

	if (prefix_len >= out_size)
	{
		return (1);
	}
	memcpy (out, prefix, prefix_len);
	pos = prefix_len;

	for (i = 0; i < command_len; i++)
	{
		if (command[i] == '\'')
		{
			// room for the 4 characters, the closing quote and '\0'
			if (pos + 4 + 2 > out_size)
			{
				return (1);
			}
			memcpy (out + pos, quote, 4);
			pos = pos + 4;
		}
		else
		{
			if (pos + 1 + 2 > out_size)
			{
				return (1);
			}
			out[pos] = command[i];
			pos++;
		}
	}
	if (pos + 2 > out_size)
	{
		return (1);
	}
	out[pos] = '\'';
	out[pos + 1] = '\0';
	return (0);
	#else
	if (command_len + 1 > out_size)
	{
		return (1);
	}
	memcpy (out, command, command_len);
	out[command_len] = '\0';
	return (0);
	#endif
}

U1 *run_shell (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 commandaddr ALIGN;
	S8 ret ALIGN;

	U1 command_str[COMMAND_STR_LEN];
	U1 *command;
	U1 *command_end;
	S8 command_len ALIGN = 0;

	if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: run_shell: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &commandaddr, sp, sp_top);
    if (sp == NULL)
    {
 	   // error
 	   printf ("ERROR: run_shell: ERROR: stack corrupt!\n");
 	   return (NULL);
    }

    // The command must end inside the first COMMAND_STR_LEN bytes: a longer
    // one can not fit into command_str. Look for the '\0' with a bounded search
    // before anything else reads the string. (strlen_safe () returns 0 for a
    // string that is longer than its limit: it reported an over-long command
    // as an empty one, and the copy below overran command_str.)
    command = &data[commandaddr];
    command_end = (U1 *) memchr (command, '\0', COMMAND_STR_LEN);
    if (command_end == NULL)
    {
        printf ("ERROR: run_shell: ERROR: command string overflow!\n");
        return (NULL);
    }
    command_len = command_end - command;

    if (searchstr (&data[commandaddr], (U1 *) "sudo", 0, 0, 0) >= 0)
    {
        // ERROR: "sudo" not allowed!

        printf ("run_shell: ERROR command contains sudo!\n");

        sp = stpushi (1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("run_shell: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    if (searchstr (&data[commandaddr], (U1 *) "su", 0, 0, 0) >= 0)
    {
        // ERROR: "su" not allowed!

        printf ("run_shell: ERROR command contains su!\n");

        sp = stpushi (1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("run_shell: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    // build command_str for linux
    if (build_command_str (command_str, COMMAND_STR_LEN, command, command_len) != 0)
    {
        printf ("ERROR: run_shell: ERROR: command string overflow!\n");
        return (NULL);
    }

    #if _WIN32
    ret = system ((const char *) &data[commandaddr]);
    if (ret == -1)
    {
        perror ("run_shell:\n");
    }
    #else
    ret = system ((const char *) command_str);
    if (ret == -1)
    {
        perror ("run_shell:\n");
    }
    else
    {
        // the exit status of the command. A shell that did not exit by itself
        // (killed by a signal) must not be reported as 0 = success: use the
        // value a shell gives for it, 128 + signal number.
        if (WIFEXITED (ret))
        {
            ret = WEXITSTATUS (ret);
        }
        else if (WIFSIGNALED (ret))
        {
            ret = 128 + WTERMSIG (ret);
        }
        else
        {
            ret = 1;
        }
    }
    #endif

    sp = stpushi (ret, sp, sp_bottom);
    if (sp == NULL)
    {
      // error
      printf ("run_shell: ERROR: stack corrupt!\n");
      return (NULL);
    }

    return (sp);
}

#else

U1 *run_shell (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// print error message!
	printf ("run_shell: process calling module switched off by default!\nSee 'include/settings.h' !!!\n");
	return (NULL);
}

#endif
