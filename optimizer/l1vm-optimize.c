/*
 * This file l1vm-optimize.c is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (info@midnight-coding.de), 2026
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

/*
 * l1vm-optimize - an assembly level optimizer for L1VM.
 * Developed with the help of AI.
 *
 * Usage:
 *   l1vm-optimize [-O0|-O1|-O2|-O4|-O5|-O6|-O7|-O8|-Oz|-Oz2] <assembly> <optimized-assembly>
 *
 * The ".l1asm" suffix is added automatically to both file names.
 * "-O1" is the default.  "-O0" disables all optimizations.
 *
 * Optimizations:
 *
 *  - "inclsijmpi" / "decgrijmpi" superopcodes for counted loops.
 *
 *    A bottom tested register loop
 *
 *        :loop
 *            ...
 *            addi one, counter, counter
 *            lsi  counter, limit, flag
 *            jmpi flag, :loop
 *
 *    is replaced by
 *
 *        :loop
 *            ...
 *            inclsijmpi counter, limit, :loop
 *
 *    The decreasing variant uses "subi"/"gri" and "decgrijmpi".
 *
 *  - The usual compiler generated top tested "for"/"while" loop:
 *
 *        :for_0
 *            loada counter, 0, 1
 *            loada limit,   0, 2
 *            lsi 1, 2, 3
 *            load f, 0, 4
 *            pullqw 3, 4, 0
 *            loada f, 0, 1
 *            jmpi 1, :for2_0
 *            jmp :forend_0
 *        :for2_0
 *            ... loop body ...
 *            loada counter, 0, 1
 *            loada one,     0, 2
 *            addi 1, 2, 3
 *            load counter, 0, 4
 *            pullqw 3, 4, 0
 *            jmp :for_0
 *        :forend_0
 *
 *    is rotated into a bottom tested loop which uses the superopcode.
 *    The loop counter is written back to memory at the body entry and
 *    on loop exit, so the memory based variable keeps its value.
 *
 *  - Redundant self moves ("movi 1, 1") are removed.
 *  - An unconditional jump to the directly following label is removed.
 *  - An address load whose destination register is overwritten before it is
 *    read is removed.
 *
 * With "-O2" the optimizer also promotes scalar variables of non-main
 * functions into registers. Variables which the compiler scoped to a
 * function with the "name@function" convention are only visible inside
 * that function, so their memory image does not have to be kept current:
 *
 *        loada counter@func, 0, 1        movi 10, 1
 *        ...                       ->    ...
 *        load counter@func, 0, 2         movi 3, 10
 *        pullqw 3, 2, 0
 *
 * If every read is preceded by a write on all control flow paths the
 * variable is kept in its register only.  Otherwise the value is loaded
 * once on function entry and written back before every "rts".
 *
 * "-O2" also promotes compiler locals which use the plain "namefunction"
 * suffix, for example "numsquare_int" inside ":square_int", and globals
 * which are referenced by only one function.  These are first moved into
 * fresh registers.  "-O4" then reuses the register which already holds the
 * value when possible, so the memory accesses can be removed completely:
 *
 *        load numsquare_int, 0, 2        (removed)
 *        pullqw 1, 2, 0
 *        muli 1, 1, 2                    muli 1, 1, 2
 *        load squaresquare_int, 0, 3     (removed)
 *        pullqw 2, 3, 0
 *        loada squaresquare_int, 0, 2    (removed)
 *
 * Register reuse is limited to straight line code without calls; otherwise
 * a fresh register is used as in "-O2".
 *
 * The same treatment applies to plain globals which are referenced by only
 * one function.  Such a variable cannot be observed by another function, so
 * it is handled like a function local:
 *
 *        max, ind, num and friends in ":3x1"
 *
 *        loada ind, 0, 1        (loop header)
 *        ...
 *        loada num, 0, 2
 *        ...
 *
 * become register accesses.  A value which is read before it is written is
 * loaded once on function entry and written back before every "rts".  A
 * read only global can be cached in a fresh register inside every function
 * which reads it more than once or on a loop path, even if several
 * functions read the same constant.
 *
 * With "-O5" the optimizer also inlines small leaf functions which use the
 * normal compiler calling convention.  For example, the call
 *
 *        stpushi 3
 *        jsr :square_int
 *        stpopi 4
 *
 * with the function body
 *
 *        :square_int
 *        loada zero, 0, 0
 *        stpopi 1
 *        muli 1, 1, 2
 *        stpushi 2
 *        rts
 *
 * becomes
 *
 *        movi 3, 7
 *        muli 7, 7, 9
 *        movi 9, 4
 *
 * The argument push, the "jsr", the result pop, the callee argument pop and
 * the callee result push all disappear.  Only functions with a single
 * straight line exit, explicit leading argument pops, only integer/double
 * arguments and at most 32 body instructions, 16 arguments and 4 call sites
 * are inlined.  The
 * inlined body gets fresh registers, so the caller register saves and restores
 * can be removed as well when their complete block is found.  An unused
 * initial "loada zero, 0, 0" is not copied.
 *
 * With "-O6" the optimizer also unrolls small rotated loops which use the
 * "inclsijmpi" / "decgrijmpi" superopcodes.
 *
 * "-O7" enables all of the above with more aggressive limits (96 body
 * instructions and 16 call sites for the inliner, unroll factor 8) and adds
 * a constant propagation and folding pass, forward copy propagation inside
 * straight line blocks and liveness based dead code elimination.  Interrupt
 * liveness uses the register operands an interrupt actually accesses, so
 * unused placeholder registers do not keep dead values alive.
 *
 * "-O8" repeats the complete -O7 pipeline until no further changes are made
 * and raises the limits once more (192 body instructions, 32 call sites for
 * the inliner and unroll factor 16).  It additionally turns a multiplication
 * by the constant two into an addition, which keeps the L1VM integer
 * overflow check intact.  Every pass is still run to a fixed point with the
 * same conservative safety checks as the lower levels.
 *
 * "-Oz" is the size oriented mode.  It runs all speed optimizations which do
 * not increase the generated code: loop rotation and superopcodes, register
 * promotion, constant folding, copy propagation, dead code elimination,
 * strength reduction, jump threading and the peephole pass.  Inlining and
 * loop unrolling are deliberately disabled because they duplicate code.
 * Additionally -Oz removes everything which is not required to run the
 * program: unreachable instructions, labels which are never used and
 * functions which cannot be reached from ":main".  Function and label
 * removal is skipped completely if the program contains a computed
 * "jsra"/"jmpa" transfer or uses the JIT compiler, because such code can
 * be entered without a static call graph edge.
 *
 * "-Oz2" is compactness first, speed second.  It first runs the complete
 * "-Oz" size pipeline and uses the resulting size as a budget.  Then it runs
 * the aggressive "-O8" speed pipeline on the original code, because the size
 * passes may remove the conventional function prologue which the inliner
 * needs.  The faster version is kept only if neither its rendered size nor
 * its instruction count is larger than the compact result.  So "-Oz2" never
 * produces bigger code than "-Oz", but it can still inline or unroll when
 * those transformations fit into the same size and therefore make the
 * program faster.  The same computed transfer and JIT safety checks as in
 * "-Oz" apply to the removal passes.
 *
 * All transformations are conservative: a loop is only changed if the
 * complete canonical pattern is found and the temporaries used by the
 * transformation are provably dead.
 */

#define _GNU_SOURCE 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>

#include "../include/global.h"
#include "../include/opcodes.h"

#define OPT_LINE_MAX 4096
#define OPT_ARG_MAX 512
#define OPT_MAX_ARGS 4
#define OPT_DATA_TOKENS 16

#define INLINE_MAX_BODY 32
#define INLINE_MAX_CALLS 4
#define UNROLL_MAX_FACTOR 4
#define INLINE_MAX_ARGS 16
#define INLINE_MAX_PUSHES 64
#define INLINE_SCAN_MAX 512

typedef enum
{
    LINE_BLANK = 0,
    LINE_COMMENT,
    LINE_DIRECTIVE,
    LINE_LABEL,
    LINE_INSTR
} LineKind;

typedef struct
{
    char *text;                                 /* original line without newline */
    LineKind kind;

    char op[OPT_ARG_MAX];                       /* opcode, directive or label */
    int argc;
    char args[OPT_MAX_ARGS][OPT_ARG_MAX];

    int active;                                 /* 0: line is removed */
    int inline_body;                            /* inserted as an inlined callee body */
    char *pre;                                  /* text printed before this line */
    char *replace;                              /* replacement text (may be multiline) */
    char *post;                                 /* text printed after this line */
} Line;

typedef struct
{
    char name[OPT_ARG_MAX];
    int known;
    long long value;
    int order;
} DataConst;

typedef struct
{
    char name[OPT_ARG_MAX];
    char type;                                  /* B, W, D, Q or F (double) */
    long long count;
    int ambiguous;
} DataSymbol;

static Line *lines = NULL;
static int nlines = 0;
static int line_cap = 0;

static DataConst *consts = NULL;
static int nconsts = 0;
static int const_cap = 0;

static DataSymbol *symbols = NULL;
static int nsymbols = 0;
static int symbol_cap = 0;

static int opcode_count = 0;
static int opt_level = 1;
static int size_opt = 0;
static int size_opt2 = 0;

/* -O7/-O8 relax the conservative inliner and unroller limits. */
static int inline_max_body = INLINE_MAX_BODY;
static int inline_max_calls = INLINE_MAX_CALLS;
static int unroll_max_factor = UNROLL_MAX_FACTOR;
static int strength_reduce = 0;

/* ------------------------------------------------------------------------- */
/* small helpers                                                             */
/* ------------------------------------------------------------------------- */

#if defined(__GNUC__) || defined(__clang__)
#define OPT_NORETURN __attribute__((noreturn))
#else
#define OPT_NORETURN
#endif

static OPT_NORETURN void die (const char *msg)
{
    fprintf (stderr, "l1vm-optimize: %s\n", msg);
    exit (1);
}

static void *xmalloc (size_t size)
{
    void *ptr = malloc (size);

    if (ptr == NULL)
    {
        die ("out of memory");
    }
    return (ptr);
}

static void *xrealloc (void *ptr, size_t size)
{
    void *newptr = realloc (ptr, size);

    if (newptr == NULL)
    {
        die ("out of memory");
    }
    return (newptr);
}

static char *xstrdup (const char *str)
{
    size_t len = strlen (str);
    char *copy = (char *) xmalloc (len + 1);

    memcpy (copy, str, len + 1);
    return (copy);
}

static void free_line_array (Line *arr, int count)
{
    int i;

    if (arr == NULL)
    {
        return;
    }

    for (i = 0; i < count; i++)
    {
        free (arr[i].text);
        free (arr[i].pre);
        free (arr[i].replace);
        free (arr[i].post);
    }
    free (arr);
}

static char *trim (char *str)
{
    char *end;

    while (*str != '\0' && isspace ((unsigned char) *str))
    {
        str++;
    }

    end = str + strlen (str);
    while (end > str && isspace ((unsigned char) end[-1]))
    {
        end--;
    }
    *end = '\0';
    return (str);
}

/* append "extra" as a new line to *dest */
static void append_extra (char **dest, const char *extra)
{
    size_t oldlen;
    size_t extralen;
    char *newstr;

    if (extra == NULL || extra[0] == '\0')
    {
        return;
    }

    oldlen = (*dest == NULL) ? 0 : strlen (*dest);
    extralen = strlen (extra);
    newstr = (char *) xmalloc (oldlen + extralen + 2);

    if (*dest != NULL)
    {
        memcpy (newstr, *dest, oldlen);
    }
    if (oldlen > 0)
    {
        newstr[oldlen] = '\n';
        oldlen++;
    }
    memcpy (newstr + oldlen, extra, extralen + 1);
    free (*dest);
    *dest = newstr;
}

/* ------------------------------------------------------------------------- */
/* line parsing                                                              */
/* ------------------------------------------------------------------------- */

/*
 * Find a "//" comment outside of a quoted string.
 * Returns the position of the comment or -1.
 */
static int find_comment (const char *str)
{
    int in_quote = 0;
    int i = 0;

    while (str[i] != '\0')
    {
        if (str[i] == '"')
        {
            in_quote = ! in_quote;
        }
        else if (! in_quote && str[i] == '/' && str[i + 1] == '/')
        {
            return (i);
        }
        i++;
    }
    return (-1);
}

/*
 * Split a line into tokens. Commas and white space separate tokens.
 * Quoted strings are kept as one token including the quotes.
 */
static int tokenize (const char *str, char tokens[][OPT_ARG_MAX], int max_tokens)
{
    int count = 0;
    int pos = 0;

    while (str[pos] != '\0' && count < max_tokens)
    {
        while (str[pos] != '\0' &&
               (isspace ((unsigned char) str[pos]) || str[pos] == ','))
        {
            pos++;
        }

        if (str[pos] == '\0')
        {
            break;
        }

        if (str[pos] == '"')
        {
            int t = 0;

            tokens[count][t] = str[pos];
            t++;
            pos++;

            while (str[pos] != '\0' && t < OPT_ARG_MAX - 1)
            {
                tokens[count][t] = str[pos];
                t++;
                if (str[pos] == '"')
                {
                    pos++;
                    break;
                }
                pos++;
            }
            tokens[count][t] = '\0';
            count++;
        }
        else
        {
            int t = 0;

            while (str[pos] != '\0' &&
                   ! isspace ((unsigned char) str[pos]) &&
                   str[pos] != ',')
            {
                if (t < OPT_ARG_MAX - 1)
                {
                    tokens[count][t] = str[pos];
                    t++;
                }
                pos++;
            }
            tokens[count][t] = '\0';
            count++;
        }
    }
    return (count);
}

static void parse_line (Line *line)
{
    char buf[OPT_LINE_MAX];
    char *ptr;
    char tokens[OPT_MAX_ARGS + 1][OPT_ARG_MAX];
    int count;
    int comment_pos;

    line->argc = 0;
    line->op[0] = '\0';
    line->kind = LINE_BLANK;

    if (strlen (line->text) >= sizeof (buf))
    {
        die ("input line too long");
    }
    strcpy (buf, line->text);

    ptr = trim (buf);
    if (ptr[0] == '\0')
    {
        line->kind = LINE_BLANK;
        return;
    }

    if (ptr[0] == '/' && ptr[1] == '/')
    {
        line->kind = LINE_COMMENT;
        return;
    }

    comment_pos = find_comment (ptr);
    if (comment_pos >= 0)
    {
        ptr[comment_pos] = '\0';
        ptr = trim (ptr);
        if (ptr[0] == '\0')
        {
            line->kind = LINE_COMMENT;
            return;
        }
    }

    if (ptr[0] == '.')
    {
        count = tokenize (ptr, tokens, OPT_MAX_ARGS + 1);
        if (count < 1)
        {
            line->kind = LINE_BLANK;
            return;
        }
        line->kind = LINE_DIRECTIVE;
        strncpy (line->op, tokens[0], OPT_ARG_MAX - 1);
        line->op[OPT_ARG_MAX - 1] = '\0';
        return;
    }

    if (ptr[0] == ':')
    {
        count = tokenize (ptr, tokens, 2);
        if (count < 1)
        {
            line->kind = LINE_BLANK;
            return;
        }
        line->kind = LINE_LABEL;
        strncpy (line->op, tokens[0], OPT_ARG_MAX - 1);
        line->op[OPT_ARG_MAX - 1] = '\0';
        return;
    }

    count = tokenize (ptr, tokens, OPT_MAX_ARGS + 1);
    if (count < 1)
    {
        line->kind = LINE_BLANK;
        return;
    }

    line->kind = LINE_INSTR;
    strncpy (line->op, tokens[0], OPT_ARG_MAX - 1);
    line->op[OPT_ARG_MAX - 1] = '\0';

    line->argc = count - 1;
    if (line->argc > OPT_MAX_ARGS)
    {
        line->argc = OPT_MAX_ARGS;
    }

    {
        int i;

        for (i = 0; i < line->argc; i++)
        {
            strncpy (line->args[i], tokens[i + 1], OPT_ARG_MAX - 1);
            line->args[i][OPT_ARG_MAX - 1] = '\0';
        }
    }
}

static void append_parsed_line (Line **arr, int *count, int *cap,
                                const char *text)
{
    Line *line;

    if (*count >= *cap)
    {
        *cap = (*cap == 0) ? 1024 : *cap * 2;
        *arr = (Line *) xrealloc (*arr, (size_t) *cap * sizeof (Line));
    }

    line = &(*arr)[*count];
    memset (line, 0, sizeof (Line));
    line->text = xstrdup (text);
    line->active = 1;
    parse_line (line);
    (*count)++;
}

static void add_line (const char *text)
{
    append_parsed_line (&lines, &nlines, &line_cap, text);
}

/* ------------------------------------------------------------------------- */
/* data constants                                                            */
/* ------------------------------------------------------------------------- */

static int parse_number_token (const char *token, long long *value)
{
    char buf[OPT_ARG_MAX];
    char *ptr;
    char *endptr;
    int base = 10;
    long long num;

    if (token == NULL || token[0] == '\0' || token[0] == '"')
    {
        return (0);
    }

    strncpy (buf, token, OPT_ARG_MAX - 1);
    buf[OPT_ARG_MAX - 1] = '\0';
    ptr = trim (buf);

    if (ptr[0] == '\0' || ptr[0] == '"')
    {
        return (0);
    }

    /* skip a type prefix like "I", "Q", "F", ... */
    if ((ptr[0] == 'I' || ptr[0] == 'F' || ptr[0] == 'W' ||
         ptr[0] == 'D' || ptr[0] == 'Q' || ptr[0] == 'B') &&
        (isdigit ((unsigned char) ptr[1]) || ptr[1] == '-' || ptr[1] == '+'))
    {
        ptr++;
    }

    if (ptr[0] == '&')
    {
        base = 16;
        ptr++;
    }
    else if (ptr[0] == '$')
    {
        base = 2;
        ptr++;
    }

    if (ptr[0] == '\0')
    {
        return (0);
    }

    errno = 0;
    num = strtoll (ptr, &endptr, base);
    if (endptr == ptr || errno == ERANGE)
    {
        return (0);
    }

    /* allow a trailing type suffix like "160Q" */
    while (*endptr != '\0')
    {
        if (*endptr == 'I' || *endptr == 'F' || *endptr == 'W' ||
            *endptr == 'D' || *endptr == 'Q' || *endptr == 'B' ||
            isspace ((unsigned char) *endptr))
        {
            endptr++;
        }
        else
        {
            return (0);
        }
    }

    *value = num;
    return (1);
}

static int compare_consts (const void *a, const void *b)
{
    const DataConst *ca = (const DataConst *) a;
    const DataConst *cb = (const DataConst *) b;
    int cmp = strcmp (ca->name, cb->name);

    if (cmp != 0)
    {
        return (cmp);
    }
    return (ca->order - cb->order);
}

static void add_const (const char *name)
{
    int i;

    for (i = 0; i < nconsts; i++)
    {
        if (strcmp (consts[i].name, name) == 0)
        {
            /* the assembler uses the first definition */
            return;
        }
    }

    if (nconsts >= const_cap)
    {
        const_cap = (const_cap == 0) ? 256 : const_cap * 2;
        consts = (DataConst *) xrealloc (consts,
                                         (size_t) const_cap * sizeof (DataConst));
    }

    memset (&consts[nconsts], 0, sizeof (DataConst));
    strncpy (consts[nconsts].name, name, OPT_ARG_MAX - 1);
    consts[nconsts].name[OPT_ARG_MAX - 1] = '\0';
    consts[nconsts].known = 0;
    consts[nconsts].order = nconsts;
    nconsts++;
}

static DataConst *find_const_linear (const char *name)
{
    int i;

    for (i = 0; i < nconsts; i++)
    {
        if (strcmp (consts[i].name, name) == 0)
        {
            return (&consts[i]);
        }
    }
    return (NULL);
}

static DataConst *find_const (const char *name)
{
    int low = 0;
    int high = nconsts - 1;

    while (low <= high)
    {
        int mid = low + (high - low) / 2;
        int cmp = strcmp (name, consts[mid].name);

        if (cmp < 0)
        {
            high = mid - 1;
        }
        else if (cmp > 0)
        {
            low = mid + 1;
        }
        else
        {
            /* the lowest "order" entry wins */
            while (mid > 0 && strcmp (consts[mid - 1].name, name) == 0)
            {
                mid--;
            }
            return (&consts[mid]);
        }
    }
    return (NULL);
}

static int data_const_value (const char *name, long long *value)
{
    DataConst *entry = find_const (name);

    if (entry != NULL && entry->known)
    {
        *value = entry->value;
        return (1);
    }
    return (0);
}

static void collect_data_constants (void)
{
    int in_data = 0;
    int i;
    char current_name[OPT_ARG_MAX] = "";
    int have_current = 0;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        char tokens[OPT_DATA_TOKENS][OPT_ARG_MAX];
        int count;

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".data") == 0)
            {
                in_data = 1;
            }
            else if (strcmp (line->op, ".dend") == 0 ||
                     strcmp (line->op, ".code") == 0 ||
                     strcmp (line->op, ".cend") == 0)
            {
                in_data = 0;
            }
            continue;
        }

        if (! in_data || line->kind == LINE_BLANK ||
            line->kind == LINE_COMMENT || line->kind == LINE_LABEL)
        {
            continue;
        }

        count = tokenize (line->text, tokens, OPT_DATA_TOKENS);
        if (count < 2)
        {
            continue;
        }

        if (strcmp (tokens[0], "@") == 0)
        {
            long long value;

            if (have_current && count >= 3)
            {
                DataConst *entry = find_const_linear (current_name);

                if (entry != NULL && ! entry->known &&
                    parse_number_token (tokens[2], &value))
                {
                    entry->known = 1;
                    entry->value = value;
                }
            }
            continue;
        }

        if (count >= 3)
        {
            int j;

            for (j = 0; j < nconsts; j++)
            {
                if (strcmp (consts[j].name, tokens[2]) == 0)
                {
                    break;
                }
            }
            if (j == nconsts)
            {
                add_const (tokens[2]);
            }

            strncpy (current_name, tokens[2], OPT_ARG_MAX - 1);
            current_name[OPT_ARG_MAX - 1] = '\0';
            have_current = 1;
        }
    }

    qsort (consts, (size_t) nconsts, sizeof (DataConst), compare_consts);
}

/* ------------------------------------------------------------------------- */
/* data symbols (used by the register promotion)                             */
/* ------------------------------------------------------------------------- */

static void add_symbol (const char *name, char type, long long count)
{
    int i;

    for (i = 0; i < nsymbols; i++)
    {
        if (strcmp (symbols[i].name, name) == 0)
        {
            /* duplicate definition: only optimize it if it is unambiguous */
            if (symbols[i].type != type || symbols[i].count != count)
            {
                symbols[i].ambiguous = 1;
            }
            return;
        }
    }

    if (nsymbols >= symbol_cap)
    {
        symbol_cap = (symbol_cap == 0) ? 256 : symbol_cap * 2;
        symbols = (DataSymbol *) xrealloc (symbols,
                                           (size_t) symbol_cap * sizeof (DataSymbol));
    }

    memset (&symbols[nsymbols], 0, sizeof (DataSymbol));
    strncpy (symbols[nsymbols].name, name, OPT_ARG_MAX - 1);
    symbols[nsymbols].name[OPT_ARG_MAX - 1] = '\0';
    symbols[nsymbols].type = type;
    symbols[nsymbols].count = count;
    nsymbols++;
}

static int compare_symbols (const void *a, const void *b)
{
    const DataSymbol *sa = (const DataSymbol *) a;
    const DataSymbol *sb = (const DataSymbol *) b;

    return (strcmp (sa->name, sb->name));
}

static void collect_data_symbols (void)
{
    int in_data = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        char tokens[OPT_DATA_TOKENS][OPT_ARG_MAX];
        int count;

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".data") == 0)
            {
                in_data = 1;
            }
            else if (strcmp (line->op, ".dend") == 0 ||
                     strcmp (line->op, ".code") == 0 ||
                     strcmp (line->op, ".cend") == 0)
            {
                in_data = 0;
            }
            continue;
        }

        if (! in_data || line->kind == LINE_BLANK ||
            line->kind == LINE_COMMENT || line->kind == LINE_LABEL)
        {
            continue;
        }

        count = tokenize (line->text, tokens, OPT_DATA_TOKENS);
        if (count < 3 || strlen (tokens[0]) != 1)
        {
            continue;
        }

        if (tokens[0][0] != 'B' && tokens[0][0] != 'W' &&
            tokens[0][0] != 'D' && tokens[0][0] != 'Q' &&
            tokens[0][0] != 'F')
        {
            continue;
        }

        {
            char *endptr;
            long long size;

            errno = 0;
            size = strtoll (tokens[1], &endptr, 10);
            if (endptr == tokens[1] || *endptr != '\0' || size < 0)
            {
                continue;
            }
            add_symbol (tokens[2], tokens[0][0], size);
        }
    }

    qsort (symbols, (size_t) nsymbols, sizeof (DataSymbol), compare_symbols);
}

/* ------------------------------------------------------------------------- */
/* register helpers                                                          */
/* ------------------------------------------------------------------------- */

static int opcode_index (const char *name)
{
    int i;

    for (i = 0; i < opcode_count; i++)
    {
        if (strcmp ((const char *) opcode[i].op, name) == 0)
        {
            return (i);
        }
    }
    return (-1);
}

static int opcode_type (int index, int arg)
{
    if (index < 0 || arg < 0 || arg >= 4)
    {
        return (-1);
    }
    return (opcode[index].type[arg]);
}

static int parse_register_token (const char *token)
{
    char buf[OPT_ARG_MAX];
    char *ptr;
    char *endptr;
    int base = 10;
    long long num;

    if (token == NULL || token[0] == '\0' || token[0] == '"')
    {
        return (-1);
    }

    strncpy (buf, token, OPT_ARG_MAX - 1);
    buf[OPT_ARG_MAX - 1] = '\0';
    ptr = trim (buf);

    if (ptr[0] == '\0')
    {
        return (-1);
    }

    /* register names may be written as "I3", "Q3", ... */
    if ((ptr[0] == 'I' || ptr[0] == 'F' || ptr[0] == 'W' ||
         ptr[0] == 'D' || ptr[0] == 'Q' || ptr[0] == 'B') &&
        (isdigit ((unsigned char) ptr[1]) || ptr[1] == '-' || ptr[1] == '+'))
    {
        ptr++;
    }

    if (ptr[0] == '&')
    {
        base = 16;
        ptr++;
    }
    else if (ptr[0] == '$')
    {
        base = 2;
        ptr++;
    }

    if (ptr[0] == '\0')
    {
        return (-1);
    }

    errno = 0;
    num = strtoll (ptr, &endptr, base);
    if (endptr == ptr || errno == ERANGE)
    {
        return (-1);
    }

    while (*endptr != '\0')
    {
        if (*endptr == 'I' || *endptr == 'F' || *endptr == 'W' ||
            *endptr == 'D' || *endptr == 'Q' || *endptr == 'B' ||
            isspace ((unsigned char) *endptr))
        {
            endptr++;
        }
        else
        {
            return (-1);
        }
    }

    if (num < 0 || num >= MAXREG)
    {
        return (-1);
    }
    return ((int) num);
}

static int reg_match (const char *a, const char *b)
{
    int ra;
    int rb;

    if (strcmp (a, b) == 0)
    {
        return (1);
    }

    ra = parse_register_token (a);
    rb = parse_register_token (b);
    return (ra >= 0 && rb >= 0 && ra == rb);
}

static int op_is (const Line *line, const char *name)
{
    return (strcmp (line->op, name) == 0);
}

static int is_push_op (const char *op)
{
    return (strcmp (op, "pushb") == 0 || strcmp (op, "pushw") == 0 ||
            strcmp (op, "pushdw") == 0 || strcmp (op, "pushqw") == 0 ||
            strcmp (op, "pushd") == 0);
}

static int is_pull_op (const char *op)
{
    return (strcmp (op, "pullb") == 0 || strcmp (op, "pullw") == 0 ||
            strcmp (op, "pulldw") == 0 || strcmp (op, "pullqw") == 0 ||
            strcmp (op, "pulld") == 0);
}

static int is_stpush_op (const char *op)
{
    return (strcmp (op, "stpushb") == 0 || strcmp (op, "stpushi") == 0 ||
            strcmp (op, "stpushd") == 0);
}

static int is_stpop_op (const char *op)
{
    return (strcmp (op, "stpopb") == 0 || strcmp (op, "stpopi") == 0 ||
            strcmp (op, "stpopd") == 0);
}

static int is_jump_op (const char *op)
{
    return (strcmp (op, "jmp") == 0 || strcmp (op, "jmpi") == 0 ||
            strcmp (op, "jmpa") == 0 || strcmp (op, "jsr") == 0 ||
            strcmp (op, "jsra") == 0 || strcmp (op, "rts") == 0);
}

static int instr_arg_reads (const Line *line, int arg)
{
    const char *op = line->op;

    if (strcmp (op, "movi") == 0 || strcmp (op, "movd") == 0 ||
        strcmp (op, "noti") == 0)
    {
        return (arg == 0);
    }

    if (strcmp (op, "loadl") == 0)
    {
        return (0);
    }

    if (is_push_op (op))
    {
        return (arg == 0 || arg == 1);
    }

    if (is_pull_op (op))
    {
        return (arg == 0 || arg == 1 || arg == 2);
    }

    if (is_stpush_op (op))
    {
        return (arg == 0);
    }

    if (is_stpop_op (op))
    {
        return (0);
    }

    if (strcmp (op, "loada") == 0 || strcmp (op, "load") == 0 ||
        strcmp (op, "loadd") == 0)
    {
        return (0);
    }

    if (strcmp (op, "intr0") == 0 || strcmp (op, "intr1") == 0)
    {
        return (1);
    }

    if (strcmp (op, "jmpi") == 0 || strcmp (op, "jmpa") == 0 ||
        strcmp (op, "jsra") == 0)
    {
        return (arg == 0);
    }

    if (strcmp (op, "inclsijmpi") == 0 || strcmp (op, "decgrijmpi") == 0)
    {
        return (arg == 0 || arg == 1);
    }

    if (is_jump_op (op))
    {
        return (0);
    }

    /* arithmetic and compare opcodes: destination is the last argument */
    return (arg != 2);
}

static int instr_arg_writes (const Line *line, int arg)
{
    const char *op = line->op;

    if (strcmp (op, "movi") == 0 || strcmp (op, "movd") == 0 ||
        strcmp (op, "noti") == 0)
    {
        return (arg == 1);
    }

    if (strcmp (op, "loadl") == 0)
    {
        return (arg == 1);
    }

    if (is_push_op (op))
    {
        return (arg == 2);
    }

    if (is_pull_op (op))
    {
        return (0);
    }

    if (is_stpush_op (op))
    {
        return (0);
    }

    if (is_stpop_op (op))
    {
        return (arg == 0);
    }

    if (strcmp (op, "loada") == 0 || strcmp (op, "load") == 0 ||
        strcmp (op, "loadd") == 0)
    {
        return (arg == 2);
    }

    if (strcmp (op, "intr0") == 0 || strcmp (op, "intr1") == 0)
    {
        return (0);
    }

    if (strcmp (op, "inclsijmpi") == 0 || strcmp (op, "decgrijmpi") == 0)
    {
        return (arg == 0);
    }

    if (is_jump_op (op))
    {
        return (0);
    }

    return (arg == 2);
}

