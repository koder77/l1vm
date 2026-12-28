/*
 * This file string.c is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (info@midnight-coding.de), 2018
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

// memory_bounds turned off, for experimental macOS build
// maybe fixed later!

#include "../../../include/global.h"
#include "../../../include/stack.h"

// for regular expression function
#include <regex.h>

// sort string array
#define EQUAL               0
#define ASCENDING           0
#define DESCENDING          1

// Windows MSYS2 fix for false positive bounds error:
#if _WIN32
#undef BOUNDSCHECK
#define BOUNDSCHECK 0
#endif

// protos
S2 memory_bounds (S8 start, S8 offset_access);

struct data_info data_info[MAXDATAINFO];
S8 data_info_ind;

S2 init_memory_bounds (struct data_info *data_info_orig, S8 data_info_ind_orig)
{
	if (data_info_orig == NULL || data_info_ind_orig <= 0)
	{
		data_info_ind = 0;
		return (-1);
	}

	if (data_info_ind_orig > MAXDATAINFO)
	{
		data_info_ind_orig = MAXDATAINFO;
	}

	memcpy (data_info, data_info_orig, (size_t) data_info_ind_orig * sizeof (struct data_info));
	data_info_ind = data_info_ind_orig;

	return (0);
}

size_t strlen_safe (const char *str, S8 maxlen)
{
	 S8 ALIGN i = 0;

	 while (1)
	 {
		if (str[i] != '\0')
		{
			i++;
		}
		else
		{
			return (i);
		}

		// if maxlen < 0, then don't check for length overflow!
		if (maxlen > 0)
		{
			if (i >= maxlen)
			{
				return (0);
			}
		}
	}
}

// get/set env functions -------------------------------
U1 *get_env (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strdestaddr ALIGN;
	S8 envnameaddr ALIGN;
	S8 offset ALIGN;
	char *rptr;

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("get_env: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &envnameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("get_env: ERROR: stack corrupt!\n");
		return (NULL);
	}

	rptr = getenv ((const char *) &data[envnameaddr]);
	if (rptr != NULL)
	{
		offset = strlen_safe (rptr, STRINGMOD_MAXSTRLEN);

		#if BOUNDSCHECK 
		if (memory_bounds (strdestaddr, offset) != 0)
		{
			printf ("get_env: ERROR: dest string overflow!\n");
			return (NULL);
		}
		#endif

		strcpy ((char *) &data[strdestaddr], getenv ((const char *) &data[envnameaddr]));
	}
	else 
	{
		strcpy ((char *) &data[strdestaddr], "");
	}
	return (sp);
}

U1 *set_env (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strvalueaddr ALIGN;
	S8 envnameaddr ALIGN;
	S8 ret ALIGN;

	U1 win_env[MAXSTRLEN];
	S8 env_len ALIGN;
	S8 value_len ALIGN;

	sp = stpopi ((U1 *) &strvalueaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("set_env: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &envnameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("set_env: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// sane check:
	if (strcmp ((const char *) &data[envnameaddr], "L1VM_ROOT") == 0)
	{
		printf ("set_env: error setting 'L1VM_ROOT' is not allowed!\n");
		return (NULL);
	}

	// set env overwrite old env value
	#if __linux__
	ret = setenv ((const char *) &data[envnameaddr], (const char *) &data[strvalueaddr], 1);
	#endif

	#if _WIN32
	env_len = strlen_safe ((const char *) &data[envnameaddr], STRINGMOD_MAXSTRLEN);
	value_len = strlen_safe ((const char *) &data[strvalueaddr], STRINGMOD_MAXSTRLEN);

	if (env_len + value_len + 1 >= STRINGMOD_MAXSTRLEN)
	{
		// ERROR string overflow
		printf ("set_env: ERROR: env string overflow!\n");
		return (NULL);
	}

	strcpy ((char *) win_env, (const char *) &data[envnameaddr]);
	strcat ((char *) win_env, "=");
	strcat ((char *) win_env, (const char *) &data[strvalueaddr]);

	ret = _putenv ((const char *) win_env);
	#endif

	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("set_env: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
}


// string functions ------------------------------------

U1 *string_len (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 slen ALIGN;
	S8 straddr ALIGN;

	sp = stpopi ((U1 *) &straddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_len: ERROR: stack corrupt!\n");
		return (NULL);
	}

	slen = strlen_safe ((const char *) &data[straddr], STRINGMOD_MAXSTRLEN);

	sp = stpushi (slen, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_len: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
}

U1 *string_copy (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 offset ALIGN;

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_copy: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_copy: ERROR: stack corrupt!\n");
		return (NULL);
	}

	offset = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);

	#if BOUNDSCHECK 
	if (memory_bounds (strdestaddr, offset) != 0)
	{
		printf ("string_copy: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	strcpy ((char *) &data[strdestaddr], (const char *) &data[strsourceaddr]);
	return (sp);
}

U1 *string_cat (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 offset_src ALIGN;
	S8 offset_dst ALIGN;

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_cat: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_cat: ERROR: stack corrupt!\n");
		return (NULL);
	}

	offset_src = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);
	offset_dst = strlen_safe ((const char *) &data[strdestaddr], STRINGMOD_MAXSTRLEN);

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, offset_src + offset_dst) != 0)
	{
		printf ("string_cat: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	strcat ((char *) &data[strdestaddr], (const char *) &data[strsourceaddr]);
	return (sp);
}

U1 *string_int64_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 num ALIGN;
	S8 strdestaddr ALIGN;
	S8 str_len ALIGN;

	sp = stpopi ((U1 *) &str_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_int64_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_int64_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &num, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_int64_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, str_len) != 0)
	{
		printf ("string_int64_to_string: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	if (snprintf ((char *) &data[strdestaddr], str_len, "%lli", num) <= 0)
	{
		printf ("string_int64_to_string: ERROR: conversion failed!\n");
		return (NULL);
	}

	return (sp);
}

U1 *string_byte_to_hexstring (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	U1 num;
	S8 strdestaddr ALIGN;
	S8 str_len ALIGN;

	sp = stpopi ((U1 *) &str_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_byte_to_hexstring: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_byte_to_hexstring: ERROR: stack corrupt!\n");
		return (NULL);
	}

	//sp = stpopb ((U1 *) &num, sp, sp_top);
	sp = stpopi ((U1 *) &num, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_byte_to_hexstring: ERROR: stack corrupt!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, str_len) != 0)
	{
		printf ("string_byte_to_hexstring: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	if (snprintf ((char *) &data[strdestaddr], str_len, "%02x", num) <= 0)
	{
		printf ("string_byte_to_hexstring: ERROR: conversion failed!\n");
		return (NULL);
	}

	return (sp);
}

U1 *string_double_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strdestaddr ALIGN;
	S8 str_len ALIGN;
	F8 num ALIGN;

	sp = stpopi ((U1 *) &str_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_double_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_double_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopd ((U1 *) &num, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_double_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, str_len) != 0)
	{
		printf ("string_double_to_string: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	if (snprintf ((char *) &data[strdestaddr], str_len, "%.10lf", num) <= 0)
	{
		printf ("string_double_to_string: ERROR: conversion failed!\n");
		return (NULL);
	}

	return (sp);
}

U1 *string_bytenum_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strdestaddr ALIGN;
	U1 num;

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_bytenum_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// sp = stpopb ((U1 *) &num, sp, sp_top);
	sp = stpopi ((U1 *) &num, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_bytenum_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, 1) != 0)
	{
		printf ("string_bytenum_to_string: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	data[strdestaddr] = num;
	data[strdestaddr + 1] = '\0';

	return (sp);
}

U1 *string_byte_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strdestaddr ALIGN;
	U1 num;

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_byte_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// sp = stpopb ((U1 *) &num, sp, sp_top);
	sp = stpopb ((U1 *) &num, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_byte_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, 1) != 0)
	{
		printf ("string_byte_to_string: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	data[strdestaddr] = num;
	data[strdestaddr + 1] = '\0';

	return (sp);
}


// string array functions
U1 *string_string_to_array (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// args: sourceaddr, destaddr, index, stringlen, arraysize
	S8 strdestaddr ALIGN;
	S8 strsrcaddr ALIGN;
	S8 index ALIGN;
	S8 array_size ALIGN;
	S8 string_len ALIGN;
	S8 index_real ALIGN;
	S8 string_len_src ALIGN;

	sp = stpopi ((U1 *) &array_size, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &string_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &index, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsrcaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: stack corrupt!\n");
		return (NULL);
	}

	string_len_src = strlen_safe ((const char *) &data[strsrcaddr], STRINGMOD_MAXSTRLEN);
	if (string_len_src > string_len)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: source string overflow!\n");
		return (NULL);
	}

	index_real = index * string_len;
	if (index_real < 0 || index_real >= array_size)
	{
		// ERROR:
		printf ("string_string_to_array: ERROR: destination array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr + index_real, string_len_src) != 0)
	{
		printf ("string_string_to_array: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	// printf ("DEBUG: string_string_to_array: '%s'\n", &data[strsrcaddr]);

	strcpy ((char *) &data[strdestaddr + index_real], (const char *) &data[strsrcaddr]);

	// printf ("DEBUG: string_string_to_array: array dest: '%s'\n", &data[strdestaddr + index_real]);
	return (sp);
}

U1 *string_array_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// args: sourceaddr, destaddr, index, stringlen, arraysize
	S8 strdestaddr ALIGN;
	S8 strsrcaddr ALIGN;
	S8 index ALIGN;
	S8 array_size ALIGN;
	S8 string_len ALIGN;
	S8 index_real ALIGN;
	S8 string_len_src ALIGN;

	sp = stpopi ((U1 *) &array_size, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &string_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &index, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsrcaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	index_real = index * string_len;
	if (index_real < 0 || index_real >= array_size)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: source array overflow!\n");
		return (NULL);
	}

	string_len_src = strlen_safe ((const char *) &data[strsrcaddr + index_real], STRINGMOD_MAXSTRLEN);
	if (string_len_src > string_len)
	{
		// ERROR:
		printf ("string_array_to_string: ERROR: source string overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, string_len_src) != 0)
	{
		printf ("string_array_to_string: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	strcpy ((char *) &data[strdestaddr], (const char *) &data[strsrcaddr + index_real]);
	return (sp);
}

U1 *string_left (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get left side n chars of string
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 str_len ALIGN;
	S8 strsource_len ALIGN;
	S8 i ALIGN;

	sp = stpopi ((U1 *) &str_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_left: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_left: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_left: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strsource_len = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);
	if (str_len < 1 || str_len > strsource_len)
	{
		// ERROR:
		printf ("string_left: ERROR: source array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, str_len) != 0)
	{
		printf ("string_left: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	for (i = 0; i < str_len; i++)
	{
		data[strdestaddr + i] = data[strsourceaddr + i];
	}
	data[strdestaddr + i] = '\0';

	return (sp);
}

U1 *string_right (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get right side n chars of string
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 str_len ALIGN;
	S8 strsource_len ALIGN;
	S8 i ALIGN;
	S8 j ALIGN;

	sp = stpopi ((U1 *) &str_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_right: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_right: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_right: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strsource_len = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);
	if (str_len < 1 || str_len > strsource_len)
	{
		// ERROR:
		printf ("string_right: ERROR: source array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, str_len) != 0)
	{
		printf ("string_right: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	i = 0;
	for (j = strsource_len - str_len; j < strsource_len; j++)
	{
		data[strdestaddr + i] = data[strsourceaddr + j];
		i++;
	}
	data[strdestaddr + i] = '\0';

	return (sp);
}

U1 *string_mid (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get char at given position in source string
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 pos ALIGN;
	S8 strsource_len ALIGN;

	sp = stpopi ((U1 *) &pos, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_mid: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_mid: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_mid: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strsource_len = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);
	if (pos < 0 || pos > strsource_len)
	{
		// ERROR:
		printf ("string_mid: ERROR: source array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, 1) != 0)
	{
		printf ("string_mid: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	data[strdestaddr] = data[strsourceaddr + pos];
	data[strdestaddr + 1] = '\0';

	// DEBUG
	// printf ("string_mid: pos: %lli, char: %s\n", pos, &data[strdestaddr]);

	return (sp);
}

U1 *string_mid_to_byte (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get char at given position in source string
	S8 strsourceaddr ALIGN;
	S8 pos ALIGN;
	S8 strsource_len ALIGN;
	U1 byte;

	sp = stpopi ((U1 *) &pos, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_mid_to_byte: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_mid_to_byte: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strsource_len = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);
	if (pos < 0 || pos > strsource_len)
	{
		// ERROR:
		printf ("string_mid_to_byte: ERROR: source array overflow!\n");
		return (NULL);
	}

	byte =  data[strsourceaddr + pos];

	sp = stpushb (byte, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_mid_to_byte: ERROR: stack corrupt!\n");
		return (NULL);
	}

	return (sp);
}

U1 *string_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 pos ALIGN;
	S8 strdest_len ALIGN;

	sp = stpopi ((U1 *) &pos, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strdest_len = strlen_safe ((const char *) &data[strdestaddr], STRINGMOD_MAXSTRLEN);
	if (pos < 0 || pos > strdest_len)
	{
		// ERROR:
		printf ("string_to_string: ERROR: source array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, pos) != 0)
	{
		printf ("string_to_string: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	data[strdestaddr + pos] = data[strsourceaddr];

	return (sp);
}

U1 *string_compare (U1 *sp, U1 *sp_top, U1 *sp_bottom, const U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 str2addr ALIGN;
	S8 ret ALIGN;

	sp = stpopi ((U1 *) &str2addr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_compare: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_compare: ERROR: stack corrupt!\n");
		return (NULL);
	}

	ret = strcmp ((const char *) &data[strsourceaddr], (const char *) &data[str2addr]);

	// ret = 0 strings are identical
	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_compare: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
}

U1 *stringmem_to_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get string from big mem string pos into a simple string
	// using separator char
	//
	// this is usefull for a txt file loaded into a byte array variable

	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 pos ALIGN;
	S8 destindex ALIGN;;
	S8 destsize ALIGN;
	S8 stringmemsize ALIGN;
	S8 separator ALIGN; 	// char which marks end of current big memory string
	S8 i ALIGN;

	sp = stpopi ((U1 *) &separator, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &destsize, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &stringmemsize, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &pos, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// set dest string to zero
	for (i = 0; i < destsize; i++)
	{
		data[strdestaddr + i] = '\0';
	}

	// try to get string
	destindex = 0;
	while (1)
	{
		if (pos < stringmemsize)
		{
			if (destindex < destsize - 1)
			{
				#if BOUNDSCHECK
				if (memory_bounds (strsourceaddr, pos) != 0)
				{
					printf ("stringmem_to_string: ERROR: dest string overflow!\n");
					pos = -1;
					break;
				}
				#endif

				if (data[strsourceaddr + pos] == separator)
				{
					data[strdestaddr + destindex] = '\0';
					break;
				}
				data[strdestaddr + destindex] = data[strsourceaddr + pos];
				pos++;
				destindex++;
			}
			else
			{
				// end of dest string
				data[strdestaddr + destindex] = '\0';
				break;
			}
		}
		else
		{
			// end of mem string
			data[strdestaddr + destindex] = '\0';
			break;
		}
	}
	// return (pos)

	sp = stpushi (pos, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_to_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	return (sp);
}

U1 *stringmem_search_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get string from big mem string pos into a simple string
	// using separator char
	//
	// this is usefull for a txt file loaded into a byte array variable

	S8 strsourceaddr ALIGN;
	S8 strsearchaddr ALIGN;
	S8 pos ALIGN;
	S8 stringmemsize ALIGN;
	S8 startpos ALIGN;		// startpos to search string start in memory string
	S8 searchlen ALIGN;
	S8 i ALIGN;
	U1 found_string;
	S8 found_pos ALIGN;

	sp = stpopi ((U1 *) &stringmemsize, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_search_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &startpos, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_search_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsearchaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_search_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_search_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	searchlen = strlen_safe ((const char *) &data[strsearchaddr], 256);

    // startpos check
    if (startpos >= stringmemsize || startpos < 0)
	{
		// ERROR:
		printf ("stringmem_search_string: ERROR: startpos out of range!\n");
		return (NULL);
	}

	i = startpos;
	while (1)
	{
        #if BOUNDSCHECK
		if (memory_bounds (strsourceaddr, i) != 0)
		{
			printf ("stringmem_search_string: ERROR: source string overflow!\n");
			return (NULL);
		}

		if (memory_bounds (strsearchaddr, 0) != 0)
		{
			printf ("stringmem_search_string: ERROR: source string overflow!\n");
			return (NULL);
		}
		#endif

		if (data[strsourceaddr + i] == data[strsearchaddr])
		{
			found_string = 1; found_pos = i;
			for (pos = 1; pos < searchlen; pos++)
			{
				i++;

			    #if BOUNDSCHECK
				if (memory_bounds (strsourceaddr, i) != 0)
				{
					printf ("stringmem_search_string: ERROR: source string overflow!\n");
					return (NULL);
				}

				if (memory_bounds (strsearchaddr, pos) != 0)
				{
					printf ("stringmem_search_string: ERROR: source string overflow!\n");
					return (NULL);
				}
                #endif

				if (data[strsourceaddr + i] != data[strsearchaddr + pos])
				{
					found_string = 0;
				}
			}
			if (found_string == 1)
			{
				// all chars are equal, return string position

				// return found_pos

				// printf ("stringmem_search_string: found string at pos: %lli\n", found_pos);

				sp = stpushi (found_pos, sp, sp_bottom);
				if (sp == NULL)
				{
					// ERROR:
					printf ("stringmem_search_string: ERROR: stack corrupt!\n");
					return (NULL);
				}

				return (sp);
			}
		}
		i++;
		if (i >= stringmemsize)
		{
			break;
		}
	}

	// return -1 -> string not found
	sp = stpushi (-1, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("stringmem_search_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	return (sp);
}

U1 *string_regex (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// regular expression match search

	S8 strsourceaddr ALIGN;
	S8 strregexaddr ALIGN;
	S8 ret ALIGN;

	regex_t regex;

	sp = stpopi ((U1 *) &strregexaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_regex: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_regex: ERROR: stack corrupt!\n");
		return (NULL);
	}

	if (regcomp (&regex, (const char *) &data[strregexaddr], REG_EXTENDED) != 0)
	{
		printf ("string_regex: ERROR can't compile regex: '%s'\n", (const char *) &data[strregexaddr]);

		// return -1, error exit!!
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// ERROR:
			printf ("string_regex: ERROR: stack corrupt!\n");
			return (NULL);
		}
	}

	// do regex search
	ret = regexec (&regex, (const char *) &data[strsourceaddr], 0, NULL, 0);
    regfree (&regex);

	// return regex return code
	// return-start
	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_regex: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
	// return-end
}

// normal string search functions =============================================
S2 searchstr (U1 *str, const U1 *srchstr, S8 start, S8 end)
{
	/* replaces the old buggy code */
	S8 pos ALIGN = -1;
	S8 str_len ALIGN;
	str_len = strlen_safe ((const char *) str, STRINGMOD_MAXSTRLEN);

	U1 *sptr;
	U1 *startptr;

	if (start < 0 || start > str_len - 1)
	{
		start = 0;
	}

	startptr = str;
	if (start > 0)
	{
		startptr = startptr + start;
	}

	sptr = (U1 *) strstr ((const char *) startptr, (const char *) srchstr);
	if (sptr)
	{
		// get position of substring
		pos = start + sptr - startptr;
	}

	return (pos);
}

