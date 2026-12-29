/*
 * This file string.c is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (jay-t@gmx.net), 2019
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
 *
 * Includes code from "flow" my Nano VM GUI server.
 */

#include "../../../include/global.h"

/*
 * strlen_safe: count characters until NUL, at most maxlen characters.
 *
 * NOTE (BUG-REPORT T1): if the buffer is not NUL-terminated within maxlen
 * bytes, this function reads out of bounds. Callers MUST therefore pass a
 * maxlen that reflects the real buffer size - passing
 * STRINGMOD_MAXSTRLEN (LLONG_MAX-1) effectively disables the guard.
 * The return value 0 is ambiguous (empty string OR overflow); callers must
 * not rely on it to distinguish the two cases.
 */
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

int strright (U1 *dst, U1 *src, int chars)
{
    int i, src_pos, src_len;

    /* BUG-REPORT T3: negative chars used to pass all checks and silently
     * leave dst untouched while reporting success */
    if (chars < 0)
    {
        dst[0] = '\0';
        return (-1);
    }

    src_len = strlen_safe ((const char *) src, STRINGMOD_MAXSTRLEN);
    src_pos = src_len - chars;

    if (src_pos < 0)
    {
        dst[0] = '\0';
        return (-1);
    }

    for (i = 0; i < chars + 1; i++)
    {
        dst[i] = src[src_pos];
        src_pos++;
    }

    return (1);
}

int strleft (U1 *dst, U1 *src, int chars)
{
    int i, src_len;

    src_len = strlen_safe ((const char *) src, STRINGMOD_MAXSTRLEN);

    if (chars > src_len)
    {
        dst[0] = '\0';
        return (-1);
    }

    for (i = 0; i < chars; i++)
    {
        dst[i] = src[i];
    }
    dst[i] = '\0';

    return (1);
}

int strremoveleft (U1 *dst, U1 *src, int pos)
{
    int i, j, src_len;

    src_len = strlen_safe ((const char *) src, STRINGMOD_MAXSTRLEN);

    if (pos < 1 || pos > src_len)
    {
        dst[0] = '\0';
        return (-1);
    }

    if (pos == src_len)
    {
        /* remove last char */

        for (i = 0; i < src_len - 1; i++)
        {
            dst[i] = src[i];
        }
        dst[i] = '\0';
    }
    else
    {
        for (i = 0; i < pos - 1; i++)
        {
            dst[i] = src[i];
        }

        for (j = pos; j < src_len; j++)
        {
            dst[i] = src[j];
            i++;
        }
        dst[i] = '\0';
    }

    return (1);
}

int strremoveright (U1 *dst, U1 *src, int pos)
{
    int i, j, src_len;

    src_len = strlen_safe ((const char *) src, STRINGMOD_MAXSTRLEN);

    if (pos < 0 || pos > src_len)
    {
        dst[0] = '\0';
        return (-1);
    }

    if (pos == src_len - 1)
    {
        /* remove last char */

        for (i = 0; i < src_len - 1; i++)
        {
            dst[i] = src[i];
        }
        dst[i] = '\0';
    }
    else
    {
        for (i = 0; i < pos; i++)
        {
            dst[i] = src[i];
        }

        for (j = pos + 1; j < src_len; j++)
        {
            dst[i] = src[j];
            i++;
        }
        dst[i] = '\0';
    }

    return (1);
}

int strinsertchar (U1 *dst, U1 *src, U1 chr, int pos)
{
    int i, j, src_len;

    src_len = strlen_safe ((const char *) src, STRINGMOD_MAXSTRLEN);

    if (pos < 0 || pos > src_len)
    {
        dst[0] = '\0';
        return (-1);
    }

    if (pos == src_len)
    {
        /* add char at end of string */

        for (i = 0; i < src_len; i++)
        {
            dst[i] = src[i];
        }
        dst[i] = chr;
        dst[i + 1] = '\0';
    }
    else
    {
        for (i = 0; i < pos; i++)
        {
            dst[i] = src[i];
        }

        dst[i] = chr;
        i++;

        for (j = pos; j < src_len; j++)
        {
            dst[i] = src[j];
            i++;
        }
        dst[i] = '\0';
    }

    return (1);
}

/*
 * NOTE (BUG-REPORT T4): the str* helpers above do NOT take a destination
 * size. Callers must guarantee that dst has enough room:
 *   strremoveleft/strremoveright: dst >= strlen(src) + 1
 *   strinsertchar:                dst >= strlen(src) + 2
 *   strleft:                      dst >= chars + 1
 *   strright:                     dst >= chars + 1
 * They also must not be called with dst == src (in-place aliasing
 * corrupts the source while it is being read).
 */

U1 *my_strcpy (U1 *destination, const U1 *source)
{
	int i = 0;

	while (source[i] != '\0')
	{
		destination[i] = source[i];
		i++;
	}

	destination[i] = '\0';
	return (destination);
}

/*
 * my_strncpy (BUG-REPORT T2): bounded copy. At most dst_size-1 characters
 * are copied and the result is always NUL-terminated (truncated if the
 * source is too long). dst_size must be > 0.
 */
U1 *my_strncpy (U1 *destination, const U1 *source, int dst_size)
{
	int i = 0;

	if (dst_size <= 0)
		return (destination);

	while (source[i] != '\0' && i < dst_size - 1)
	{
		destination[i] = source[i];
		i++;
	}

	destination[i] = '\0';
	return (destination);
}