static int instr_arg_is_register (const Line *line, int arg)
{
    int index = opcode_index (line->op);
    int type;

    /* the first argument of an interrupt is the interrupt number */
    if ((strcmp (line->op, "intr0") == 0 ||
         strcmp (line->op, "intr1") == 0) && arg == 0)
    {
        return (0);
    }

    if (index < 0)
    {
        return (parse_register_token (line->args[arg]) >= 0);
    }

    type = opcode_type (index, arg);
    return (type == I_REG || type == D_REG || type == ALL);
}

static int instr_reads_reg (const Line *line, int reg)
{
    int arg;

    if (line->kind != LINE_INSTR)
    {
        return (0);
    }

    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        if (instr_arg_is_register (line, arg) &&
            instr_arg_reads (line, arg) &&
            parse_register_token (line->args[arg]) == reg)
        {
            return (1);
        }
    }
    return (0);
}

static int instr_writes_reg (const Line *line, int reg)
{
    int arg;

    if (line->kind != LINE_INSTR)
    {
        return (0);
    }

    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        if (instr_arg_is_register (line, arg) &&
            instr_arg_writes (line, arg) &&
            parse_register_token (line->args[arg]) == reg)
        {
            return (1);
        }
    }
    return (0);
}

/*
 * Integer and double registers use separate banks, so address register
 * liveness must ignore instructions which only touch the double bank.
 */
static int instr_arg_is_ireg (const Line *line, int arg)
{
    int index = opcode_index (line->op);
    int type;

    if ((strcmp (line->op, "intr0") == 0 ||
         strcmp (line->op, "intr1") == 0) && arg == 0)
    {
        return (0);
    }

    if (index < 0)
    {
        return (parse_register_token (line->args[arg]) >= 0);
    }

    type = opcode_type (index, arg);
    return (type == I_REG || type == ALL);
}

static int instr_reads_ireg (const Line *line, int reg)
{
    int arg;

    if (line->kind != LINE_INSTR)
    {
        return (0);
    }

    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        if (instr_arg_is_ireg (line, arg) &&
            instr_arg_reads (line, arg) &&
            parse_register_token (line->args[arg]) == reg)
        {
            return (1);
        }
    }
    return (0);
}

static int instr_writes_ireg (const Line *line, int reg)
{
    int arg;

    if (line->kind != LINE_INSTR)
    {
        return (0);
    }

    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        if (instr_arg_is_ireg (line, arg) &&
            instr_arg_writes (line, arg) &&
            parse_register_token (line->args[arg]) == reg)
        {
            return (1);
        }
    }
    return (0);
}

static int instr_arg_is_dreg (const Line *line, int arg)
{
    int index = opcode_index (line->op);
    int type;

    if ((strcmp (line->op, "intr0") == 0 ||
         strcmp (line->op, "intr1") == 0) && arg == 0)
    {
        return (0);
    }

    if (index < 0)
    {
        return (parse_register_token (line->args[arg]) >= 0);
    }

    type = opcode_type (index, arg);
    return (type == D_REG || type == ALL);
}

static int instr_writes_dreg (const Line *line, int reg)
{
    int arg;

    if (line->kind != LINE_INSTR)
    {
        return (0);
    }

    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        if (instr_arg_is_dreg (line, arg) &&
            instr_arg_writes (line, arg) &&
            parse_register_token (line->args[arg]) == reg)
        {
            return (1);
        }
    }
    return (0);
}

static int instr_arg_is_label (const Line *line, int arg)
{
    int index = opcode_index (line->op);

    if (index < 0)
    {
        return (0);
    }
    return (opcode_type (index, arg) == LABEL);
}

/* ------------------------------------------------------------------------- */
/* navigation helpers                                                        */
/* ------------------------------------------------------------------------- */

static int next_line_any (int from)
{
    int i;

    for (i = from + 1; i < nlines; i++)
    {
        if (! lines[i].active)
        {
            continue;
        }
        if (lines[i].kind == LINE_BLANK || lines[i].kind == LINE_COMMENT)
        {
            continue;
        }
        return (i);
    }
    return (-1);
}

static int next_instr_here (int from)
{
    int i;

    for (i = from + 1; i < nlines; i++)
    {
        if (! lines[i].active)
        {
            continue;
        }
        if (lines[i].kind == LINE_BLANK || lines[i].kind == LINE_COMMENT)
        {
            continue;
        }
        if (lines[i].kind != LINE_INSTR)
        {
            return (-1);
        }
        return (i);
    }
    return (-1);
}

static int prev_instr_here (int from)
{
    int i;

    for (i = from - 1; i >= 0; i--)
    {
        if (! lines[i].active)
        {
            continue;
        }
        if (lines[i].kind == LINE_BLANK || lines[i].kind == LINE_COMMENT)
        {
            continue;
        }
        if (lines[i].kind != LINE_INSTR)
        {
            return (-1);
        }
        return (i);
    }
    return (-1);
}

static int find_label (const char *label)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        if (lines[i].active && lines[i].kind == LINE_LABEL &&
            strcmp (lines[i].op, label) == 0)
        {
            return (i);
        }
    }
    return (-1);
}

static int count_label_refs (const char *label)
{
    int count = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        int arg;

        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < lines[i].argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_label (&lines[i], arg) &&
                strcmp (lines[i].args[arg], label) == 0)
            {
                count++;
            }
        }
    }
    return (count);
}

static int has_indirect_label_ref (const char *label)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        int arg;

        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        if (! (op_is (&lines[i], "loadl") || op_is (&lines[i], "jsr")))
        {
            continue;
        }

        for (arg = 0; arg < lines[i].argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_label (&lines[i], arg) &&
                strcmp (lines[i].args[arg], label) == 0)
            {
                return (1);
            }
        }
    }
    return (0);
}

/* returns 1 if "reg" is read before it is written in the given range */
static int reg_read_before_write (int start, int end, int reg)
{
    int seen_write = 0;
    int i;

    for (i = start; i <= end; i++)
    {
        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        if (instr_reads_reg (&lines[i], reg) && ! seen_write)
        {
            return (1);
        }

        if (instr_writes_reg (&lines[i], reg))
        {
            seen_write = 1;
        }
    }
    return (0);
}

/* integer register variant of reg_read_before_write() */
static int reg_read_before_write_ireg (int start, int end, int reg)
{
    int seen_write = 0;
    int i;

    for (i = start; i <= end; i++)
    {
        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        if (instr_reads_ireg (&lines[i], reg) && ! seen_write)
        {
            return (1);
        }

        if (instr_writes_ireg (&lines[i], reg))
        {
            seen_write = 1;
        }
    }
    return (0);
}

/* returns 1 if the data variable address is loaded in the given range */
static int data_addr_used (int start, int end, const char *name)
{
    int i;

    for (i = start; i <= end; i++)
    {
        Line *line;

        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        line = &lines[i];

        if (op_is (line, "load") &&
            line->argc >= 1 && strcmp (line->args[0], name) == 0)
        {
            return (1);
        }
    }
    return (0);
}

/* returns 1 if the data variable value is read before a store to it */
static int data_read_before_store (int start, int end, const char *name)
{
    int seen_store = 0;
    int i;

    for (i = start; i <= end; i++)
    {
        Line *line;

        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        line = &lines[i];

        if (op_is (line, "load") &&
            line->argc >= 1 && strcmp (line->args[0], name) == 0)
        {
            seen_store = 1;
        }

        if ((op_is (line, "loada") || op_is (line, "loadd")) &&
            line->argc >= 1 && strcmp (line->args[0], name) == 0 &&
            ! seen_store)
        {
            return (1);
        }
    }
    return (0);
}

/* ------------------------------------------------------------------------- */
/* constant tracking for the simple register loop optimization               */
/* ------------------------------------------------------------------------- */

static int reg_known[MAXREG];
static long long reg_value[MAXREG];

static void regs_invalidate_all (void)
{
    memset (reg_known, 0, sizeof (reg_known));
}

static void regs_set (const char *reg, long long value)
{
    int r = parse_register_token (reg);

    if (r >= 0)
    {
        reg_known[r] = 1;
        reg_value[r] = value;
    }
}

static void regs_unknown (const char *reg)
{
    int r = parse_register_token (reg);

    if (r >= 0)
    {
        reg_known[r] = 0;
    }
}

static int regs_get (const char *reg, long long *value)
{
    int r = parse_register_token (reg);

    if (r >= 0 && reg_known[r])
    {
        *value = reg_value[r];
        return (1);
    }
    return (0);
}

static int intr0_readonly (const Line *line)
{
    long long interrupt;

    /*
     * The print and delay interrupts don't write integer registers.
     */
    if (line->argc >= 1 && parse_number_token (line->args[0], &interrupt) &&
        (interrupt == 4 || interrupt == 5 || interrupt == 6 ||
         interrupt == 7 || interrupt == 8 || interrupt == 14))
    {
        return (1);
    }
    return (0);
}

/* update the tracked register constants after an instruction */
static void update_regs (const Line *line)
{
    if (line->kind != LINE_INSTR)
    {
        return;
    }

    if (strcmp (line->op, "loada") == 0)
    {
        long long value;

        if (line->argc >= 3)
        {
            long long offset;

            if (parse_number_token (line->args[1], &offset) && offset == 0 &&
                data_const_value (line->args[0], &value))
            {
                regs_set (line->args[2], value);
            }
            else
            {
                regs_unknown (line->args[2]);
            }
        }
        return;
    }

    if (strcmp (line->op, "movi") == 0)
    {
        long long value;

        if (line->argc >= 2)
        {
            if (regs_get (line->args[0], &value))
            {
                regs_set (line->args[1], value);
            }
            else
            {
                regs_unknown (line->args[1]);
            }
        }
        return;
    }

    if (strcmp (line->op, "addi") == 0 || strcmp (line->op, "subi") == 0)
    {
        long long a;
        long long b;

        if (line->argc >= 3 && regs_get (line->args[0], &a) &&
            regs_get (line->args[1], &b))
        {
            if (strcmp (line->op, "addi") == 0)
            {
                regs_set (line->args[2], a + b);
            }
            else
            {
                regs_set (line->args[2], a - b);
            }
        }
        else if (line->argc >= 3)
        {
            regs_unknown (line->args[2]);
        }
        return;
    }

    if (strcmp (line->op, "intr0") == 0)
    {
        if (intr0_readonly (line))
        {
            return;
        }
        regs_invalidate_all ();
        return;
    }

    if (is_jump_op (line->op) || strcmp (line->op, "intr1") == 0)
    {
        regs_invalidate_all ();
        return;
    }

    if (strcmp (line->op, "inclsijmpi") == 0 ||
        strcmp (line->op, "decgrijmpi") == 0)
    {
        if (line->argc >= 1)
        {
            regs_unknown (line->args[0]);
        }
        return;
    }

    /* invalidate every written register */
    {
        int arg;

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_register (line, arg) &&
                instr_arg_writes (line, arg))
            {
                regs_unknown (line->args[arg]);
            }
        }
    }
}

/* find the instruction that references a label, or -1 */
static int find_label_ref_index (const char *label)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        int arg;

        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < lines[i].argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_label (&lines[i], arg) &&
                strcmp (lines[i].args[arg], label) == 0)
            {
                return (i);
            }
        }
    }
    return (-1);
}

/*
 * Look backwards for the last definition of "reg" and return its constant
 * value. Only simple "loada constant" definitions are accepted. Labels are
 * crossed only if they have exactly one reference and that reference cannot
 * skip the definition.
 */
static int find_known_def_before (int before, int reg, long long *value)
{
    int def_index = -1;
    int i;

    for (i = before - 1; i >= 0; i--)
    {
        Line *line = &lines[i];
        long long offset;
        long long const_value;

        if (! line->active || line->kind == LINE_BLANK ||
            line->kind == LINE_COMMENT)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            return (0);
        }

        if (line->kind == LINE_LABEL)
        {
            continue;
        }

        if (line->kind != LINE_INSTR)
        {
            continue;
        }

        if (strcmp (line->op, "intr0") == 0)
        {
            if (intr0_readonly (line))
            {
                continue;
            }
            return (0);
        }

        if (strcmp (line->op, "intr1") == 0 || is_jump_op (line->op) ||
            strcmp (line->op, "jsr") == 0 || strcmp (line->op, "rts") == 0 ||
            strcmp (line->op, "loadl") == 0)
        {
            return (0);
        }

        if (instr_writes_reg (line, reg))
        {
            if (! op_is (line, "loada") || line->argc < 3 ||
                ! parse_number_token (line->args[1], &offset) || offset != 0 ||
                ! data_const_value (line->args[0], &const_value))
            {
                return (0);
            }

            *value = const_value;
            def_index = i;
            break;
        }
    }

    if (def_index < 0)
    {
        return (0);
    }

    /* labels between the definition and the use must not skip it */
    for (i = def_index + 1; i < before; i++)
    {
        Line *line = &lines[i];

        if (! line->active || line->kind != LINE_LABEL)
        {
            continue;
        }

        if (has_indirect_label_ref (line->op) ||
            count_label_refs (line->op) != 1)
        {
            return (0);
        }

        if (find_label_ref_index (line->op) < def_index)
        {
            return (0);
        }
    }

    return (1);
}

static int try_simple_loop (int index)
{
    Line *inc = &lines[index];
    int cmp_index;
    int jmp_index;
    Line *cmp;
    Line *jmp;
    long long one_value;
    int label_index;
    int cond_reg;
    int counter_reg;
    int limit_reg;
    int i;
    char replacement[OPT_ARG_MAX * 4];

    if (! (op_is (inc, "addi") || op_is (inc, "subi")) || inc->argc < 3)
    {
        return (0);
    }

    if (! reg_match (inc->args[0], inc->args[2]))
    {
        return (0);
    }

    if (! regs_get (inc->args[1], &one_value))
    {
        int inc_reg = parse_register_token (inc->args[1]);

        if (inc_reg < 0 ||
            ! find_known_def_before (index, inc_reg, &one_value))
        {
            return (0);
        }
    }

    if (one_value != 1)
    {
        return (0);
    }

    cmp_index = next_instr_here (index);
    if (cmp_index < 0)
    {
        return (0);
    }
    cmp = &lines[cmp_index];

    if (op_is (inc, "addi"))
    {
        if (! op_is (cmp, "lsi") || cmp->argc < 3)
        {
            return (0);
        }
    }
    else
    {
        if (! op_is (cmp, "gri") || cmp->argc < 3)
        {
            return (0);
        }
    }

    if (! reg_match (cmp->args[0], inc->args[2]))
    {
        return (0);
    }

    jmp_index = next_instr_here (cmp_index);
    if (jmp_index < 0)
    {
        return (0);
    }
    jmp = &lines[jmp_index];

    if (! op_is (jmp, "jmpi") || jmp->argc < 2)
    {
        return (0);
    }

    if (! reg_match (jmp->args[0], cmp->args[2]))
    {
        return (0);
    }

    label_index = find_label (jmp->args[1]);
    if (label_index < 0 || label_index >= index)
    {
        return (0);
    }

    cond_reg = parse_register_token (cmp->args[2]);
    counter_reg = parse_register_token (cmp->args[0]);
    limit_reg = parse_register_token (cmp->args[1]);

    if (cond_reg < 0 || cond_reg == counter_reg || cond_reg == limit_reg)
    {
        return (0);
    }

    /* the condition register must not be read in the loop body */
    for (i = label_index + 1; i < index; i++)
    {
        if (lines[i].active && lines[i].kind == LINE_INSTR &&
            instr_reads_reg (&lines[i], cond_reg))
        {
            return (0);
        }
    }

    /* and it must not be read before it is overwritten after the loop */
    for (i = jmp_index + 1; i < nlines; i++)
    {
        if (! lines[i].active || lines[i].kind != LINE_INSTR)
        {
            continue;
        }

        if (instr_reads_reg (&lines[i], cond_reg))
        {
            return (0);
        }
        if (instr_writes_reg (&lines[i], cond_reg))
        {
            break;
        }
    }

    snprintf (replacement, sizeof (replacement), "%s %s, %s, %s",
              op_is (inc, "addi") ? "inclsijmpi" : "decgrijmpi",
              cmp->args[0], cmp->args[1], jmp->args[1]);

    free (inc->replace);
    inc->replace = xstrdup (replacement);
    lines[cmp_index].active = 0;
    lines[jmp_index].active = 0;

    regs_unknown (inc->args[0]);
    regs_unknown (cmp->args[2]);

    return (1);
}

static void optimize_simple_loops (void)
{
    int in_code = 0;
    int i;

    regs_invalidate_all ();

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            regs_invalidate_all ();
            continue;
        }

        if (line->kind == LINE_LABEL)
        {
            regs_invalidate_all ();
            continue;
        }

        if (! in_code || line->kind != LINE_INSTR)
        {
            continue;
        }

        if (try_simple_loop (i))
        {
            regs_invalidate_all ();
        }
        else
        {
            update_regs (line);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* rotated compiler for/while loops                                          */
/* ------------------------------------------------------------------------- */

static int used_regs[MAXREG];
static int scratch_reg = -1;
static int scratch2_reg = -1;
static char scratch_name[16];
static char scratch2_name[16];
static int last_loop_end = -1;

static void mark_reg_value (const char *token)
{
    int reg = parse_register_token (token);

    if (reg >= 0)
    {
        used_regs[reg] = 1;
    }
}

static void compute_used_regs (void)
{
    int i;

    memset (used_regs, 0, sizeof (used_regs));

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_register (line, arg))
            {
                mark_reg_value (line->args[arg]);
            }
        }
    }

    scratch_reg = -1;
    scratch2_reg = -1;
}

/* reserve two unused registers for the rotated loop */
static int alloc_scratch (void)
{
    int i;

    scratch_reg = -1;
    scratch2_reg = -1;

    for (i = 0; i < MAXREG; i++)
    {
        if (! used_regs[i])
        {
            if (scratch_reg < 0)
            {
                scratch_reg = i;
            }
            else
            {
                scratch2_reg = i;
                break;
            }
        }
    }

    if (scratch_reg < 0 || scratch2_reg < 0)
    {
        return (0);
    }

    used_regs[scratch_reg] = 1;
    used_regs[scratch2_reg] = 1;

    snprintf (scratch_name, sizeof (scratch_name), "%d", scratch_reg);
    snprintf (scratch2_name, sizeof (scratch2_name), "%d", scratch2_reg);
    return (1);
}

/*
 * Match a top tested loop at a label and rotate it into a bottom tested
 * loop which uses the inclsijmpi/decgrijmpi superopcode.
 */
static int try_rotated_loop (int label_index)
{
    Line *cond_label = &lines[label_index];
    int load_var_i;
    int load_lim_i;
    int cmp_i;
    int jmpi_i;
    int spill = 0;
    int f_load_i;
    int f_store_i;
    int f_reload_i = -1;
    int false_jmp_i;
    int body_i;
    int end_i;
    int back_jmp_i;
    int store_i;
    int addr_i;
    int arith_i;
    int one_i;
    int var_i;
    int inc;

    Line *load_var;
    Line *load_lim;
    Line *cmp;
    Line *jmpi;
    Line *store;
    Line *addr;
    Line *arith;
    Line *one;
    Line *var;

    long long offset;
    long long one_value;
    int rc;
    int rl;
    int rcond;
    int rj = -1;
    int rt = -1;
    int rc2;
    int rone;
    int rd;
    int ra;

    char body_label[OPT_ARG_MAX];
    char end_label[OPT_ARG_MAX];
    char f_name[OPT_ARG_MAX];
    char replacement[OPT_ARG_MAX * 16];
    char prologue[OPT_ARG_MAX * 3];

    if (cond_label->kind != LINE_LABEL)
    {
        return (0);
    }

    load_var_i = next_instr_here (label_index);
    if (load_var_i < 0)
    {
        return (0);
    }
    load_var = &lines[load_var_i];
    if (! op_is (load_var, "loada") || load_var->argc < 3)
    {
        return (0);
    }
    if (! parse_number_token (load_var->args[1], &offset) || offset != 0)
    {
        return (0);
    }

    load_lim_i = next_instr_here (load_var_i);
    if (load_lim_i < 0)
    {
        return (0);
    }
    load_lim = &lines[load_lim_i];
    if (! op_is (load_lim, "loada") || load_lim->argc < 3)
    {
        return (0);
    }
    if (! parse_number_token (load_lim->args[1], &offset) || offset != 0)
    {
        return (0);
    }

    cmp_i = next_instr_here (load_lim_i);
    if (cmp_i < 0)
    {
        return (0);
    }
    cmp = &lines[cmp_i];
    if (! (op_is (cmp, "lsi") || op_is (cmp, "gri")) || cmp->argc < 3)
    {
        return (0);
    }

    if (! reg_match (cmp->args[0], load_var->args[2]) ||
        ! reg_match (cmp->args[1], load_lim->args[2]))
    {
        return (0);
    }

    inc = op_is (cmp, "lsi") ? 1 : 0;
    rcond = parse_register_token (cmp->args[2]);
    rc = parse_register_token (load_var->args[2]);
    rl = parse_register_token (load_lim->args[2]);

    if (rcond < 0 || rc < 0 || rl < 0)
    {
        return (0);
    }
    if (rc == rl || rc == rcond || rl == rcond)
    {
        return (0);
    }
    if (strcmp (load_var->args[0], load_lim->args[0]) == 0)
    {
        return (0);
    }

    /* condition spill to a memory variable "f" (optional) */
    {
        int next = next_instr_here (cmp_i);

        if (next < 0)
        {
            return (0);
        }

        if (op_is (&lines[next], "jmpi"))
        {
            jmpi_i = next;
        }
        else
        {
            if (! op_is (&lines[next], "load"))
            {
                return (0);
            }
            f_load_i = next;
            if (! parse_number_token (lines[f_load_i].args[1], &offset) ||
                offset != 0)
            {
                return (0);
            }

            f_store_i = next_instr_here (f_load_i);
            if (f_store_i < 0 || ! op_is (&lines[f_store_i], "pullqw") ||
                lines[f_store_i].argc < 3)
            {
                return (0);
            }
            if (! reg_match (lines[f_store_i].args[0], cmp->args[2]) ||
                ! reg_match (lines[f_store_i].args[1], lines[f_load_i].args[2]))
            {
                return (0);
            }
            if (! parse_number_token (lines[f_store_i].args[2], &offset) ||
                offset != 0)
            {
                return (0);
            }

            f_reload_i = next_instr_here (f_store_i);
            if (f_reload_i < 0 || ! op_is (&lines[f_reload_i], "loada") ||
                lines[f_reload_i].argc < 3)
            {
                return (0);
            }
            if (strcmp (lines[f_reload_i].args[0], lines[f_load_i].args[0]) != 0)
            {
                return (0);
            }
            if (! parse_number_token (lines[f_reload_i].args[1], &offset) ||
                offset != 0)
            {
                return (0);
            }

            jmpi_i = next_instr_here (f_reload_i);
            if (jmpi_i < 0 || ! op_is (&lines[jmpi_i], "jmpi"))
            {
                return (0);
            }

            strncpy (f_name, lines[f_load_i].args[0], OPT_ARG_MAX - 1);
            f_name[OPT_ARG_MAX - 1] = '\0';
            rt = parse_register_token (lines[f_load_i].args[2]);
            rj = parse_register_token (lines[f_reload_i].args[2]);
            spill = 1;
        }
    }

    jmpi = &lines[jmpi_i];
    if (jmpi->argc < 2)
    {
        return (0);
    }
    if (! reg_match (jmpi->args[0], spill ? lines[f_reload_i].args[2] : cmp->args[2]))
    {
        return (0);
    }

    strncpy (body_label, jmpi->args[1], OPT_ARG_MAX - 1);
    body_label[OPT_ARG_MAX - 1] = '\0';

    false_jmp_i = next_instr_here (jmpi_i);
    if (false_jmp_i < 0 || ! op_is (&lines[false_jmp_i], "jmp"))
    {
        return (0);
    }
    if (lines[false_jmp_i].argc < 1)
    {
        return (0);
    }
    strncpy (end_label, lines[false_jmp_i].args[0], OPT_ARG_MAX - 1);
    end_label[OPT_ARG_MAX - 1] = '\0';

    body_i = next_line_any (false_jmp_i);
    if (body_i < 0 || lines[body_i].kind != LINE_LABEL ||
        strcmp (lines[body_i].op, body_label) != 0)
    {
        return (0);
    }

    end_i = find_label (end_label);
    if (end_i < 0 || end_i <= body_i)
    {
        return (0);
    }

    /* the body label must only be used by the condition jump */
    if (count_label_refs (body_label) != 1)
    {
        return (0);
    }

    /* no computed jump or call into the condition label */
    if (has_indirect_label_ref (body_label) || has_indirect_label_ref (cond_label->op))
    {
        return (0);
    }

    /* loop back edge must be the last instruction before the end label */
    back_jmp_i = prev_instr_here (end_i);
    if (back_jmp_i < 0 || ! op_is (&lines[back_jmp_i], "jmp") ||
        lines[back_jmp_i].argc < 1 ||
        strcmp (lines[back_jmp_i].args[0], cond_label->op) != 0)
    {
        return (0);
    }
    store_i = prev_instr_here (back_jmp_i);
    addr_i = store_i >= 0 ? prev_instr_here (store_i) : -1;
    arith_i = addr_i >= 0 ? prev_instr_here (addr_i) : -1;
    one_i = arith_i >= 0 ? prev_instr_here (arith_i) : -1;
    var_i = one_i >= 0 ? prev_instr_here (one_i) : -1;

    if (var_i < 0 || var_i <= body_i)
    {
        return (0);
    }

    var = &lines[var_i];
    one = &lines[one_i];
    arith = &lines[arith_i];
    addr = &lines[addr_i];
    store = &lines[store_i];

    if (! op_is (var, "loada") || var->argc < 3)
    {
        return (0);
    }
    if (! parse_number_token (var->args[1], &offset) || offset != 0)
    {
        return (0);
    }
    if (strcmp (var->args[0], load_var->args[0]) != 0)
    {
        return (0);
    }

    if (! op_is (one, "loada") || one->argc < 3)
    {
        return (0);
    }
    if (! parse_number_token (one->args[1], &offset) || offset != 0)
    {
        return (0);
    }
    if (! data_const_value (one->args[0], &one_value) || one_value != 1)
    {
        return (0);
    }

    if (inc)
    {
        if (! op_is (arith, "addi") || arith->argc < 3)
        {
            return (0);
        }
    }
    else
    {
        if (! op_is (arith, "subi") || arith->argc < 3)
        {
            return (0);
        }
    }

    if (! reg_match (arith->args[0], var->args[2]) ||
        ! reg_match (arith->args[1], one->args[2]))
    {
        return (0);
    }

    if (! op_is (addr, "load") || addr->argc < 3)
    {
        return (0);
    }
    if (! parse_number_token (addr->args[1], &offset) || offset != 0)
    {
        return (0);
    }
    if (strcmp (addr->args[0], load_var->args[0]) != 0)
    {
        return (0);
    }

    if (! op_is (store, "pullqw") || store->argc < 3)
    {
        return (0);
    }
    if (! reg_match (store->args[0], arith->args[2]) ||
        ! reg_match (store->args[1], addr->args[2]))
    {
        return (0);
    }
    if (! parse_number_token (store->args[2], &offset) || offset != 0)
    {
        return (0);
    }

    rc2 = parse_register_token (var->args[2]);
    rone = parse_register_token (one->args[2]);
    rd = parse_register_token (arith->args[2]);
    ra = parse_register_token (addr->args[2]);

    if (rc2 < 0 || rone < 0 || rd < 0 || ra < 0)
    {
        return (0);
    }

    /* temporaries of the removed bottom must be written before they are read
       in the loop body */
    if (reg_read_before_write (body_i + 1, var_i - 1, rc) ||
        reg_read_before_write (body_i + 1, var_i - 1, rl) ||
        reg_read_before_write (body_i + 1, var_i - 1, rc2) ||
        reg_read_before_write (body_i + 1, var_i - 1, rone) ||
        reg_read_before_write (body_i + 1, var_i - 1, rd) ||
        reg_read_before_write (body_i + 1, var_i - 1, ra))
    {
        return (0);
    }

    /* the body must not store to the loop counter through its address */
    if (data_addr_used (body_i + 1, var_i - 1, load_var->args[0]))
    {
        return (0);
    }

    if (spill)
    {
        if (reg_read_before_write (body_i + 1, var_i - 1, rt) ||
            reg_read_before_write (body_i + 1, var_i - 1, rj) ||
            reg_read_before_write (body_i + 1, var_i - 1, rcond) ||
            data_read_before_store (body_i + 1, var_i - 1, f_name))
        {
            return (0);
        }
    }

    if (! alloc_scratch ())
    {
        return (0);
    }

    /* use an unused register as the loop counter in the rotated loop */
    {
        char cmp_replacement[OPT_ARG_MAX * 4];
        char init_copy[OPT_ARG_MAX * 2];

        snprintf (cmp_replacement, sizeof (cmp_replacement), "%s %s, %s, %s",
                  inc ? "lsi" : "gri", scratch_name, load_lim->args[2],
                  cmp->args[2]);
        free (lines[cmp_i].replace);
        lines[cmp_i].replace = xstrdup (cmp_replacement);

        snprintf (init_copy, sizeof (init_copy), "movi %s, %s",
                  load_var->args[2], scratch_name);
        append_extra (&lines[load_var_i].post, init_copy);
    }

    /* build the new body prologue: store the current counter value */
    snprintf (prologue, sizeof (prologue),
              "load %s, 0, %s\npullqw %s, %s, 0",
              load_var->args[0], scratch2_name, scratch_name, scratch2_name);

    /* build the new loop bottom */
    {
        size_t pos = 0;
        int n;

        n = snprintf (replacement + pos, sizeof (replacement) - pos,
                      "loada %s, 0, %s\n%s %s, %s, %s",
                      load_lim->args[0], load_lim->args[2],
                      inc ? "inclsijmpi" : "decgrijmpi",
                      scratch_name, load_lim->args[2], body_label);
        if (n < 0)
        {
            return (0);
        }
        pos += (size_t) n;

        /* on exit the condition is false, like in the original loop */
        n = snprintf (replacement + pos, sizeof (replacement) - pos,
                      "\n%s %s, %s, %s",
                      inc ? "lsi" : "gri", scratch_name,
                      load_lim->args[2], cmp->args[2]);
        if (n < 0)
        {
            return (0);
        }
        pos += (size_t) n;

        if (spill)
        {
            n = snprintf (replacement + pos, sizeof (replacement) - pos,
                          "\nload %s, 0, %s\npullqw %s, %s, 0",
                          f_name, scratch2_name, cmp->args[2], scratch2_name);
            if (n < 0)
            {
                return (0);
            }
            pos += (size_t) n;
        }

        n = snprintf (replacement + pos, sizeof (replacement) - pos,
                      "\nload %s, 0, %s\npullqw %s, %s, 0\njmp %s",
                      load_var->args[0], scratch2_name,
                      scratch_name, scratch2_name, end_label);
        if (n < 0)
        {
            return (0);
        }
    }

    append_extra (&lines[body_i].post, prologue);

    free (var->replace);
    var->replace = xstrdup (replacement);

    lines[one_i].active = 0;
    lines[arith_i].active = 0;
    lines[addr_i].active = 0;
    lines[store_i].active = 0;
    lines[back_jmp_i].active = 0;

    last_loop_end = end_i;

    return (1);
}