U1 *string_search (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strsearchaddr ALIGN;
	S8 ret ALIGN;

	sp = stpopi ((U1 *) &strsearchaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	ret = searchstr (&data[strsourceaddr], &data[strsearchaddr], 0, 0);

	// return search return code
	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
}

S2 parse_json (U1 *json_str, U1 *key_str, U1 *value_str, S8 max_len)
{
    S8 i ALIGN = 0;
    S8 j ALIGN = 0;
    S8 json_str_len ALIGN = 0;
    S8 start_pos ALIGN = 0;
    S8 end_pos ALIGN = 0;
    S8 colon_pos ALIGN = 0;

    // clear value string
    value_str[0] = '\0';

    json_str_len = strlen_safe ((const char *) json_str, STRINGMOD_MAXSTRLEN);
    if (json_str_len == 0)
    {
        return (1);
    }

    // get start of key
    start_pos = searchstr (json_str, (U1 *) "\"", i, 0);
    if (start_pos == -1)
    {
        // no quote found, return
        return (1);
    }

    // get end of key
    end_pos = searchstr (json_str, (U1 *) "\"", start_pos + 1, 0);
    if (end_pos == -1)
    {
        // no quote found, return
        return (1);
    }

    // get key string
    j = 0;
    for (i = start_pos + 1; i < end_pos; i++)
    {
        if (j < max_len)
        {
            key_str[j] = json_str[i];
        }
        j++;
    }
    key_str[j] = '\0';

    // get value, check for quote
    start_pos = searchstr (json_str, (U1 *) "\"", end_pos + 2, 0);
    if (start_pos == -1)
    {
        // no quote found get value not inside of quote
        j = 0;
        for (i = end_pos + 2; i < json_str_len; i++)
        {
            switch (json_str[i])
            {
                case ',':
                case '{':
                case '}':
                case '[':
                case ']':
                case ' ':
                case ':':
                    break;

                default:
                    if (j < max_len)
                    {
                        value_str[j] = json_str[i];
                        j++;
                    }
                    break;
            }
        }
    }
    else
    {
        // search for start value quote
        colon_pos = searchstr (json_str, (U1 *) ":", 0, 0);
        if (colon_pos == -1)
        {
            return (1);
        }

        colon_pos++;
        start_pos = searchstr (json_str, (U1 *) "\"", colon_pos, 0);
        if (start_pos == -1)
        {
            return (1);
        }

        j = 0;
        for (i = start_pos + 1; i < json_str_len; i++)
        {
            if (json_str[i] == '\"')
            {
                break;
            }

            if (j < max_len)
            {
				value_str[j] = json_str[i];
                 j++;
            }
        }
    }
    value_str[j] = '\0';
    return (0);
}

U1 *string_parse_json (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 jsonstraddr ALIGN;
	S8 keystraddr ALIGN;
	S8 valuestraddr ALIGN;
	S8 max_len ALIGN;
	S8 ret ALIGN;

	sp = stpopi ((U1 *) &max_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &valuestraddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

    sp = stpopi ((U1 *) &keystraddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

    sp = stpopi ((U1 *) &jsonstraddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (keystraddr, max_len) != 0)
    {
		printf ("strin_parse_json: ERROR: key string overflow!\n");
		return (NULL);
	}

	if (memory_bounds (valuestraddr, max_len) != 0)
    {
		printf ("strin_parse_json: ERROR: value string overflow!\n");
		return (NULL);
	}
    #endif

	ret = parse_json (&data[jsonstraddr], &data[keystraddr], &data[valuestraddr], max_len);

    // return return code
	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_parse_json: ERROR: stack corrupt!\n");
		return (NULL);
	}

	return (sp);
}

// sort string array ===========================================================
S2 swap_str (char *str1, char *str2)
{
    char *temp;
	S8 temp_len ALIGN;
	S8 str1_len ALIGN;
	S8 str2_len ALIGN;

	str1_len = strlen_safe (str1, STRINGMOD_MAXSTRLEN);
	str2_len = strlen_safe (str2, STRINGMOD_MAXSTRLEN);

	if (str1_len > str2_len)
	{
		temp_len = str1_len + 1;
	}
	else
	{
		temp_len = str2_len + 1;
	}

	temp = calloc (temp_len, sizeof (char));
    if (temp == NULL)
	{
		printf ("swap_str: ERROR! out of memory!\n");
		return (1);
	}

    strcpy (temp, str1);
    strcpy (str1, str2);
    strcpy (str2, temp);

	free (temp);
	return (0);
}

S2 sort_strings (char *str, S8 len, S8 string_len, int order_type)
{
    S8 i ALIGN = 0;
    while (i < len)
	{
        int j = 0;
        while (j < len)
		{
            if ((order_type == ASCENDING) && (strcmp (&str[i * string_len], &str[j *string_len]) < EQUAL))
			{
                if (swap_str (&str[i * string_len], &str[j * string_len]) == 1)
				{
					return (1);
				}
            }
			else
			{
			    if ((order_type == DESCENDING) && (strcmp (&str[i * string_len], &str[j * string_len]) > EQUAL))
				{
					if (swap_str (&str[i * string_len], &str[j * string_len]) == 1)
					{
						return (1);
					}
				}
            }
            j++;
        }
        i++;
    }
    return (0);
}

U1 *string_array_sort (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// args: sourceaddr, index, stringlen, arraysize, order
	S8 strsrcaddr ALIGN;
	S8 index ALIGN;
	S8 array_size ALIGN;
	S8 string_len ALIGN;
	S8 index_real ALIGN;
	S8 entries ALIGN;
	S8 order ALIGN;

	sp = stpopi ((U1 *) &order, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_sort: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &array_size, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_sort: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &string_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_sort: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &index, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_sort: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsrcaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_sort: ERROR: stack corrupt!\n");
		return (NULL);
	}

	index_real = index * string_len;
	if (index_real < 0 || index_real >= array_size)
	{
		// ERROR:
		printf ("string_array_sort: ERROR: source array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strsrcaddr + index_real, array_size - 1) != 0)
	{
		printf ("string_array_sort: ERROR: source string overflow!\n");
		return (NULL);
	}
	#endif

	entries = array_size / string_len;

	if (sort_strings ((char *) &data[strsrcaddr + index_real], entries, string_len, order) == 0)
	{
		// return-start
		sp = stpushi (0, sp, sp_bottom); // all OK
		if (sp == NULL)
		{
			printf ("string_array_sort: ERROR: stack corrupt!\n");
			return (NULL);
		}
		// return-end
	}
	else
	{
		sp = stpushi (1, sp, sp_bottom); // ERRIR
		if (sp == NULL)
		{
			printf ("string_array_sort: ERROR: stack corrupt!\n");
			return (NULL);
		}
	}

	return (sp);
}

U1 *string_array_search (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// args: sourceaddr, searchstringaddr, index, stringlen, arraysize
	S8 strsrcaddr ALIGN;
	S8 strsearchaddr ALIGN;
	S8 index ALIGN;
	S8 array_size ALIGN;
	S8 string_len ALIGN;
	S8 index_real ALIGN;
	S8 entries ALIGN;
	S8 i ALIGN;
	S8 pos ALIGN = -1;
	S8 ret ALIGN = -1;

	sp = stpopi ((U1 *) &array_size, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &string_len, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &index, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsearchaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsrcaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	index_real = index * string_len;
	if (index_real < 0 || index_real >= array_size)
	{
		// ERROR:
		printf ("string_array_search: ERROR: source array overflow!\n");
		return (NULL);
	}

	#if BOUNDSCHECK
	if (memory_bounds (strsrcaddr + index_real, array_size - 1) != 0)
	{
		printf ("string_array_search: ERROR: source string overflow!\n");
		return (NULL);
	}
	#endif

	entries = array_size / string_len;
	// search for string in array
	for (i = 0; i < entries; i++)
	{
		pos = searchstr (&data[strsrcaddr + index_real], &data[strsearchaddr], 0, 0);
		if (pos != -1)
		{
			// found search string in array entry
			ret = i;
			break;
		}
        index_real = index_real + string_len;
    }

	sp = stpushi (pos, sp, sp_bottom);
	if (sp == NULL)
	{
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		printf ("string_array_search: ERROR: stack corrupt!\n");
		return (NULL);
	}

	return (sp);
}

U1 *string_verify (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	#define NEWSTRING_LEN 4096

	S8 stringaddr ALIGN;
	S8 strvalidaddr ALIGN;
	S8 string_len ALIGN;
	S8 strvalid_len ALIGN;
	S8 i ALIGN;
	S8 v ALIGN;
	U1 match = 0;
	S8 ret ALIGN = 0;
	S8 pos ALIGN = 0;
	U1 start = 0;
	U1 end = 0;
	U1 create_newstr = 0;
	S8 newstr_ind ALIGN = 0;

	U1 newstr[NEWSTRING_LEN];
	S8 pos_save ALIGN = 0;
	S8 pos_search ALIGN = 0;

	sp = stpopi ((U1 *) &strvalidaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_verify: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &stringaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_verify: ERROR: stack corrupt!\n");
		return (NULL);
	}

	string_len = strlen_safe ((const char *) &data[stringaddr], NEWSTRING_LEN - 1);
	strvalid_len = strlen_safe ((const char *) &data[strvalidaddr], NEWSTRING_LEN - 1);

	// ret = searchstr (&data[strsourceaddr], &data[strsearchaddr], 0, 0);
	// check if range: is set
	while (create_newstr == 0)
	{
		pos_search = searchstr (&data[strvalidaddr], (U1 *) "range: ", pos, 0);
		if (pos_search == -1)
		{
			// range: not found, break loop
			create_newstr = 1;
			continue;
		}

		pos = pos_search + 7;
		if (pos + 3 <= strvalid_len)
		{
			// parse part after range:
			if (data[strvalidaddr + pos + 1] != '-')
			{
				printf ("string_verify: error on pos: %lli, no - char!\n", pos);

				sp = stpushi (1, sp, sp_bottom);
				if (sp == NULL)
				{
					printf ("string_verify: ERROR: stack corrupt!\n");
					return (NULL);
				}

				return (sp);
			}
			start = data[strvalidaddr + pos];
			end = data[strvalidaddr + pos + 2];

			if (end <= start)
			{
				printf ("string_verify: error on pos: %lli, start char must be lower than end char!\n", pos);

				sp = stpushi (1, sp, sp_bottom);
				if (sp == NULL)
				{
					printf ("string_verify: ERROR: stack corrupt!\n");
					return (NULL);
				}

				return (sp);
			}

			for (i = start; i <= end; i++)
			{
				if (newstr_ind < NEWSTRING_LEN - 2)
				{
					newstr[newstr_ind] = i;
					newstr_ind++;
				}
			}

			// set new string search pos
			pos = pos + 3;
			pos_save = pos;
			if (pos >= strvalid_len)
			{
				create_newstr = 1;
				continue;
			}
		}
		else
		{
			printf ("string_verify: error on pos: %lli, no valid range found!\n", pos);

			sp = stpushi (1, sp, sp_bottom);
			if (sp == NULL)
			{
				printf ("string_verify: ERROR: stack corrupt!\n");
				return (NULL);
			}

			return (sp);
		}
	}

	// check for other chars
	if (pos_save < strvalid_len)
	{
		for (i = pos; i < strvalid_len; i++)
		{
			newstr[newstr_ind] = data[strvalidaddr + i];
			// printf ("added: '%c'\n", newstr[newstr_ind]);

			if (newstr_ind < NEWSTRING_LEN - 2)
			{
				newstr_ind++;
			}
		}
	}

    if (newstr_ind > 0)
	{
		newstr[newstr_ind] = '\0';
	    strvalid_len = strlen_safe ((const char *) newstr, NEWSTRING_LEN - 1);

		// check if all chars in stringaddr are valid chars of newstr
		for (i = 0; i < string_len; i++)
		{
			match = 0;
			for (v = 0; v < strvalid_len; v++)
			{
				if (data[stringaddr + i] == newstr[v])
				{
					match = 1;
					break;
				}
			}
			if (match == 0)
			{
				// char not found in newstr , set error return value 1
				ret = 1;
				break;
			}
		}
	}
	else
	{
		// check if all chars in stringaddr are valid chars of strvalidaddr
		for (i = 0; i < string_len; i++)
		{
			match = 0;
			for (v = 0; v < strvalid_len; v++)
			{
				if (data[stringaddr + i] == data[strvalidaddr + v])
				{
					match = 1;
					break;
				}
			}
			if (match == 0)
			{
				// char not found in strvalidaddr, set error return value 1
				ret = 1;
				break;
			}
		}
	}

	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		printf ("string_verify: ERROR: stack corrupt!\n");
		return (NULL);
	}

	return (sp);
}

// format string to: 100,000,000,123456

char* format_string_with_commas (const char* input) {
    if (!input) return NULL;

    // Check for negative sign to avoid miscounting digits
    S8 is_negative ALIGN = (input[0] == '-') ? 1 : 0;

    // Start numeric analysis after the optional sign
    const char *start_of_digits = input + is_negative;
    char *dot = strchr(start_of_digits, '.');

    // Calculate length of the integer part (before decimal point or end of string)
    S8 int_part_len ALIGN = dot ? (int)(dot - start_of_digits) : (int)strlen(start_of_digits);

    // Calculate required commas: one for every three digits (except at the very start)
    S8 num_commas ALIGN = (int_part_len > 0) ? (int_part_len - 1) / 3 : 0;

    // Calculate new total length: original string + additional commas
    size_t input_len = strlen_safe (input, STRINGMOD_MAXSTRLEN);
    size_t new_len = input_len + num_commas;

    // Allocate memory through your VM's allocation system (using malloc as placeholder)
    char* result = (char*)malloc(new_len + 1);
    if (!result) return NULL;

    S8 res_ptr ALIGN = 0;
    S8 src_ptr ALIGN = 0;

    // 1. Copy negative sign if present
    if (is_negative) {
        result[res_ptr++] = input[src_ptr++];
    }

    // 2. Process integer part and insert thousand separators
    for (S8 i ALIGN = 0; i < int_part_len; i++) {
        // Insert comma if we are at a thousand position (counting from right to left)
        if (i > 0 && (int_part_len - i) % 3 == 0) {
            result[res_ptr++] = ',';
        }
        result[res_ptr++] = input[src_ptr++];
    }

    // 3. Copy remaining part (decimal point and fractional digits) 1:1
    while (input[src_ptr] != '\0') {
        result[res_ptr++] = input[src_ptr++];
    }

    // Null-terminate the resulting string
    result[res_ptr] = '\0';

    return result;
}

U1 *string_format_num (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 offset ALIGN;

	U1 *result_str = NULL;

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_format_num: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_format_num: ERROR: stack corrupt!\n");
		return (NULL);
	}

	result_str = (U1 *) format_string_with_commas ((const char *) &data[strsourceaddr]);

	offset = strlen_safe ((const char *) result_str, STRINGMOD_MAXSTRLEN);

	#if BOUNDSCHECK
	if (memory_bounds (strdestaddr, offset) != 0)
	{
		printf ("string_format_num: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	strcpy ((char *) &data[strdestaddr], (const char *) result_str);

	if (result_str != NULL) free (result_str);
	return (sp);
}

// insert padding char into string

char* pad_left_flexible(const char* input, S8 width, char pad_char) {
    if (!input) return NULL;
    S8 len ALIGN = (S8) strlen_safe (input, STRINGMOD_MAXSTRLEN);

    if (len >= width) {
        char* res = (char*)malloc(len + 1);
        if (res) strcpy(res, input);
        return res;
    }

    char* result = (char*)malloc(width + 1);
    if (!result) return NULL;

    int padding_count = width - len;
    memset(result, pad_char, padding_count);
    memcpy(result + padding_count, input, len);
    result[width] = '\0';
    return result;
}

U1 *string_padd (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strdestaddr ALIGN;
	S8 strpaddaddr ALIGN;
	S8 width ALIGN;
	S8 offset ALIGN;
	S8 paddlen ALIGN;

	U1 *result_str = NULL;

	sp = stpopi ((U1 *) &strpaddaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_padd: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &width, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_padd: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_padd: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &strdestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_padd: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// check if paddlen of paddchar is one:
    paddlen = strlen_safe ((const char *) &data[strpaddaddr], STRINGMOD_MAXSTRLEN);
	if (paddlen > 1 || paddlen == 0)
	{
		printf ("string_padd: error padding char not one char!\n");
		return (NULL);
	}

	//char* pad_left_flexible(const char* input, S8 width, char pad_char)

	result_str = (U1 *) pad_left_flexible ((const char *) &data[strsourceaddr], width, (char) data[strpaddaddr]);
	offset = strlen_safe ((const char *) result_str, STRINGMOD_MAXSTRLEN);

    #if BOUNDSCHECK
	if (memory_bounds (strdestaddr, offset) != 0)
	{
		printf ("string_padd: ERROR: dest string overflow!\n");
		return (NULL);
	}
	#endif

	strcpy ((char *) &data[strdestaddr], (const char *) result_str);

	if (result_str != NULL) free (result_str);
	return (sp);
}


U1 *string_tolower (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strlen ALIGN;
	S8 i ALIGN;

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_tolower: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strlen = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);

	for (i = 0; i < strlen; i++)
	{
		tolower ((int) &data[strsourceaddr + i]);
	}

    return (sp);
}

U1 *string_toupper (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 strsourceaddr ALIGN;
	S8 strlen ALIGN;
	S8 i ALIGN;

	sp = stpopi ((U1 *) &strsourceaddr, sp, sp_top);
	if (sp == NULL)
	{
		// ERROR:
		printf ("string_toupper: ERROR: stack corrupt!\n");
		return (NULL);
	}

	strlen = strlen_safe ((const char *) &data[strsourceaddr], STRINGMOD_MAXSTRLEN);

	for (i = 0; i < strlen; i++)
	{
		toupper ((int) &data[strsourceaddr + i]);
	}

    return (sp);
}