static void optimize_rotated_loops (void)
{
    int in_code = 0;
    int i;
    int active_count = 0;
    int active_end[MAXREG / 2];
    int active_r1[MAXREG / 2];
    int active_r2[MAXREG / 2];

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int j = 0;

        while (j < active_count)
        {
            if (active_end[j] <= i)
            {
                used_regs[active_r1[j]] = 0;
                used_regs[active_r2[j]] = 0;

                active_count--;
                active_end[j] = active_end[active_count];
                active_r1[j] = active_r1[active_count];
                active_r2[j] = active_r2[active_count];
            }
            else
            {
                j++;
            }
        }

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (in_code && line->kind == LINE_LABEL)
        {
            if (try_rotated_loop (i) && active_count < MAXREG / 2)
            {
                active_end[active_count] = last_loop_end;
                active_r1[active_count] = scratch_reg;
                active_r2[active_count] = scratch2_reg;
                active_count++;
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* -O2/-O4: register promotion of function local scalars                     */
/* ------------------------------------------------------------------------- */

#define PROMO_READ     1
#define PROMO_STORE    2

typedef struct
{
    int line;                                   /* loada/loadd or load line */
    int store_line;                             /* pullqw/pulld line, -1 for a read */
    int kind;
    int value_reg;                              /* destination/source register */
    int addr_reg;                               /* address register of a store */
} PromoRef;

typedef struct
{
    int symbol;                                 /* index into symbols[] */
    int reg;                                    /* assigned register, -1 if none */
    int owner;                                  /* function label line */
    int owner_end;                              /* first line after the function */
    int is_double;
    int reads;
    int writes;
    int rts_count;
    int full;                                   /* value lives only in the register */
    int entry_load;
    int exit_store;
    int dead;                                   /* no reads: remove all stores */
    int benefit;
    int enabled;
    PromoRef *refs;
    int nrefs;
} PromoPlan;

typedef struct
{
    int *edges;
    int nedges;
    int cap;
    int unsafe;                                 /* computed call: don't optimize */
} FuncNode;

static int *func_starts = NULL;
static int nfunc_starts = 0;
static FuncNode *func_nodes = NULL;
static int func_nodes_count = 0;
static int *func_skip = NULL;

static int compare_int (const void *a, const void *b)
{
    int ia = *(const int *) a;
    int ib = *(const int *) b;

    return (ia < ib) ? -1 : (ia > ib);
}

static void add_function_start (int index)
{
    int i;

    if (index < 0)
    {
        return;
    }

    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_starts[i] == index)
        {
            return;
        }
    }

    func_starts = (int *) xrealloc (func_starts,
                                    (size_t) (nfunc_starts + 1) * sizeof (int));
    func_starts[nfunc_starts] = index;
    nfunc_starts++;
}

static int function_ordinal (int line_index)
{
    int i;

    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_starts[i] == line_index)
        {
            return (i);
        }
    }
    return (-1);
}

static int function_region_end (int start)
{
    int i;

    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_starts[i] == start)
        {
            return ((i + 1 < nfunc_starts) ? func_starts[i + 1] : nlines);
        }
    }
    return (nlines);
}

/* the function entry whose region contains "index", or -1 */
static int function_start_containing (int index)
{
    int best = -1;
    int i;

    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_starts[i] <= index && func_starts[i] > best)
        {
            best = func_starts[i];
        }
    }
    return (best);
}

/*
 * Labels passed to "intr0 253" as the JIT start/end address are code
 * addresses, not function entries.  Treating them as function entries splits
 * the surrounding function and can place read-only global entry loads inside
 * the JIT region.  The JIT compiler flushes dirty registers at loop labels,
 * which can clobber values which are live across a back edge.
 */
static int *find_jit_boundary_labels (void)
{
    int *marked;
    int i;

    if (nlines <= 0)
    {
        return (NULL);
    }

    marked = (int *) xmalloc ((size_t) nlines * sizeof (int));
    memset (marked, 0, (size_t) nlines * sizeof (int));

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        long long intr;
        int start_reg;
        int end_reg;
        int start_resolved;
        int end_resolved;
        int j;

        if (! line->active || line->kind != LINE_INSTR ||
            ! op_is (line, "intr0") || line->argc < 3)
        {
            continue;
        }
        if (! parse_number_token (line->args[0], &intr) || intr != 253)
        {
            continue;
        }

        start_reg = parse_register_token (line->args[1]);
        end_reg = parse_register_token (line->args[2]);
        if (start_reg < 0 || end_reg < 0)
        {
            continue;
        }

        start_resolved = 0;
        end_resolved = 0;

        for (j = i - 1; j >= 0 && (! start_resolved || ! end_resolved); j--)
        {
            Line *prev = &lines[j];

            if (! prev->active)
            {
                continue;
            }
            if (prev->kind == LINE_BLANK || prev->kind == LINE_COMMENT)
            {
                continue;
            }
            if (prev->kind != LINE_INSTR)
            {
                break;
            }
            if (is_jump_op (prev->op) ||
                op_is (prev, "inclsijmpi") || op_is (prev, "decgrijmpi"))
            {
                break;
            }

            if (! start_resolved && instr_writes_ireg (prev, start_reg))
            {
                if (op_is (prev, "loadl") && prev->argc >= 2 &&
                    parse_register_token (prev->args[1]) == start_reg)
                {
                    int label_line = find_label (prev->args[0]);

                    if (label_line >= 0)
                    {
                        marked[label_line] = 1;
                    }
                }
                start_resolved = 1;
            }

            if (! end_resolved && instr_writes_ireg (prev, end_reg))
            {
                if (op_is (prev, "loadl") && prev->argc >= 2 &&
                    parse_register_token (prev->args[1]) == end_reg)
                {
                    int label_line = find_label (prev->args[0]);

                    if (label_line >= 0)
                    {
                        marked[label_line] = 1;
                    }
                }
                end_resolved = 1;
            }
        }
    }
    return (marked);
}

/*
 * Mark every line which belongs to a JIT region.  The optimizer must not
 * move or remove instructions across the loop labels of a JIT region: the
 * JIT compiler keeps its own register state at those labels and a rewrite
 * which is valid for the interpreter can be miscompiled by the JIT.
 */
static int *find_jit_region_mask (void)
{
    int *boundary;
    int *mask;
    int in_region = 0;
    int i;

    if (nlines <= 0)
    {
        return (NULL);
    }

    boundary = find_jit_boundary_labels ();
    mask = (int *) xmalloc ((size_t) nlines * sizeof (int));
    memset (mask, 0, (size_t) nlines * sizeof (int));

    for (i = 0; i < nlines; i++)
    {
        if (boundary != NULL && boundary[i])
        {
            in_region = ! in_region;
            mask[i] = 1;
        }
        else
        {
            mask[i] = in_region;
        }
    }

    free (boundary);
    return (mask);
}

/*
 * Function entries are "main", every label used by jsr or loadl and every
 * label which has compiler generated local variables ("name@function").
 * Labels which the JIT uses as code addresses are not function entries.
 */
static void build_function_starts (void)
{
    int *jit_labels;
    int i;

    free (func_starts);
    func_starts = NULL;
    nfunc_starts = 0;

    add_function_start (find_label (":main"));

    jit_labels = find_jit_boundary_labels ();

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }

        if (! (op_is (line, "jsr") || op_is (line, "loadl")))
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_label (line, arg))
            {
                int label_line = find_label (line->args[arg]);

                if (jit_labels != NULL && label_line >= 0 &&
                    jit_labels[label_line])
                {
                    continue;
                }
                add_function_start (label_line);
            }
        }
    }

    free (jit_labels);

    for (i = 0; i < nsymbols; i++)
    {
        DataSymbol *sym = &symbols[i];
        char label[OPT_ARG_MAX + 2];
        char *at;

        if ((sym->type != 'Q' && sym->type != 'F') || sym->count != 1 ||
            sym->ambiguous)
        {
            continue;
        }

        at = strrchr (sym->name, '@');
        if (at == NULL || at[1] == '\0' || strcmp (at + 1, "main") == 0)
        {
            continue;
        }

        snprintf (label, sizeof (label), ":%s", at + 1);
        add_function_start (find_label (label));
    }

    if (nfunc_starts > 1)
    {
        qsort (func_starts, (size_t) nfunc_starts, sizeof (int), compare_int);
    }
}

/*
 * The compiler also supports locals which are simply named with the function
 * name as a suffix ("numsquare_int" inside ":square_int") instead of using
 * "name@function".  Find the longest matching function label.  A non-empty
 * prefix is required, so a global variable which happens to have the same
 * name as a function is not treated as local.
 */
static int function_label_for_suffix (const char *name)
{
    int best = -1;
    size_t best_len = 0;
    size_t name_len = strlen (name);
    int i;

    for (i = 0; i < nfunc_starts; i++)
    {
        Line *line = &lines[func_starts[i]];
        const char *label = line->op;
        size_t label_len;

        if (label[0] == ':')
        {
            label++;
        }
        label_len = strlen (label);
        if (label_len == 0 || name_len <= label_len ||
            strcmp (label, "main") == 0)
        {
            continue;
        }
        if (strcmp (name + name_len - label_len, label) != 0)
        {
            continue;
        }
        if (label_len > best_len)
        {
            best = func_starts[i];
            best_len = label_len;
        }
    }
    return (best);
}

static void build_call_graph (void)
{
    int *jit_labels;
    int i;

    if (func_nodes != NULL)
    {
        for (i = 0; i < func_nodes_count; i++)
        {
            free (func_nodes[i].edges);
        }
        free (func_nodes);
    }

    func_nodes = (FuncNode *) xmalloc ((size_t) nfunc_starts * sizeof (FuncNode));
    memset (func_nodes, 0, (size_t) nfunc_starts * sizeof (FuncNode));
    func_nodes_count = nfunc_starts;
    jit_labels = find_jit_boundary_labels ();

    for (i = 0; i < nfunc_starts; i++)
    {
        int end = function_region_end (func_starts[i]);
        int j;

        for (j = func_starts[i]; j < end; j++)
        {
            Line *line = &lines[j];
            int arg;

            if (! line->active || line->kind != LINE_INSTR)
            {
                continue;
            }

            if (op_is (line, "jsra") || op_is (line, "jmpa"))
            {
                func_nodes[i].unsafe = 1;
            }
            else if (op_is (line, "loadl"))
            {
                int target = (line->argc > 0) ? find_label (line->args[0]) : -1;

                /*
                 * Loading the start or end address of a JIT region is not a
                 * computed call.  The JIT region is part of this function and
                 * is entered at the matching "intr0 254".
                 */
                if (jit_labels == NULL || target < 0 || ! jit_labels[target])
                {
                    func_nodes[i].unsafe = 1;
                }
            }

            if (! op_is (line, "jsr"))
            {
                continue;
            }

            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_label (line, arg))
                {
                    int target = function_ordinal (find_label (line->args[arg]));

                    if (target >= 0)
                    {
                        FuncNode *node = &func_nodes[i];

                        if (node->nedges >= node->cap)
                        {
                            node->cap = (node->cap == 0) ? 4 : node->cap * 2;
                            node->edges = (int *) xrealloc (node->edges,
                                                            (size_t) node->cap * sizeof (int));
                        }
                        node->edges[node->nedges] = target;
                        node->nedges++;
                    }
                    else
                    {
                        /* a call to code we can't see may do anything */
                        func_nodes[i].unsafe = 1;
                    }
                }
            }
        }
    }

    free (jit_labels);
}

static int function_reaches (int from, int current, int *visited)
{
    int i;

    if (current == from)
    {
        return (1);
    }
    if (visited[current])
    {
        return (0);
    }
    visited[current] = 1;

    for (i = 0; i < func_nodes[current].nedges; i++)
    {
        if (function_reaches (from, func_nodes[current].edges[i], visited))
        {
            return (1);
        }
    }
    return (0);
}

/*
 * A function which is called recursively can't keep its locals in registers,
 * because the recursive invocation would overwrite them. Computed calls are
 * treated as potentially recursive.
 */
static void compute_recursive_functions (void)
{
    int i;
    int changed;

    free (func_skip);
    func_skip = (int *) xmalloc ((size_t) nfunc_starts * sizeof (int));
    memset (func_skip, 0, (size_t) nfunc_starts * sizeof (int));

    /* functions with computed calls can run arbitrary code */
    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_nodes[i].unsafe)
        {
            func_skip[i] = 1;
        }
    }

    /*
     * A caller of an unsafe function can be re-entered by that function
     * through a computed call, so it must be treated as unsafe too.
     */
    do
    {
        changed = 0;
        for (i = 0; i < nfunc_starts; i++)
        {
            int j;

            if (func_skip[i])
            {
                continue;
            }
            for (j = 0; j < func_nodes[i].nedges; j++)
            {
                if (func_skip[func_nodes[i].edges[j]])
                {
                    func_skip[i] = 1;
                    changed = 1;
                    break;
                }
            }
        }
    } while (changed);

    for (i = 0; i < nfunc_starts; i++)
    {
        int *visited;
        int j;

        if (func_skip[i])
        {
            continue;
        }

        visited = (int *) xmalloc ((size_t) nfunc_starts * sizeof (int));
        memset (visited, 0, (size_t) nfunc_starts * sizeof (int));

        for (j = 0; j < func_nodes[i].nedges; j++)
        {
            if (function_reaches (i, func_nodes[i].edges[j], visited))
            {
                func_skip[i] = 1;
                break;
            }
        }
        free (visited);
    }
}

static int instr_arg_is_data (const Line *line, int arg)
{
    int index = opcode_index (line->op);

    if (index < 0)
    {
        return (0);
    }
    return (opcode_type (index, arg) == DATA);
}

/*
 * Return the function index which contains the given line, or -1 if the line
 * is not inside a known function.
 */
static int function_index_for_line (int line_index)
{
    int result = -1;
    int i;

    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_starts[i] <= line_index)
        {
            result = i;
        }
        else
        {
            break;
        }
    }
    return (result);
}

/*
 * Find the only function which references a plain global variable.  A global
 * which is used by exactly one function can be treated like a function local:
 * no other function can observe its memory image.
 */
static int symbol_function_owner (int sym_index)
{
    DataSymbol *sym = &symbols[sym_index];
    int owner = -1;
    int in_code = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (! in_code || line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            int ord;
            int start;

            if (strcmp (line->args[arg], sym->name) != 0)
            {
                continue;
            }
            if (! instr_arg_is_data (line, arg))
            {
                return (-1);
            }

            ord = function_index_for_line (i);
            if (ord < 0)
            {
                return (-1);
            }
            start = func_starts[ord];
            if (owner < 0)
            {
                owner = start;
            }
            else if (owner != start)
            {
                return (-1);
            }
        }
    }
    return (owner);
}

static int is_name_char (char c)
{
    return (isalnum ((unsigned char) c) || c == '_' || c == '@');
}

static int text_mentions_name (const char *text, const char *name)
{
    size_t len = strlen (name);
    const char *ptr = text;

    while ((ptr = strstr (ptr, name)) != NULL)
    {
        char before = (ptr == text) ? ' ' : ptr[-1];
        char after = ptr[len];

        if (! is_name_char (before) && ! is_name_char (after))
        {
            return (1);
        }
        ptr++;
    }
    return (0);
}

/*
 * A read only global can be kept in a register inside every function which
 * reads it: its value never changes, so each function may load its own copy.
 * Only plain "loada"/"loadd" reads are accepted.  Taking the address, storing
 * or passing the variable to another instruction would make this unsafe.
 */
static int symbol_is_readonly (int sym_index)
{
    DataSymbol *sym = &symbols[sym_index];
    int in_code = 0;
    int refs = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }

        if ((line->pre != NULL && text_mentions_name (line->pre, sym->name)) ||
            (line->replace != NULL && text_mentions_name (line->replace, sym->name)) ||
            (line->post != NULL && text_mentions_name (line->post, sym->name)))
        {
            return (0);
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (! in_code || line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            long long offset;
            int reg;

            if (strcmp (line->args[arg], sym->name) != 0)
            {
                continue;
            }
            if (! instr_arg_is_data (line, arg))
            {
                return (0);
            }
            if (! ((sym->type == 'Q' && op_is (line, "loada")) ||
                   (sym->type == 'F' && op_is (line, "loadd"))))
            {
                return (0);
            }
            if (line->argc < 3 ||
                ! parse_number_token (line->args[1], &offset) || offset != 0)
            {
                return (0);
            }
            reg = parse_register_token (line->args[2]);
            if (reg < 0)
            {
                return (0);
            }
            refs++;
        }
    }
    return (refs > 0);
}

/*
 * The loop mask marks every line which belongs to a backward branch region,
 * so a value read just once but on a hot loop path is still worth keeping in
 * a register.
 */
static int *loop_mask = NULL;

static int jump_target_line (const Line *line)
{
    if (op_is (line, "jmp") && line->argc >= 1)
    {
        return (find_label (line->args[0]));
    }
    if (op_is (line, "jmpi") && line->argc >= 2)
    {
        return (find_label (line->args[1]));
    }
    if ((op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi")) &&
        line->argc >= 3)
    {
        return (find_label (line->args[2]));
    }
    return (-1);
}

static void build_loop_mask (void)
{
    int i;

    free (loop_mask);
    loop_mask = NULL;

    if (nlines <= 0)
    {
        return;
    }

    loop_mask = (int *) xmalloc ((size_t) nlines * sizeof (int));
    memset (loop_mask, 0, (size_t) nlines * sizeof (int));

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int target;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }

        target = jump_target_line (line);
        if (target >= 0 && target < i)
        {
            int j;

            for (j = target; j < i; j++)
            {
                loop_mask[j] = 1;
            }
        }
    }
}

static int line_in_loop (int line)
{
    return (loop_mask != NULL && line >= 0 && line < nlines && loop_mask[line]);
}

/*
 * Function starts are only known for called functions.  Some assembler files
 * contain additional, uncalled functions after the end of a called function.
 * They are not part of that function, so stop at its first "rts" when
 * promoting globals.  This keeps a load at the real function entry.
 */
static int promotion_function_end (int owner, int owner_end)
{
    int i;

    for (i = owner; i < owner_end && i < nlines; i++)
    {
        Line *line = &lines[i];

        if (line->active && line->kind == LINE_INSTR && op_is (line, "rts"))
        {
            return (i + 1);
        }
    }
    return (owner_end);
}

static int refs_in_loop (const PromoRef *refs, int nrefs)
{
    int i;

    for (i = 0; i < nrefs; i++)
    {
        if (line_in_loop (refs[i].line))
        {
            return (1);
        }
    }
    return (0);
}

/*
 * Collect the simple reads of a read only variable inside one function.
 */
static int collect_readonly_refs (int sym_index, int owner, int owner_end,
                                  PromoRef **refs_out, int *nrefs_out)
{
    DataSymbol *sym = &symbols[sym_index];
    PromoRef *refs = NULL;
    int nrefs = 0;
    int ref_cap = 0;
    int end = promotion_function_end (owner, owner_end);
    int i;

    for (i = owner; i < end && i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            long long offset;
            int value_reg;

            if (strcmp (line->args[arg], sym->name) != 0)
            {
                continue;
            }
            if (! instr_arg_is_data (line, arg) ||
                ! ((sym->type == 'Q' && op_is (line, "loada")) ||
                   (sym->type == 'F' && op_is (line, "loadd"))) ||
                line->argc < 3 ||
                ! parse_number_token (line->args[1], &offset) || offset != 0)
            {
                free (refs);
                return (0);
            }

            value_reg = parse_register_token (line->args[2]);
            if (value_reg < 0)
            {
                free (refs);
                return (0);
            }

            if (nrefs >= ref_cap)
            {
                ref_cap = (ref_cap == 0) ? 8 : ref_cap * 2;
                refs = (PromoRef *) xrealloc (refs,
                                              (size_t) ref_cap * sizeof (PromoRef));
            }
            refs[nrefs].line = i;
            refs[nrefs].store_line = -1;
            refs[nrefs].kind = PROMO_READ;
            refs[nrefs].value_reg = value_reg;
            refs[nrefs].addr_reg = -1;
            nrefs++;
        }
    }

    *refs_out = refs;
    *nrefs_out = nrefs;
    return (nrefs > 0);
}

/*
 * Find the scalar store which uses the address loaded by "load name, 0, addr".
 * The compiler may compute the value to store between the address load and
 * the store, so the store is not necessarily the next instruction.  The
 * address register must not be touched on the way and must not be read
 * again after the store.
 */
static int find_address_store (int load_i, int owner_end, int addr_reg,
                               const char *store_op, int is_double)
{
    int i;
    int steps = 0;

    for (i = load_i + 1; i < owner_end; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            return (-1);
        }

        if (steps++ > 64)
        {
            return (-1);
        }

        /* control flow or a call can change the address register */
        if (op_is (line, "jmp") || op_is (line, "jmpi") ||
            op_is (line, "jmpa") || op_is (line, "jsr") ||
            op_is (line, "jsra") || op_is (line, "rts") ||
            op_is (line, "intr0") || op_is (line, "intr1") ||
            op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi"))
        {
            return (-1);
        }

        if (instr_reads_ireg (line, addr_reg))
        {
            long long offset;
            int value_reg;

            if (! op_is (line, store_op) || line->argc < 3 ||
                ! reg_match (line->args[1], lines[load_i].args[2]) ||
                ! parse_number_token (line->args[2], &offset) || offset != 0)
            {
                return (-1);
            }

            value_reg = parse_register_token (line->args[0]);
            /* double values and addresses live in separate register banks */
            if (value_reg < 0 || (! is_double && value_reg == addr_reg) ||
                line->replace != NULL || line->post != NULL)
            {
                return (-1);
            }
            return (i);
        }

        if (instr_writes_ireg (line, addr_reg))
        {
            return (-1);
        }
    }
    return (-1);
}

/*
 * Collect and classify all uses of a candidate variable.  Only value reads
 * ("loada"/"loadd") and scalar stores ("load" + "pullqw"/"pulld") are
 * accepted.  Anything else, like taking the address of the variable, makes
 * the variable unsuitable for register promotion.
 */
static int classify_symbol (int sym_index, int owner, int owner_end,
                            PromoRef **refs_out, int *nrefs_out,
                            int *reads_out, int *writes_out, int *rts_out)
{
    DataSymbol *sym = &symbols[sym_index];
    PromoRef *refs = NULL;
    int nrefs = 0;
    int ref_cap = 0;
    int reads = 0;
    int writes = 0;
    int rts_count = 0;
    int in_code = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        /* text created by earlier passes must not use this variable */
        if ((line->replace != NULL && text_mentions_name (line->replace, sym->name)) ||
            (line->post != NULL && text_mentions_name (line->post, sym->name)))
        {
            goto fail;
        }

        if (! in_code || line->kind != LINE_INSTR)
        {
            continue;
        }

        if (op_is (line, "rts") && i >= owner && i < owner_end)
        {
            rts_count++;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (strcmp (line->args[arg], sym->name) != 0)
            {
                continue;
            }

            if (! instr_arg_is_data (line, arg))
            {
                goto fail;
            }
            if (i < owner || i >= owner_end)
            {
                goto fail;
            }
            if (line->replace != NULL || line->post != NULL)
            {
                goto fail;
            }

            if ((op_is (line, "loada") && sym->type == 'Q') ||
                (op_is (line, "loadd") && sym->type == 'F'))
            {
                long long offset;
                int value_reg;

                if (line->argc < 3 ||
                    ! parse_number_token (line->args[1], &offset) || offset != 0)
                {
                    goto fail;
                }

                value_reg = parse_register_token (line->args[2]);
                if (value_reg < 0)
                {
                    goto fail;
                }

                if (nrefs >= ref_cap)
                {
                    ref_cap = (ref_cap == 0) ? 8 : ref_cap * 2;
                    refs = (PromoRef *) xrealloc (refs,
                                                  (size_t) ref_cap * sizeof (PromoRef));
                }
                refs[nrefs].line = i;
                refs[nrefs].store_line = -1;
                refs[nrefs].kind = PROMO_READ;
                refs[nrefs].value_reg = value_reg;
                refs[nrefs].addr_reg = -1;
                nrefs++;
                reads++;
            }
            else if (op_is (line, "load"))
            {
                long long offset;
                int store_i;
                int addr_reg;
                int value_reg;
                Line *store;

                if (line->argc < 3 ||
                    ! parse_number_token (line->args[1], &offset) || offset != 0)
                {
                    goto fail;
                }

                store_i = find_address_store (i, owner_end,
                                              parse_register_token (line->args[2]),
                                              (sym->type == 'Q') ? "pullqw" : "pulld",
                                              (sym->type == 'F'));
                if (store_i < 0)
                {
                    goto fail;
                }
                store = &lines[store_i];

                addr_reg = parse_register_token (line->args[2]);
                value_reg = parse_register_token (store->args[0]);
                if (addr_reg < 0 || value_reg < 0)
                {
                    goto fail;
                }

                /* the address register must be dead after the store */
                if (reg_read_before_write_ireg (store_i + 1, owner_end - 1,
                                                addr_reg))
                {
                    goto fail;
                }

                if (nrefs >= ref_cap)
                {
                    ref_cap = (ref_cap == 0) ? 8 : ref_cap * 2;
                    refs = (PromoRef *) xrealloc (refs,
                                                  (size_t) ref_cap * sizeof (PromoRef));
                }
                refs[nrefs].line = i;
                refs[nrefs].store_line = store_i;
                refs[nrefs].kind = PROMO_STORE;
                refs[nrefs].value_reg = value_reg;
                refs[nrefs].addr_reg = addr_reg;
                nrefs++;
                writes++;
            }
            else
            {
                goto fail;
            }
        }
    }

    *refs_out = refs;
    *nrefs_out = nrefs;
    *reads_out = reads;
    *writes_out = writes;
    *rts_out = rts_count;
    return (1);

fail:
    free (refs);
    return (0);
}

/*
 * Return the possible successors of a line inside [start, end).  The return
 * value is the number of successors, or -1 for an unknown computed jump.
 */
static int promo_successors (int i, int start, int end, int out[2])
{
    Line *line = &lines[i];
    int target;

    if (! line->active || line->kind != LINE_INSTR)
    {
        out[0] = i + 1;
        return ((i + 1 < end) ? 1 : 0);
    }

    if (op_is (line, "rts"))
    {
        return (0);
    }
    if (op_is (line, "jmpa"))
    {
        return (-1);
    }
    if (op_is (line, "jmp"))
    {
        target = (line->argc >= 1) ? find_label (line->args[0]) : -1;
        if (target < start || target >= end)
        {
            return (0);
        }
        out[0] = target;
        return (1);
    }
    if (op_is (line, "jmpi"))
    {
        int n = 0;

        target = (line->argc >= 2) ? find_label (line->args[1]) : -1;
        if (target >= start && target < end)
        {
            out[n++] = target;
        }
        if (i + 1 < end)
        {
            out[n++] = i + 1;
        }
        return (n);
    }
    if (op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi"))
    {
        int n = 0;

        target = (line->argc >= 3) ? find_label (line->args[2]) : -1;
        if (target >= start && target < end)
        {
            out[n++] = target;
        }
        if (i + 1 < end)
        {
            out[n++] = i + 1;
        }
        return (n);
    }

    out[0] = i + 1;
    return ((i + 1 < end) ? 1 : 0);
}

/*
 * Check that every read of the variable is preceded by a write on all
 * control flow paths.  If so, neither an entry load nor exit stores are
 * needed and the variable can live in its register only.
 */
static int promo_must_define (int start, int end, PromoRef *refs, int nrefs)
{
    int n = end - start;
    int *in;
    int *out;
    int *is_store;
    int *pred_head;
    int *edge_to;
    int *edge_next;
    int edge_count = 0;
    int edge_cap;
    int *queue;
    int *queued;
    int qhead = 0;
    int qtail = 0;
    int qcap;
    int i;
    int ok = 1;

    if (n <= 0)
    {
        return (0);
    }

    in = (int *) xmalloc ((size_t) n * sizeof (int));
    out = (int *) xmalloc ((size_t) n * sizeof (int));
    is_store = (int *) xmalloc ((size_t) n * sizeof (int));
    pred_head = (int *) xmalloc ((size_t) n * sizeof (int));
    queued = (int *) xmalloc ((size_t) n * sizeof (int));
    qcap = n * 2 + 16;
    queue = (int *) xmalloc ((size_t) qcap * sizeof (int));
    edge_cap = n * 2 + 16;
    edge_to = (int *) xmalloc ((size_t) edge_cap * sizeof (int));
    edge_next = (int *) xmalloc ((size_t) edge_cap * sizeof (int));

    memset (is_store, 0, (size_t) n * sizeof (int));
    memset (queued, 0, (size_t) n * sizeof (int));

    for (i = 0; i < n; i++)
    {
        in[i] = 1;
        out[i] = 1;
        pred_head[i] = -1;
    }

    for (i = 0; i < nrefs; i++)
    {
        if (refs[i].kind == PROMO_STORE)
        {
            int rel = refs[i].store_line - start;

            if (rel >= 0 && rel < n)
            {
                is_store[rel] = 1;
            }
        }
    }

    for (i = start; i < end; i++)
    {
        int succ[2];
        int count = promo_successors (i, start, end, succ);
        int j;

        if (count < 0)
        {
            ok = 0;
            goto done;
        }

        for (j = 0; j < count; j++)
        {
            int to = succ[j];

            if (to < start || to >= end)
            {
                continue;
            }
            if (edge_count >= edge_cap)
            {
                edge_cap *= 2;
                edge_to = (int *) xrealloc (edge_to,
                                            (size_t) edge_cap * sizeof (int));
                edge_next = (int *) xrealloc (edge_next,
                                              (size_t) edge_cap * sizeof (int));
            }
            edge_to[edge_count] = i - start;
            edge_next[edge_count] = pred_head[to - start];
            pred_head[to - start] = edge_count;
            edge_count++;
        }
    }

    for (i = 0; i < n; i++)
    {
        queued[i] = 1;
        queue[qtail++] = i;
    }
    in[0] = 0;

    while (qhead < qtail)
    {
        int rel = queue[qhead++];
        int new_in = (rel == 0) ? 0 : 1;
        int new_out;
        int edge;

        queued[rel] = 0;

        for (edge = pred_head[rel]; edge >= 0; edge = edge_next[edge])
        {
            new_in &= out[edge_to[edge]];
        }

        new_out = new_in || is_store[rel];

        if (new_in != in[rel] || new_out != out[rel])
        {
            int succ[2];
            int count;
            int j;

            in[rel] = new_in;
            out[rel] = new_out;

            count = promo_successors (start + rel, start, end, succ);
            for (j = 0; j < count; j++)
            {
                int to = succ[j];

                if (to < start || to >= end)
                {
                    continue;
                }
                if (! queued[to - start])
                {
                    if (qtail >= qcap)
                    {
                        qcap *= 2;
                        queue = (int *) xrealloc (queue,
                                                  (size_t) qcap * sizeof (int));
                    }
                    queued[to - start] = 1;
                    queue[qtail++] = to - start;
                }
            }
        }
    }

    for (i = 0; i < nrefs; i++)
    {
        if (refs[i].kind == PROMO_READ)
        {
            int rel = refs[i].line - start;

            if (rel < 0 || rel >= n || ! in[rel])
            {
                ok = 0;
                break;
            }
        }
    }

done:
    free (in);
    free (out);
    free (is_store);
    free (pred_head);
    free (edge_to);
    free (edge_next);
    free (queue);
    free (queued);
    return (ok);
}

static int compare_plans (const void *a, const void *b)
{
    const PromoPlan *pa = (const PromoPlan *) a;
    const PromoPlan *pb = (const PromoPlan *) b;

    return (pb->benefit - pa->benefit);
}

/* find a register which is not used anywhere in the program, skip r0 */
static int promo_alloc_reg (void)
{
    int i;

    for (i = 1; i < MAXREG; i++)
    {
        if (! used_regs[i])
        {
            used_regs[i] = 1;
            return (i);
        }
    }
    return (-1);
}

static int promo_ref_line (const PromoPlan *plan, int line)
{
    int i;

    for (i = 0; i < plan->nrefs; i++)
    {
        if (plan->refs[i].line == line ||
            plan->refs[i].store_line == line)
        {
            return (1);
        }
    }
    return (0);
}

/*
 * If all stores and reads already use the same register, the memory image
 * of the variable is only a copy of that register.  Keep the value in the
 * register and remove the memory accesses entirely.  This is only safe for
 * straight line code without calls: otherwise the original register may be
 * clobbered between a store and a read.  If the check fails the variable is
 * promoted to a fresh, globally unused register instead.
 */
static int promo_natural_reg (PromoPlan *plan, const int *natural_used)
{
    int r;
    int first_store;
    int last_read = -1;
    int i;

    if (! plan->full || plan->dead || plan->entry_load || plan->exit_store ||
        plan->nrefs < 2 || plan->refs[0].kind != PROMO_STORE)
    {
        return (-1);
    }

    r = plan->refs[0].value_reg;
    if (r <= 0 || natural_used[r])
    {
        return (-1);
    }

    first_store = plan->refs[0].store_line;
    if (first_store < 0 || first_store >= nlines)
    {
        return (-1);
    }

    for (i = 0; i < plan->nrefs; i++)
    {
        PromoRef *ref = &plan->refs[i];

        if (ref->value_reg != r || ref->line < 0 || ref->line >= nlines)
        {
            return (-1);
        }
        if (lines[ref->line].pre != NULL ||
            lines[ref->line].replace != NULL ||
            lines[ref->line].post != NULL)
        {
            return (-1);
        }

        if (ref->kind == PROMO_STORE)
        {
            if (ref->store_line < 0 || ref->store_line >= nlines ||
                lines[ref->store_line].pre != NULL ||
                lines[ref->store_line].replace != NULL ||
                lines[ref->store_line].post != NULL)
            {
                return (-1);
            }
        }
        else if (ref->kind == PROMO_READ)
        {
            if (ref->line > last_read)
            {
                last_read = ref->line;
            }
        }
    }

    if (last_read < 0 || first_store >= last_read)
    {
        return (-1);
    }

    for (i = first_store + 1; i < last_read; i++)
    {
        Line *line = &lines[i];

        if (! line->active || promo_ref_line (plan, i))
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR ||
            line->pre != NULL || line->replace != NULL || line->post != NULL)
        {
            return (-1);
        }

        /* unknown instructions, calls and control flow can clobber r */
        if (opcode_index (line->op) < 0 || is_jump_op (line->op) ||
            op_is (line, "intr0") || op_is (line, "intr1") ||
            op_is (line, "loadl") ||
            op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi"))
        {
            return (-1);
        }

        if (plan->is_double)
        {
            if (instr_writes_dreg (line, r))
            {
                return (-1);
            }
        }
        else if (instr_writes_ireg (line, r))
        {
            return (-1);
        }
    }

    return (r);
}

static void mark_text_registers (const char *text)
{
    char buf[OPT_LINE_MAX];
    const char *start = text;

    while (*start != '\0')
    {
        const char *newline = strchr (start, '\n');
        size_t len = (newline != NULL) ? (size_t) (newline - start) : strlen (start);
        Line tmp;
        int arg;

        if (len >= sizeof (buf))
        {
            len = sizeof (buf) - 1;
        }
        memcpy (buf, start, len);
        buf[len] = '\0';

        memset (&tmp, 0, sizeof (tmp));
        tmp.text = buf;
        parse_line (&tmp);

        if (tmp.kind == LINE_INSTR)
        {
            for (arg = 0; arg < tmp.argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_register (&tmp, arg))
                {
                    mark_reg_value (tmp.args[arg]);
                }
            }
        }

        if (newline == NULL)
        {
            break;
        }
        start = newline + 1;
    }
}

/* recompute the registers used by the final text of the current passes */
static void recompute_used_regs (void)
{
    int i;

    memset (used_regs, 0, sizeof (used_regs));

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_INSTR)
        {
            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_register (line, arg))
                {
                    mark_reg_value (line->args[arg]);
                }
            }
        }

        if (line->pre != NULL)
        {
            mark_text_registers (line->pre);
        }
        if (line->replace != NULL)
        {
            mark_text_registers (line->replace);
        }
        if (line->post != NULL)
        {
            mark_text_registers (line->post);
        }
    }
}

static void apply_promo_plan (PromoPlan *plan, int addr_tmp)
{
    DataSymbol *sym = &symbols[plan->symbol];
    char text[OPT_ARG_MAX * 2];
    int i;

    for (i = 0; i < plan->nrefs; i++)
    {
        PromoRef *ref = &plan->refs[i];
        Line *load = &lines[ref->line];

        if (plan->dead)
        {
            load->active = 0;
            lines[ref->store_line].active = 0;
            continue;
        }

        if (ref->kind == PROMO_READ)
        {
            if (ref->value_reg == plan->reg)
            {
                load->active = 0;
            }
            else
            {
                snprintf (text, sizeof (text), "%s %d, %s",
                          plan->is_double ? "movd" : "movi",
                          plan->reg, load->args[2]);
                free (load->replace);
                load->replace = xstrdup (text);
            }
        }
        else if (ref->kind == PROMO_STORE)
        {
            Line *store = &lines[ref->store_line];

            if (ref->value_reg == plan->reg)
            {
                load->active = 0;
                store->active = 0;
            }
            else
            {
                /*
                 * The value is only available after the instructions which
                 * compute the store source.  Replace the store itself, not
                 * the address load, so the assignment keeps its position.
                 */
                snprintf (text, sizeof (text), "%s %s, %d",
                          plan->is_double ? "movd" : "movi",
                          store->args[0], plan->reg);
                free (store->replace);
                store->replace = xstrdup (text);
                load->active = 0;
            }
        }
    }

    if (plan->dead)
    {
        return;
    }

    if (plan->entry_load)
    {
        snprintf (text, sizeof (text), "%s %s, 0, %d",
                  plan->is_double ? "loadd" : "loada", sym->name, plan->reg);
        append_extra (&lines[plan->owner].post, text);
    }

    if (plan->exit_store && addr_tmp >= 0)
    {
        char store_text[OPT_ARG_MAX * 3];

        snprintf (store_text, sizeof (store_text),
                  "load %s, 0, %d\n%s %d, %d, 0",
                  sym->name, addr_tmp,
                  plan->is_double ? "pulld" : "pullqw",
                  plan->reg, addr_tmp);

        for (i = plan->owner; i < plan->owner_end && i < nlines; i++)
        {
            if (lines[i].active && lines[i].kind == LINE_INSTR &&
                op_is (&lines[i], "rts"))
            {
                append_extra (&lines[i].pre, store_text);
            }
        }
    }
}

static void promote_function_locals (int level)
{
    PromoPlan *plans = NULL;
    int nplans = 0;
    int plan_cap = 0;
    int addr_tmp = -1;
    int need_addr_tmp = 0;
    int aggressive = (level >= 4);
    int natural_used[MAXREG];
    int i;

    build_function_starts ();
    if (nfunc_starts == 0)
    {
        return;
    }

    build_call_graph ();
    compute_recursive_functions ();
    recompute_used_regs ();
    build_loop_mask ();
    memset (natural_used, 0, sizeof (natural_used));

    for (i = 0; i < nsymbols; i++)
    {
        DataSymbol *sym = &symbols[i];
        PromoRef *refs = NULL;
        PromoPlan plan;
        char label[OPT_ARG_MAX + 2];
        char *at;
        int nrefs = 0;
        int reads = 0;
        int writes = 0;
        int rts_count = 0;
        int owner;
        int owner_ord;
        int owner_end;
        int global_owner = 0;

        if ((sym->type != 'Q' && sym->type != 'F') || sym->count != 1 ||
            sym->ambiguous)
        {
            continue;
        }

        /*
         * A read only variable can be loaded once per function into a fresh
         * register, even if several functions read it.  Only promote it when
         * it is read more than once or on a loop path, so a single cold load
         * is left alone.
         */
        if (aggressive && symbol_is_readonly (i))
        {
            int f;

            for (f = 0; f < nfunc_starts; f++)
            {
                int fstart = func_starts[f];
                int fend = function_region_end (fstart);
                PromoRef *rrefs = NULL;
                int rnrefs = 0;
                int in_loop;

                if (! collect_readonly_refs (i, fstart, fend, &rrefs, &rnrefs))
                {
                    free (rrefs);
                    continue;
                }

                in_loop = refs_in_loop (rrefs, rnrefs);
                if (rnrefs < 2 && ! in_loop)
                {
                    free (rrefs);
                    continue;
                }

                memset (&plan, 0, sizeof (plan));
                plan.symbol = i;
                plan.owner = fstart;
                plan.owner_end = fend;
                plan.is_double = (sym->type == 'F');
                plan.reads = rnrefs;
                plan.writes = 0;
                plan.refs = rrefs;
                plan.nrefs = rnrefs;
                plan.reg = -1;
                plan.enabled = 1;
                plan.full = 1;
                plan.entry_load = 1;
                plan.benefit = rnrefs * 2 + (in_loop ? 8 : 0);

                if (nplans >= plan_cap)
                {
                    plan_cap = (plan_cap == 0) ? 32 : plan_cap * 2;
                    plans = (PromoPlan *) xrealloc (plans,
                                                    (size_t) plan_cap * sizeof (PromoPlan));
                }
                plans[nplans] = plan;
                nplans++;
            }
            continue;
        }

        at = strrchr (sym->name, '@');
        if (at != NULL)
        {
            if (at[1] == '\0' || strcmp (at + 1, "main") == 0)
            {
                continue;
            }

            snprintf (label, sizeof (label), ":%s", at + 1);
            owner = find_label (label);
        }
        else if (aggressive || level >= 2)
        {
            owner = function_label_for_suffix (sym->name);
            if (owner < 0)
            {
                owner = symbol_function_owner (i);
                global_owner = (owner >= 0);
            }
        }
        else
        {
            continue;
        }

        if (owner < 0)
        {
            continue;
        }

        owner_ord = function_ordinal (owner);
        if (owner_ord < 0 || func_skip[owner_ord])
        {
            continue;
        }

        owner_end = function_region_end (owner);
        if (global_owner)
        {
            owner_end = promotion_function_end (owner, owner_end);
        }

        if (! classify_symbol (i, owner, owner_end, &refs, &nrefs,
                               &reads, &writes, &rts_count))
        {
            continue;
        }

        if (writes == 0)
        {
            free (refs);
            continue;
        }

        memset (&plan, 0, sizeof (plan));
        plan.symbol = i;
        plan.owner = owner;
        plan.owner_end = owner_end;
        plan.is_double = (sym->type == 'F');
        plan.reads = reads;
        plan.writes = writes;
        plan.rts_count = rts_count;
        plan.refs = refs;
        plan.nrefs = nrefs;
        plan.reg = -1;
        plan.enabled = 1;

        if (reads == 0)
        {
            /* only stores: the values are never read, remove them */
            plan.dead = 1;
            plan.full = 1;
            plan.benefit = writes * 2 + 1;
        }
        else if (promo_must_define (owner, owner_end, refs, nrefs))
        {
            /* every read is preceded by a write: keep it in the register */
            plan.full = 1;
            plan.benefit = writes * 3 + reads;
        }
        else
        {
            int gain;

            if (rts_count <= 0)
            {
                free (refs);
                continue;
            }

            gain = writes - 1 - 2 * rts_count;
            if (gain <= 0)
            {
                /*
                 * A global which lives in a single function is still worth
                 * promoting when it is touched on a loop path: the entry
                 * load and exit store are then paid only once per call.
                 */
                if (! global_owner || ! refs_in_loop (refs, nrefs))
                {
                    free (refs);
                    continue;
                }
                gain = 1;
            }

            plan.entry_load = 1;
            plan.exit_store = 1;
            plan.benefit = gain;
            need_addr_tmp = 1;
        }

        if (nplans >= plan_cap)
        {
            plan_cap = (plan_cap == 0) ? 32 : plan_cap * 2;
            plans = (PromoPlan *) xrealloc (plans,
                                            (size_t) plan_cap * sizeof (PromoPlan));
        }
        plans[nplans] = plan;
        nplans++;
    }

    if (nplans == 0)
    {
        free (loop_mask);
        loop_mask = NULL;
        return;
    }

    if (need_addr_tmp)
    {
        addr_tmp = promo_alloc_reg ();
        if (addr_tmp < 0)
        {
            for (i = 0; i < nplans; i++)
            {
                if (plans[i].exit_store)
                {
                    plans[i].enabled = 0;
                }
            }
        }
    }

    qsort (plans, (size_t) nplans, sizeof (PromoPlan), compare_plans);

    /*
     * At -O4 prefer the register which already holds the value.  This makes
     * the original store/read pair disappear without introducing moves.
     */
    if (aggressive)
    {
        for (i = 0; i < nplans; i++)
        {
            int reg;

            if (! plans[i].enabled || plans[i].dead)
            {
                continue;
            }

            reg = promo_natural_reg (&plans[i], natural_used);
            if (reg >= 0)
            {
                plans[i].reg = reg;
                natural_used[reg] = 1;
                used_regs[reg] = 1;
            }
        }
    }

    for (i = 0; i < nplans; i++)
    {
        if (! plans[i].enabled || plans[i].dead || plans[i].reg >= 0)
        {
            continue;
        }

        plans[i].reg = promo_alloc_reg ();
        if (plans[i].reg < 0)
        {
            plans[i].enabled = 0;
        }
    }

    for (i = 0; i < nplans; i++)
    {
        if (plans[i].enabled)
        {
            apply_promo_plan (&plans[i], addr_tmp);
        }
        free (plans[i].refs);
    }

    free (plans);
    free (loop_mask);
    loop_mask = NULL;
}

/* ------------------------------------------------------------------------- */
/* -O5: inline small leaf functions                                          */
/* ------------------------------------------------------------------------- */

/*
 * Earlier passes attach replacement lines to an existing line with the
 * pre/replace/post fields instead of rewriting the line array.  The inliner
 * works on real instruction lines, so expand these fields first.  This keeps
 * the output identical while letting promoted locals be inlined as well.
 */
static void append_text_block (Line **arr, int *count, int *cap,
                               const char *text)
{
    const char *start = text;

    while (start != NULL)
    {
        const char *end = strchr (start, '\n');
        char buf[OPT_LINE_MAX];
        size_t len = (end != NULL) ? (size_t) (end - start) : strlen (start);

        if (len >= sizeof (buf))
        {
            die ("replacement line too long");
        }
        memcpy (buf, start, len);
        buf[len] = '\0';
        append_parsed_line (arr, count, cap, buf);

        start = (end != NULL) ? end + 1 : NULL;
    }
}

static int materialize_transformations (void)
{
    Line *newlines = NULL;
    int newcount = 0;
    int newcap = 0;
    int changed = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (line->active &&
            (line->pre != NULL || line->replace != NULL ||
             line->post != NULL))
        {
            changed = 1;
            break;
        }
    }

    if (! changed)
    {
        return (0);
    }

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->pre != NULL)
        {
            append_text_block (&newlines, &newcount, &newcap, line->pre);
        }

        if (line->replace != NULL)
        {
            int first = newcount;
            int k;

            append_text_block (&newlines, &newcount, &newcap, line->replace);
            if (line->inline_body)
            {
                for (k = first; k < newcount; k++)
                {
                    newlines[k].inline_body = 1;
                }
            }
        }
        else
        {
            int first = newcount;

            append_parsed_line (&newlines, &newcount, &newcap, line->text);
            if (line->inline_body && newcount > first)
            {
                newlines[first].inline_body = 1;
            }
        }

        if (line->post != NULL)
        {
            append_text_block (&newlines, &newcount, &newcap, line->post);
        }
    }

    free_line_array (lines, nlines);

    lines = newlines;
    nlines = newcount;
    line_cap = newcap;
    return (1);
}

typedef struct
{
    int start;
    int end;
    int return_line;                            /* push of the return value */
    char return_type;                           /* 0, 'Q' or 'F' */
    int return_reg;
    int pops[INLINE_MAX_ARGS];                  /* argument pops in body order */
    int npops;
    int body_count;                             /* instructions excluding rts */
} InlineFunc;

static int size_label_in_data (const char *label);
static int size_has_computed_transfer (void);
static int size_function_has_clean_entry (int start);
static int size_code_region_end (int start);

/*
 * A function is only a candidate if its body is straight line code with a
 * single exit.  The compiler passes arguments with leading "stpop" and the
 * return value with a "stpush" directly before "rts".  Anything more complex
 * is left alone.
 */
static int inline_is_prefix_op (const Line *line)
{
    return (op_is (line, "stpopi") || op_is (line, "stpopd") ||
            op_is (line, "load") || op_is (line, "loada") ||
            op_is (line, "loadd") || op_is (line, "pullb") ||
            op_is (line, "pullw") || op_is (line, "pulldw") ||
            op_is (line, "pullqw") || op_is (line, "pulld") ||
            op_is (line, "movi") || op_is (line, "movd"));
}

static int inline_analyze_function (int start, InlineFunc *info)
{
    int idx[INLINE_SCAN_MAX];
    int nidx = 0;
    int pos;
    int prefix_end;
    int i;

    memset (info, 0, sizeof (*info));
    info->start = start;
    info->end = function_region_end (start);
    info->return_line = -1;

    if (start < 0 || start >= nlines ||
        lines[start].kind != LINE_LABEL ||
        lines[start].pre != NULL || lines[start].replace != NULL ||
        lines[start].post != NULL)
    {
        return (0);
    }

    for (i = start + 1; i < info->end; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind == LINE_DIRECTIVE && strcmp (line->op, ".cend") == 0)
        {
            info->end = i;
            break;
        }
        if (line->kind != LINE_INSTR)
        {
            return (0);
        }
        if (line->pre != NULL || line->replace != NULL || line->post != NULL)
        {
            return (0);
        }
        if (opcode_index (line->op) < 0)
        {
            return (0);
        }

        /*
         * Interrupt calls use the "ALL" register type, so the integer and
         * double register banks can't be rewritten safely.  Computed calls
         * and control flow are too complex for this conservative inliner.
         */
        if (op_is (line, "intr0") || op_is (line, "intr1") ||
            op_is (line, "loadl") || op_is (line, "jsr") ||
            op_is (line, "jsra") || op_is (line, "jmp") ||
            op_is (line, "jmpi") || op_is (line, "jmpa") ||
            op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi"))
        {
            return (0);
        }

        /* byte and word stack values are not part of the supported ABI */
        if ((is_stpush_op (line->op) || is_stpop_op (line->op)) &&
            ! op_is (line, "stpushi") && ! op_is (line, "stpushd") &&
            ! op_is (line, "stpopi") && ! op_is (line, "stpopd"))
        {
            return (0);
        }

        if (nidx >= INLINE_SCAN_MAX)
        {
            return (0);
        }
        idx[nidx++] = i;
    }

    /*
     * The compiler starts every function with "loada zero, 0, 0".  -O4 may
     * prepend "loadd" entry loads for promoted double locals, so skip those
     * and require that the conventional data address load is still present.
     */
    pos = 0;
    while (pos < nidx && op_is (&lines[idx[pos]], "loadd"))
    {
        pos++;
    }
    if (pos >= nidx || ! op_is (&lines[idx[pos]], "loada"))
    {
        return (0);
    }

    /* find the trailing run of "rts" (the compiler emits up to two) */
    pos = nidx - 1;
    while (pos >= 0 && op_is (&lines[idx[pos]], "rts"))
    {
        pos--;
    }
    if (pos == nidx - 1)
    {
        return (0);
    }

    for (i = 0; i <= pos; i++)
    {
        if (op_is (&lines[idx[i]], "rts"))
        {
            return (0);
        }
    }

    if (pos >= 0 && (op_is (&lines[idx[pos]], "stpushi") ||
                     op_is (&lines[idx[pos]], "stpushd")))
    {
        info->return_line = idx[pos];
        info->return_type = op_is (&lines[idx[pos]], "stpushd") ? 'F' : 'Q';
        info->return_reg = parse_register_token (lines[idx[pos]].args[0]);
        if (info->return_reg < 0)
        {
            return (0);
        }
        pos--;
    }

    info->body_count = pos + 1;
    if (info->body_count <= 0 || info->body_count > inline_max_body)
    {
        return (0);
    }

    /*
     * Argument pops must be in the leading prologue.  Locals which were
     * promoted by -O4 may insert moves between the pops, so allow the usual
     * load/store/move instructions here.
     */
    prefix_end = 0;
    while (prefix_end <= pos &&
           inline_is_prefix_op (&lines[idx[prefix_end]]))
    {
        Line *line = &lines[idx[prefix_end]];

        if (op_is (line, "stpopi") || op_is (line, "stpopd"))
        {
            if (info->npops >= INLINE_MAX_ARGS)
            {
                return (0);
            }
            info->pops[info->npops] = idx[prefix_end];
            info->npops++;
        }
        prefix_end++;
    }

    for (i = prefix_end; i <= pos; i++)
    {
        if (is_stpop_op (lines[idx[i]].op))
        {
            return (0);
        }
    }

    for (i = 0; i <= pos; i++)
    {
        if (is_stpush_op (lines[idx[i]].op))
        {
            return (0);
        }
    }

    return (1);
}

static int inline_count_calls (int target)
{
    const char *label = lines[target].op;
    int count = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR ||
            line->replace != NULL || ! op_is (line, "jsr"))
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_label (line, arg) &&
                strcmp (line->args[arg], label) == 0)
            {
                count++;
                break;
            }
        }
    }
    return (count);
}

static void inline_caller_bounds (int line, int *start, int *end)
{
    int i;

    *start = 0;
    *end = nlines;

    for (i = 0; i < nfunc_starts; i++)
    {
        if (func_starts[i] <= line)
        {
            *start = func_starts[i];
        }
        else
        {
            *end = func_starts[i];
            break;
        }
    }
}

static int inline_next_code (int from, int end)
{
    int i;

    for (i = from + 1; i < end; i++)
    {
        if (! lines[i].active)
        {
            continue;
        }
        if (lines[i].kind == LINE_BLANK || lines[i].kind == LINE_COMMENT)
        {
            continue;
        }
        return (i);
    }
    return (-1);
}

/*
 * Collect the compiler's data stack pushes which belong to the call block.
 * The scan stops at control flow, labels and stack pops, so pushes from an
 * earlier statement are not mixed in.
 */
static int inline_collect_pushes (int jsr, int caller_start,
                                  int *push_lines, char *push_types,
                                  int *count_out)
{
    int count = 0;
    int i;
    int j;

    for (i = jsr - 1; i >= caller_start; i--)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            break;
        }
        if (line->replace != NULL || line->pre != NULL || line->post != NULL)
        {
            break;
        }

        if (op_is (line, "stpushi") || op_is (line, "stpushd"))
        {
            if (count >= INLINE_MAX_PUSHES)
            {
                return (0);
            }
            push_lines[count] = i;
            push_types[count] = op_is (line, "stpushd") ? 'D' : 'I';
            count++;
            continue;
        }
        if (is_stpush_op (line->op))
        {
            return (0);
        }
        if (is_stpop_op (line->op))
        {
            break;
        }
        if (is_jump_op (line->op) ||
            op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi") ||
            op_is (line, "intr0") || op_is (line, "intr1") ||
            op_is (line, "loadl"))
        {
            break;
        }
    }

    /* the scan ran backwards, restore source order */
    for (i = 0, j = count - 1; i < j; i++, j--)
    {
        int tmp_line = push_lines[i];
        char tmp_type = push_types[i];

        push_lines[i] = push_lines[j];
        push_types[i] = push_types[j];
        push_lines[j] = tmp_line;
        push_types[j] = tmp_type;
    }

    *count_out = count;
    return (1);
}

/*
 * Find the matching restore block.  The compiler restores doubles first and
 * then integers, both in decreasing register order.  A block is only used if
 * it is contiguous and matches every saved register.
 */
static int inline_find_restore (int start, int end,
                                const int *save_lines,
                                const char *save_types, int nsaves,
                                int *restore_lines)
{
    int i;

    if (nsaves == 0)
    {
        return (1);
    }

    for (i = start; i < end; )
    {
        Line *line = &lines[i];
        int run[INLINE_MAX_PUSHES];
        int nrun = 0;
        int j;

        if (! line->active)
        {
            i++;
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            i++;
            continue;
        }
        if (line->kind != LINE_INSTR ||
            line->replace != NULL || line->pre != NULL || line->post != NULL)
        {
            break;
        }
        if (is_jump_op (line->op) ||
            op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi") ||
            op_is (line, "intr0") || op_is (line, "intr1") ||
            op_is (line, "loadl"))
        {
            break;
        }

        if (! is_stpop_op (line->op))
        {
            i++;
            continue;
        }

        j = i;
        while (j < end)
        {
            Line *run_line = &lines[j];

            if (! run_line->active)
            {
                j++;
                continue;
            }
            if (run_line->kind == LINE_BLANK || run_line->kind == LINE_COMMENT)
            {
                j++;
                continue;
            }
            if (run_line->kind != LINE_INSTR ||
                run_line->replace != NULL ||
                run_line->pre != NULL || run_line->post != NULL ||
                ! is_stpop_op (run_line->op))
            {
                break;
            }
            if (nrun >= INLINE_MAX_PUSHES)
            {
                return (0);
            }
            run[nrun++] = j;
            j++;
        }

        if (nrun == nsaves)
        {
            int ok = 1;
            int k;

            for (k = 0; k < nsaves; k++)
            {
                Line *save = &lines[save_lines[nsaves - 1 - k]];
                Line *restore = &lines[run[k]];

                if ((save_types[nsaves - 1 - k] == 'I' &&
                     ! op_is (restore, "stpopi")) ||
                    (save_types[nsaves - 1 - k] == 'D' &&
                     ! op_is (restore, "stpopd")) ||
                    ! reg_match (save->args[0], restore->args[0]))
                {
                    ok = 0;
                    break;
                }
            }

            if (ok)
            {
                for (k = 0; k < nsaves; k++)
                {
                    restore_lines[k] = run[k];
                }
                return (1);
            }
        }

        i = (j > i) ? j : i + 1;
    }
    return (0);
}

static int inline_line_removable (int index)
{
    Line *line = &lines[index];

    return (line->active && line->kind == LINE_INSTR &&
            line->pre == NULL && line->replace == NULL &&
            line->post == NULL);
}

/*
 * Removing a caller register save is only safe if the saved register is not
 * written before its matching restore.  The inlined body uses fresh registers,
 * so only the surrounding caller code is checked here.
 */
static int inline_saved_regs_untouched (int first_save, int last_restore,
                                        int jsr, int result_line,
                                        const int *save_lines,
                                        const char *save_types, int nsaves,
                                        const int *restore_lines)
{
    int i;

    for (i = 0; i < nsaves; i++)
    {
        int reg = parse_register_token (lines[save_lines[i]].args[0]);
        int k;

        if (reg < 0)
        {
            return (0);
        }

        for (k = first_save + 1; k < last_restore; k++)
        {
            Line *line = &lines[k];
            int skip = 0;
            int j;

            if (k == jsr || k == result_line)
            {
                continue;
            }
            for (j = 0; j < nsaves; j++)
            {
                if (k == save_lines[j] || k == restore_lines[j])
                {
                    skip = 1;
                    break;
                }
            }
            if (skip || ! line->active || line->kind != LINE_INSTR)
            {
                continue;
            }

            if (save_types[i] == 'I')
            {
                if (instr_writes_ireg (line, reg))
                {
                    return (0);
                }
            }
            else if (instr_writes_dreg (line, reg))
            {
                return (0);
            }
        }
    }
    return (1);
}

static int inline_args_match (const InlineFunc *info,
                              const char *push_types, int first_arg)
{
    int i;

    for (i = 0; i < info->npops; i++)
    {
        int argpos = first_arg + info->npops - 1 - i;
        Line *pop = &lines[info->pops[i]];
        char want = op_is (pop, "stpopd") ? 'D' : 'I';

        if (argpos < first_arg || push_types[argpos] != want)
        {
            return (0);
        }
    }
    return (1);
}

/*
 * Removing a push is only safe if its register still holds the pushed value
 * at the call site.  It also rejects interrupts between argument evaluation
 * and the call, because they may use the data stack.
 */
static int inline_arg_regs_stable (int jsr, const int *push_lines,
                                   const char *push_types, int first_arg,
                                   int nargs)
{
    int i;

    for (i = 0; i < nargs; i++)
    {
        int push_i = push_lines[first_arg + i];
        int reg = parse_register_token (lines[push_i].args[0]);
        int k;

        if (reg < 0)
        {
            return (0);
        }

        for (k = push_i + 1; k < jsr; k++)
        {
            Line *line = &lines[k];

            if (! line->active)
            {
                continue;
            }
            if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
            {
                continue;
            }
            if (line->kind != LINE_INSTR ||
                line->replace != NULL || line->pre != NULL ||
                line->post != NULL)
            {
                return (0);
            }
            if (op_is (line, "intr0") || op_is (line, "intr1"))
            {
                return (0);
            }
            if (push_types[first_arg + i] == 'I')
            {
                if (instr_writes_ireg (line, reg))
                {
                    return (0);
                }
            }
            else if (instr_writes_dreg (line, reg))
            {
                return (0);
            }
        }
    }
    return (1);
}

/*
 * The compiler starts every function with "loada zero, 0, 0".  If the body
 * never reads register 0 before writing it, that initial load can be dropped
 * from the inlined copy.
 */
static int inline_initial_load_unneeded (const InlineFunc *info)
{
    int defined = 0;
    int first = 1;
    int i;

    for (i = info->start + 1; i < info->end; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            return (0);
        }

        if (first)
        {
            int dest;

            first = 0;
            if (! op_is (line, "loada"))
            {
                return (0);
            }
            dest = parse_register_token (line->args[2]);
            if (dest != 0)
            {
                return (0);
            }
            continue;
        }

        if (instr_reads_ireg (line, 0) && ! defined)
        {
            return (0);
        }
        if (instr_writes_ireg (line, 0))
        {
            defined = 1;
        }
    }
    return (1);
}

/* allocate fresh registers for every register used by the inlined body */
static int inline_map_registers (const InlineFunc *info, int *map_i,
                                 int *map_d)
{
    int i;
    int arg;

    for (i = 0; i < MAXREG; i++)
    {
        map_i[i] = -1;
        map_d[i] = -1;
    }

    for (i = info->start + 1; i < info->end; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            return (0);
        }
        if (line->pre != NULL || line->replace != NULL || line->post != NULL)
        {
            return (0);
        }
        if (op_is (line, "rts"))
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            int is_i = instr_arg_is_ireg (line, arg);
            int is_d = instr_arg_is_dreg (line, arg);
            int reg;

            if (is_i && is_d)
            {
                return (0);
            }
            if (! is_i && ! is_d)
            {
                if (instr_arg_is_register (line, arg))
                {
                    return (0);
                }
                continue;
            }

            reg = parse_register_token (line->args[arg]);
            if (reg < 0)
            {
                return (0);
            }

            if (is_i)
            {
                if (map_i[reg] < 0)
                {
                    map_i[reg] = promo_alloc_reg ();
                    if (map_i[reg] < 0)
                    {
                        return (0);
                    }
                }
            }
            else if (map_d[reg] < 0)
            {
                map_d[reg] = promo_alloc_reg ();
                if (map_d[reg] < 0)
                {
                    return (0);
                }
            }
        }
    }
    return (1);
}

static int inline_format_line (const Line *line, const int *map_i,
                               const int *map_d, char *buf, size_t bufsize)
{
    int pos;
    int arg;

    pos = snprintf (buf, bufsize, "%s", line->op);
    if (pos < 0 || (size_t) pos >= bufsize)
    {
        return (0);
    }

    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        const char *value = line->args[arg];
        char number[32];
        int is_i = instr_arg_is_ireg (line, arg);
        int is_d = instr_arg_is_dreg (line, arg);
        int written;

        if (is_i && is_d)
        {
            return (0);
        }
        if (is_i)
        {
            int reg = parse_register_token (line->args[arg]);

            if (reg < 0 || map_i[reg] < 0)
            {
                return (0);
            }
            snprintf (number, sizeof (number), "%d", map_i[reg]);
            value = number;
        }
        else if (is_d)
        {
            int reg = parse_register_token (line->args[arg]);

            if (reg < 0 || map_d[reg] < 0)
            {
                return (0);
            }
            snprintf (number, sizeof (number), "%d", map_d[reg]);
            value = number;
        }
        else if (instr_arg_is_register (line, arg))
        {
            return (0);
        }

        written = snprintf (buf + pos, bufsize - (size_t) pos, "%s%s",
                            (arg == 0) ? " " : ", ", value);
        if (written < 0 || (size_t) (pos + written) >= bufsize)
        {
            return (0);
        }
        pos += written;
    }
    return (1);
}

static int inline_build_body (const InlineFunc *info, const int *map_i,
                              const int *map_d, const int *push_lines,
                              int first_arg, int result_dest,
                              char **body_out)
{
    char *body = NULL;
    int pop_pos = 0;
    int first = 1;
    int skip_initial_load = inline_initial_load_unneeded (info);
    int i;

    for (i = info->start + 1; i < info->end; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            free (body);
            return (0);
        }
        if (op_is (line, "rts") || i == info->return_line)
        {
            continue;
        }
        if (first)
        {
            first = 0;
            if (skip_initial_load)
            {
                continue;
            }
        }

        if (pop_pos < info->npops && i == info->pops[pop_pos])
        {
            int argpos = first_arg + info->npops - 1 - pop_pos;
            Line *push;
            int src;
            int dest;
            const char *move_op;
            char text[OPT_ARG_MAX * 2];

            if (argpos < first_arg)
            {
                free (body);
                return (0);
            }
            push = &lines[push_lines[argpos]];
            src = parse_register_token (push->args[0]);
            if (src < 0)
            {
                free (body);
                return (0);
            }

            if (op_is (line, "stpopi"))
            {
                dest = map_i[parse_register_token (line->args[0])];
                move_op = "movi";
            }
            else if (op_is (line, "stpopd"))
            {
                dest = map_d[parse_register_token (line->args[0])];
                move_op = "movd";
            }
            else
            {
                free (body);
                return (0);
            }

            if (dest < 0)
            {
                free (body);
                return (0);
            }

            snprintf (text, sizeof (text), "%s %d, %d", move_op, src, dest);
            append_extra (&body, text);
            pop_pos++;
            continue;
        }

        if (is_stpush_op (line->op) || is_stpop_op (line->op))
        {
            free (body);
            return (0);
        }

        {
            char text[OPT_LINE_MAX];

            if (! inline_format_line (line, map_i, map_d,
                                      text, sizeof (text)))
            {
                free (body);
                return (0);
            }
            append_extra (&body, text);
        }
    }

    if (pop_pos != info->npops)
    {
        free (body);
        return (0);
    }

    if (info->return_line >= 0)
    {
        char text[OPT_ARG_MAX * 2];
        int src;

        if (info->return_type == 'F')
        {
            src = map_d[info->return_reg];
        }
        else
        {
            src = map_i[info->return_reg];
        }
        if (src < 0 || result_dest < 0)
        {
            free (body);
            return (0);
        }

        snprintf (text, sizeof (text), "%s %d, %d",
                  (info->return_type == 'F') ? "movd" : "movi",
                  src, result_dest);
        append_extra (&body, text);
    }

    *body_out = body;
    return (1);
}

static int inline_call_site (int jsr)
{
    Line *call = &lines[jsr];
    InlineFunc info;
    int target;
    int target_ord;
    int caller_start;
    int caller_end;
    int push_lines[INLINE_MAX_PUSHES];
    char push_types[INLINE_MAX_PUSHES];
    int npushes;
    int first_arg;
    int nargs;
    int result_line = -1;
    int result_dest = -1;
    int save_count;
    int restore_lines[INLINE_MAX_PUSHES];
    int remove_saves = 0;
    int map_i[MAXREG];
    int map_d[MAXREG];
    char *body = NULL;
    int i;

    if (! call->active || call->kind != LINE_INSTR ||
        call->pre != NULL || call->replace != NULL || call->post != NULL ||
        ! op_is (call, "jsr") || call->argc < 1)
    {
        return (0);
    }

    target = find_label (call->args[0]);
    if (target < 0 || strcmp (lines[target].op, ":main") == 0)
    {
        return (0);
    }

    /*
     * -Oz only inlines a function when the single jsr is its only reference.
     * Otherwise the original function has to stay (address taken, tail call
     * or data reference) and inlining would duplicate the body.
     */
    if (size_opt)
    {
        int calls = inline_count_calls (target);

        if (count_label_refs (lines[target].op) != calls ||
            size_label_in_data (lines[target].op))
        {
            return (0);
        }
    }

    target_ord = function_ordinal (target);
    if (target_ord < 0 || func_skip == NULL || func_skip[target_ord] ||
        inline_count_calls (target) > inline_max_calls)
    {
        return (0);
    }

    if (! inline_analyze_function (target, &info) || info.npops > INLINE_MAX_ARGS)
    {
        return (0);
    }

    inline_caller_bounds (jsr, &caller_start, &caller_end);
    if (! inline_collect_pushes (jsr, caller_start, push_lines, push_types,
                                 &npushes))
    {
        return (0);
    }

    nargs = info.npops;
    if (npushes < nargs)
    {
        return (0);
    }
    first_arg = npushes - nargs;

    if (! inline_args_match (&info, push_types, first_arg) ||
        ! inline_arg_regs_stable (jsr, push_lines, push_types,
                                  first_arg, nargs))
    {
        return (0);
    }

    for (i = first_arg; i < npushes; i++)
    {
        if (! inline_line_removable (push_lines[i]))
        {
            return (0);
        }
    }

    if (info.return_type != 0)
    {
        int after = inline_next_code (jsr, caller_end);

        if (after < 0 || ! inline_line_removable (after))
        {
            return (0);
        }
        if (info.return_type == 'Q')
        {
            if (! op_is (&lines[after], "stpopi"))
            {
                return (0);
            }
        }
        else if (! op_is (&lines[after], "stpopd"))
        {
            return (0);
        }

        result_line = after;
        result_dest = parse_register_token (lines[after].args[0]);
        if (result_dest < 0)
        {
            return (0);
        }
    }

    /*
     * Saving the live caller registers is optional.  If the complete block
     * can be matched, both the pushes and the restores are removed.  If not,
     * they are left alone and remain balanced.
     */
    save_count = first_arg;
    if (save_count > 0)
    {
        int all_removable = 1;
        int scan_start;

        for (i = 0; i < save_count; i++)
        {
            if (! inline_line_removable (push_lines[i]))
            {
                all_removable = 0;
                break;
            }
        }

        if (all_removable)
        {
            scan_start = (result_line >= 0) ? result_line + 1 : jsr + 1;
            if (inline_find_restore (scan_start, caller_end,
                                     push_lines, push_types, save_count,
                                     restore_lines))
            {
                int last_restore = restore_lines[0];
                int k;

                for (k = 1; k < save_count; k++)
                {
                    if (restore_lines[k] > last_restore)
                    {
                        last_restore = restore_lines[k];
                    }
                }

                if (inline_saved_regs_untouched (push_lines[0], last_restore,
                                                 jsr, result_line,
                                                 push_lines, push_types,
                                                 save_count, restore_lines))
                {
                    remove_saves = 1;
                }
            }
        }

        /*
         * If the result is written into a saved register, the original
         * restore would overwrite it later.  Keep that save/restore pair.
         */
        if (remove_saves && result_line >= 0)
        {
            for (i = 0; i < save_count; i++)
            {
                int same_bank =
                    (push_types[i] == 'I' && info.return_type == 'Q') ||
                    (push_types[i] == 'D' && info.return_type == 'F');

                if (same_bank &&
                    parse_register_token (lines[push_lines[i]].args[0]) ==
                    result_dest)
                {
                    remove_saves = 0;
                    break;
                }
            }
        }
    }

    if (! inline_map_registers (&info, map_i, map_d))
    {
        return (0);
    }

    if (! inline_build_body (&info, map_i, map_d, push_lines, first_arg,
                             result_dest, &body))
    {
        return (0);
    }

    if (body == NULL)
    {
        body = xstrdup ("");
    }

    call->replace = body;
    call->inline_body = 1;

    for (i = first_arg; i < npushes; i++)
    {
        lines[push_lines[i]].active = 0;
    }

    if (result_line >= 0)
    {
        lines[result_line].active = 0;
    }

    if (remove_saves)
    {
        for (i = 0; i < save_count; i++)
        {
            lines[push_lines[i]].active = 0;
            lines[restore_lines[i]].active = 0;
        }
    }

    return (1);
}

static int inline_pending_mentions (const char *label)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if ((line->pre != NULL && text_mentions_name (line->pre, label)) ||
            (line->replace != NULL && text_mentions_name (line->replace, label)) ||
            (line->post != NULL && text_mentions_name (line->post, label)))
        {
            return (1);
        }
    }
    return (0);
}

/*
 * References from a line with a "replace" text are not real references
 * anymore: the original instruction is not emitted, only the replacement.
 * Pending replacement text is checked separately.
 */
static int inline_label_has_reference (const char *label)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR ||
            line->replace != NULL)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (strcmp (line->args[arg], label) == 0)
            {
                return (1);
            }
        }
    }
    return (0);
}

/*
 * Remove a function whose calls have all been inlined.  The check only drops
 * the function when nothing can enter or reference it anymore: no remaining
 * code/data reference, no pending replacement text, no fallthrough entry and
 * no computed or JIT transfer.
 */
static int inline_remove_function (const char *label)
{
    int start;
    int end;
    int removed = 0;
    int i;

    if (strcmp (label, ":main") == 0 || size_has_computed_transfer () ||
        inline_label_has_reference (label) || inline_pending_mentions (label))
    {
        return (0);
    }

    start = find_label (label);
    if (start < 0)
    {
        return (0);
    }

    end = size_code_region_end (start);
    if (end <= start || ! size_function_has_clean_entry (start))
    {
        return (0);
    }

    for (i = start; i < end; i++)
    {
        if (lines[i].active &&
            (lines[i].kind == LINE_INSTR || lines[i].kind == LINE_LABEL))
        {
            lines[i].active = 0;
            removed++;
        }
    }
    return (removed > 0);
}

static int inline_label_in_list (char **labels, int count, const char *label)
{
    int i;

    for (i = 0; i < count; i++)
    {
        if (strcmp (labels[i], label) == 0)
        {
            return (1);
        }
    }
    return (0);
}

static void inline_functions (void)
{
    char **inlined_labels = NULL;
    int inlined_count = 0;
    int inlined_cap = 0;
    int i;

    if (materialize_transformations ())
    {
        build_function_starts ();
        build_call_graph ();
        compute_recursive_functions ();
    }

    if (nfunc_starts == 0 || func_skip == NULL)
    {
        return;
    }

    recompute_used_regs ();

    for (i = 0; i < nlines; i++)
    {
        if (lines[i].active && lines[i].kind == LINE_INSTR &&
            op_is (&lines[i], "jsr"))
        {
            if (inline_call_site (i) &&
                ! inline_label_in_list (inlined_labels, inlined_count,
                                        lines[i].args[0]))
            {
                if (inlined_count >= inlined_cap)
                {
                    inlined_cap = (inlined_cap == 0) ? 8 : inlined_cap * 2;
                    inlined_labels = (char **) xrealloc (
                        inlined_labels,
                        (size_t) inlined_cap * sizeof (char *));
                }
                inlined_labels[inlined_count++] = xstrdup (lines[i].args[0]);
            }
        }
    }

    for (i = 0; i < inlined_count; i++)
    {
        inline_remove_function (inlined_labels[i]);
        free (inlined_labels[i]);
    }
    free (inlined_labels);
}

/* ------------------------------------------------------------------------- */
/* -O6: loop unrolling                                                       */
/* ------------------------------------------------------------------------- */

/*
 * The unroll pass runs after -O5, which materialised every pre/replace/post
 * transformation into plain instruction lines.  So the lines it copies are
 * guaranteed to have no attached text.
 */
static int unroll_line_clean (int index)
{
    Line *line = &lines[index];

    return (line->active && line->kind == LINE_INSTR);
}

/*
 * The loop body must be pure straight line for unrolling to be safe: every
 * line a known instruction and no control flow, calls or interrupts.
 */
static int unroll_body_straight (int start, int end)
{
    int i;

    for (i = start; i < end; i++)
    {
        Line *line = &lines[i];

        if (! unroll_line_clean (i))
        {
            return (0);
        }
        if (opcode_index (line->op) < 0)
        {
            return (0);
        }
        if (is_jump_op (line->op) || op_is (line, "intr0") ||
            op_is (line, "intr1") || op_is (line, "inclsijmpi") ||
            op_is (line, "decgrijmpi"))
        {
            return (0);
        }
    }
    return (1);
}

/*
 * Count the distinct integer registers used by the body (excluding r0 which
 * is reserved for data addresses) and return them so the unroller can allocate
 * the factor-1 extra copies.  r0 is excluded because the superop keeps the
 * loop address register.
 */
static int unroll_distinct_regs (int start, int end, int *use_i)
{
    int i;
    int arg;

    memset (use_i, 0, sizeof (int) * MAXREG);

    for (i = start; i < end; i++)
    {
        Line *line = &lines[i];

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_ireg (line, arg) &&
                ! instr_arg_is_label (line, arg) &&
                ! instr_arg_is_data (line, arg))
            {
                int reg = parse_register_token (line->args[arg]);

                if (reg >= 0 && reg != 0)
                {
                    use_i[reg] = 1;
                }
            }
        }
    }
    return (1);
}

static void unroll_map_regs (const int *use_i, int *map_i)
{
    int i;

    memset (map_i, -1, sizeof (int) * MAXREG);

    for (i = 0; i < MAXREG; i++)
    {
        if (use_i[i])
        {
            map_i[i] = promo_alloc_reg ();

            if (map_i[i] < 0)
            {
                memset (map_i, -1, sizeof (int) * MAXREG);
                return;
            }
        }
    }
}

static void unroll_map_dregs (int start, int end, int *map_d)
{
    int i;
    int use_d[MAXREG];
    int arg;

    memset (use_d, 0, sizeof (int) * MAXREG);
    memset (map_d, -1, sizeof (int) * MAXREG);

    for (i = start; i < end; i++)
    {
        Line *line = &lines[i];

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_dreg (line, arg) &&
                ! instr_arg_is_label (line, arg) &&
                ! instr_arg_is_data (line, arg))
            {
                int reg = parse_register_token (line->args[arg]);

                if (reg >= 0 && reg != 0 && ! use_d[reg])
                {
                    use_d[reg] = 1;
                    if (map_d[reg] < 0)
                    {
                        map_d[reg] = promo_alloc_reg ();
                        if (map_d[reg] < 0)
                        {
                            memset (map_d, -1, sizeof (int) * MAXREG);
                            return;
                        }
                    }
                }
            }
        }
    }
}

static int unroll_format_body (int start, int end, int factor,
                               const int *map_i, const int *map_d,
                               char *buf, size_t bufsize)
{
    int pos;
    int i;
    int f;
    int arg;
    int is_i;
    int is_d;
    int reg;
    int newreg;

    pos = 0;

    for (f = 0; f < factor; f++)
    {
        for (i = start; i < end; i++)
        {
            Line *line = &lines[i];

            if (! unroll_line_clean (i))
            {
                return (0);
            }

            pos += snprintf (buf + pos, bufsize - (size_t) pos, "%s", line->op);
            if (pos < 0 || (size_t) pos >= bufsize)
            {
                return (0);
            }

            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                is_i = instr_arg_is_ireg (line, arg);
                is_d = instr_arg_is_dreg (line, arg);
                reg = parse_register_token (line->args[arg]);

                if (instr_arg_is_label (line, arg))
                {
                    pos += snprintf (buf + pos, bufsize - (size_t) pos, " %s",
                                     line->args[arg]);
                }
                else if (is_i)
                {
                    newreg = map_i[reg];
                    if (newreg < 0)
                    {
                        return (0);
                    }
                    pos += snprintf (buf + pos, bufsize - (size_t) pos,
                                     ", %d", newreg);
                }
                else if (is_d)
                {
                    newreg = map_d[reg];
                    if (newreg < 0)
                    {
                        return (0);
                    }
                    pos += snprintf (buf + pos, bufsize - (size_t) pos,
                                     ", %d", newreg);
                }
                else if (instr_arg_is_register (line, arg))
                {
                    return (0);
                }
                else
                {
                    pos += snprintf (buf + pos, bufsize - (size_t) pos, " %s",
                                     line->args[arg]);
                }

                if (pos < 0 || (size_t) pos >= bufsize)
                {
                    return (0);
                }
            }
            pos += snprintf (buf + pos, bufsize - (size_t) pos, "\n");
            if (pos < 0 || (size_t) pos >= bufsize)
            {
                return (0);
            }
        }
    }
    return (1);
}

/*
 * Find the "var" line (whose replace text contains the inclsijmpi/decgrijmpi
 * superop) and the ":end" label of the rotated loop rooted at label_index.
 *
 * The rotated loop produced by try_rotated_loop() has this layout:
 *
 *   :label        (label_index)
 *     <body instructions>
 *     <var line>  replace = "loada lim, 0, lim_reg\ninclsijmpi counter, lim_reg, :label\n<cond>\n[spill]\nload var, 0, s2\npullqw counter, s2, 0\njmp :end"
 *     <back-edge jmp :label  (inactive)>
 *   :end
 *
 * Return 0 on success with *bottom_i and *end_i set; -1 otherwise.
 */
static int locate_unroll_loop (int label_index, int *bottom_i, int *end_i)
{
    int i;
    int in_code = 1;

    for (i = label_index + 1; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }
        if (! in_code)
        {
            continue;
        }
        if (line->kind == LINE_LABEL)
        {
            /* hitting another label before the superop means this label
               is not the root of a superop loop */
            return (-1);
        }
        if (line->kind == LINE_INSTR && line->replace != NULL)
        {
            if (strstr (line->replace, "inclsijmpi") != NULL ||
                strstr (line->replace, "decgrijmpi") != NULL)
            {
                /* the superop's jump target must be the label at label_index
                   (the body label).  The superop text is
                   "inclsijmpi <counter>, <lim_reg>, :label" -- the label
                   is the last arg on the line.  We confirm it matches. */
                {
                    char *p = line->replace;
                    char *superop;
                    char *superop_line_start;
                    char *superop_line_end;
                    char *arg3;

                    superop = strstr (p, "inclsijmpi");
                    if (superop == NULL)
                    {
                        superop = strstr (p, "decgrijmpi");
                    }
                    if (superop == NULL)
                    {
                        continue;
                    }

                    /* walk back to the start of the superop's line */
                    superop_line_start = superop;
                    while (superop_line_start > p && *superop_line_start != '\n')
                    {
                        superop_line_start--;
                    }

                    /* walk forward to the end of the superop's line */
                    superop_line_end = superop;
                    while (*superop_line_end != '\n' && *superop_line_end != '\0')
                    {
                        superop_line_end++;
                    }

                    /* arg3 is everything after the second comma on this line,
                       trimmed. */
                    arg3 = superop;
                    while (*arg3 && *arg3 != ',')
                    {
                        arg3++;
                    }
                    while (*arg3 == ' ' || *arg3 == '\t')
                    {
                        arg3++;
                    }
                    while (*arg3 && *arg3 != ',')
                    {
                        arg3++;
                    }
                    while (*arg3 == ' ' || *arg3 == '\t')
                    {
                        arg3++;
                    }

                    {
                        char label_buf[128];
                        int n = 0;

                        while (*arg3 && *arg3 != '\n' && *arg3 != '\0' && n < 127)
                        {
                            if (*arg3 == ' ' || *arg3 == '\t')
                            {
                                break;
                            }
                            label_buf[n++] = *arg3;
                            arg3++;
                        }
                        label_buf[n] = '\0';

                        if (strcmp (label_buf, lines[label_index].op) == 0)
                        {
                            *bottom_i = i;
                            /* find the :end label after this line */
                            for (i = i + 1; i < nlines; i++)
                            {
                                if (! lines[i].active)
                                {
                                    continue;
                                }
                                if (lines[i].kind == LINE_LABEL)
                                {
                                    *end_i = i;
                                    return (0);
                                }
                                if (lines[i].kind == LINE_DIRECTIVE &&
                                    strcmp (lines[i].op, ".cend") == 0)
                                {
                                    return (-1);
                                }
                            }
                            return (-1);
                        }
                    }
                }
            }
        }
    }
    return (-1);
}

/*
 * Unroll a single rotated loop rooted at label_index.
 *
 * The body (between the body label and the superop line) is duplicated
 * factor times and emitted before the original bottom text in
 * bottom_i->replace.  The original body lines are then marked inactive.
 *
 * The counter register (first arg of the superop) is NOT remapped in the
 * body copies: the superop writes to it once per iteration and the body
 * reads it (factor times per iteration), always seeing the same value
 * until the next superop updates it.  This is correct for loop counters.
 *
 * Safety: the body must not write to the counter register (otherwise the
 * write would be applied factor times).
 *
 * Return 1 on success, 0 otherwise.
 */
static int try_unroll_loop (int label_index)
{
    int bottom_i;
    int end_i;
    int body_start;
    int body_end;
    int j;
    int first_instr;
    int last_instr;
    int counter_reg;
    int use_i[MAXREG];
    int map_i[MAXREG];
    int map_d[MAXREG];
    char buf[262144];
    int ret;

    if ((ret = locate_unroll_loop (label_index, &bottom_i, &end_i)) != 0)
    {
        return (0);
    }
    (void) end_i;

    {
        Line *bottom = &lines[bottom_i];
        char *p;
        char *superop;
        int n;
        char counter_tok[32];
        char lim_tok[32];
        char label_tok[128];
        int tpos;
        int tpos2;
        int n2;
        char *start2;
        char *token_end;
        char *token_end2;
        int n3;
        char *start3;

        if (bottom->replace == NULL)
        {
            return (0);
        }
        p = bottom->replace;

        superop = strstr (p, "inclsijmpi");
        if (superop == NULL)
        {
            superop = strstr (p, "decgrijmpi");
        }
        if (superop == NULL)
        {
            return (0);
        }

        n = (strncmp (superop, "inclsijmpi", 12) == 0) ? 12 : 12;
        p = superop + n;

        token_end = p;
        while (*token_end && *token_end != ',' && *token_end != '\n')
        {
            token_end++;
        }
        n = (int) (token_end - p);
        tpos = 0;
        while (p[tpos] == ' ' || p[tpos] == '\t')
        {
            tpos++;
        }
        n -= tpos;
        if (n < 0 || n >= (int) sizeof (counter_tok))
        {
            return (0);
        }
        memcpy (counter_tok, p + tpos, n);
        counter_tok[n] = '\0';

        token_end2 = token_end;
        while (*token_end2 == ',' || *token_end2 == ' ' || *token_end2 == '\t')
        {
            token_end2++;
        }
        start2 = token_end2;
        token_end2 = start2;
        while (*token_end2 && *token_end2 != ',' && *token_end2 != '\n')
        {
            token_end2++;
        }
        n2 = (int) (token_end2 - start2);
        tpos2 = 0;
        while (start2[tpos2] == ' ' || start2[tpos2] == '\t')
        {
            tpos2++;
        }
        n2 -= tpos2;
        if (n2 < 0 || n2 >= (int) sizeof (lim_tok))
        {
            return (0);
        }
        memcpy (lim_tok, start2 + tpos2, n2);
        lim_tok[n2] = '\0';

        token_end2 += n2 + tpos2;
        while (*token_end2 == ',' || *token_end2 == ' ' || *token_end2 == '\t')
        {
            token_end2++;
        }
        start3 = token_end2;
        n3 = 0;
        while (*start3 && *start3 != '\n' && *start3 != ',' && n3 < 127)
        {
            if (*start3 == ' ' || *start3 == '\t')
            {
                break;
            }
            label_tok[n3++] = *start3;
            start3++;
        }
        label_tok[n3] = '\0';

        if (strcmp (label_tok, lines[label_index].op) != 0)
        {
            return (0);
        }

        counter_reg = parse_register_token (counter_tok);
        if (counter_reg < 0)
        {
            return (0);
        }

        (void) lim_tok;
    }

    body_start = label_index + 1;
    body_end = bottom_i;

    first_instr = -1;
    last_instr = -1;
    for (j = body_start; j < body_end; j++)
    {
        if (lines[j].active && lines[j].kind == LINE_INSTR)
        {
            if (first_instr < 0)
            {
                first_instr = j;
            }
            last_instr = j;
        }
    }
    if (first_instr < 0)
    {
        return (0);
    }
    if (! unroll_body_straight (first_instr, last_instr + 1))
    {
        return (0);
    }
    body_start = first_instr;
    body_end = last_instr + 1;

    for (j = body_start; j < body_end; j++)
    {
        if (instr_writes_ireg (&lines[j], counter_reg))
        {
            return (0);
        }
    }

    unroll_distinct_regs (body_start, body_end, use_i);

    unroll_map_dregs (body_start, body_end, map_d);
    unroll_map_regs (use_i, map_i);

    if (map_i[counter_reg] >= 0)
    {
        map_i[counter_reg] = -1;
    }

    if (! unroll_format_body (body_start, body_end, unroll_max_factor,
                               map_i, map_d, buf, sizeof (buf)))
    {
        return (0);
    }

    {
        Line *bottom = &lines[bottom_i];
        size_t body_len = strlen (buf);
        size_t bottom_len = strlen (bottom->replace);
        char *new_replace;
        int i2;

        new_replace = (char *) xmalloc (body_len + bottom_len + 2);
        if (new_replace == NULL)
        {
            return (0);
        }
        memcpy (new_replace, buf, body_len);
        memcpy (new_replace + body_len, bottom->replace, bottom_len + 1);
        new_replace[body_len + bottom_len + 1] = '\0';
        free (bottom->replace);
        bottom->replace = new_replace;
        (void) i2;
    }

    for (j = body_start; j < body_end; j++)
    {
        lines[j].active = 0;
    }

    recompute_used_regs ();

    return (1);
}

/*
 * -O6: main entry point.  Walks all labels in the code section and tries
 * to unroll each rotated loop (body labels referenced exactly once by the
 * superop).
 */
static void optimize_loop_unroll (void)
{
    int in_code = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (! in_code || line->kind != LINE_LABEL)
        {
            continue;
        }

        /* a body label is referenced exactly once (by the superop's
           implicit jump).  Only such labels root a unrollable loop. */
        if (count_label_refs (line->op) == 1)
        {
            try_unroll_loop (i);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* -O7: aggressive constant folding, copy propagation and dead code removal  */
/* ------------------------------------------------------------------------- */

#define AGGR_REGSET_WORDS ((MAXREG + 63) / 64)

/*
 * Liveness is tracked by register number, not by bank.  The integer and
 * double banks both use the numbers 0..MAXREG-1, so marking a number keeps
 * both the integer and the double register of that number alive.  This is
 * intentionally conservative: it can keep an unrelated integer value alive
 * when only the double register with the same number is used, but it never
 * removes a live value.
 */
typedef struct
{
    uint64_t word[AGGR_REGSET_WORDS];
} AggrRegSet;

static void aggr_set_clear (AggrRegSet *set)
{
    memset (set, 0, sizeof (*set));
}

static void aggr_set_add (AggrRegSet *set, int reg)
{
    if (reg >= 0 && reg < MAXREG)
    {
        set->word[reg >> 6] |= ((uint64_t) 1) << (reg & 63);
    }
}

static int aggr_set_has (const AggrRegSet *set, int reg)
{
    if (reg < 0 || reg >= MAXREG)
    {
        return (0);
    }
    return ((set->word[reg >> 6] & (((uint64_t) 1) << (reg & 63))) != 0);
}

static void aggr_set_or (AggrRegSet *dest, const AggrRegSet *src)
{
    int i;

    for (i = 0; i < AGGR_REGSET_WORDS; i++)
    {
        dest->word[i] |= src->word[i];
    }
}

static int aggr_set_equal (const AggrRegSet *a, const AggrRegSet *b)
{
    return (memcmp (a->word, b->word, sizeof (a->word)) == 0);
}

static void aggr_set_all (AggrRegSet *set)
{
    int i;

    aggr_set_clear (set);
    for (i = 0; i < MAXREG; i++)
    {
        aggr_set_add (set, i);
    }
}

static int aggr_opaque (const Line *line)
{
    const char *op = line->op;

    if (opcode_index (op) < 0)
    {
        return (1);
    }
    if (op_is (line, "intr0") || op_is (line, "intr1") ||
        op_is (line, "jsr") || op_is (line, "jsra") ||
        op_is (line, "jmpa"))
    {
        return (1);
    }
    return (0);
}

static void aggr_rewrite_line (Line *line)
{
    char buf[OPT_LINE_MAX];
    size_t pos;
    int arg;

    pos = (size_t) snprintf (buf, sizeof (buf), "%s", line->op);
    for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
    {
        int n = snprintf (buf + pos, sizeof (buf) - pos,
                          (arg == 0) ? " %s" : ", %s", line->args[arg]);

        if (n < 0 || pos + (size_t) n >= sizeof (buf))
        {
            die ("aggressive rewrite line too long");
        }
        pos += (size_t) n;
    }

    free (line->replace);
    line->replace = xstrdup (buf);
}

/*
 * Replace an instruction with "movi <src>, <dest>".  "dest" is copied first
 * because both arguments live in the same Line structure.
 */
static void aggr_rewrite_move (Line *line, const char *src)
{
    char dest[OPT_ARG_MAX];
    char source[OPT_ARG_MAX];

    strcpy (dest, line->args[2]);
    strcpy (source, src);

    strcpy (line->op, "movi");
    line->argc = 2;
    strcpy (line->args[0], source);
    strcpy (line->args[1], dest);

    aggr_rewrite_line (line);
}

static int aggr_find_constant_reg (const unsigned char *known,
                                   const long long *value, long long wanted)
{
    int reg;

    for (reg = 0; reg < MAXREG; reg++)
    {
        if (known[reg] && value[reg] == wanted)
        {
            return (reg);
        }
    }
    return (-1);
}

static int aggr_fold_constants (const char *op, long long a, long long b,
                                long long *result)
{
    if (strcmp (op, "addi") == 0)
    {
        *result = (long long) ((unsigned long long) a +
                               (unsigned long long) b);
        return (1);
    }
    if (strcmp (op, "subi") == 0)
    {
        *result = (long long) ((unsigned long long) a -
                               (unsigned long long) b);
        return (1);
    }
    if (strcmp (op, "muli") == 0)
    {
        *result = (long long) ((unsigned long long) a *
                               (unsigned long long) b);
        return (1);
    }
    if (strcmp (op, "divi") == 0 || strcmp (op, "modi") == 0)
    {
        if (b == 0 || (a == LLONG_MIN && b == -1))
        {
            return (0);
        }
        *result = (strcmp (op, "divi") == 0) ? (a / b) : (a % b);
        return (1);
    }
    if (strcmp (op, "andi") == 0)
    {
        *result = (a != 0 && b != 0) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "ori") == 0)
    {
        *result = (a != 0 || b != 0) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "bandi") == 0)
    {
        *result = a & b;
        return (1);
    }
    if (strcmp (op, "bori") == 0)
    {
        *result = a | b;
        return (1);
    }
    if (strcmp (op, "bxori") == 0)
    {
        *result = a ^ b;
        return (1);
    }
    if (strcmp (op, "smuli") == 0)
    {
        if (b < 0 || b >= 64)
        {
            return (0);
        }
        *result = (long long) ((unsigned long long) a << (unsigned int) b);
        return (1);
    }
    if (strcmp (op, "eqi") == 0)
    {
        *result = (a == b) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "neqi") == 0)
    {
        *result = (a != b) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "gri") == 0)
    {
        *result = (a > b) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "lsi") == 0)
    {
        *result = (a < b) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "greqi") == 0)
    {
        *result = (a >= b) ? 1 : 0;
        return (1);
    }
    if (strcmp (op, "lseqi") == 0)
    {
        *result = (a <= b) ? 1 : 0;
        return (1);
    }
    return (0);
}

static int aggr_symbol_index (const char *name)
{
    int low = 0;
    int high = nsymbols - 1;

    while (low <= high)
    {
        int mid = low + (high - low) / 2;
        int cmp = strcmp (name, symbols[mid].name);

        if (cmp == 0)
        {
            return (mid);
        }
        if (cmp < 0)
        {
            high = mid - 1;
        }
        else
        {
            low = mid + 1;
        }
    }
    return (-1);
}

/* -------------------------------------------------------------------------
 * Structural loop transformations for -O7 and above
 *
 * These helpers support passes which rewrite control flow shapes that are
 * common in compiler output.  Every transformation is conservative: unknown,
 * opaque or unmaterialised instructions make the pass bail out instead of
 * guessing.
 * ---------------------------------------------------------------------- */

static int next_active_index (int from)
{
    int i;

    for (i = from + 1; i < nlines; i++)
    {
        if (lines[i].active && lines[i].kind != LINE_BLANK &&
            lines[i].kind != LINE_COMMENT)
        {
            return (i);
        }
    }
    return (-1);
}

static int prev_active_index (int from)
{
    int i;

    for (i = from - 1; i >= 0; i--)
    {
        if (lines[i].active && lines[i].kind != LINE_BLANK &&
            lines[i].kind != LINE_COMMENT)
        {
            return (i);
        }
    }
    return (-1);
}

/* 1 when an active instruction or unmaterialised text outside [lo, hi]
   references "label" */
static int label_refs_outside (const char *label, int lo, int hi)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }
        if (i >= lo && i <= hi)
        {
            continue;
        }
        if (line->kind == LINE_INSTR)
        {
            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_label (line, arg) &&
                    strcmp (line->args[arg], label) == 0)
                {
                    return (1);
                }
            }
        }
        if ((line->pre != NULL && text_mentions_name (line->pre, label)) ||
            (line->replace != NULL &&
             text_mentions_name (line->replace, label)) ||
            (line->post != NULL && text_mentions_name (line->post, label)))
        {
            return (1);
        }
    }
    return (0);
}

/*
 * 1 when the loop region [header, back] is self contained: no JIT code,
 * no opaque instructions, no "rts", no unmaterialised insertions and no
 * label inside the region is referenced from outside.
 */
static int region_is_selfcontained (int header, int back, const int *jit_region)
{
    int i;

    if (header < 0 || back < 0 || header > back)
    {
        return (0);
    }

    for (i = header; i <= back; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (jit_region != NULL && jit_region[i])
        {
            return (0);
        }
        if (line->kind == LINE_DIRECTIVE)
        {
            return (0);
        }
        if (line->pre != NULL || line->post != NULL)
        {
            return (0);
        }
        if (line->kind != LINE_INSTR)
        {
            continue;
        }
        if (op_is (line, "rts"))
        {
            return (0);
        }
        if (aggr_opaque (line) &&
            ! (op_is (line, "intr0") && intr0_readonly (line)))
        {
            return (0);
        }
    }

    for (i = header; i <= back; i++)
    {
        if (lines[i].active && lines[i].kind == LINE_LABEL &&
            label_refs_outside (lines[i].op, header, back))
        {
            return (0);
        }
    }
    return (1);
}

/* 1 when no instruction inside [lo, hi] jumps to a label outside the range */
static int region_has_no_external_jumps (int lo, int hi)
{
    int i;

    for (i = lo; i <= hi; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }
        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_label (line, arg))
            {
                int target = find_label (line->args[arg]);

                if (target < lo || target > hi)
                {
                    return (0);
                }
            }
        }
    }
    return (1);
}

/*
 * Single register liveness.  Returns 1 when "reg" is never read before it
 * is written again on any control flow path starting at line "index".
 * Opaque instructions and unresolved jump targets make the register live,
 * and the fixpoint iteration is bounded, so an unresolved analysis reports
 * "live" and the caller must not transform.
 */
static int reg_dead_at (int index, int reg)
{
    char *live = NULL;
    char *in_code = NULL;
    char result = 0;
    int max_iter;
    int iter;
    int i;
    int converged = 0;

    if (index < 0 || index >= nlines)
    {
        return (0);
    }

    live = (char *) xmalloc ((size_t) nlines);
    in_code = (char *) xmalloc ((size_t) nlines);
    memset (live, 0, (size_t) nlines);

    {
        int cur = 0;

        for (i = 0; i < nlines; i++)
        {
            if (lines[i].active && lines[i].kind == LINE_DIRECTIVE)
            {
                cur = (strcmp (lines[i].op, ".code") == 0);
            }
            in_code[i] = (char) cur;
        }
    }

    max_iter = nlines + 4;
    if (max_iter > 1024)
    {
        max_iter = 1024;
    }

    for (iter = 0; iter < max_iter && ! converged; iter++)
    {
        int changed = 0;

        for (i = nlines - 1; i >= 0; i--)
        {
            Line *line = &lines[i];
            char val = 0;

            if (! line->active || ! in_code[i])
            {
                val = 0;
            }
            else if (line->kind == LINE_DIRECTIVE ||
                     line->kind == LINE_BLANK || line->kind == LINE_COMMENT ||
                     line->kind == LINE_LABEL)
            {
                int nxt = next_active_index (i);

                val = (nxt >= 0 && in_code[nxt]) ? live[nxt] : 0;
            }
            else if (line->pre != NULL || line->post != NULL)
            {
                val = 1;
            }
            else if (aggr_opaque (line) &&
                     ! (op_is (line, "intr0") && intr0_readonly (line)))
            {
                /* calls and interrupts may read or clobber anything */
                val = 1;
            }
            else
            {
                int reads = instr_reads_ireg (line, reg);
                int writes = instr_writes_ireg (line, reg);
                int live_out = 0;
                int arg;

                if (op_is (line, "jmp"))
                {
                    int target = -1;

                    for (arg = 0; arg < line->argc; arg++)
                    {
                        if (instr_arg_is_label (line, arg))
                        {
                            target = find_label (line->args[arg]);
                        }
                    }
                    if (target < 0)
                    {
                        val = 1;
                    }
                    else
                    {
                        live_out = live[target];
                    }
                }
                else if (op_is (line, "rts"))
                {
                    live_out = 0;
                }
                else
                {
                    /* conditional jumps and super instructions have a
                       fall through path in addition to the target */
                    for (arg = 0; arg < line->argc; arg++)
                    {
                        if (instr_arg_is_label (line, arg))
                        {
                            int target = find_label (line->args[arg]);

                            if (target < 0)
                            {
                                val = 1;
                            }
                            else
                            {
                                live_out |= live[target];
                            }
                        }
                    }
                    if (val == 0)
                    {
                        int succ = next_active_index (i);

                        if (succ >= 0 && in_code[succ])
                        {
                            live_out |= live[succ];
                        }
                    }
                }

                if (val == 0)
                {
                    val = (char) (reads || (live_out && ! writes));
                }
            }

            if (val != live[i])
            {
                live[i] = val;
                changed = 1;
            }
        }

        if (! changed)
        {
            converged = 1;
        }
    }

    result = live[index];

    free (live);
    free (in_code);

    if (! converged)
    {
        return (0);
    }
    return (! result);
}

/*
 * 1 when every read of "reg" inside [lo, hi] is dominated by a write to
 * "reg" in the same straight line segment.  Segments are separated by
 * labels, branch instructions and the region borders.  "skip_line" is
 * excluded from the read scan and "ignore_write" from the write scan
 * (used when the writing instruction itself is being removed).
 */
static int region_reads_domestic (int lo, int hi, int reg,
                                  int skip_line, int ignore_write)
{
    int j;

    for (j = lo; j <= hi; j++)
    {
        Line *line = &lines[j];
        int seg_start;
        int m;
        int found;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }
        if (j == skip_line || ! instr_reads_ireg (line, reg))
        {
            continue;
        }

        seg_start = lo;
        for (m = j - 1; m >= lo; m--)
        {
            Line *lm = &lines[m];

            if (! lm->active)
            {
                continue;
            }
            if (lm->kind == LINE_LABEL || is_jump_op (lm->op) ||
                op_is (lm, "inclsijmpi") || op_is (lm, "decgrijmpi"))
            {
                seg_start = next_active_index (m);
                if (seg_start < 0 || seg_start > j)
                {
                    seg_start = m + 1;
                }
                break;
            }
        }

        found = 0;
        for (m = seg_start; m < j; m++)
        {
            if (m == ignore_write)
            {
                continue;
            }
            if (lines[m].active && lines[m].kind == LINE_INSTR &&
                instr_writes_ireg (&lines[m], reg))
            {
                found = 1;
                break;
            }
        }
        if (! found)
        {
            return (0);
        }
    }
    return (1);
}

/*
 * 1 when every control flow path inside the region [header, back] from
 * the header to the back edge passes through the line "blocked".
 */
static int line_dominates_back_edge (int header, int blocked, int back)
{
    char *visited = NULL;
    int *stack = NULL;
    int top = 0;
    int reached = 0;

    visited = (char *) xmalloc ((size_t) nlines);
    memset (visited, 0, (size_t) nlines);
    stack = (int *) xmalloc ((size_t) (nlines + 4) * sizeof (int));

    visited[header] = 1;
    stack[top++] = header;

    while (top > 0 && ! reached)
    {
        int node = stack[--top];
        Line *line = &lines[node];
        int arg;

        if (node == blocked)
        {
            continue;                     /* the wall: paths stop here */
        }

        if (line->kind == LINE_LABEL)
        {
            int nxt = next_active_index (node);

            if (nxt >= 0 && nxt <= back)
            {
                if (nxt == back)
                {
                    reached = 1;
                }
                else if (! visited[nxt])
                {
                    visited[nxt] = 1;
                    stack[top++] = nxt;
                }
            }
            continue;
        }

        if (line->kind != LINE_INSTR)
        {
            continue;
        }
        if (op_is (line, "rts"))
        {
            continue;                     /* leaves the region */
        }

        if (op_is (line, "jmp"))
        {
            for (arg = 0; arg < line->argc; arg++)
            {
                if (instr_arg_is_label (line, arg))
                {
                    int target = find_label (line->args[arg]);

                    if (target >= header && target <= back)
                    {
                        if (target == back)
                        {
                            reached = 1;
                        }
                        else if (! visited[target])
                        {
                            visited[target] = 1;
                            stack[top++] = target;
                        }
                    }
                }
            }
            continue;
        }

        /* jmpi, inclsijmpi, decgrijmpi and plain instructions */
        for (arg = 0; arg < line->argc; arg++)
        {
            if (instr_arg_is_label (line, arg))
            {
                int target = find_label (line->args[arg]);

                if (target >= header && target <= back)
                {
                    if (target == back)
                    {
                        reached = 1;
                    }
                    else if (! visited[target])
                    {
                        visited[target] = 1;
                        stack[top++] = target;
                    }
                }
            }
        }
        {
            int nxt = next_active_index (node);

            if (nxt >= 0 && nxt <= back)
            {
                if (nxt == back)
                {
                    reached = 1;
                }
                else if (! visited[nxt])
                {
                    visited[nxt] = 1;
                    stack[top++] = nxt;
                }
            }
        }
    }

    free (visited);
    free (stack);

    return (! reached);
}

/* comparison and bitwise ops whose result is a 0/1 or mask flag */
static int op_is_flag_op (const char *op)
{
    return (strcmp (op, "eqi") == 0 || strcmp (op, "neqi") == 0 ||
            strcmp (op, "gri") == 0 || strcmp (op, "lsi") == 0 ||
            strcmp (op, "greqi") == 0 || strcmp (op, "lseqi") == 0 ||
            strcmp (op, "andi") == 0 || strcmp (op, "ori") == 0 ||
            strcmp (op, "bandi") == 0 || strcmp (op, "bori") == 0 ||
            strcmp (op, "bxori") == 0);
}

/* pure register-to-register ops which can be sunk to a loop exit */
static int op_is_sinkable (const char *op)
{
    return (strcmp (op, "movi") == 0 ||
            strcmp (op, "addi") == 0 || strcmp (op, "subi") == 0 ||
            strcmp (op, "muli") == 0 || strcmp (op, "smuli") == 0 ||
            strcmp (op, "andi") == 0 || strcmp (op, "ori") == 0 ||
            strcmp (op, "bandi") == 0 || strcmp (op, "bori") == 0 ||
            strcmp (op, "bxori") == 0 || strcmp (op, "noti") == 0 ||
            strcmp (op, "eqi") == 0 || strcmp (op, "neqi") == 0 ||
            strcmp (op, "gri") == 0 || strcmp (op, "lsi") == 0 ||
            strcmp (op, "greqi") == 0 || strcmp (op, "lseqi") == 0);
}

typedef struct
{
    int reg;
    long long value;
} InvConst;

/*
 * Registers which hold the same constant for the whole function: loaded
 * once with "loada <readonly constant>" before the first label of the
 * function and never written afterwards.  The function must not contain
 * opaque instructions and no label inside it may be referenced from
 * outside, so the loads dominate every label of the function.  Returns
 * the number of candidates; "*out" receives a malloc'd array the caller
 * must free.
 */
static int compute_inv_consts (int start, int end, const int *readonly,
                               const int *jit_region, InvConst **out)
{
    static int write_state[MAXREG];     /* 0 none, 1 constant, 2 other */
    static long long write_value[MAXREG];
    static int write_line[MAXREG];
    InvConst *list = NULL;
    int cap = 8;
    int count = 0;
    int first_label = -1;
    int i;
    int arg;

    *out = NULL;
    memset (write_state, 0, sizeof (write_state));

    for (i = start + 1; i < end; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (jit_region != NULL && jit_region[i])
        {
            return (0);
        }
        if (line->kind == LINE_DIRECTIVE)
        {
            break;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind == LINE_LABEL)
        {
            if (first_label < 0)
            {
                first_label = i;
            }
            continue;
        }
        if (line->pre != NULL || line->post != NULL)
        {
            return (0);
        }
        if (op_is (line, "intr0") && intr0_readonly (line))
        {
            continue;
        }
        if (aggr_opaque (line))
        {
            return (0);
        }
        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            int reg;

            if (! instr_arg_is_ireg (line, arg) ||
                ! instr_arg_writes (line, arg))
            {
                continue;
            }
            reg = parse_register_token (line->args[arg]);
            if (reg < 0 || reg >= MAXREG)
            {
                continue;
            }
            if (op_is (line, "loada") && arg == 2)
            {
                long long offset;
                long long constant;
                int sym = aggr_symbol_index (line->args[0]);

                if (parse_number_token (line->args[1], &offset) &&
                    offset == 0 && sym >= 0 && ! symbols[sym].ambiguous &&
                    readonly != NULL && readonly[sym] &&
                    data_const_value (line->args[0], &constant))
                {
                    if (write_state[reg] == 0)
                    {
                        write_state[reg] = 1;
                        write_value[reg] = constant;
                        write_line[reg] = i;
                    }
                    else
                    {
                        write_state[reg] = 2;
                    }
                    continue;
                }
            }
            write_state[reg] = 2;
        }
    }

    /* no label of the function may be reachable from outside */
    for (i = start + 1; i < end; i++)
    {
        if (lines[i].active && lines[i].kind == LINE_LABEL &&
            label_refs_outside (lines[i].op, start, end - 1))
        {
            return (0);
        }
    }

    list = (InvConst *) xmalloc ((size_t) cap * sizeof (InvConst));

    for (i = 0; i < MAXREG; i++)
    {
        int clean;
        int j;

        if (write_state[i] != 1)
        {
            continue;
        }
        if (first_label >= 0 && write_line[i] >= first_label)
        {
            continue;
        }
        /* the load must run on the fall through path from the function
           entry: no label or branch between the entry and the load */
        clean = 1;
        for (j = start + 1; j < write_line[i]; j++)
        {
            if (! lines[j].active || lines[j].kind == LINE_BLANK ||
                lines[j].kind == LINE_COMMENT)
            {
                continue;
            }
            if (lines[j].kind == LINE_LABEL ||
                (lines[j].kind == LINE_INSTR && is_jump_op (lines[j].op)))
            {
                clean = 0;
                break;
            }
        }
        if (! clean)
        {
            continue;
        }
        if (count == cap)
        {
            cap *= 2;
            list = (InvConst *) xrealloc (list, (size_t) cap *
                                          sizeof (InvConst));
        }
        list[count].reg = i;
        list[count].value = write_value[i];
        count++;
    }

    *out = list;
    return (count);
}

static int aggressive_constant_fold (void)
{
    unsigned char known[MAXREG];
    long long value[MAXREG];
    int *readonly = NULL;
    int *jit_region = NULL;
    InvConst *inv_consts = NULL;
    int inv_count = 0;
    int inv_region = -1;
    int in_code = 0;
    int changed = 0;
    int i;

    if (nsymbols > 0)
    {
        readonly = (int *) xmalloc ((size_t) nsymbols * sizeof (int));
        for (i = 0; i < nsymbols; i++)
        {
            readonly[i] = symbol_is_readonly (i);
        }
    }

    jit_region = find_jit_region_mask ();

    memset (known, 0, sizeof (known));
    memset (value, 0, sizeof (value));

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        const char *op;
        int a_arg;
        int b_arg;
        int d_arg;
        int d_reg;
        int a_known;
        int b_known;
        long long a_value = 0;
        long long b_value = 0;

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            memset (known, 0, sizeof (known));
            continue;
        }

        if (! in_code)
        {
            continue;
        }

        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }

        if (line->kind == LINE_LABEL)
        {
            int fstart;
            int c;

            memset (known, 0, sizeof (known));

            /*
             * Seed the registers which hold a function invariant constant
             * so that folding can see them across loop headers and joins.
             * The entry label itself is not seeded: the constant loads sit
             * below it and have not executed yet at the entry point.
             */
            fstart = function_start_containing (i);
            if (fstart >= 0 && fstart < i &&
                (jit_region == NULL || ! jit_region[i]))
            {
                if (fstart != inv_region)
                {
                    free (inv_consts);
                    inv_consts = NULL;
                    inv_count = compute_inv_consts (fstart,
                                                    function_region_end (fstart),
                                                    readonly, jit_region,
                                                    &inv_consts);
                    inv_region = fstart;
                }
                for (c = 0; c < inv_count; c++)
                {
                    known[inv_consts[c].reg] = 1;
                    value[inv_consts[c].reg] = inv_consts[c].value;
                }
            }
            continue;
        }

        if (line->kind != LINE_INSTR || line->pre != NULL ||
            line->post != NULL)
        {
            memset (known, 0, sizeof (known));
            continue;
        }

        /*
         * The print and delay interrupts are known not to write integer
         * registers, so constants can flow across them.
         */
        if (op_is (line, "intr0") && intr0_readonly (line))
        {
            continue;
        }

        if (aggr_opaque (line))
        {
            memset (known, 0, sizeof (known));
            continue;
        }

        op = line->op;

        if (strcmp (op, "movi") == 0 && line->argc >= 2)
        {
            int src = parse_register_token (line->args[0]);
            int dst = parse_register_token (line->args[1]);

            if (dst >= 0)
            {
                if (src >= 0 && known[src])
                {
                    known[dst] = 1;
                    value[dst] = value[src];
                }
                else
                {
                    known[dst] = 0;
                }
            }
            continue;
        }

        if (strcmp (op, "loada") == 0 && line->argc >= 3)
        {
            long long offset;
            long long constant;
            int dst = parse_register_token (line->args[2]);
            int sym = aggr_symbol_index (line->args[0]);

            if (dst >= 0)
            {
                if (parse_number_token (line->args[1], &offset) && offset == 0 &&
                    sym >= 0 && ! symbols[sym].ambiguous &&
                    readonly != NULL && readonly[sym] &&
                    data_const_value (line->args[0], &constant))
                {
                    known[dst] = 1;
                    value[dst] = constant;
                }
                else
                {
                    known[dst] = 0;
                }
            }
            continue;
        }

        if (strcmp (op, "loadd") == 0 || strcmp (op, "load") == 0 ||
            strcmp (op, "loadl") == 0)
        {
            int arg;

            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_ireg (line, arg) &&
                    instr_arg_writes (line, arg))
                {
                    int reg = parse_register_token (line->args[arg]);

                    if (reg >= 0)
                    {
                        known[reg] = 0;
                    }
                }
            }
            continue;
        }

        if (strcmp (op, "jmpi") == 0 && line->argc >= 2)
        {
            int cond = parse_register_token (line->args[0]);

            if (cond >= 0 && known[cond])
            {
                if (value[cond] == 0)
                {
                    line->active = 0;
                }
                else
                {
                    char label[OPT_ARG_MAX];

                    strcpy (label, line->args[1]);
                    strcpy (line->op, "jmp");
                    line->argc = 1;
                    strcpy (line->args[0], label);
                    aggr_rewrite_line (line);
                }
                changed = 1;
            }
            memset (known, 0, sizeof (known));
            continue;
        }

        if (strcmp (op, "jmp") == 0 || strcmp (op, "rts") == 0 ||
            strcmp (op, "inclsijmpi") == 0 ||
            strcmp (op, "decgrijmpi") == 0)
        {
            memset (known, 0, sizeof (known));
            continue;
        }

        if (strcmp (op, "noti") == 0 && line->argc >= 2)
        {
            a_arg = 0;
            b_arg = -1;
            d_arg = 1;
        }
        else if (line->argc >= 3)
        {
            a_arg = 0;
            b_arg = 1;
            d_arg = 2;
        }
        else
        {
            int arg;

            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_ireg (line, arg) &&
                    instr_arg_writes (line, arg))
                {
                    int reg = parse_register_token (line->args[arg]);

                    if (reg >= 0)
                    {
                        known[reg] = 0;
                    }
                }
            }
            continue;
        }

        d_reg = parse_register_token (line->args[d_arg]);
        if (d_reg < 0 || ! instr_arg_is_ireg (line, d_arg) ||
            ! instr_arg_writes (line, d_arg))
        {
            int arg;

            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_ireg (line, arg) &&
                    instr_arg_writes (line, arg))
                {
                    int reg = parse_register_token (line->args[arg]);

                    if (reg >= 0)
                    {
                        known[reg] = 0;
                    }
                }
            }
            continue;
        }

        {
            int ar = parse_register_token (line->args[a_arg]);
            int br = (b_arg >= 0) ? parse_register_token (line->args[b_arg]) : -1;

            a_known = (ar >= 0 && known[ar]);
            b_known = (b_arg < 0) ? 1 : (br >= 0 && known[br]);
            if (a_known)
            {
                a_value = value[ar];
            }
            if (b_arg >= 0 && b_known)
            {
                b_value = value[br];
            }
        }

        /*
         * Keep arithmetic which was inserted by the function inliner.  The
         * callee is not necessarily marked as pure, so its body must remain
         * visible even when the caller happens to pass constants.  Otherwise
         * -O7 and above can constant fold an inlined call to a bare result and
         * it looks like both the call and its calculation were dropped.
         */
        if (line->inline_body)
        {
            known[d_reg] = 0;
            continue;
        }

        /* fold a fully constant operation into a constant register */
        if (a_known && b_known)
        {
            long long result;

            if (strcmp (op, "noti") == 0)
            {
                result = (a_value == 0) ? 1 : 0;
            }
            else if (! aggr_fold_constants (op, a_value, b_value, &result))
            {
                result = 0;
                goto identity_or_unknown;
            }

            {
                int src = aggr_find_constant_reg (known, value, result);

                if (src >= 0)
                {
                    char dest[OPT_ARG_MAX];

                    strcpy (dest, line->args[d_arg]);
                    strcpy (line->op, "movi");
                    line->argc = 2;
                    snprintf (line->args[0], OPT_ARG_MAX, "%d", src);
                    strcpy (line->args[1], dest);
                    aggr_rewrite_line (line);
                    known[d_reg] = 1;
                    value[d_reg] = result;
                    changed = 1;
                    continue;
                }
            }
        }

        /*
         * -O8: replace a multiplication by the constant two with an
         * addition.  This uses the same two's complement result and the
         * same integer overflow check as "muli", so it is safe even in
         * builds with MATH_LIMITS_INT enabled.  Larger powers of two are
         * not rewritten because the shift instructions have no overflow
         * check.
         */
        if (strength_reduce && strcmp (op, "muli") == 0)
        {
            const char *var_src = NULL;

            if (b_known && b_value == 2)
            {
                var_src = line->args[0];
            }
            else if (a_known && a_value == 2)
            {
                var_src = line->args[1];
            }

            if (var_src != NULL)
            {
                char dest[OPT_ARG_MAX];
                char source[OPT_ARG_MAX];

                strcpy (dest, line->args[d_arg]);
                strcpy (source, var_src);
                strcpy (line->op, "addi");
                line->argc = 3;
                strcpy (line->args[0], source);
                strcpy (line->args[1], source);
                strcpy (line->args[2], dest);
                aggr_rewrite_line (line);
                known[d_reg] = 0;
                changed = 1;
                continue;
            }
        }

        /*
         * "modi a, c, d" followed by "eqi d, zero, f" or "neqi d, zero, f"
         * only tests whether the remainder is zero.  For a power of two
         * divisor c this is the same test as "bandi a, c-1, d" followed by
         * the comparison, because the low bit mask and the remainder agree
         * on zero for every input.  The mask register must already hold
         * c-1 and d must be dead after the comparison so the different
         * remainder value for negative inputs cannot be observed.
         */
        if (strcmp (op, "modi") == 0 && line->argc >= 3 &&
            b_known && b_value >= 2 && (b_value & (b_value - 1)) == 0 &&
            (jit_region == NULL || ! jit_region[i]))
        {
            int nxt = next_active_index (i);

            if (nxt >= 0 && (jit_region == NULL || ! jit_region[nxt]))
            {
                Line *consumer = &lines[nxt];
                int a_reg = parse_register_token (line->args[0]);
                int x_reg;
                int z_reg;
                int mask_reg;
                char mask_buf[16];

                if (consumer->kind == LINE_INSTR &&
                    (op_is (consumer, "eqi") || op_is (consumer, "neqi")) &&
                    consumer->argc >= 3 &&
                    consumer->pre == NULL && consumer->post == NULL &&
                    ! consumer->inline_body)
                {
                    x_reg = parse_register_token (consumer->args[0]);
                    z_reg = parse_register_token (consumer->args[1]);

                    if (x_reg == d_reg && z_reg >= 0 && known[z_reg] &&
                        value[z_reg] == 0)
                    {
                        mask_reg = aggr_find_constant_reg (known, value,
                                                           b_value - 1);
                        if (mask_reg >= 0 && mask_reg != d_reg &&
                            mask_reg != a_reg &&
                            reg_dead_at (next_active_index (nxt), d_reg))
                        {
                            snprintf (mask_buf, sizeof (mask_buf), "%d",
                                      mask_reg);
                            strcpy (line->op, "bandi");
                            strcpy (line->args[1], mask_buf);
                            aggr_rewrite_line (line);
                            known[d_reg] = 0;
                            changed = 1;
                            continue;
                        }
                    }
                }
            }
        }

identity_or_unknown:
        /* algebraic identities which avoid a full constant materialisation */
        {
            const char *copy_src = NULL;
            char one_buf[16];

            if (strcmp (op, "addi") == 0)
            {
                if (b_known && b_value == 0)
                {
                    copy_src = line->args[0];
                }
                else if (a_known && a_value == 0)
                {
                    copy_src = line->args[1];
                }
            }
            else if (strcmp (op, "subi") == 0)
            {
                if (b_known && b_value == 0)
                {
                    copy_src = line->args[0];
                }
            }
            else if (strcmp (op, "muli") == 0)
            {
                if (a_known && a_value == 0)
                {
                    copy_src = line->args[0];
                }
                else if (b_known && b_value == 0)
                {
                    copy_src = line->args[1];
                }
                else if (b_known && b_value == 1)
                {
                    copy_src = line->args[0];
                }
                else if (a_known && a_value == 1)
                {
                    copy_src = line->args[1];
                }
            }
            else if (strcmp (op, "divi") == 0)
            {
                if (b_known && b_value == 1)
                {
                    copy_src = line->args[0];
                }
                else if (a_known && a_value == 0 && b_known && b_value != 0)
                {
                    copy_src = line->args[0];
                }
            }
            else if (strcmp (op, "modi") == 0)
            {
                if (b_known && b_value == 1)
                {
                    int zero = aggr_find_constant_reg (known, value, 0);

                    if (zero >= 0)
                    {
                        snprintf (one_buf, sizeof (one_buf), "%d", zero);
                        copy_src = one_buf;
                    }
                }
                else if (a_known && a_value == 0 && b_known && b_value != 0)
                {
                    copy_src = line->args[0];
                }
            }
            else if (strcmp (op, "andi") == 0 || strcmp (op, "bandi") == 0)
            {
                if (a_known && a_value == 0)
                {
                    copy_src = line->args[0];
                }
                else if (b_known && b_value == 0)
                {
                    copy_src = line->args[1];
                }
                else if (strcmp (op, "bandi") == 0 &&
                         b_known && b_value == -1)
                {
                    copy_src = line->args[0];
                }
                else if (strcmp (op, "bandi") == 0 &&
                         a_known && a_value == -1)
                {
                    copy_src = line->args[1];
                }
            }
            else if (strcmp (op, "ori") == 0)
            {
                if (a_known && a_value != 0)
                {
                    int one = aggr_find_constant_reg (known, value, 1);

                    if (one >= 0)
                    {
                        snprintf (one_buf, sizeof (one_buf), "%d", one);
                        copy_src = one_buf;
                    }
                }
                else if (b_known && b_value != 0)
                {
                    int one = aggr_find_constant_reg (known, value, 1);

                    if (one >= 0)
                    {
                        snprintf (one_buf, sizeof (one_buf), "%d", one);
                        copy_src = one_buf;
                    }
                }
            }
            else if (strcmp (op, "bori") == 0 || strcmp (op, "bxori") == 0)
            {
                if (a_known && a_value == 0)
                {
                    copy_src = line->args[1];
                }
                else if (b_known && b_value == 0)
                {
                    copy_src = line->args[0];
                }
                else if (strcmp (op, "bori") == 0 &&
                         b_known && b_value == -1)
                {
                    copy_src = line->args[1];
                }
                else if (strcmp (op, "bori") == 0 &&
                         a_known && a_value == -1)
                {
                    copy_src = line->args[0];
                }
            }
            else if (strcmp (op, "smuli") == 0)
            {
                if (b_known && b_value == 0)
                {
                    copy_src = line->args[0];
                }
            }

            if (copy_src != NULL)
            {
                int src_reg = parse_register_token (copy_src);

                aggr_rewrite_move (line, copy_src);
                if (src_reg >= 0 && known[src_reg])
                {
                    known[d_reg] = 1;
                    value[d_reg] = value[src_reg];
                }
                else
                {
                    known[d_reg] = 0;
                }
                changed = 1;
                continue;
            }
        }

        /* unknown result: invalidate the destination */
        known[d_reg] = 0;
    }

    free (inv_consts);
    free (jit_region);
    free (readonly);
    return (changed);
}

/*
 * Propagate "movi src, dst" forward inside one straight line block.  Uses of
 * "dst" are rewritten to "src" until either register is written or control
 * flow starts.  The dead move is removed later by the liveness pass.
 */
static int aggressive_copy_propagate (void)
{
    int *jit_region = find_jit_region_mask ();
    int changed = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int src;
        int dst;
        int j;

        if (! line->active || line->kind != LINE_INSTR ||
            line->pre != NULL || line->post != NULL ||
            ! op_is (line, "movi") || line->argc < 2)
        {
            continue;
        }

        /* the JIT compiler has its own register state at region labels */
        if (jit_region != NULL && jit_region[i])
        {
            continue;
        }

        src = parse_register_token (line->args[0]);
        dst = parse_register_token (line->args[1]);
        if (src < 0 || dst < 0 || src == dst)
        {
            continue;
        }

        for (j = i + 1; j < nlines; j++)
        {
            Line *next = &lines[j];
            int arg;
            int line_changed = 0;
            int writes_src;
            int writes_dst;
            int control_flow;
            int no_replace;

            if (! next->active)
            {
                continue;
            }
            if (next->kind == LINE_BLANK || next->kind == LINE_COMMENT)
            {
                continue;
            }
            if (next->kind != LINE_INSTR || next->pre != NULL ||
                next->post != NULL)
            {
                break;
            }
            if (! (op_is (next, "intr0") && intr0_readonly (next)) &&
                aggr_opaque (next))
            {
                break;
            }

            writes_src = instr_writes_ireg (next, src);
            writes_dst = instr_writes_ireg (next, dst);
            control_flow = (is_jump_op (next->op) ||
                            op_is (next, "inclsijmpi") ||
                            op_is (next, "decgrijmpi"));

            /*
             * The loop superopcodes increment/decrement before comparing the
             * counter with the limit.  Rewriting the limit to the counter
             * register would therefore change the loop condition.
             */
            no_replace = (op_is (next, "inclsijmpi") ||
                          op_is (next, "decgrijmpi"));

            /*
             * Interrupt arguments are typed "ALL" and may refer to the
             * double register bank, so their numeric tokens must not be
             * rewritten as if they were integer registers.
             */
            if (! no_replace && ! op_is (next, "intr0") && ! op_is (next, "intr1"))
            {
                for (arg = 0; arg < next->argc && arg < OPT_MAX_ARGS; arg++)
                {
                    if (instr_arg_is_ireg (next, arg) &&
                        instr_arg_reads (next, arg) &&
                        ! instr_arg_writes (next, arg) &&
                        parse_register_token (next->args[arg]) == dst)
                    {
                        snprintf (next->args[arg], OPT_ARG_MAX, "%d", src);
                        line_changed = 1;
                    }
                }
            }

            if (line_changed)
            {
                aggr_rewrite_line (next);
                changed = 1;
            }

            if (control_flow)
            {
                break;
            }
            if (writes_dst)
            {
                break;
            }
            if (writes_src)
            {
                break;
            }
        }
    }
    free (jit_region);
    return (changed);
}

/*
 * Interrupts normally access only the register operands encoded in the
 * instruction.  Return the number of encoded register operands which the
 * interrupt actually uses.  A negative result means the interrupt can access
 * the complete register file (debugger, JIT compiler, JIT execution, or an
 * unknown opcode), so liveness has to keep every register alive.
 */
static int intr_reg_operand_count (const Line *line)
{
    long long number;

    if (! (op_is (line, "intr0") || op_is (line, "intr1")))
    {
        return (-1);
    }
    if (line->argc < 1 || ! parse_number_token (line->args[0], &number))
    {
        return (-1);
    }

    if (op_is (line, "intr0"))
    {
        switch (number)
        {
            case 7:  case 14: case 24: case 26: case 27:
            case 38: case 39: case 40:
                return (0);
            case 0:  case 3:  case 11: case 13: case 20:
            case 21: case 30: case 31: case 33:
                return (2);
            case 2:  case 17: case 18: case 28: case 29:
                return (3);
            case 37:                                /* debugger */
            case 253:                               /* JIT compiler */
            case 254:                               /* run JIT code */
                return (-1);
            default:
                return (1);
        }
    }

    switch (number)
    {
        case 1:  case 2:  case 3:  case 8:  case 9:
        case 10: case 11: case 12: case 13: case 14:
            return (0);
        default:
            return (1);
    }
}

static int aggr_line_pure (const Line *line)
{
    static const char *pure_ops[] =
    {
        "movi", "movd",
        "load", "loada", "loadl", "loadd",
        "addi", "subi", "muli", "smuli",
        "andi", "ori", "bandi", "bori", "bxori", "noti",
        "eqi", "neqi", "gri", "lsi", "greqi", "lseqi",
        "addd", "subd", "muld",
        "eqd", "neqd", "grd", "lsd", "greqd", "lseqd",
        NULL
    };
    int i;

    for (i = 0; pure_ops[i] != NULL; i++)
    {
        if (strcmp (line->op, pure_ops[i]) == 0)
        {
            return (1);
        }
    }
    return (0);
}

static int aggressive_dead_code (void)
{
    AggrRegSet *uses = NULL;
    AggrRegSet *defs = NULL;
    AggrRegSet *live_in = NULL;
    AggrRegSet *live_out = NULL;
    int *succ1 = NULL;
    int *succ2 = NULL;
    int *fall = NULL;
    int code_start = -1;
    int code_end = -1;
    int changed;
    int removed = 0;
    int i;
    int k;

    for (i = 0; i < nlines; i++)
    {
        if (! lines[i].active || lines[i].kind != LINE_DIRECTIVE)
        {
            continue;
        }
        if (strcmp (lines[i].op, ".code") == 0)
        {
            code_start = i + 1;
            break;
        }
    }
    for (i = (code_start < 0) ? nlines - 1 : nlines - 1; i >= 0; i--)
    {
        if (! lines[i].active || lines[i].kind != LINE_DIRECTIVE)
        {
            continue;
        }
        if (strcmp (lines[i].op, ".cend") == 0 && i >= code_start)
        {
            code_end = i;
            break;
        }
    }
    if (code_start < 0 || code_end <= code_start)
    {
        return (0);
    }

    uses = (AggrRegSet *) xmalloc ((size_t) nlines * sizeof (AggrRegSet));
    defs = (AggrRegSet *) xmalloc ((size_t) nlines * sizeof (AggrRegSet));
    live_in = (AggrRegSet *) xmalloc ((size_t) nlines * sizeof (AggrRegSet));
    live_out = (AggrRegSet *) xmalloc ((size_t) nlines * sizeof (AggrRegSet));
    succ1 = (int *) xmalloc ((size_t) nlines * sizeof (int));
    succ2 = (int *) xmalloc ((size_t) nlines * sizeof (int));
    fall = (int *) xmalloc ((size_t) nlines * sizeof (int));

    for (i = 0; i < nlines; i++)
    {
        aggr_set_clear (&uses[i]);
        aggr_set_clear (&defs[i]);
        aggr_set_clear (&live_in[i]);
        aggr_set_clear (&live_out[i]);
        succ1[i] = -1;
        succ2[i] = -1;
        fall[i] = -1;
    }

    {
        int next = -1;

        for (i = code_end - 1; i >= code_start; i--)
        {
            fall[i] = next;
            if (lines[i].active && lines[i].kind != LINE_BLANK &&
                lines[i].kind != LINE_COMMENT)
            {
                next = i;
            }
        }
    }

    for (i = code_start; i < code_end; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind == LINE_BLANK ||
            line->kind == LINE_COMMENT)
        {
            continue;
        }

        if (line->kind == LINE_LABEL)
        {
            succ1[i] = fall[i];
            continue;
        }
        if (line->kind == LINE_DIRECTIVE)
        {
            succ1[i] = fall[i];
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            succ1[i] = fall[i];
            continue;
        }

        if (aggr_opaque (line))
        {
            int intr_operands = intr_reg_operand_count (line);

            if (intr_operands < 0)
            {
                aggr_set_all (&uses[i]);
            }
            else
            {
                /*
                 * The interrupt number is not a register.  Only the encoded
                 * register operands it actually uses may be read or written.
                 * Marking both keeps the liveness conservative while no
                 * longer keeping every unrelated register alive.
                 */
                for (arg = 1; arg <= intr_operands && arg < line->argc &&
                              arg < OPT_MAX_ARGS; arg++)
                {
                    if (instr_arg_is_ireg (line, arg))
                    {
                        int reg = parse_register_token (line->args[arg]);

                        if (reg >= 0)
                        {
                            aggr_set_add (&uses[i], reg);
                            aggr_set_add (&defs[i], reg);
                        }
                    }
                }
            }
        }
        else
        {
            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                if (instr_arg_is_ireg (line, arg))
                {
                    int reg = parse_register_token (line->args[arg]);

                    if (reg >= 0)
                    {
                        if (instr_arg_reads (line, arg))
                        {
                            aggr_set_add (&uses[i], reg);
                        }
                        if (instr_arg_writes (line, arg))
                        {
                            aggr_set_add (&defs[i], reg);
                        }
                    }
                }
            }
        }

        if (op_is (line, "jmp") && line->argc >= 1)
        {
            int target = find_label (line->args[0]);

            succ1[i] = (target >= 0) ? fall[target] : -1;
        }
        else if (op_is (line, "jmpi") && line->argc >= 2)
        {
            int target = find_label (line->args[1]);

            succ1[i] = (target >= 0) ? fall[target] : -1;
            succ2[i] = fall[i];
        }
        else if ((op_is (line, "inclsijmpi") ||
                  op_is (line, "decgrijmpi")) && line->argc >= 3)
        {
            int target = find_label (line->args[2]);

            succ1[i] = (target >= 0) ? fall[target] : -1;
            succ2[i] = fall[i];
        }
        else if (op_is (line, "rts") || op_is (line, "jmpa") ||
                 op_is (line, "jsra"))
        {
            succ1[i] = -1;
            succ2[i] = -1;
        }
        else
        {
            succ1[i] = fall[i];
        }
    }

    changed = 1;
    while (changed)
    {
        changed = 0;

        for (i = code_end - 1; i >= code_start; i--)
        {
            AggrRegSet out;
            AggrRegSet in;

            if (! lines[i].active || lines[i].kind == LINE_BLANK ||
                lines[i].kind == LINE_COMMENT)
            {
                continue;
            }

            aggr_set_clear (&out);
            if (succ1[i] >= 0 && succ1[i] < nlines)
            {
                aggr_set_or (&out, &live_in[succ1[i]]);
            }
            if (succ2[i] >= 0 && succ2[i] < nlines)
            {
                aggr_set_or (&out, &live_in[succ2[i]]);
            }

            in = uses[i];
            for (k = 0; k < AGGR_REGSET_WORDS; k++)
            {
                in.word[k] |= out.word[k] & ~defs[i].word[k];
            }

            if (! aggr_set_equal (&in, &live_in[i]) ||
                ! aggr_set_equal (&out, &live_out[i]))
            {
                live_in[i] = in;
                live_out[i] = out;
                changed = 1;
            }
        }
    }

    for (i = code_start; i < code_end; i++)
    {
        Line *line = &lines[i];
        int arg;
        int writes = 0;
        int live = 0;
        int has_double = 0;

        if (! line->active || line->kind != LINE_INSTR ||
            ! aggr_line_pure (line))
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_dreg (line, arg) && instr_arg_writes (line, arg))
            {
                has_double = 1;
                break;
            }
        }
        if (has_double)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (instr_arg_is_ireg (line, arg) &&
                instr_arg_writes (line, arg))
            {
                int reg = parse_register_token (line->args[arg]);

                if (reg >= 0)
                {
                    writes = 1;
                    if (aggr_set_has (&live_out[i], reg))
                    {
                        live = 1;
                    }
                }
            }
        }

        if (writes && ! live)
        {
            line->active = 0;
            removed++;
        }
    }

    free (uses);
    free (defs);
    free (live_in);
    free (live_out);
    free (succ1);
    free (succ2);
    free (fall);
    return (removed);
}

/*
 * Rewrite the classic compiler diamond
 *
 *     jmpi  c, :L_if
 *     jmp   :L_else
 *   :L_if   <if body>
 *     jmp   :L_end
 *   :L_else <else body>
 *   :L_end
 *
 * so that the else body falls through and the if body is reached by the
 * taken branch.  This removes one unconditional jump from every execution
 * of the statement.  The else body must be straight line code without
 * labels or jumps and :L_else must not be referenced anywhere else.
 */
static int aggressive_flip_if_else (void)
{
    int *jit_region = find_jit_region_mask ();
    int changed = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *cond_line = &lines[i];
        Line *jmp_else;
        Line *if_label;
        Line *else_jmp;
        Line *else_label;
        const char *if_name;
        const char *else_name;
        const char *end_name;
        char *body_copy = NULL;
        int q;
        int r;
        int s;
        int t;
        int u;
        int b;
        int ok;

        if (! cond_line->active || cond_line->kind != LINE_INSTR)
        {
            continue;
        }
        if (jit_region != NULL && jit_region[i])
        {
            continue;
        }
        if (! op_is (cond_line, "jmpi") || cond_line->argc < 2 ||
            ! instr_arg_is_label (cond_line, 1) ||
            cond_line->pre != NULL || cond_line->post != NULL)
        {
            continue;
        }
        if_name = cond_line->args[1];

        q = next_active_index (i);
        if (q < 0)
        {
            continue;
        }
        jmp_else = &lines[q];
        if (jmp_else->kind != LINE_INSTR || ! op_is (jmp_else, "jmp") ||
            jmp_else->argc != 1 || ! instr_arg_is_label (jmp_else, 0) ||
            jmp_else->pre != NULL || jmp_else->post != NULL)
        {
            continue;
        }
        else_name = jmp_else->args[0];

        r = next_active_index (q);
        if (r < 0)
        {
            continue;
        }
        if_label = &lines[r];
        if (if_label->kind != LINE_LABEL ||
            strcmp (if_label->op, if_name) != 0)
        {
            continue;
        }

        /* locate :L_else after the if body */
        t = -1;
        for (b = r + 1; b < nlines; b++)
        {
            if (lines[b].active && lines[b].kind == LINE_LABEL)
            {
                if (strcmp (lines[b].op, else_name) == 0)
                {
                    t = b;
                    break;
                }
            }
        }
        if (t < 0)
        {
            continue;
        }
        else_label = &lines[t];

        /* the if body must end with "jmp :L_end" right before :L_else */
        s = prev_active_index (t);
        if (s < 0 || s <= r)
        {
            continue;
        }
        else_jmp = &lines[s];
        if (else_jmp->kind != LINE_INSTR || ! op_is (else_jmp, "jmp") ||
            else_jmp->argc != 1 || ! instr_arg_is_label (else_jmp, 0) ||
            else_jmp->pre != NULL || else_jmp->post != NULL)
        {
            continue;
        }
        end_name = else_jmp->args[0];
        if (strcmp (end_name, if_name) == 0 ||
            strcmp (end_name, else_name) == 0)
        {
            continue;
        }

        /* the else body ends at the next label, which must be :L_end */
        u = -1;
        for (b = t + 1; b < nlines; b++)
        {
            if (lines[b].active && lines[b].kind == LINE_LABEL)
            {
                u = b;
                break;
            }
        }
        if (u < 0 || strcmp (lines[u].op, end_name) != 0)
        {
            continue;
        }
        if (jit_region != NULL)
        {
            for (b = i; b <= u; b++)
            {
                if (jit_region[b])
                {
                    goto next_candidate;
                }
            }
        }

        /* :L_else must have exactly one reference: the jump we remove */
        if (count_label_refs (else_name) != 1)
        {
            continue;
        }
        for (b = 0; b < nlines; b++)
        {
            Line *lb = &lines[b];

            if (! lb->active || b == q)
            {
                continue;
            }
            if ((lb->pre != NULL && text_mentions_name (lb->pre, else_name)) ||
                (lb->replace != NULL &&
                 text_mentions_name (lb->replace, else_name)) ||
                (lb->post != NULL &&
                 text_mentions_name (lb->post, else_name)))
            {
                goto next_candidate;
            }
        }

        /* the else body must be straight line code which can be copied */
        ok = 1;
        for (b = t + 1; b < u; b++)
        {
            Line *lb = &lines[b];

            if (! lb->active)
            {
                if (lb->kind == LINE_BLANK || lb->kind == LINE_COMMENT)
                {
                    continue;
                }
                ok = 0;
                break;
            }
            if (lb->kind != LINE_INSTR)
            {
                ok = 0;
                break;
            }
            if (lb->pre != NULL || lb->post != NULL || lb->inline_body ||
                is_jump_op (lb->op) || op_is (lb, "inclsijmpi") ||
                op_is (lb, "decgrijmpi"))
            {
                ok = 0;
                break;
            }
        }
        if (! ok)
        {
            continue;
        }

        /* build the copy of the else body plus the jump to :L_end */
        {
            int len = 0;

            for (b = t + 1; b < u; b++)
            {
                if (lines[b].active && lines[b].kind == LINE_INSTR)
                {
                    const char *text = (lines[b].replace != NULL) ?
                                       lines[b].replace : lines[b].text;
                    len += (int) strlen (text) + 1;
                }
            }
            len += (int) strlen (end_name) + 16;
            body_copy = (char *) xmalloc ((size_t) len + 1);
            body_copy[0] = '\0';
            for (b = t + 1; b < u; b++)
            {
                if (lines[b].active && lines[b].kind == LINE_INSTR)
                {
                    const char *text = (lines[b].replace != NULL) ?
                                       lines[b].replace : lines[b].text;
                    strcat (body_copy, text);
                    strcat (body_copy, "\n");
                }
            }
            strcat (body_copy, "jmp ");
            strcat (body_copy, end_name);
        }

        /*
         * Apply: the else body falls through from the unconditional jump,
         * the if body keeps its label but loses its trailing jump.
         */
        free (jmp_else->replace);
        jmp_else->replace = body_copy;
        body_copy = NULL;
        else_jmp->active = 0;
        else_label->active = 0;
        for (b = t + 1; b < u; b++)
        {
            lines[b].active = 0;
        }
        changed = 1;

next_candidate:
        free (body_copy);
    }

    free (jit_region);
    return (changed);
}

/*
 * Hoist a loop invariant flag computation out of a single entry loop.
 *
 *     preheader:
 *   :L          <body which reads a and b>
 *               op   a, b, f
 *               jmpi f, :M
 *               ...
 *               jmpi/jmp ... :L
 *
 * becomes
 *
 *     preheader:
 *               op   a, b, k        <- fresh register k
 *   :L          ...
 *               jmpi k, :M
 *
 * The operands must not be written inside the region, every read of the
 * destination must be dominated by a write in the same segment (except the
 * branch which is rewritten), and the destination must be dead where the
 * region is left.
 */
static int aggressive_hoist_invariants (void)
{
    int *jit_region = find_jit_region_mask ();
    int changed = 0;
    int i;

    recompute_used_regs ();

    for (i = 0; i < nlines; i++)
    {
        Line *back_line = &lines[i];
        int header;
        int b = i;
        int p;
        int targ_arg;

        if (! back_line->active || back_line->kind != LINE_INSTR)
        {
            continue;
        }
        if (op_is (back_line, "jmpi"))
        {
            targ_arg = 1;
        }
        else if (op_is (back_line, "jmp"))
        {
            targ_arg = 0;
        }
        else
        {
            continue;
        }
        if (back_line->argc <= targ_arg ||
            ! instr_arg_is_label (back_line, targ_arg))
        {
            continue;
        }
        header = find_label (back_line->args[targ_arg]);
        if (header < 0 || header >= b)
        {
            continue;
        }
        if (! region_is_selfcontained (header, b, jit_region))
        {
            continue;
        }

        for (p = next_active_index (header); p >= 0 && p < b;
             p = next_active_index (p))
        {
            Line *op_line = &lines[p];
            Line *jmpi_line;
            int a_reg;
            int b_reg;
            int dst_reg;
            int p2;
            int j;
            int k;
            char hoist_buf[4 * OPT_ARG_MAX + 16];
            int ok;

            if (op_line->kind != LINE_INSTR || op_line->argc != 3 ||
                ! op_is_flag_op (op_line->op) || op_line->inline_body ||
                op_line->replace != NULL)
            {
                continue;
            }
            a_reg = parse_register_token (op_line->args[0]);
            b_reg = parse_register_token (op_line->args[1]);
            dst_reg = parse_register_token (op_line->args[2]);
            if (a_reg < 0 || b_reg < 0 || dst_reg < 0 ||
                dst_reg == a_reg || dst_reg == b_reg)
            {
                continue;
            }

            p2 = next_active_index (p);
            if (p2 < 0 || p2 > b)
            {
                continue;
            }
            jmpi_line = &lines[p2];
            if (jmpi_line->kind != LINE_INSTR || ! op_is (jmpi_line, "jmpi") ||
                jmpi_line->argc < 1 ||
                jmpi_line->pre != NULL || jmpi_line->post != NULL ||
                parse_register_token (jmpi_line->args[0]) != dst_reg)
            {
                continue;
            }

            /* the operands must not be written inside the region */
            ok = 1;
            for (j = header; j <= b && ok; j++)
            {
                if (! lines[j].active || lines[j].kind != LINE_INSTR)
                {
                    continue;
                }
                if (instr_writes_ireg (&lines[j], a_reg) ||
                    instr_writes_ireg (&lines[j], b_reg))
                {
                    ok = 0;
                }
            }
            if (! ok)
            {
                continue;
            }

            /* reads of the destination must be segment dominated */
            if (! region_reads_domestic (header, b, dst_reg, p2, -1))
            {
                continue;
            }

            /* the destination must be dead where the region is left */
            ok = 1;
            if (op_is (back_line, "jmpi"))
            {
                int ft = next_active_index (b);

                if (ft >= 0 && ! reg_dead_at (ft, dst_reg))
                {
                    ok = 0;
                }
            }
            for (j = header; j <= b && ok; j++)
            {
                Line *lj = &lines[j];
                int arg;

                if (! lj->active || lj->kind != LINE_INSTR)
                {
                    continue;
                }
                for (arg = 0; arg < lj->argc; arg++)
                {
                    if (instr_arg_is_label (lj, arg))
                    {
                        int target = find_label (lj->args[arg]);

                        if (target >= 0 && (target < header || target > b) &&
                            ! reg_dead_at (target, dst_reg))
                        {
                            ok = 0;
                        }
                    }
                }
            }
            if (! ok)
            {
                continue;
            }

            /* allocate a fresh register for the hoisted result */
            k = -1;
            for (j = 0; j < MAXREG; j++)
            {
                if (! used_regs[j])
                {
                    k = j;
                    break;
                }
            }
            if (k < 0)
            {
                continue;
            }
            used_regs[k] = 1;

            if (lines[header].pre != NULL || lines[header].post != NULL ||
                lines[header].replace != NULL)
            {
                continue;
            }

            snprintf (hoist_buf, sizeof (hoist_buf), "%s %s, %s, %d",
                      op_line->op, op_line->args[0], op_line->args[1], k);
            lines[header].pre = xstrdup (hoist_buf);
            op_line->active = 0;
            snprintf (jmpi_line->args[0], OPT_ARG_MAX, "%d", k);
            aggr_rewrite_line (jmpi_line);
            changed = 1;
        }
    }

    free (jit_region);
    return (changed);
}

/*
 * Sink a loop invariant computation below the single exit of a loop so it
 * only runs when the loop is left:
 *
 *   :L   ... p:  op s1, s2, d  ...
 *        jmpi c, :L
 *   end: ...                     ->  jmpi c, :L  with post "op ..."
 *
 * The instruction must dominate the back edge, its sources must not be
 * written between it and the back edge, no later instruction may write the
 * destination, and every read of the destination inside the loop must be
 * dominated by another write in the same segment.
 */
static int aggressive_sink_exit_moves (void)
{
    int *jit_region = find_jit_region_mask ();
    int changed = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *back_line = &lines[i];
        int header;
        int b = i;
        int p;

        if (! back_line->active || back_line->kind != LINE_INSTR)
        {
            continue;
        }
        /* the single exit must be the fall through of a conditional
           back edge */
        if (! op_is (back_line, "jmpi") || back_line->argc < 2 ||
            ! instr_arg_is_label (back_line, 1))
        {
            continue;
        }
        header = find_label (back_line->args[1]);
        if (header < 0 || header >= b)
        {
            continue;
        }
        if (back_line->post != NULL || back_line->pre != NULL)
        {
            continue;
        }
        if (! region_is_selfcontained (header, b, jit_region))
        {
            continue;
        }
        if (! region_has_no_external_jumps (header, b))
        {
            continue;
        }

        for (p = next_active_index (header); p >= 0 && p < b;
             p = next_active_index (p))
        {
            Line *sink = &lines[p];
            int dst_reg;
            int src0_reg;
            int src1_reg = -1;
            int ok = 1;
            int j;

            if (sink->kind != LINE_INSTR || ! op_is_sinkable (sink->op) ||
                sink->inline_body || sink->replace != NULL)
            {
                continue;
            }
            if (sink->argc == 2)
            {
                src0_reg = parse_register_token (sink->args[0]);
                dst_reg = parse_register_token (sink->args[1]);
            }
            else if (sink->argc == 3)
            {
                src0_reg = parse_register_token (sink->args[0]);
                src1_reg = parse_register_token (sink->args[1]);
                dst_reg = parse_register_token (sink->args[2]);
            }
            else
            {
                continue;
            }
            if (dst_reg < 0 || src0_reg < 0 || dst_reg == src0_reg ||
                (src1_reg >= 0 && dst_reg == src1_reg))
            {
                continue;
            }

            /* the instruction must run on every path to the back edge */
            if (! line_dominates_back_edge (header, p, b))
            {
                continue;
            }

            /* reads of the destination inside the loop must be dominated
               by a write other than the sunk instruction */
            if (! region_reads_domestic (header, b, dst_reg, -1, p))
            {
                continue;
            }

            /* nothing between the instruction and the back edge may
               overwrite the sources or the destination */
            for (j = p + 1; j <= b && ok; j++)
            {
                if (! lines[j].active || lines[j].kind != LINE_INSTR)
                {
                    continue;
                }
                if (instr_writes_ireg (&lines[j], dst_reg) ||
                    instr_writes_ireg (&lines[j], src0_reg) ||
                    (src1_reg >= 0 &&
                     instr_writes_ireg (&lines[j], src1_reg)))
                {
                    ok = 0;
                }
            }
            if (! ok)
            {
                continue;
            }

            back_line->post = xstrdup (sink->text);
            sink->active = 0;
            changed = 1;
            break;              /* one sink per back edge per call */
        }
    }

    free (jit_region);
    return (changed);
}

/* materialise pending transformations and refresh derived tables */
static void aggressive_rebuild (void)
{
    if (materialize_transformations ())
    {
        build_function_starts ();
        build_call_graph ();
        compute_recursive_functions ();
        recompute_used_regs ();
    }
}

static void optimize_aggressive (void)
{
    int round;

    build_function_starts ();

    aggressive_rebuild ();

    for (round = 0; round < 3; round++)
    {
        int changed = 0;

        changed |= aggressive_flip_if_else ();
        aggressive_rebuild ();
        changed |= aggressive_hoist_invariants ();
        aggressive_rebuild ();
        changed |= aggressive_sink_exit_moves ();
        aggressive_rebuild ();
        changed |= aggressive_constant_fold ();
        changed |= aggressive_copy_propagate ();
        changed |= (aggressive_dead_code () > 0);

        if (! changed)
        {
            break;
        }
    }

    recompute_used_regs ();
}

static void peephole (void);

/*
 * Signature of the active code lines.  Used by -O8 to stop when a complete
 * optimizer round no longer changes any instruction, label or argument.
 */
static uint64_t optimize_code_signature (void)
{
    uint64_t hash = 1469598103934665603ULL;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }

        hash = (hash ^ (uint64_t) line->kind) * 1099511628211ULL;
        hash = (hash ^ (uint64_t) line->argc) * 1099511628211ULL;

        {
            const char *p = line->op;

            while (*p != '\0')
            {
                hash = (hash ^ (unsigned char) *p) * 1099511628211ULL;
                p++;
            }
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            const char *p = line->args[arg];

            hash = (hash ^ 0xff) * 1099511628211ULL;
            while (*p != '\0')
            {
                hash = (hash ^ (unsigned char) *p) * 1099511628211ULL;
                p++;
            }
        }
    }
    return (hash);
}

/*
 * -O8: run the complete pipeline repeatedly.  Every individual pass is the
 * same conservative pass used by the lower levels; repeating the pipeline
 * only exposes optimization opportunities created by the previous round.
 */
static void optimize_o8 (void)
{
    uint64_t last_signature = 0;
    int round;

    for (round = 0; round < 4; round++)
    {
        uint64_t signature;

        compute_used_regs ();
        optimize_simple_loops ();
        optimize_rotated_loops ();
        promote_function_locals (opt_level);
        inline_functions ();
        optimize_loop_unroll ();
        optimize_aggressive ();
        peephole ();

        signature = optimize_code_signature ();
        if (round > 0 && signature == last_signature)
        {
            break;
        }
        last_signature = signature;
    }

    recompute_used_regs ();
}

/* ------------------------------------------------------------------------- */
/* -Oz: size optimizations                                                   */
/* ------------------------------------------------------------------------- */

/*
 * A computed "jsra"/"jmpa" transfer or JIT compiled code can enter code
 * which is not part of the static call graph.  In that case no code or
 * label may be removed.
 */
static int size_has_computed_transfer (void)
{
    int in_code = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (! in_code || line->kind != LINE_INSTR)
        {
            continue;
        }

        if (op_is (line, "jsra") || op_is (line, "jmpa"))
        {
            return (1);
        }

        /* the JIT compiler can execute code which is not in the call graph */
        if (op_is (line, "intr0") && line->argc >= 1 &&
            (strcmp (line->args[0], "253") == 0 ||
             strcmp (line->args[0], "254") == 0))
        {
            return (1);
        }
    }
    return (0);
}

/*
 * Check whether "label" is mentioned by an active instruction or data line.
 * Data lines are parsed as instructions too, so a label stored in the data
 * section keeps the label alive.
 */
static int size_label_has_reference (const char *label)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (strcmp (line->args[arg], label) == 0)
            {
                return (1);
            }
        }
    }
    return (0);
}

/* Check whether a label is stored in the data section. */
static int size_label_in_data (const char *label)
{
    int in_data = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".data") == 0)
            {
                in_data = 1;
            }
            else if (strcmp (line->op, ".dend") == 0)
            {
                in_data = 0;
            }
            continue;
        }

        if (! in_data || line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            if (strcmp (line->args[arg], label) == 0)
            {
                return (1);
            }
        }
    }
    return (0);
}

/*
 * Follow a label through directly following labels and unconditional
 * "jmp" instructions.  Jumping to the first label is then equivalent to
 * jumping to the returned label.
 */
static void size_resolve_label (const char *label, char *out, size_t out_size)
{
    char current[OPT_ARG_MAX];
    int guard;

    strncpy (current, label, OPT_ARG_MAX - 1);
    current[OPT_ARG_MAX - 1] = '\0';

    for (guard = 0; guard < 256; guard++)
    {
        int index = find_label (current);
        int next;

        if (index < 0)
        {
            break;
        }

        next = next_line_any (index);
        if (next < 0)
        {
            break;
        }

        if (lines[next].kind == LINE_LABEL)
        {
            if (strcmp (lines[next].op, current) == 0)
            {
                break;
            }
            strncpy (current, lines[next].op, OPT_ARG_MAX - 1);
            current[OPT_ARG_MAX - 1] = '\0';
            continue;
        }

        if (lines[next].kind == LINE_INSTR && op_is (&lines[next], "jmp") &&
            lines[next].argc >= 1)
        {
            if (strcmp (lines[next].args[0], current) == 0)
            {
                break;
            }
            strncpy (current, lines[next].args[0], OPT_ARG_MAX - 1);
            current[OPT_ARG_MAX - 1] = '\0';
            continue;
        }

        break;
    }

    strncpy (out, current, out_size - 1);
    out[out_size - 1] = '\0';
}

/*
 * Retarget direct jumps and calls to the final target of a label chain.
 * This removes a jump at runtime and lets the size passes delete the now
 * unused intermediate label.
 */
static int size_thread_jumps (void)
{
    int changed = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int label_arg = -1;
        char resolved[OPT_ARG_MAX];

        if (! line->active || line->kind != LINE_INSTR)
        {
            continue;
        }

        if (op_is (line, "jmp") || op_is (line, "jsr"))
        {
            label_arg = 0;
        }
        else if (op_is (line, "jmpi"))
        {
            label_arg = 1;
        }
        else if (op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi"))
        {
            label_arg = 2;
        }

        if (label_arg < 0 || label_arg >= line->argc)
        {
            continue;
        }

        size_resolve_label (line->args[label_arg], resolved, sizeof (resolved));
        if (strcmp (resolved, line->args[label_arg]) != 0)
        {
            strcpy (line->args[label_arg], resolved);
            aggr_rewrite_line (line);
            changed = 1;
        }
    }
    return (changed);
}

/*
 * Remove instructions which are not reachable because the previous
 * instruction transfers control unconditionally.  Labels start a new
 * reachable block.
 */
static int size_remove_unreachable (void)
{
    int in_code = 0;
    int dead = 0;
    int removed = 0;
    int i;

    if (size_has_computed_transfer ())
    {
        return (0);
    }

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
                dead = 0;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
                dead = 0;
            }
            continue;
        }

        if (! in_code)
        {
            continue;
        }

        if (line->kind == LINE_LABEL)
        {
            dead = 0;
            continue;
        }

        if (line->kind != LINE_INSTR)
        {
            continue;
        }

        if (dead)
        {
            line->active = 0;
            removed++;
            continue;
        }

        if (op_is (line, "jmp") || op_is (line, "rts") || op_is (line, "jmpa"))
        {
            dead = 1;
        }
    }
    return (removed);
}

/* Remove labels which are neither a function entry nor referenced. */
static int size_remove_unused_labels (void)
{
    int in_code = 0;
    int removed = 0;
    int i;

    if (size_has_computed_transfer ())
    {
        return (0);
    }

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (! in_code || line->kind != LINE_LABEL)
        {
            continue;
        }

        if (strcmp (line->op, ":main") == 0 || function_ordinal (i) >= 0)
        {
            continue;
        }

        if (! size_label_has_reference (line->op))
        {
            line->active = 0;
            removed++;
        }
    }
    return (removed);
}

/*
 * Check whether a label inside [start, end) is referenced from outside the
 * function region.  This catches jumps, calls, loaded addresses and labels
 * stored in the data section.
 */
static int size_region_externally_referenced (int start, int end)
{
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];
        int arg;

        if (! line->active || (i >= start && i < end) ||
            line->kind != LINE_INSTR)
        {
            continue;
        }

        for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
        {
            const char *name = line->args[arg];
            int target;

            if (name[0] != ':')
            {
                continue;
            }

            target = find_label (name);
            if (target >= start && target < end)
            {
                return (1);
            }
        }
    }
    return (0);
}

/*
 * The line before a function entry must transfer control unconditionally,
 * otherwise the function can be entered by fallthrough.
 */
static int size_function_has_clean_entry (int start)
{
    int i;

    for (i = start - 1; i >= 0; i--)
    {
        Line *line = &lines[i];

        if (! line->active || line->kind == LINE_BLANK ||
            line->kind == LINE_COMMENT)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            return (strcmp (line->op, ".code") == 0);
        }

        if (line->kind != LINE_INSTR)
        {
            return (0);
        }

        return (op_is (line, "jmp") || op_is (line, "rts") ||
                op_is (line, "jmpa"));
    }
    return (1);
}

/*
 * End of the code region which starts at "start".  This is the next function
 * entry, but never beyond the terminating ".cend" directive.  Otherwise the
 * last function in a file would extend into a following ".data" section and
 * the removal pass would delete its data lines.
 */
static int size_code_region_end (int start)
{
    int end = function_region_end (start);
    int i;

    for (i = start; i < end; i++)
    {
        Line *line = &lines[i];

        if (! line->active || line->kind != LINE_DIRECTIVE)
        {
            continue;
        }

        if (strcmp (line->op, ".cend") == 0)
        {
            return (i);
        }
    }
    return (end);
}

/*
 * Remove functions which are not reachable from ":main".  The reachability
 * walk follows calls, jumps and loaded label addresses.  A function is only
 * removed if it is not referenced from outside its own region and cannot be
 * entered by fallthrough.
 */
static int size_remove_unused_functions (void)
{
    int *reachable = NULL;
    int *queue = NULL;
    int head = 0;
    int tail = 0;
    int main_ord;
    int removed = 0;
    int i;

    if (size_has_computed_transfer ())
    {
        return (0);
    }

    main_ord = function_ordinal (find_label (":main"));
    if (main_ord < 0)
    {
        return (0);
    }

    reachable = (int *) xmalloc ((size_t) nfunc_starts * sizeof (int));
    queue = (int *) xmalloc ((size_t) nfunc_starts * sizeof (int));
    memset (reachable, 0, (size_t) nfunc_starts * sizeof (int));

    /* a function address stored in the data section can be called indirectly */
    for (i = 0; i < nfunc_starts; i++)
    {
        if (size_label_in_data (lines[func_starts[i]].op) && ! reachable[i])
        {
            reachable[i] = 1;
            queue[tail++] = i;
        }
    }

    if (! reachable[main_ord])
    {
        reachable[main_ord] = 1;
        queue[tail++] = main_ord;
    }

    while (head < tail)
    {
        int ord = queue[head++];
        int start = func_starts[ord];
        int end = size_code_region_end (start);
        int j;

        for (j = start; j < end; j++)
        {
            Line *line = &lines[j];
            int arg;

            if (! line->active || line->kind != LINE_INSTR)
            {
                continue;
            }

            if (op_is (line, "jsra") || op_is (line, "jmpa"))
            {
                /* should have been caught above, keep everything */
                int k;

                for (k = 0; k < nfunc_starts; k++)
                {
                    if (! reachable[k])
                    {
                        reachable[k] = 1;
                        queue[tail++] = k;
                    }
                }
                continue;
            }

            for (arg = 0; arg < line->argc && arg < OPT_MAX_ARGS; arg++)
            {
                int target;

                if (! instr_arg_is_label (line, arg))
                {
                    continue;
                }

                target = function_ordinal (find_label (line->args[arg]));
                if (target >= 0 && ! reachable[target])
                {
                    reachable[target] = 1;
                    queue[tail++] = target;
                }
            }
        }
    }

    for (i = 0; i < nfunc_starts; i++)
    {
        int start;
        int end;
        int j;

        if (reachable[i] || strcmp (lines[func_starts[i]].op, ":main") == 0)
        {
            continue;
        }

        start = func_starts[i];
        end = size_code_region_end (start);
        if (start < 0 || end <= start)
        {
            continue;
        }

        if (! size_function_has_clean_entry (start) ||
            size_region_externally_referenced (start, end))
        {
            continue;
        }

        for (j = start; j < end; j++)
        {
            if (lines[j].active &&
                (lines[j].kind == LINE_INSTR || lines[j].kind == LINE_LABEL))
            {
                lines[j].active = 0;
                removed++;
            }
        }
    }

    free (reachable);
    free (queue);
    return (removed);
}

/*
 * -Oz: run the speed optimizations which do not grow the code and then
 * remove everything which is not needed to run the program.
 */
static void optimize_oz (void)
{
    uint64_t last_signature = 0;
    int round;

    for (round = 0; round < 8; round++)
    {
        uint64_t signature;

        materialize_transformations ();

        compute_used_regs ();
        optimize_simple_loops ();
        optimize_rotated_loops ();
        promote_function_locals (opt_level);

        /*
         * Inline only single call functions.  Their body is moved instead of
         * copied and the original function is removed by the size pass
         * below, so this improves speed without growing the code.  Computed
         * transfers prevent the removal pass, therefore don't inline then.
         */
        if (! size_has_computed_transfer ())
        {
            inline_functions ();
        }

        optimize_aggressive ();
        peephole ();

        materialize_transformations ();
        build_function_starts ();

        size_thread_jumps ();
        peephole ();
        size_remove_unused_functions ();
        size_remove_unreachable ();
        size_remove_unused_labels ();
        peephole ();
        recompute_used_regs ();

        signature = optimize_code_signature ();
        if (round > 0 && signature == last_signature)
        {
            break;
        }
        last_signature = signature;
    }

    recompute_used_regs ();
}

/*
 * Rendered size of the active output in bytes.  This mirrors write_output()
 * and includes replacements and the text attached to a line.
 */
static long long output_size_bytes (void)
{
    long long size = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->pre != NULL)
        {
            size += (long long) strlen (line->pre) + 1;
        }

        if (line->replace != NULL)
        {
            size += (long long) strlen (line->replace) + 1;
        }
        else if (line->text != NULL)
        {
            size += (long long) strlen (line->text) + 1;
        }

        if (line->post != NULL)
        {
            size += (long long) strlen (line->post) + 1;
        }
    }
    return (size);
}

/* Number of active instruction lines; data lines are unchanged by -Oz2. */
static int output_instruction_count (void)
{
    int count = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        if (lines[i].active && lines[i].kind == LINE_INSTR)
        {
            count++;
        }
    }
    return (count);
}

typedef struct
{
    Line *lines;
    int nlines;
    int line_cap;
} LineState;

static Line *clone_line_array (const Line *src, int count)
{
    Line *dst;
    int alloc_count = (count > 0) ? count : 1;
    int i;

    dst = (Line *) xmalloc ((size_t) alloc_count * sizeof (Line));
    memset (dst, 0, (size_t) alloc_count * sizeof (Line));

    for (i = 0; i < count; i++)
    {
        dst[i] = src[i];
        dst[i].text = (src[i].text != NULL) ? xstrdup (src[i].text) : NULL;
        dst[i].pre = (src[i].pre != NULL) ? xstrdup (src[i].pre) : NULL;
        dst[i].replace = (src[i].replace != NULL) ? xstrdup (src[i].replace) : NULL;
        dst[i].post = (src[i].post != NULL) ? xstrdup (src[i].post) : NULL;
    }
    return (dst);
}

static void line_state_save (LineState *state)
{
    state->lines = clone_line_array (lines, nlines);
    state->nlines = nlines;
    state->line_cap = (nlines > 0) ? nlines : 1;
}

static void line_state_free (LineState *state)
{
    free_line_array (state->lines, state->nlines);
    state->lines = NULL;
    state->nlines = 0;
    state->line_cap = 0;
}

static void line_state_restore (LineState *state)
{
    free_line_array (lines, nlines);

    lines = state->lines;
    nlines = state->nlines;
    line_cap = state->line_cap;

    state->lines = NULL;
    state->nlines = 0;
    state->line_cap = 0;

    build_function_starts ();
    build_call_graph ();
    compute_recursive_functions ();
    recompute_used_regs ();
    last_loop_end = -1;
}

/*
 * -Oz2 speed phase: the aggressive -O8 pipeline followed by the size removal
 * passes, so the result can still shrink enough to fit the compact budget.
 */
static void optimize_oz2_speed (void)
{
    uint64_t last_signature = 0;
    int round;

    for (round = 0; round < 8; round++)
    {
        uint64_t signature;

        materialize_transformations ();

        compute_used_regs ();
        optimize_simple_loops ();
        optimize_rotated_loops ();
        promote_function_locals (opt_level);
        inline_functions ();
        optimize_loop_unroll ();
        optimize_aggressive ();
        peephole ();

        materialize_transformations ();
        build_function_starts ();

        size_thread_jumps ();
        peephole ();
        size_remove_unused_functions ();
        size_remove_unreachable ();
        size_remove_unused_labels ();
        peephole ();
        recompute_used_regs ();

        signature = optimize_code_signature ();
        if (round > 0 && signature == last_signature)
        {
            break;
        }
        last_signature = signature;
    }

    recompute_used_regs ();
}

/*
 * -Oz2: compactness first, then speed.
 *
 * The original code is first reduced with the complete -Oz size pipeline.
 * The compact result is the reference and its size is the budget.  Then
 * aggressive speed pipelines run both from the original code (where size
 * optimization has not removed prologues the inliner needs) and from the
 * compact code.  The best result which is not larger than the compact
 * reference in bytes or instruction count is kept, so -Oz2 never produces
 * bigger code than -Oz while it can still take advantage of inlining,
 * unrolling and speed transformations when they fit into the same size.
 */
static void optimize_oz2 (void)
{
    LineState original;
    LineState compact;
    LineState best;
    long long compact_size;
    long long best_size;
    int compact_instructions;
    int best_instructions;
    int saved_size_opt = size_opt;
    int saved_inline_body = inline_max_body;
    int saved_inline_calls = inline_max_calls;
    int saved_unroll = unroll_max_factor;
    int saved_strength = strength_reduce;
    int saved_opt_level = opt_level;

    line_state_save (&original);

    /* Phase 1: most compact code, exactly like -Oz. */
    size_opt = 1;
    inline_max_body = INLINE_MAX_BODY;
    inline_max_calls = 1;
    optimize_oz ();

    materialize_transformations ();
    compact_size = output_size_bytes ();
    compact_instructions = output_instruction_count ();
    best_size = compact_size;
    best_instructions = compact_instructions;
    line_state_save (&compact);
    line_state_save (&best);

    /* Phase 2: aggressive speed from the original code. */
    line_state_restore (&original);
    size_opt = 0;
    opt_level = 8;
    inline_max_body = (saved_inline_body > 192) ? saved_inline_body : 192;
    inline_max_calls = (saved_inline_calls > 32) ? saved_inline_calls : 32;
    unroll_max_factor = (saved_unroll > 16) ? saved_unroll : 16;
    strength_reduce = 1;
    optimize_oz2_speed ();

    materialize_transformations ();
    {
        long long speed_size = output_size_bytes ();
        int speed_instructions = output_instruction_count ();

        if (speed_size <= compact_size &&
            speed_instructions <= compact_instructions &&
            (speed_instructions < best_instructions ||
             (speed_instructions == best_instructions && speed_size < best_size)))
        {
            line_state_restore (&best);
            line_state_save (&best);
            best_size = speed_size;
            best_instructions = speed_instructions;
        }
    }

    /* Phase 3: aggressive speed from the compact code. */
    line_state_restore (&compact);
    size_opt = 0;
    opt_level = 8;
    inline_max_body = (saved_inline_body > 192) ? saved_inline_body : 192;
    inline_max_calls = (saved_inline_calls > 32) ? saved_inline_calls : 32;
    unroll_max_factor = (saved_unroll > 16) ? saved_unroll : 16;
    strength_reduce = 1;
    optimize_oz2_speed ();

    materialize_transformations ();
    {
        long long speed_size = output_size_bytes ();
        int speed_instructions = output_instruction_count ();

        if (speed_size <= compact_size &&
            speed_instructions <= compact_instructions &&
            (speed_instructions < best_instructions ||
             (speed_instructions == best_instructions && speed_size < best_size)))
        {
            line_state_restore (&best);
            line_state_save (&best);
            best_size = speed_size;
            best_instructions = speed_instructions;
        }
    }

    line_state_restore (&best);
    line_state_free (&compact);
    line_state_free (&original);

    size_opt = saved_size_opt;
    inline_max_body = saved_inline_body;
    inline_max_calls = saved_inline_calls;
    unroll_max_factor = saved_unroll;
    strength_reduce = saved_strength;
    opt_level = saved_opt_level;
}

/* ------------------------------------------------------------------------- */
/* peephole                                                                  */
/* ------------------------------------------------------------------------- */

/*
 * A "loada"/"loadl" only computes an address in a register.  If the target
 * register is overwritten before it is read, the load has no effect.  Labels,
 * control flow and instructions with attached text stop the search because
 * another path may use the register.
 */
static int dead_address_load (int index, int dst)
{
    int i;

    for (i = index + 1; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }
        if (line->kind == LINE_BLANK || line->kind == LINE_COMMENT)
        {
            continue;
        }
        if (line->kind != LINE_INSTR)
        {
            return (0);
        }
        if (line->pre != NULL || line->post != NULL || line->replace != NULL)
        {
            return (0);
        }
        if (is_jump_op (line->op) ||
            op_is (line, "inclsijmpi") || op_is (line, "decgrijmpi") ||
            op_is (line, "rts") || op_is (line, "intr0") ||
            op_is (line, "intr1") || op_is (line, "jsr") ||
            op_is (line, "jsra"))
        {
            return (0);
        }
        if (instr_reads_ireg (line, dst))
        {
            return (0);
        }
        if (instr_writes_ireg (line, dst))
        {
            return (1);
        }
    }
    return (0);
}

static void peephole (void)
{
    int in_code = 0;
    int i;

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->kind == LINE_DIRECTIVE)
        {
            if (strcmp (line->op, ".code") == 0)
            {
                in_code = 1;
            }
            else if (strcmp (line->op, ".cend") == 0)
            {
                in_code = 0;
            }
            continue;
        }

        if (! in_code || line->kind != LINE_INSTR)
        {
            continue;
        }

        if ((op_is (line, "movi") || op_is (line, "movd")) &&
            line->argc >= 2 && reg_match (line->args[0], line->args[1]))
        {
            line->active = 0;
            continue;
        }

        if ((op_is (line, "loada") || op_is (line, "loadl")) &&
            line->pre == NULL && line->post == NULL && line->replace == NULL)
        {
            int dst = -1;

            if (op_is (line, "loada") && line->argc >= 3)
            {
                dst = parse_register_token (line->args[2]);
            }
            else if (op_is (line, "loadl") && line->argc >= 2)
            {
                dst = parse_register_token (line->args[1]);
            }

            if (dst >= 0 && dead_address_load (i, dst))
            {
                line->active = 0;
                continue;
            }
        }

        if (op_is (line, "jmp") && line->argc >= 1)
        {
            int next = next_line_any (i);

            if (next >= 0 && lines[next].kind == LINE_LABEL &&
                strcmp (lines[next].op, line->args[0]) == 0)
            {
                line->active = 0;
                continue;
            }
        }

        /*
         * jmpi r, L
         * jmp  L
         * -> jmp L
         *
         * Both paths reach the same label, so the conditional branch is
         * redundant and can be removed for both speed and size.
         */
        if (op_is (line, "jmpi") && line->argc >= 2)
        {
            int next = next_line_any (i);

            if (next >= 0 && lines[next].active &&
                lines[next].kind == LINE_INSTR &&
                op_is (&lines[next], "jmp") && lines[next].argc >= 1 &&
                strcmp (line->args[1], lines[next].args[0]) == 0)
            {
                line->active = 0;
                continue;
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* output                                                                    */
/* ------------------------------------------------------------------------- */

static void write_output (const char *filename)
{
    FILE *file;
    int i;

    file = fopen (filename, "w");
    if (file == NULL)
    {
        fprintf (stderr, "l1vm-optimize: can't open output file '%s': %s\n",
                 filename, strerror (errno));
        exit (1);
    }

    for (i = 0; i < nlines; i++)
    {
        Line *line = &lines[i];

        if (! line->active)
        {
            continue;
        }

        if (line->pre != NULL)
        {
            if (fprintf (file, "%s\n", line->pre) < 0)
            {
                fprintf (stderr, "l1vm-optimize: can't write output file!\n");
                fclose (file);
                exit (1);
            }
        }

        if (line->replace != NULL)
        {
            if (fprintf (file, "%s\n", line->replace) < 0)
            {
                fprintf (stderr, "l1vm-optimize: can't write output file!\n");
                fclose (file);
                exit (1);
            }
        }
        else
        {
            if (fprintf (file, "%s\n", line->text) < 0)
            {
                fprintf (stderr, "l1vm-optimize: can't write output file!\n");
                fclose (file);
                exit (1);
            }
        }

        if (line->post != NULL)
        {
            if (fprintf (file, "%s\n", line->post) < 0)
            {
                fprintf (stderr, "l1vm-optimize: can't write output file!\n");
                fclose (file);
                exit (1);
            }
        }
    }

    fclose (file);
}

/* ------------------------------------------------------------------------- */
/* file names and main                                                       */
/* ------------------------------------------------------------------------- */

static void check_file_ending (char *name)
{
    size_t len = strlen (name);

    if (len >= 6 && strcmp (name + len - 6, ".l1asm") == 0)
    {
        name[len - 6] = '\0';
    }
}

static void read_input (const char *filename)
{
    FILE *file;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;

    file = fopen (filename, "r");
    if (file == NULL)
    {
        fprintf (stderr, "l1vm-optimize: can't open assembly file '%s': %s\n",
                 filename, strerror (errno));
        exit (1);
    }

    while ((len = getline (&line, &cap, file)) != -1)
    {
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        {
            line[len - 1] = '\0';
            len--;
        }
        add_line (line);
    }

    free (line);
    fclose (file);
}

static void show_info (void)
{
    printf ("l1vm-optimize [-O0|-O1|-O2|-O4|-O5|-O6|-O7|-O8|-Oz|-Oz2] <assembly> <optimized-assembly>\n\n");
    printf ("optimizes the L1VM assembly file '<assembly>.l1asm' and writes\n");
    printf ("the result to '<optimized-assembly>.l1asm'.\n\n");
    printf ("  -O0  no optimization\n");
    printf ("  -O1  loop and peephole optimizations (default)\n");
    printf ("  -O2  additionally promote function locals, plain-suffix locals and\n");
    printf ("       single-function globals to registers\n");
    printf ("  -O4  additionally reuse natural registers and promote read only\n");
    printf ("       globals to registers\n");
    printf ("  -O5  additionally inline small leaf functions\n");
    printf ("  -O6  all from -O4 and -O5 plus loop unrolling\n");
    printf ("  -O7  all from -O6 plus aggressive inlining and unrolling, constant\n");
    printf ("       folding, copy propagation and dead code elimination\n");
    printf ("  -O8  all from -O7 with higher limits, repeated up to four rounds\n");
    printf ("       until stable, plus strength reduction of multiplications by two\n");
    printf ("  -Oz  size optimized: all speed passes which do not grow the code,\n");
    printf ("       no inlining or unrolling, plus removal of unreachable code,\n");
    printf ("       unused labels and functions not reachable from ':main'\n");
    printf ("  -Oz2 compactness first, then speed: starts from the compact -Oz\n");
    printf ("       result and keeps the aggressive speed result only if it is\n");
    printf ("       not larger, so the code is never bigger than with -Oz\n");
}

int main (int ac, char *av[])
{
    char input_name[OPT_LINE_MAX];
    char output_name[OPT_LINE_MAX];
    int arg = 1;

    opcode_count = (int) (sizeof (opcode) / sizeof (opcode[0]));

    if (ac == 2 && (strcmp (av[1], "--help") == 0 ||
                    strcmp (av[1], "-?") == 0 ||
                    strcmp (av[1], "-h") == 0))
    {
        show_info ();
        return (0);
    }

    if (arg < ac && strncmp (av[arg], "-O", 2) == 0)
    {
        if (strcmp (av[arg], "-O0") == 0)
        {
            opt_level = 0;
        }
        else if (strcmp (av[arg], "-O1") == 0 || strcmp (av[arg], "-O") == 0)
        {
            opt_level = 1;
        }
        else if (strcmp (av[arg], "-O2") == 0)
        {
            opt_level = 2;
        }
        else if (strcmp (av[arg], "-O4") == 0)
        {
            opt_level = 4;
        }
        else if (strcmp (av[arg], "-O5") == 0)
        {
            opt_level = 5;
        }
        else if (strcmp (av[arg], "-O6") == 0)
        {
            opt_level = 6;
        }
        else if (strcmp (av[arg], "-O7") == 0)
        {
            opt_level = 7;
        }
        else if (strcmp (av[arg], "-O8") == 0)
        {
            opt_level = 8;
        }
        else if (strcmp (av[arg], "-Oz") == 0)
        {
            opt_level = 8;
            size_opt = 1;
        }
        else if (strcmp (av[arg], "-Oz2") == 0)
        {
            opt_level = 8;
            size_opt2 = 1;
        }
        else
        {
            show_info ();
            return (1);
        }
        arg++;
    }

    if (opt_level >= 7)
    {
        inline_max_body = 96;
        inline_max_calls = 16;
        unroll_max_factor = 8;
    }

    if (opt_level >= 8)
    {
        inline_max_body = 192;
        inline_max_calls = 32;
        unroll_max_factor = 16;
        strength_reduce = 1;
    }

    if (size_opt)
    {
        /* -Oz moves single call functions instead of copying them. */
        inline_max_body = 32;
        inline_max_calls = 1;
    }

    if (ac - arg != 2)
    {
        show_info ();
        return (1);
    }

    if (strlen (av[arg]) >= sizeof (input_name) - 7 ||
        strlen (av[arg + 1]) >= sizeof (output_name) - 7)
    {
        die ("file name too long");
    }

    strcpy (input_name, av[arg]);
    strcpy (output_name, av[arg + 1]);
    check_file_ending (input_name);
    check_file_ending (output_name);
    strcat (input_name, ".l1asm");
    strcat (output_name, ".l1asm");

    if (strcmp (input_name, output_name) == 0)
    {
        die ("input and output file are identical");
    }

    read_input (input_name);
    collect_data_constants ();
    collect_data_symbols ();
    compute_used_regs ();

    if (size_opt2)
    {
        optimize_oz2 ();
    }
    else if (size_opt)
    {
        optimize_oz ();
    }
    else if (opt_level >= 8)
    {
        optimize_o8 ();
    }
    else
    {
        if (opt_level >= 1)
        {
            optimize_simple_loops ();
            optimize_rotated_loops ();
        }

        if (opt_level >= 2)
        {
            promote_function_locals (opt_level);
        }

        if (opt_level >= 5)
        {
            inline_functions ();
        }

        if (opt_level >= 6)
        {
            optimize_loop_unroll ();
        }

        if (opt_level >= 7)
        {
            optimize_aggressive ();
        }

        if (opt_level >= 1)
        {
            peephole ();
        }
    }

    write_output (output_name);

    printf ("optimized assembly: '%s' -> '%s'\n", input_name, output_name);
    return (0);
}
