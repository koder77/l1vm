/*
 * linter-solver.c - bounded model checking / constraint solving for the
 * L1VM linter.
 *
 * This file is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (info@midnight-coding.de), 2024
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
 * The interval analysis of the main linter is a fast over-approximation.
 * It cannot remember relations such as x + y == 10 or x == y, so it loses
 * many proofs at control flow joins.
 *
 * This module follows the CBMC idea instead:
 *
 *   1. split the source text into parts (functions),
 *   2. build a small structured control flow tree for every part,
 *   3. symbolically execute every feasible path through the tree,
 *   4. collect the mathematical constraints of the path, and
 *   5. let the Z3 solver decide whether a branch, assertion or assumption
 *      can actually be reached / violated.
 *
 * All bit-vector operations use the exact 64 bit L1VM semantics. Paths are
 * bounded (loops are unrolled) and the analysis is conservative: whenever the
 * model is incomplete (unknown calls, unsupported statements, budget or
 * unrolling limits) the affected path is marked "imprecise" and no diagnostic
 * is based on it. That keeps the solver output free of false positives.
 */

#include "../include/global.h"
#include "linter-bmc.h"

/* These globals live outside HAVE_Z3 so linter-main.c can parse flags and
 * evaluate the result without needing a solver-enabled build. */
struct linter_bmc_cfg linter_bmc_cfg;
S8 linter_bmc_vc_total = 0;
S8 linter_bmc_vc_pass = 0;
S8 linter_bmc_vc_fail = 0;
S8 linter_bmc_vc_unknown = 0;

void linter_bmc_config_reset (void)
{
    memset (&linter_bmc_cfg, 0, sizeof (linter_bmc_cfg));
    linter_bmc_cfg.unroll = 8;
    linter_bmc_cfg.depth = 4;
    linter_bmc_cfg.unknown_exit = 0;
}

#ifdef HAVE_Z3

#include <z3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* linter-main.c defines the bool variable type; keep the value in sync
 * (global.h maps "string" to BYTE, getvartype("bool") returns BOOL). */
#ifndef BOOL
#define BOOL 13
#endif

/* helpers and state of the main linter */
extern S8 linter_warnings;
extern S2 linenum;
extern U1 file_inside;
extern U1 warn_line_marked (S8 line);
extern void warn_line_mark (S8 line);

extern S2 tokenize_line (U1 *line, U1 tokens[][MAXSTRLEN + 1], S2 max_tokens);
extern S2 find_close_paren (S2 nt, U1 tokens[][MAXSTRLEN + 1], S2 open);
extern S2 find_open_paren (S2 nt, U1 tokens[][MAXSTRLEN + 1], S2 close);
extern U1 is_number_token (U1 *tok);
extern U1 is_float_token (U1 *tok);
extern U1 is_ident_start (U1 c);
extern U1 is_ident_char (U1 c);
extern U1 is_operator_suffix (U1 c);
extern U1 token_is_keyword (U1 *tok);
extern U1 getvartype (U1 *type);
extern char *fgets_uni (char *str, int len, FILE *fptr);
extern size_t strlen_safe (const char * str, S8 maxlen);
extern S2 ip_extract_func_start (U1 *line, U1 *name);
extern S2 ip_is_funcend (U1 *line);

#define SV_MAXTOK           128
#define SV_MAX_VARS         1024
#define SV_MAX_CASES        256
#define SV_MAX_UNROLL       8
#define SV_MAX_QUERIES      5000
#define SV_MAX_STEPS        40000
#define SV_MAX_ENV_SLOTS    400000
#define SV_MAX_LIST         4096
#define SV_MAX_NEST         256

#define SV_ESC_NONE         0
#define SV_ESC_BREAK        1
#define SV_ESC_RETURN       2
#define SV_ESC_JUMP         3

/* statement kinds */
#define SVN_STMT            1
#define SVN_ASSERT          2
#define SVN_ASSUME          3
#define SVN_IF              4
#define SVN_DO              5
#define SVN_FOR             6
#define SVN_SWITCH          7
#define SVN_BREAK           8
#define SVN_RETURN          9
#define SVN_JMP             10
#define SVN_LABEL           11
#define SVN_NONDET          12

/* parser stop reasons */
#define SVSTOP_ELSE         100
#define SVSTOP_ENDIF        101
#define SVSTOP_WHILE        102
#define SVSTOP_NEXT         103
#define SVSTOP_CASE         104
#define SVSTOP_SWITCHEND    105

/* Per-line contract/unsafe region tags (filled by sv_scan_regions). Guards
 * inside a precondition/postcondition region produce contract VCs; unsafe
 * regions produce audit VCs because they disable runtime bounds checks. */
#define SV_REGION_NONE      0
#define SV_REGION_PRE       1
#define SV_REGION_POST      2
#define SV_REGION_UNSAFE    3

/* Structural marker recognition (sv_marker_kind). */
#define SV_MARK_NONE        0
#define SV_MARK_PRE         1   /* (precondition) */
#define SV_MARK_PRE_END     2   /* (precondition-end) */
#define SV_MARK_POST        3   /* (postcondition) */
#define SV_MARK_POST_END    4   /* (postcondition-end) */
#define SV_MARK_UNSAFE      5   /* (unsafe) */
#define SV_MARK_UNSAFE_END  6   /* (unsafe-end) */
#define SV_MARK_IGNORE      7   /* solver-invisible directive, no region */

struct sv_var
{
    U1 name[MAXSTRLEN + 1];
    U1 type;
    U1 is_const;
    U1 modeled;
    U1 is_array;               /* declared with count > 1 or string type */
    S8 arr_count;              /* number of elements */
    U1 elem_size;              /* bytes per element, 0 for scalars */
};

struct sv_node;

struct sv_case
{
    S2 line;
    struct sv_node *body;
};

struct sv_node
{
    S2 kind;
    S2 line;
    S2 cond_line;
    /* Marker token of the condition line: NULL means "for" (SVN_FOR) or
     * "while" (SVN_DO).  Hand-written loops converted from an "if" line or
     * a "jmpi" back edge carry their own marker here. */
    const char *cond_marker;
    struct sv_node *next;
    struct sv_node *body;
    struct sv_node *else_body;
    struct sv_case *cases;
    S2 ncases;
};

struct sv_part
{
    U1 name[MAXSTRLEN + 1];
    U1 **lines;
    S8 *line_nums;
    U1 *file_nums;              /* active FILE: region for each line */
    U1 *region_tags;            /* SV_REGION_* for each line */
    S2 count;
    S2 cap;
    struct sv_var vars[SV_MAX_VARS];
    S2 nvars;
    struct sv_node *body;
};

struct sv_val
{
    Z3_ast ast;
    U1 is_bool;
    U1 is_fp;                     /* 1 = fp64 value, 0 = bv64 (or bool) */
    U1 ok;
    U1 clean;                     /* 1 = exact for all executions reaching here */
};

struct sv_env;

static struct sv_val sv_val_unknown (void);
static void sv_stack_clear (struct sv_env *e);
static U1 sv_stack_push (struct sv_env *e, struct sv_val v);
static struct sv_val sv_stack_pop (struct sv_env *e);

struct sv_env
{
    Z3_ast *v;
    U1 *clean;                  /* 1 = v[i] exact, 0 = fresh/over-approximated */
    Z3_ast pc;
    U1 precise;
    U1 esc;
    struct sv_val *stack;       /* symbolic expression stack (stpush / stpop) */
    S2 stack_n;
    S2 stack_cap;
};

struct sv_list
{
    struct sv_env **e;
    S2 n;
    S2 cap;
};

struct sv_ctx
{
    Z3_context z3;
    Z3_solver solver;
    Z3_sort bv64;
    Z3_sort fp64;                 /* IEEE 754 double for "double" variables */
    Z3_ast rne;                   /* rounding mode: nearest, ties to even */
    S8 queries;
    S8 steps;
    S8 env_slots;
    S8 fresh;
    U1 truncated;
    S2 nest_depth;                /* current parse/exec recursion depth */
    S2 unroll;
    S8 cur_line;
    U1 *cur_text;
    U1 fname[MAXSTRLEN + 1];    /* preprocessed input file (fallback) */
    U1 cur_file_index;          /* active FILE: region for the current line */
    S2 cur_unroll;              /* current loop unrolling index, -1 = none */
    S2 bc_ok;                   /* last checked access: offset proven in range */
    U1 cur_func[MAXSTRLEN + 1]; /* function owning the current statement */
    struct sv_part *vc_part;    /* environment used for the active VC */
    struct sv_env *vc_env;
};

/* forward declaration: div/shift checks report before sv_report is defined */
static void sv_report (struct sv_ctx *c, U1 kind, U1 reason,
                       const char *short_name, const char *msg);

/* ------------------------------------------------------------------------- */
/* named verification conditions                                             */
/* ------------------------------------------------------------------------- */

#define LV_VC_NAME_MAX   160
#define LV_VC_MSG_MAX    512
#define LV_VC_TRACE_MAX  64
#define LV_VC_TRACE_TEXT 256

struct lv_trace_step
{
    U1 text[LV_VC_TRACE_TEXT];
};

/* forward declarations: the div/shift checks inside sv_apply_bin report and
 * capture witness traces long before these helpers are defined below. */
static void sv_report_steps (struct sv_ctx *c, U1 kind, U1 reason,
                             const char *short_name, const char *msg,
                             struct lv_trace_step *steps, S2 nsteps);
static S2 sv_struct_trace (struct sv_ctx *c, struct sv_part *p,
                           struct sv_env *e, struct lv_trace_step *steps,
                           S2 max);

struct lv_vc
{
    U1 name[LV_VC_NAME_MAX];
    U1 msg[LV_VC_MSG_MAX];
    U1 func[MAXSTRLEN + 1];
    S2 line;
    S2 unroll;
    U1 kind;
    U1 status;
    U1 rule;
    U1 confidence;
    U1 reason;
    S2 nsteps;
    const U1 *source_file;      /* stable argv string */
    U1 *source_text;            /* stable line buffer in sv_part */
    struct lv_trace_step steps[LV_VC_TRACE_MAX];
};

static struct lv_vc lv_vcs[L1VM_BMC_VC_MAX];
static S2 lv_vc_count = 0;

/* FILE: markers in preprocessed sources name the real source file. Index 0 is
 * always the main input program. */
#define SV_FILE_MAX 64
struct sv_file_name
{
    U1 name[MAXSTRLEN + 1];
};
static struct sv_file_name sv_files[SV_FILE_MAX];
static S2 sv_nfiles = 0;

/* one token buffer is enough: every caller finishes with a line before it
 * recurses into another block. */
static U1 sv_tokens[SV_MAXTOK][MAXSTRLEN + 1];

/* ------------------------------------------------------------------------- */
/* small helpers                                                             */
/* ------------------------------------------------------------------------- */

static U1 sv_is (U1 *a, const char *b)
{
    return (U1) (strcmp ((const char *) a, b) == 0);
}

static void sv_trim (U1 *line, S2 *start)
{
    S2 i = 0;

    while (line[i] == ' ' || line[i] == '\t')
    {
        i++;
    }
    *start = i;
}

static U1 sv_line_is_comment (U1 *line)
{
    S2 p;

    sv_trim (line, &p);
    return (U1) (line[p] == '/' && line[p + 1] == '/');
}

static U1 sv_line_has (U1 *line, const char *what)
{
    return (U1) (strstr ((const char *) line, what) != NULL);
}

/* Recognise the structural markers of the form "(word)" and "(word-end)".
 * The tokenizer splits "precondition-end" into "precondition" "-" "end",
 * so the exact token count and layout decide the marker kind. Lines which
 * are not a whole marker statement (e.g. a trailing comment) are left
 * untouched. Comments never open or close a region. */
static S2 sv_marker_kind (U1 *line)
{
    S2 nt;
    S2 i;

    if (sv_line_is_comment (line) == 1)
    {
        return (SV_MARK_NONE);
    }
    nt = tokenize_line (line, sv_tokens, SV_MAXTOK);
    if (nt < 3 || sv_tokens[0][0] != '(')
    {
        return (SV_MARK_NONE);
    }
    for (i = 1; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "precondition") == 1)
        {
            if (nt == 3) return (SV_MARK_PRE);
            if (nt == 5 && sv_is (sv_tokens[2], "-") == 1 &&
                sv_is (sv_tokens[3], "end") == 1) return (SV_MARK_PRE_END);
            return (SV_MARK_NONE);
        }
        if (sv_is (sv_tokens[i], "postcondition") == 1)
        {
            if (nt == 3) return (SV_MARK_POST);
            if (nt == 5 && sv_is (sv_tokens[2], "-") == 1 &&
                sv_is (sv_tokens[3], "end") == 1) return (SV_MARK_POST_END);
            return (SV_MARK_NONE);
        }
        if (sv_is (sv_tokens[i], "unsafe") == 1)
        {
            if (nt == 3) return (SV_MARK_UNSAFE);
            if (nt == 5 && sv_is (sv_tokens[2], "-") == 1 &&
                sv_is (sv_tokens[3], "end") == 1) return (SV_MARK_UNSAFE_END);
            return (SV_MARK_NONE);
        }
    }
    /* Directives like "(optimize-if)", "(contracts-on)" and
     * "(variable-local-only-on)" are split on '-' by the tokenizer and
     * carry no runtime meaning for the solver. They must not fall through
     * to the unknown-call handler, which would havoc the environment. */
    if (nt >= 4 && sv_is (sv_tokens[2], "-") == 1 &&
        (sv_is (sv_tokens[1], "optimize") == 1 ||
         sv_is (sv_tokens[1], "contracts") == 1 ||
         sv_is (sv_tokens[1], "variable") == 1))
    {
        return (SV_MARK_IGNORE);
    }
    return (SV_MARK_NONE);
}

/* Region tag of one line of a part (0 when the part was never scanned). */
static U1 sv_line_region (struct sv_part *p, S2 idx)
{
    if (p == NULL || p->region_tags == NULL || idx < 0 || idx >= p->count)
    {
        return (SV_REGION_NONE);
    }
    return (p->region_tags[idx]);
}

/* Return the table slot for a filename from a FILE: marker. */
static U1 sv_file_slot (const char *name)
{
    S2 i;

    if (name != NULL && *name != '\0')
    {
        for (i = 1; i < sv_nfiles; i++)
        {
            if (strcmp ((const char *) sv_files[i].name, name) == 0)
            {
                return (U1) i;
            }
        }
    }
    if (sv_nfiles >= SV_FILE_MAX)
    {
        return (0);             /* fall back to the main program name */
    }
    i = sv_nfiles++;
    snprintf ((char *) sv_files[i].name, MAXSTRLEN + 1, "%s",
              name == NULL || *name == '\0' ? "unknown.l1h" : name);
    sv_files[i].name[MAXSTRLEN] = 0;
    return (U1) i;
}

/* Extract "intr-func.l1h" from "FILE: intr-func.l1h\n". */
static void sv_marker_name (U1 *line, U1 *name, S2 name_size)
{
    const char *p = strstr ((const char *) line, "FILE:");
    S2 n = 0;

    if (p != NULL)
    {
        p += 5;
        while (*p == ' ' || *p == '\t') p++;
        while (*p != '\0' && *p != '\n' && *p != '\r' && n < name_size - 1)
        {
            name[n++] = (U1) *p++;
        }
    }
    while (n > 0 && (name[n - 1] == ' ' || name[n - 1] == '\t')) n--;
    name[n] = 0;
}

/* Set the current source line and its real file name together. */
static void sv_set_line (struct sv_ctx *c, struct sv_part *p, S2 idx)
{
    if (p == NULL || idx < 0 || idx >= p->count)
    {
        return;
    }
    c->cur_line = p->line_nums[idx];
    c->cur_text = p->lines[idx];
    c->cur_file_index = (p->file_nums != NULL) ? p->file_nums[idx] : 0;
}

/* Keep warnings from different files with identical line numbers distinct. */
static S8 sv_warn_key (struct sv_ctx *c)
{
    return (c->cur_line + (S8) c->cur_file_index * 1000000LL);
}

static const char *sv_current_file (struct sv_ctx *c)
{
    if (c->cur_file_index < SV_FILE_MAX && sv_files[c->cur_file_index].name[0] != 0)
    {
        return ((const char *) sv_files[c->cur_file_index].name);
    }
    return ((const char *) c->fname);
}

static S2 sv_classify (U1 *line, S2 *nt_out)
{
    S2 nt;
    S2 i;
    S2 p;

    if (sv_line_is_comment (line) == 1)
    {
        if (sv_line_has (line, "(assert ") == 1)
        {
            if (nt_out) *nt_out = 0;
            return (SVN_ASSERT);
        }
        if (sv_line_has (line, "(assume ") == 1)
        {
            if (nt_out) *nt_out = 0;
            return (SVN_ASSUME);
        }
        if (nt_out) *nt_out = 0;
        return (0);
    }

    nt = tokenize_line (line, sv_tokens, SV_MAXTOK);
    if (nt_out)
    {
        *nt_out = nt;
    }
    if (nt == 0)
    {
        return (0);
    }

    sv_trim (line, &p);
    if (line[p] == '#')
    {
        return (0);
    }

    /* Structural markers ("(precondition)", "(unsafe)", "(optimize-if)" ...)
     * are invisible to the execution engine: no node, no statement handling.
     * This must run before the keyword scan below, because the tokenizer
     * splits "(optimize-if)" on '-' and the leftover "if" token would be
     * misread as a branch. */
    if (sv_marker_kind (line) != SV_MARK_NONE)
    {
        if (nt_out) *nt_out = 0;
        return (0);
    }

    /* First-class path constraints: a bare "(assume ...)" or "(assert ...)"
     * statement line feeds Z3 exactly like the comment annotation above.
     * The line must start with the keyword group, so a statement that
     * merely contains the word (a call named "reassume", say) is not
     * misread as a constraint. */
    if (line[p] == '(')
    {
        if (strncmp ((const char *) line + p, "(assume ", 8) == 0)
        {
            return (SVN_ASSUME);
        }
        if (strncmp ((const char *) line + p, "(assert ", 8) == 0)
        {
            return (SVN_ASSERT);
        }
    }

    /* "(nondet x :=)" gives x a fresh unconstrained input (CBMC nondet).
     * Lines with string literals are skipped so their contents cannot be
     * misread as the keyword. */
    if (strchr ((const char *) line, '"') == NULL)
    {
        for (i = 0; i < nt; i++)
        {
            if (sv_is (sv_tokens[i], "nondet") == 1)
            {
                return (SVN_NONDET);
            }
        }
    }

    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "else") == 1) return (SVSTOP_ELSE);
        if (sv_is (sv_tokens[i], "endif") == 1) return (SVSTOP_ENDIF);
        if (sv_is (sv_tokens[i], "while") == 1) return (SVSTOP_WHILE);
        if (sv_is (sv_tokens[i], "next") == 1) return (SVSTOP_NEXT);
        if (sv_is (sv_tokens[i], "switchend") == 1) return (SVSTOP_SWITCHEND);
    }

    /* for-loop is split into "for" "-" "loop" by the tokenizer */
    for (i = 0; i + 2 < nt; i++)
    {
        if (sv_is (sv_tokens[i], "for") == 1 &&
            sv_is (sv_tokens[i + 1], "-") == 1 &&
            sv_is (sv_tokens[i + 2], "loop") == 1)
        {
            return (SVN_FOR);
        }
    }
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "for") == 1) return (SVN_FOR);
    }
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "?") == 1) return (SVSTOP_CASE);
    }
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "switch") == 1) return (SVN_SWITCH);
        if (sv_is (sv_tokens[i], "do") == 1) return (SVN_DO);
        if (sv_is (sv_tokens[i], "if") == 1 ||
            sv_is (sv_tokens[i], "if+") == 1) return (SVN_IF);
        if (sv_is (sv_tokens[i], "break") == 1) return (SVN_BREAK);
        if (sv_is (sv_tokens[i], "return") == 1) return (SVN_RETURN);
        if (sv_is (sv_tokens[i], "jmp") == 1 ||
            sv_is (sv_tokens[i], "jmpi") == 1) return (SVN_JMP);
    }

    /* (label :) */
    if (nt == 4 && sv_is (sv_tokens[2], ":") == 1 &&
        is_ident_start (sv_tokens[1][0]) == 1)
    {
        return (SVN_LABEL);
    }

    /* (:label) is the label definition used by L1VM */
    if (nt == 4 && sv_is (sv_tokens[1], ":") == 1 &&
        is_ident_start (sv_tokens[2][0]) == 1 &&
        token_is_keyword (sv_tokens[2]) == 0)
    {
        return (SVN_LABEL);
    }

    return (SVN_STMT);
}

/* ------------------------------------------------------------------------- */
/* Z3 helpers                                                                */
/* ------------------------------------------------------------------------- */

static Z3_ast sv_num (struct sv_ctx *c, S8 v)
{
    return Z3_mk_int64 (c->z3, (int64_t) v, c->bv64);
}

static Z3_ast sv_true (struct sv_ctx *c)
{
    return Z3_mk_true (c->z3);
}

static Z3_ast sv_and (struct sv_ctx *c, Z3_ast a, Z3_ast b)
{
    if (a == NULL) return b;
    if (b == NULL) return a;
    return Z3_mk_and (c->z3, 2, (Z3_ast[]) { a, b });
}

static Z3_ast sv_or (struct sv_ctx *c, Z3_ast a, Z3_ast b)
{
    if (a == NULL) return b;
    if (b == NULL) return a;
    return Z3_mk_or (c->z3, 2, (Z3_ast[]) { a, b });
}

static Z3_ast sv_not (struct sv_ctx *c, Z3_ast a)
{
    if (a == NULL) return NULL;
    return Z3_mk_not (c->z3, a);
}

static Z3_ast sv_eq (struct sv_ctx *c, Z3_ast a, Z3_ast b)
{
    return Z3_mk_eq (c->z3, a, b);
}

static Z3_ast sv_to_bool (struct sv_ctx *c, struct sv_val v)
{
    if (v.ok == 0 || v.ast == NULL)
    {
        return NULL;
    }
    if (v.is_bool == 1)
    {
        return v.ast;
    }
    if (v.is_fp == 1)
    {
        /* IEEE truth: zero (and -0) are false, everything else including
         * NaN is true. */
        return Z3_mk_not (c->z3, Z3_mk_fpa_is_zero (c->z3, v.ast));
    }
    return Z3_mk_not (c->z3, Z3_mk_eq (c->z3, v.ast, sv_num (c, 0)));
}

static Z3_ast sv_to_bv (struct sv_ctx *c, struct sv_val v)
{
    if (v.ok == 0 || v.ast == NULL)
    {
        return NULL;
    }
    if (v.is_fp == 1)
    {
        /* Floating values have no lossless bit-vector image in the model;
         * callers treat NULL as "not modelled in this domain". */
        return NULL;
    }
    if (v.is_bool == 0)
    {
        return v.ast;
    }
    return Z3_mk_ite (c->z3, v.ast, sv_num (c, 1), sv_num (c, 0));
}

/* Store an evaluated value into variable vi. "double" variables hold fp64
 * values; integer values are converted with C semantics (round to nearest,
 * ties to even). A floating value stored into an integer variable has no
 * modelled image, so NULL tells the caller to fall back to a fresh input. */
static Z3_ast sv_store_val (struct sv_ctx *c, struct sv_part *p, S2 vi,
                            struct sv_val v)
{
    Z3_ast bv;

    if (v.ok == 0 || v.ast == NULL)
    {
        return NULL;
    }
    if (p->vars[vi].type == DOUBLEFLOAT)
    {
        if (v.is_fp == 1)
        {
            return (v.ast);
        }
        bv = sv_to_bv (c, v);
        if (bv == NULL)
        {
            return NULL;
        }
        return Z3_mk_fpa_to_fp_signed (c->z3, c->rne, bv, c->fp64);
    }
    return sv_to_bv (c, v);
}

/* result: 1 = satisfiable, 0 = unsatisfiable, -1 = unknown/budget.
 * If model_out is not NULL a satisfiable result keeps a reference to the
 * model; the caller must release it with Z3_model_dec_ref. */
static S2 sv_check_model (struct sv_ctx *c, Z3_ast pc, Z3_ast extra,
                          Z3_model *model_out)
{
    Z3_lbool r;

    if (c->queries >= SV_MAX_QUERIES)
    {
        c->truncated = 1;
        return (-1);
    }
    c->queries++;

    Z3_solver_push (c->z3, c->solver);
    if (pc != NULL)
    {
        Z3_solver_assert (c->z3, c->solver, pc);
    }
    if (extra != NULL)
    {
        Z3_solver_assert (c->z3, c->solver, extra);
    }
    r = Z3_solver_check (c->z3, c->solver);
    if (r == Z3_L_TRUE && model_out != NULL)
    {
        *model_out = Z3_solver_get_model (c->z3, c->solver);
        Z3_model_inc_ref (c->z3, *model_out);
    }
    Z3_solver_pop (c->z3, c->solver, 1);

    if (r == Z3_L_TRUE) return (1);
    if (r == Z3_L_FALSE) return (0);
    return (-1);
}

/* result: 1 = satisfiable, 0 = unsatisfiable, -1 = unknown/budget */
static S2 sv_check (struct sv_ctx *c, Z3_ast pc, Z3_ast extra)
{
    return (sv_check_model (c, pc, extra, NULL));
}

/* ------------------------------------------------------------------------- */
/* variable table and environments                                           */
/* ------------------------------------------------------------------------- */

static S2 sv_find_var (struct sv_part *p, U1 *name)
{
    S2 i;

    for (i = 0; i < p->nvars; i++)
    {
        if (sv_is (p->vars[i].name, (const char *) name) == 1)
        {
            return (i);
        }
    }
    return (-1);
}

static S2 sv_add_var (struct sv_part *p, U1 *name, U1 type, U1 is_const)
{
    S2 i;

    i = sv_find_var (p, name);
    if (i >= 0)
    {
        return (i);
    }
    if (p->nvars >= SV_MAX_VARS || name[0] == '\0')
    {
        return (-1);
    }
    strncpy ((char *) p->vars[p->nvars].name, (const char *) name, MAXSTRLEN);
    p->vars[p->nvars].name[MAXSTRLEN] = '\0';
    p->vars[p->nvars].type = type;
    p->vars[p->nvars].is_const = is_const;
    /* Integer types are modelled as bv64 values; their type range is
     * asserted on fresh inputs (sv_fresh_var), mirroring type_range().
     * "double" variables are modelled as IEEE 754 fp64 values. */
    p->vars[p->nvars].modeled = (U1) (type == BYTE || type == WORD ||
                                      type == DOUBLEWORD || type == QUADWORD ||
                                      type == BOOL || type == DOUBLEFLOAT);
    p->vars[p->nvars].is_array = 0;
    p->vars[p->nvars].arr_count = 0;
    p->vars[p->nvars].elem_size = 0;
    return (p->nvars++);
}

static Z3_ast sv_fresh (struct sv_ctx *c, struct sv_part *p, U1 *name)
{
    char buf[MAXSTRLEN + 64];

    c->fresh++;
    snprintf (buf, sizeof (buf), "%s@%s!%lld", (const char *) name,
              (const char *) p->name, (long long) c->fresh);
    return Z3_mk_fresh_const (c->z3, buf, c->bv64);
}

/* Type-aware fresh input: integer variable types carry their value domain
 * as a path constraint, mirroring the linter's type_range() so the solver
 * and the interval pass agree on which values a variable can hold.
 * "double" variables become unconstrained fp64 inputs.
 * QUADWORD (and unknown types) stay in the full bv64 domain. */
static Z3_ast sv_fresh_var (struct sv_ctx *c, struct sv_part *p,
                            struct sv_env *e, S2 vi)
{
    Z3_ast range = NULL;
    Z3_ast x;
    Z3_ast lo;
    Z3_ast hi;

    if (p->vars[vi].type == DOUBLEFLOAT)
    {
        char buf[MAXSTRLEN + 64];

        if (e->clean != NULL && vi >= 0)
        {
            e->clean[vi] = 0;
        }
        c->fresh++;
        snprintf (buf, sizeof (buf), "%s@%s!%lld",
                  (const char *) p->vars[vi].name, (const char *) p->name,
                  (long long) c->fresh);
        return Z3_mk_fresh_const (c->z3, buf, c->fp64);
    }
    if (e->clean != NULL && vi >= 0)
    {
        e->clean[vi] = 0;
    }
    x = sv_fresh (c, p, p->vars[vi].name);
    switch (p->vars[vi].type)
    {
        case BYTE:
            lo = Z3_mk_bvuge (c->z3, x, sv_num (c, 0));
            hi = Z3_mk_bvule (c->z3, x, sv_num (c, 255));
            range = Z3_mk_and (c->z3, 2, (Z3_ast[]) { lo, hi });
            break;
        case WORD:
            lo = Z3_mk_bvsge (c->z3, x, sv_num (c, -32768));
            hi = Z3_mk_bvsle (c->z3, x, sv_num (c, 32767));
            range = Z3_mk_and (c->z3, 2, (Z3_ast[]) { lo, hi });
            break;
        case DOUBLEWORD:
            lo = Z3_mk_bvsge (c->z3, x, sv_num (c, -2147483647LL - 1));
            hi = Z3_mk_bvsle (c->z3, x, sv_num (c, 2147483647LL));
            range = Z3_mk_and (c->z3, 2, (Z3_ast[]) { lo, hi });
            break;
        case BOOL:
            /* compiler: "boolean variable only can be true or false" */
            lo = Z3_mk_bvuge (c->z3, x, sv_num (c, 0));
            hi = Z3_mk_bvule (c->z3, x, sv_num (c, 1));
            range = Z3_mk_and (c->z3, 2, (Z3_ast[]) { lo, hi });
            break;
        default:
            range = NULL;
            break;
    }
    if (range != NULL)
    {
        e->pc = sv_and (c, e->pc, range);
    }
    return (x);
}

static struct sv_env *sv_env_new (struct sv_ctx *c, struct sv_part *p)
{
    struct sv_env *e;

    if (c->env_slots + p->nvars > SV_MAX_ENV_SLOTS)
    {
        c->truncated = 1;
        return (NULL);
    }
    e = (struct sv_env *) calloc (1, sizeof (struct sv_env));
    if (e == NULL)
    {
        c->truncated = 1;
        return (NULL);
    }
    e->v = (Z3_ast *) calloc ((size_t) p->nvars + 1, sizeof (Z3_ast));
    e->clean = (U1 *) calloc ((size_t) p->nvars + 1, sizeof (U1));
    if (e->v == NULL || e->clean == NULL)
    {
        free (e->v);
        free (e->clean);
        free (e);
        c->truncated = 1;
        return (NULL);
    }
    c->env_slots += p->nvars + 1;
    e->pc = sv_true (c);
    e->precise = 1;
    e->esc = SV_ESC_NONE;
    return (e);
}

static void sv_stack_clear (struct sv_env *e)
{
    e->stack_n = 0;
}

static U1 sv_stack_push (struct sv_env *e, struct sv_val v)
{
    struct sv_val *ns;
    S2 nc;

    if (e->stack_n >= e->stack_cap)
    {
        nc = e->stack_cap == 0 ? 16 : e->stack_cap * 2;
        if (nc > 256)
        {
            return (0);
        }
        ns = (struct sv_val *) realloc (e->stack,
                                        (size_t) nc * sizeof (struct sv_val));
        if (ns == NULL)
        {
            return (0);
        }
        e->stack = ns;
        e->stack_cap = nc;
    }
    e->stack[e->stack_n++] = v;
    return (1);
}

static struct sv_val sv_stack_pop (struct sv_env *e)
{
    if (e->stack_n <= 0)
    {
        return (sv_val_unknown ());
    }
    return (e->stack[--e->stack_n]);
}

static struct sv_env *sv_env_clone (struct sv_ctx *c, struct sv_part *p,
                                    struct sv_env *src)
{
    struct sv_env *e = sv_env_new (c, p);
    S2 k;

    if (e == NULL)
    {
        return (NULL);
    }
    if (p->nvars > 0 && src->v != NULL)
    {
        memcpy (e->v, src->v, (size_t) p->nvars * sizeof (Z3_ast));
        if (src->clean != NULL)
        {
            memcpy (e->clean, src->clean, (size_t) p->nvars * sizeof (U1));
        }
    }
    e->pc = src->pc;
    e->precise = src->precise;
    e->esc = src->esc;
    if (src->stack_n > 0)
    {
        for (k = 0; k < src->stack_n; k++)
        {
            if (sv_stack_push (e, src->stack[k]) == 0)
            {
                sv_stack_clear (e);
                e->precise = 0;
                break;
            }
        }
    }
    return (e);
}

static void sv_list_add (struct sv_ctx *c, struct sv_list *l, struct sv_env *e)
{
    if (e == NULL)
    {
        return;
    }
    if (l->n >= l->cap)
    {
        S2 nc = l->cap == 0 ? 8 : l->cap * 2;
        struct sv_env **ne;

        if (nc > SV_MAX_LIST)
        {
            nc = SV_MAX_LIST;
        }
        if (nc <= l->cap)
        {
            c->truncated = 1;
            return;
        }
        ne = (struct sv_env **) realloc (l->e, (size_t) nc * sizeof (struct sv_env *));
        if (ne == NULL)
        {
            c->truncated = 1;
            return;
        }
        l->e = ne;
        l->cap = nc;
    }
    l->e[l->n] = e;
    l->n++;
}

static void sv_env_havoc_all (struct sv_ctx *c, struct sv_part *p,
                              struct sv_env *e, U1 set_imprecise)
{
    S2 i;

    for (i = 0; i < p->nvars; i++)
    {
        if (p->vars[i].modeled == 1 && p->vars[i].is_const == 0)
        {
            e->v[i] = sv_fresh_var (c, p, e, i);
            if (e->clean != NULL)
            {
                e->clean[i] = 0;
            }
        }
    }
    /* An opaque call may consume or push arbitrary stack slots. */
    sv_stack_clear (e);
    if (set_imprecise == 1)
    {
        e->precise = 0;
    }
}

/* intr0 opcodes that provably never write a program variable: the print and
 * delay family and exit. Verified against the VM intr0 dispatch table in
 * vm/main.c: cases 4 (print_i), 5 (print_d), 6 (print_s), 7 (print_n),
 * 8 (detime/usleep), 14 (show_st_p), 20 (printf_i), 21 (printf_d),
 * 22 (print_16), 23 (print_32), 27 (debug) and 255 (exit) only read
 * registers and print; none assigns to a regi/regd slot. Keeping these
 * side-effect free is what lets loop unrolling survive a print inside the
 * loop body - otherwise every print kills the precision and hides
 * out-of-bounds accesses in the later iterations. All other intrinsics
 * (input, timers, machine info, thread ops, JIT, ...) may write, so they
 * still havoc the environment. */
static U1 sv_intr0_no_write (S2 op)
{
    switch (op)
    {
        case 4:
        case 5:
        case 6:
        case 7:
        case 8:
        case 14:
        case 20:
        case 21:
        case 22:
        case 23:
        case 26:
        case 27:
        case 28:
        case 29:
        case 30:
        case 255:
            return (1);
        default:
            return (0);
    }
}

/* Effect classes of the intr1 opcodes. intr1 carries the vcpu scheduling,
 * mutex and thread-local data window intrinsics, and most of them write at
 * most one operand slot. Verified against the intr1 dispatch table in
 * vm/main-scheduler.c (the l1vms VM that implements the vcpu intrinsics):
 *   SV_I1_NOWRITE  provably never assigns to a regi/regd slot: 6
 *                  (globallock), 7 (globalunlock), 8 (data_local_alloc -
 *                  fills the thread-local copy; variables still read the
 *                  global window until 9 switches it), 16 (set exit
 *                  request), 20 (stop vcpu), 23 (scheduler_max)
 *   SV_I1_TARGET   assigns to exactly one operand variable: 4 (get_cpu),
 *                  5 (free_cpus), 17 (check exit request), 19 (vcpu_RUN -
 *                  the second operand, the vcpu number variable), 22
 *                  (vcpu_JOIN)
 *   SV_I1_ESCAPE   stops the current vcpu, no later instruction of this
 *                  part runs: 21 (vcpu_EXIT), 255 (thread exit)
 * Everything else (the data window switches 9/10, cpu spawn, bytecode
 * reload, unknown opcodes, ...) may change the meaning or the value of
 * arbitrary variables and still havocs the environment. */
#define SV_I1_HAVOC   0
#define SV_I1_NOWRITE 1
#define SV_I1_TARGET  2
#define SV_I1_ESCAPE  3

static U1 sv_intr1_kind (S2 op)
{
    switch (op)
    {
        case 4:
        case 5:
        case 17:
        case 19:
        case 22:
            return (SV_I1_TARGET);
        case 6:
        case 7:
        case 8:
        case 16:
        case 20:
        case 23:
            return (SV_I1_NOWRITE);
        case 21:
        case 255:
            return (SV_I1_ESCAPE);
        default:
            return (SV_I1_HAVOC);
    }
}

/* Operand position of the single variable written by a SV_I1_TARGET opcode:
 * vcpu_RUN (19) writes its second operand (the vcpu number variable), all
 * other targeted opcodes write their first operand. */
static S2 sv_intr1_target_idx (S2 op)
{
    return (op == 19 ? 3 : 2);
}

/* Havoc the single variable an intr1 writes and keep every other modeled
 * variable precise. The intr1 does not touch the value stack, so the
 * symbolic stack survives too. When the target operand is not a modeled
 * variable of this part (a constant, a foreign name, a bare slot), the
 * written location is unknown and the environment havocs fully to stay
 * sound. */
static void sv_env_havoc_target (struct sv_ctx *c, struct sv_part *p,
                                 struct sv_env *e, U1 *name)
{
    S2 vi = sv_find_var (p, name);

    if (vi < 0)
    {
        sv_env_havoc_all (c, p, e, 1);
        return;
    }
    if (p->vars[vi].modeled == 1 && p->vars[vi].is_const == 0)
    {
        /* sv_fresh_var taints the variable: it clears the clean flag */
        e->v[vi] = sv_fresh_var (c, p, e, vi);
    }
}

/* ------------------------------------------------------------------------- */
/* expressions                                                               */
/* ------------------------------------------------------------------------- */

static struct sv_val sv_val_exact (struct sv_val v, U1 clean)
{
    v.clean = (U1) (v.ok == 1 && clean == 1);
    return (v);
}

static struct sv_val sv_val_unknown (void)
{
    struct sv_val v;

    v.ast = NULL;
    v.is_bool = 0;
    v.is_fp = 0;
    v.ok = 0;
    v.clean = 0;
    return (v);
}

static struct sv_val sv_val_bv (Z3_ast a)
{
    struct sv_val v;

    v.ast = a;
    v.is_bool = 0;
    v.is_fp = 0;
    v.ok = (U1) (a != NULL);
    v.clean = 0;
    return (v);
}

static struct sv_val sv_val_bool (Z3_ast a)
{
    struct sv_val v;

    v.ast = a;
    v.is_bool = 1;
    v.is_fp = 0;
    v.ok = (U1) (a != NULL);
    v.clean = 0;
    return (v);
}

static struct sv_val sv_val_fp (Z3_ast a)
{
    struct sv_val v;

    v.ast = a;
    v.is_bool = 0;
    v.is_fp = 1;
    v.ok = (U1) (a != NULL);
    v.clean = 0;
    return (v);
}

static const char *sv_op_base (U1 *tok)
{
    S2 len;

    len = (S2) strlen ((const char *) tok);
    if (len >= 2 && is_operator_suffix (tok[len - 1]) == 1)
    {
        static char buf[8];

        /* typed operators such as +i, <=i or ==b carry a type suffix */
        if (len - 1 < (S2) sizeof (buf))
        {
            memcpy (buf, tok, (size_t) (len - 1));
            buf[len - 1] = '\0';
            return (buf);
        }
    }
    return ((const char *) tok);
}

static U1 sv_is_operator (U1 *tok)
{
    const char *b = sv_op_base (tok);

    if (strcmp (b, "+") == 0 || strcmp (b, "-") == 0 ||
        strcmp (b, "*") == 0 || strcmp (b, "/") == 0 ||
        strcmp (b, "%") == 0 || strcmp (b, "==") == 0 ||
        strcmp (b, "!=") == 0 || strcmp (b, "<") == 0 ||
        strcmp (b, "<=") == 0 || strcmp (b, ">") == 0 ||
        strcmp (b, ">=") == 0 || strcmp (b, "&") == 0 ||
        strcmp (b, "|") == 0 || strcmp (b, "&&") == 0 ||
        strcmp (b, "||") == 0)
    {
        return (1);
    }
    return (0);
}

static Z3_ast sv_lookup (struct sv_ctx *c, struct sv_part *p,
                         struct sv_env *e, U1 *name, U1 *precise, U1 *clean)
{
    S2 i = sv_find_var (p, name);

    *clean = 0;
    if (i < 0)
    {
        *precise = 0;
        return (sv_fresh (c, p, name));
    }
    if (p->vars[i].modeled == 0)
    {
        *precise = 0;
        return (sv_fresh (c, p, name));
    }
    if (e->v[i] == NULL)
    {
        e->v[i] = sv_fresh_var (c, p, e, i);
    }
    *clean = (e->clean != NULL) ? e->clean[i] : 0;
    return (e->v[i]);
}

static struct sv_val sv_eval (struct sv_ctx *c, struct sv_part *p,
                              struct sv_env *e, S2 nt,
                              U1 toks[][MAXSTRLEN + 1],
                              S2 start, S2 end);

static void sv_apply_group (struct sv_ctx *c, struct sv_part *p,
                            struct sv_env *e, S2 nt,
                            U1 toks[][MAXSTRLEN + 1],
                            S2 start, S2 end);

static struct sv_val sv_apply_bin (struct sv_ctx *c, struct sv_part *p,
                                   struct sv_env *e, const char *op,
                                   struct sv_val l, struct sv_val r)
{
    Z3_ast a;
    Z3_ast b;
    S8 forced = 0;
    U1 clean;

    (void) p;

    if (l.ok == 0 || r.ok == 0)
    {
        return (sv_val_unknown ());
    }
    clean = (U1) (l.clean == 1 && r.clean == 1);

    /* Floating-point dispatch: "double" operands use IEEE 754 fp64
     * semantics (rounding to nearest, ties to even). A division by zero
     * yields an infinity or a NaN and is therefore not a hard error.
     * Mixed fp/bv operations have no defined model here and degrade the
     * path to imprecise instead of guessing a conversion. */
    if (l.is_fp == 1 || r.is_fp == 1)
    {
        if (l.is_fp == 0 || r.is_fp == 0)
        {
            e->precise = 0;
            return (sv_val_unknown ());
        }
        if (strcmp (op, "+") == 0)
            return (sv_val_exact (sv_val_fp (Z3_mk_fpa_add (c->z3, c->rne, l.ast, r.ast)), clean));
        if (strcmp (op, "-") == 0)
            return (sv_val_exact (sv_val_fp (Z3_mk_fpa_sub (c->z3, c->rne, l.ast, r.ast)), clean));
        if (strcmp (op, "*") == 0)
            return (sv_val_exact (sv_val_fp (Z3_mk_fpa_mul (c->z3, c->rne, l.ast, r.ast)), clean));
        if (strcmp (op, "/") == 0)
            return (sv_val_exact (sv_val_fp (Z3_mk_fpa_div (c->z3, c->rne, l.ast, r.ast)), clean));
        if (strcmp (op, "==") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_fpa_eq (c->z3, l.ast, r.ast)), clean));
        if (strcmp (op, "!=") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_not (c->z3, Z3_mk_fpa_eq (c->z3, l.ast, r.ast))), clean));
        if (strcmp (op, "<") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_fpa_lt (c->z3, l.ast, r.ast)), clean));
        if (strcmp (op, "<=") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_fpa_leq (c->z3, l.ast, r.ast)), clean));
        if (strcmp (op, ">") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_fpa_gt (c->z3, l.ast, r.ast)), clean));
        if (strcmp (op, ">=") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_fpa_geq (c->z3, l.ast, r.ast)), clean));
        e->precise = 0;
        return (sv_val_unknown ());
    }

    /* A check is based only on values whose model is exact for all real
     * executions reaching this point. Opaque calls and unconstrained stack
     * pops taint their results (clean = 0), so checks on those values stay
     * silent instead of reporting spurious counterexamples. */
    forced = (clean == 1);

    if (strcmp (op, "==") == 0 || strcmp (op, "!=") == 0 ||
        strcmp (op, "<") == 0 || strcmp (op, "<=") == 0 ||
        strcmp (op, ">") == 0 || strcmp (op, ">=") == 0)
    {
        if (l.is_bool == 1 && r.is_bool == 1)
        {
            if (strcmp (op, "==") == 0)
                return (sv_val_bool (Z3_mk_iff (c->z3, l.ast, r.ast)));
            if (strcmp (op, "!=") == 0)
                return (sv_val_bool (Z3_mk_xor (c->z3, l.ast, r.ast)));
        }
        a = sv_to_bv (c, l);
        b = sv_to_bv (c, r);
        if (a == NULL || b == NULL)
        {
            return (sv_val_unknown ());
        }
        if (strcmp (op, "==") == 0) return (sv_val_exact (sv_val_bool (Z3_mk_eq (c->z3, a, b)), clean));
        if (strcmp (op, "!=") == 0) return (sv_val_exact (sv_val_bool (Z3_mk_not (c->z3, Z3_mk_eq (c->z3, a, b))), clean));
        if (strcmp (op, "<") == 0) return (sv_val_exact (sv_val_bool (Z3_mk_bvslt (c->z3, a, b)), clean));
        if (strcmp (op, "<=") == 0) return (sv_val_exact (sv_val_bool (Z3_mk_bvsle (c->z3, a, b)), clean));
        if (strcmp (op, ">") == 0) return (sv_val_exact (sv_val_bool (Z3_mk_bvsgt (c->z3, a, b)), clean));
        return (sv_val_exact (sv_val_bool (Z3_mk_bvsge (c->z3, a, b)), clean));
    }

    if (strcmp (op, "&&") == 0 || strcmp (op, "||") == 0)
    {
        a = sv_to_bool (c, l);
        b = sv_to_bool (c, r);
        if (a == NULL || b == NULL)
        {
            return (sv_val_unknown ());
        }
        if (strcmp (op, "&&") == 0)
            return (sv_val_exact (sv_val_bool (Z3_mk_and (c->z3, 2, (Z3_ast[]) { a, b })), clean));
        return (sv_val_exact (sv_val_bool (Z3_mk_or (c->z3, 2, (Z3_ast[]) { a, b })), clean));
    }

    a = sv_to_bv (c, l);
    b = sv_to_bv (c, r);
    if (a == NULL || b == NULL)
    {
        return (sv_val_unknown ());
    }

    if (strcmp (op, "+") == 0) return (sv_val_exact (sv_val_bv (Z3_mk_bvadd (c->z3, a, b)), clean));
    if (strcmp (op, "-") == 0) return (sv_val_exact (sv_val_bv (Z3_mk_bvsub (c->z3, a, b)), clean));
    if (strcmp (op, "*") == 0) return (sv_val_exact (sv_val_bv (Z3_mk_bvmul (c->z3, a, b)), clean));
    if (strcmp (op, "&") == 0) return (sv_val_exact (sv_val_bv (Z3_mk_bvand (c->z3, a, b)), clean));
    if (strcmp (op, "|") == 0) return (sv_val_exact (sv_val_bv (Z3_mk_bvor (c->z3, a, b)), clean));

    if (strcmp (op, "/") == 0 || strcmp (op, "%") == 0)
    {
        if (forced == 1)
        {
            /* A divisor which is zero on every feasible path is a real bug.
             * The interval analysis only knows local ranges, the solver
             * knows the path constraints. The result is only modeled while
             * the divisor is provably nonzero. */
            Z3_ast zero = Z3_mk_eq (c->z3, b, sv_num (c, 0));
            Z3_ast nz = Z3_mk_not (c->z3, zero);
            S2 sat_nz = sv_check (c, e->pc, nz);

            if (sat_nz == 0)
            {
                U1 msg[128];
                struct lv_trace_step steps[LV_VC_TRACE_MAX];
                S2 nsteps = 0;

                snprintf ((char *) msg, sizeof (msg),
                          "%s by zero on every feasible path!",
                          strcmp (op, "%") == 0 ? "modulo" : "division");
                if (linter_bmc_cfg.trace == 1 || linter_bmc_cfg.sarif == 1)
                {
                    nsteps = sv_struct_trace (c, p, e, steps,
                                              LV_VC_TRACE_MAX);
                }
                sv_report_steps (c, LV_VC_DIV0, LV_REASON_SOLVER,
                                 strcmp (op, "%") == 0 ? "mod0" : "div0",
                                 (const char *) msg, steps, nsteps);
                e->precise = 0;
            }
            else
            {
                U1 safe = (U1) (sat_nz == 1 && sv_check (c, e->pc, zero) == 0);

                if (safe == 1)
                {
                    /* INT64_MIN / -1 and INT64_MIN % -1 overflow in C and
                     * L1VM, so the result is not defined either. */
                    Z3_ast ov = Z3_mk_and (c->z3, 2, (Z3_ast[]) {
                        Z3_mk_eq (c->z3, a, sv_num (c, LLONG_MIN)),
                        Z3_mk_eq (c->z3, b, sv_num (c, -1)) });
                    if (sv_check (c, e->pc, ov) != 0)
                    {
                        safe = 0;
                    }
                }
                if (safe == 0)
                {
                    /* A zero divisor or an overflowing division is possible
                     * or unknown, so the value is undefined. */
                    e->precise = 0;
                }
            }
        }
        if (strcmp (op, "/") == 0) return (sv_val_exact (sv_val_bv (Z3_mk_bvsdiv (c->z3, a, b)), clean));
        return (sv_val_exact (sv_val_bv (Z3_mk_bvsrem (c->z3, a, b)), clean));
    }

    if (strcmp (op, "<|") == 0 || strcmp (op, ">|") == 0)
    {
        if (forced == 1)
        {
            Z3_ast lo = Z3_mk_bvsge (c->z3, b, sv_num (c, 0));
            Z3_ast hi = Z3_mk_bvsle (c->z3, b, sv_num (c, 63));
            Z3_ast in_range = Z3_mk_and (c->z3, 2, (Z3_ast[]) { lo, hi });
            S2 sat_ok = sv_check (c, e->pc, in_range);

            if (sat_ok == 0)
            {
                struct lv_trace_step steps[LV_VC_TRACE_MAX];
                S2 nsteps = 0;

                if (linter_bmc_cfg.trace == 1 || linter_bmc_cfg.sarif == 1)
                {
                    nsteps = sv_struct_trace (c, p, e, steps,
                                              LV_VC_TRACE_MAX);
                }
                sv_report_steps (c, LV_VC_SHIFT, LV_REASON_SOLVER, "shift",
                                 "shift amount is outside [0, 63] on every feasible path!",
                                 steps, nsteps);
                e->precise = 0;
            }
            else if (sat_ok != 1 ||
                     sv_check (c, e->pc, Z3_mk_not (c->z3, in_range)) != 0)
            {
                /* An out-of-range shift is possible or unknown, so the
                 * shifted value is undefined. */
                e->precise = 0;
            }
        }
        if (strcmp (op, "<|") == 0)
            return (sv_val_exact (sv_val_bv (Z3_mk_bvshl (c->z3, a, b)), clean));
        return (sv_val_exact (sv_val_bv (Z3_mk_bvashr (c->z3, a, b)), clean));
    }

    return (sv_val_unknown ());
}

static struct sv_val sv_eval (struct sv_ctx *c, struct sv_part *p,
                              struct sv_env *e, S2 nt,
                              U1 toks[][MAXSTRLEN + 1],
                              S2 start, S2 end)
{
    S2 i;
    S2 op_at = -1;
    S2 op_width = 1;
    S2 r_start;
    S2 r_end;
    S2 depth;
    U1 op_buf[8];
    const char *op;
    struct sv_val l;
    struct sv_val r;

    if (start < 0 || end < 0 || start > end || end >= nt)
    {
        return (sv_val_unknown ());
    }

    /* strip exactly one enclosing group */
    if (sv_is (toks[start], "(") == 1)
    {
        S2 close = find_close_paren (nt, toks, start);
        if (close == end)
        {
            return (sv_eval (c, p, e, nt, toks, start + 1, end - 1));
        }
    }

    /* scan for the last top level operator */
    depth = 0;
    for (i = start; i <= end; i++)
    {
        if (sv_is (toks[i], "(") == 1)
        {
            S2 close = find_close_paren (nt, toks, i);
            if (close < 0 || close > end)
            {
                return (sv_val_unknown ());
            }
            i = close;
            continue;
        }
        if (sv_is (toks[i], "[") == 1)
        {
            /* array subscript: unmodeled */
            return (sv_val_unknown ());
        }
        if (i + 1 <= end && sv_is (toks[i], "<") == 1 &&
            sv_is (toks[i + 1], "|") == 1)
        {
            op_at = i;
            op_width = 2;
            i++;
            continue;
        }
        if (i + 1 <= end && sv_is (toks[i], ">") == 1 &&
            sv_is (toks[i + 1], "|") == 1)
        {
            op_at = i;
            op_width = 2;
            i++;
            continue;
        }
        if (sv_is_operator (toks[i]) == 1)
        {
            op_at = i;
            op_width = 1;
        }
    }
    (void) depth;

    if (op_at < 0)
    {
        if (start == end)
        {
            if (is_number_token (toks[start]) == 1)
            {
                char *endptr = NULL;
                long long v;

                v = strtoll ((const char *) toks[start], &endptr, 10);
                if (endptr != NULL && *endptr == '\0')
                {
                    return (sv_val_exact (sv_val_bv (sv_num (c, (S8) v)), 1));
                }
                return (sv_val_unknown ());
            }
            if (is_float_token (toks[start]) == 1)
            {
                char *endptr = NULL;
                double d;

                d = strtod ((const char *) toks[start], &endptr);
                if (endptr != NULL && *endptr == '\0')
                {
                    return (sv_val_exact (sv_val_fp (Z3_mk_fpa_numeral_double
                                        (c->z3, d, c->fp64)), 1));
                }
                return (sv_val_unknown ());
            }
            if (is_ident_start (toks[start][0]) == 1)
            {
                U1 keep = e->precise;
                U1 clean = 0;
                Z3_ast a;

                if (sv_find_var (p, toks[start]) < 0 &&
                    sv_is (toks[start], "true") == 1)
                {
                    /* bool keyword: the compiler only accepts true/false
                     * as the value of a boolean variable. */
                    return (sv_val_exact (sv_val_bv (sv_num (c, 1)), 1));
                }
                if (sv_find_var (p, toks[start]) < 0 &&
                    sv_is (toks[start], "false") == 1)
                {
                    return (sv_val_exact (sv_val_bv (sv_num (c, 0)), 1));
                }
                a = sv_lookup (c, p, e, toks[start], &e->precise, &clean);

                if (keep == 1 && e->precise == 0)
                {
                    /* reading an unmodeled value does not make the path
                     * wrong, but no proof may be based on it. */
                }
                {
                    S2 vi = sv_find_var (p, toks[start]);

                    if (vi >= 0 && p->vars[vi].type == DOUBLEFLOAT)
                    {
                        return (sv_val_exact (sv_val_fp (a), clean));
                    }
                }
                return (sv_val_exact (sv_val_bv (a), clean));
            }
        }
        return (sv_val_unknown ());
    }

    if (op_width == 2)
    {
        op = sv_is (toks[op_at], "<") == 1 ? "<|" : ">|";
    }
    else
    {
        op = sv_op_base (toks[op_at]);
    }
    strncpy ((char *) op_buf, op, sizeof (op_buf) - 1);
    op_buf[sizeof (op_buf) - 1] = '\0';
    op = (const char *) op_buf;

    if (op_at + op_width - 1 == end)
    {
        /* postfix: left right op */
        r_end = op_at - 1;
        if (r_end < start)
        {
            return (sv_val_unknown ());
        }
        if (sv_is (toks[r_end], ")") == 1)
        {
            r_start = find_open_paren (nt, toks, r_end);
            if (r_start < 0)
            {
                return (sv_val_unknown ());
            }
        }
        else
        {
            r_start = r_end;
        }
        if (r_start <= start)
        {
            return (sv_val_unknown ());
        }
        l = sv_eval (c, p, e, nt, toks, start, r_start - 1);
        r = sv_eval (c, p, e, nt, toks, r_start, r_end);
    }
    else if (op_at > start && op_at + op_width - 1 < end)
    {
        /* infix: left op right */
        l = sv_eval (c, p, e, nt, toks, start, op_at - 1);
        r = sv_eval (c, p, e, nt, toks, op_at + op_width, end);
    }
    else
    {
        return (sv_val_unknown ());
    }

    return (sv_apply_bin (c, p, e, op, l, r));
}

/* find the condition token range of an "(EXPR if)" style line. The actual
 * condition may be a comparison group or a variable which was filled by an
 * assignment group earlier on the same line, for example
 *
 *   (((x y <) f =) f if)
 */
static struct sv_val sv_line_condition (struct sv_ctx *c, struct sv_part *p,
                                        struct sv_env *e, S2 nt,
                                        U1 toks[][MAXSTRLEN + 1],
                                        const char *marker)
{
    S2 m = -1;
    S2 i;

    for (i = 0; i < nt; i++)
    {
        if (sv_is (toks[i], marker) == 1)
        {
            m = i;
        }
    }
    if (m <= 0 && strcmp (marker, "if") == 0)
    {
        for (i = 0; i < nt; i++)
        {
            if (sv_is (toks[i], "if+") == 1)
            {
                m = i;
            }
        }
    }
    if (m <= 0 && strcmp (marker, "while") == 0)
    {
        /* a bare (while) belongs to a do-loop without condition */
    }
    if (m <= 0)
    {
        e->precise = 0;
        return (sv_val_unknown ());
    }

    if (strcmp (marker, "jmpi") == 0)
    {
        /* "(f :label jmpi)" — the condition operand is the first token
         * after the opening paren; the token before "jmpi" is the label
         * name, not a variable.  Anything else stays unmodelled. */
        if (nt >= 3 && sv_is (toks[0], "(") == 1 &&
            is_ident_start (toks[1][0]) == 1 &&
            token_is_keyword (toks[1]) == 0 &&
            sv_is (toks[2], ":") == 1)
        {
            U1 clean = 0;
            Z3_ast a = sv_lookup (c, p, e, toks[1], &e->precise, &clean);

            if (a == NULL)
            {
                return (sv_val_unknown ());
            }
            return (sv_val_exact (sv_val_bv (a), clean));
        }
        e->precise = 0;
        return (sv_val_unknown ());
    }

    if (sv_is (toks[m - 1], ")") == 1)
    {
        S2 open = find_open_paren (nt, toks, m - 1);

        if (open >= 0)
        {
            return (sv_eval (c, p, e, nt, toks, open, m - 1));
        }
    }
    else if (is_ident_start (toks[m - 1][0]) == 1)
    {
        /* an assignment group may be written before the condition variable */
        if (m >= 3 && sv_is (toks[m - 2], ")") == 1)
        {
            S2 open = find_open_paren (nt, toks, m - 2);

            if (open >= 0)
            {
                sv_apply_group (c, p, e, nt, toks, open, m - 2);
            }
        }
        {
            U1 keep = e->precise;
            U1 clean = 0;
            Z3_ast a = sv_lookup (c, p, e, toks[m - 1], &e->precise, &clean);
            (void) keep;
            if (a == NULL)
            {
                return (sv_val_unknown ());
            }
            return (sv_val_exact (sv_val_bv (a), clean));
        }
    }

    return (sv_eval (c, p, e, nt, toks, m - 1, m - 1));
}

/* ------------------------------------------------------------------------- */
/* statements                                                                */
/* ------------------------------------------------------------------------- */

static const char *vc_status_name (U1 status)
{
    if (status == LV_VC_PASS) return ("PASS");
    if (status == LV_VC_FAIL) return ("FAIL");
    if (status == LV_VC_UNKNOWN) return ("UNKNOWN");
    return ("SUPPRESSED");
}

/* FAIL dominates UNKNOWN, which dominates PASS. */
static U1 vc_rank (U1 status)
{
    if (status == LV_VC_PASS) return (1);
    if (status == LV_VC_UNKNOWN) return (2);
    if (status == LV_VC_FAIL) return (3);
    return (0);
}

static U1 vc_rule_for_kind (U1 kind)
{
    switch (kind)
    {
        case LV_VC_DIVERGENCE:   return (LINTER_RULE_UNREACHABLE);
        case LV_VC_DEAD_BRANCH:  return (LINTER_RULE_DEAD_BRANCH);
        case LV_VC_DEAD_LOOP:    return (LINTER_RULE_DEAD_BRANCH);
        case LV_VC_ASSERT:       return (LINTER_RULE_ASSERTION);
        case LV_VC_ASSUME:       return (LINTER_RULE_PRECONDITION);
        case LV_VC_DIV0:         return (LINTER_RULE_DIV_ZERO);
        case LV_VC_SHIFT:        return (LINTER_RULE_SHIFT);
        case LV_VC_UNWIND:       return (LINTER_RULE_UNWIND);
        case LV_VC_BOUNDS:       return (LINTER_RULE_BOUNDS);
        case LV_VC_ALIGN:        return (LINTER_RULE_BOUNDS);
        case LV_VC_CONST_WRITE:  return (LINTER_RULE_CONST_WRITE);
        case LV_VC_ADDR_OVF:     return (LINTER_RULE_ADDRESS);
        case LV_VC_STACK:        return (LINTER_RULE_STACK);
        case LV_VC_PRE:          return (LINTER_RULE_PRECONDITION);
        case LV_VC_POST:         return (LINTER_RULE_POSTCONDITION);
        case LV_VC_CONTRACT:     return (LINTER_RULE_PRECONDITION);
        case LV_VC_RACE:         return (LINTER_RULE_DATA_RACE);
        default:                 return (LINTER_RULE_OTHER);
    }
}

/* Record a verification result. UNKNOWN always downgrades to low confidence
 * with reason "unmodelled"; proved results keep the caller's proof source
 * (z3-proof vs structural rule) at high confidence. */
static void vc_set_result (struct lv_vc *vc, U1 status, U1 reason)
{
    vc->status = status;
    if (status == LV_VC_UNKNOWN)
    {
        vc->confidence = LV_CONF_LOW;
        vc->reason = LV_REASON_UNMODELLED;
    }
    else
    {
        vc->confidence = LV_CONF_HIGH;
        vc->reason = reason;
    }
}

static const char *vc_rule_id (const struct lv_vc *vc)
{
    U1 rule = vc->rule;

    if (rule == 0 || rule >= linter_rule_count)
    {
        rule = vc_rule_for_kind (vc->kind);
    }
    return ((const char *) linter_rules[rule].id);
}

static S2 vc_find (const char *name)
{
    S2 i;

    for (i = 0; i < lv_vc_count; i++)
    {
        if (strcmp ((const char *) lv_vcs[i].name, name) == 0)
        {
            return (i);
        }
    }
    return (-1);
}

/* Count and print the final status of one VC. Every report names the source
 * file and line, as required for CI log parsing. */
static void vc_publish (struct lv_vc *vc)
{
    S2 i;

    if (vc->status == LV_VC_PASS) linter_bmc_vc_pass++;
    else if (vc->status == LV_VC_FAIL)
    {
        linter_bmc_vc_fail++;
        linter_warnings++;
        printf ("linter error: solver: %s\n", vc->msg);
        printf ("file: '%s' line: %d\n",
                vc->source_file == NULL ? "" : (const char *) vc->source_file,
                (int) vc->line);
        if (vc->source_text != NULL)
        {
            printf (" > %s\n", vc->source_text);
        }
    }
    else if (vc->status == LV_VC_UNKNOWN)
    {
        linter_bmc_vc_unknown++;
        if (linter_bmc_cfg.bmc == 1)
        {
            printf ("bmc: [%s] UNKNOWN: %s\n", vc->name, vc->msg);
            printf ("file: '%s' line: %d\n",
                    vc->source_file == NULL ? "" : (const char *) vc->source_file,
                    (int) vc->line);
        }
    }

    if (linter_bmc_cfg.trace == 1 &&
        (vc->status == LV_VC_FAIL ||
         (vc->status == LV_VC_UNKNOWN && vc->nsteps > 0)))
    {
        printf ("bmc: counterexample for %s\n", vc->name);
        printf ("file: '%s' line: %d\n",
                vc->source_file == NULL ? "" : (const char *) vc->source_file,
                (int) vc->line);
        for (i = 0; i < vc->nsteps; i++)
        {
            printf ("    %s\n", vc->steps[i].text);
        }
    }
}

/* Register a named verification condition. FAIL keeps the original linter
 * diagnostic format so the existing regression tests stay byte-identical. */
static void vc_add (struct sv_ctx *c, U1 kind, U1 reason, const char *name,
                    S2 line, S2 unroll, U1 status, const char *msg,
                    struct lv_trace_step *steps, S2 nsteps)
{
    struct lv_vc *vc;
    S2 found;
    S2 i;

    if (name == NULL)
    {
        return;
    }
    found = vc_find (name);
    if (found >= 0)
    {
        vc = &lv_vcs[found];
        if (vc_rank (status) <= vc_rank (vc->status))
        {
            return;
        }
        /* Replace a weaker result with a stronger one. */
        if (vc->status == LV_VC_PASS) linter_bmc_vc_pass--;
        else if (vc->status == LV_VC_UNKNOWN) linter_bmc_vc_unknown--;
        else if (vc->status == LV_VC_FAIL) linter_bmc_vc_fail--;
        vc_set_result (vc, status, reason);
        vc->source_file = (const U1 *) sv_current_file (c);
        vc->source_text = c->cur_text;
        vc_publish (vc);
        return;
    }
    if (lv_vc_count >= L1VM_BMC_VC_MAX)
    {
        c->truncated = 1;
        return;
    }
    vc = &lv_vcs[lv_vc_count++];

    snprintf ((char *) vc->name, LV_VC_NAME_MAX, "%.159s", name);
    vc->name[LV_VC_NAME_MAX - 1] = 0;
    snprintf ((char *) vc->msg, LV_VC_MSG_MAX, "%s", msg == NULL ? "" : msg);
    vc->msg[LV_VC_MSG_MAX - 1] = 0;
    snprintf ((char *) vc->func, MAXSTRLEN + 1, "%s", c->cur_func);
    vc->func[MAXSTRLEN] = 0;
    vc->kind = kind;
    vc_set_result (vc, status, reason);
    vc->rule = vc_rule_for_kind (kind);
    vc->line = line;
    vc->unroll = unroll;
    vc->source_file = (const U1 *) sv_current_file (c);
    vc->source_text = c->cur_text;

    if (steps != NULL)
    {
        for (i = 0; i < nsteps && i < LV_VC_TRACE_MAX; i++)
        {
            memcpy (vc->steps[i].text, steps[i].text, LV_VC_TRACE_TEXT);
        }
        vc->nsteps = (S2) ((nsteps < LV_VC_TRACE_MAX) ? nsteps : LV_VC_TRACE_MAX);
    }

    linter_bmc_vc_total++;
    vc_publish (vc);
}

/* Turn plain interval/logic diagnostics into named VCs without printing them
 * a second time. The interval pass already counted them in linter_warnings. */
static void vc_add_plain_diags (void)
{
    S2 i;

    for (i = 0; i < linter_diag_count; i++)
    {
        const struct linter_diag *d = &linter_diags[i];
        U1 rule = d->rule;
        U1 short_name[32];
        U1 base[LV_VC_NAME_MAX];
        U1 name[LV_VC_NAME_MAX];
        struct lv_vc *vc;
        S2 n;

        if (rule == 0 || rule >= linter_rule_count)
        {
            rule = LINTER_RULE_OTHER;
        }
        {
            const char *s = (const char *) linter_rules[rule].name;
            size_t j = 0;

            while (*s != '\0' && j + 1 < sizeof (short_name))
            {
                U1 ch = (U1) *s++;
                if (ch >= 'A' && ch <= 'Z') ch = (U1) (ch + 32);
                short_name[j++] = ch;
            }
            short_name[j] = 0;
        }
        snprintf ((char *) base, sizeof (base), "linter.%s.%d",
                  (const char *) short_name, (int) d->line);
        base[LV_VC_NAME_MAX - 1] = 0;
        snprintf ((char *) name, sizeof (name), "%s", (const char *) base);
        name[LV_VC_NAME_MAX - 1] = 0;
        for (n = 2; vc_find ((const char *) name) >= 0 && n < 1000; n++)
        {
            int base_len = (int) strlen ((const char *) base);
            int room = LV_VC_NAME_MAX - 1 - 8;

            if (room < 0) room = 0;
            if (base_len > room) base_len = room;
            snprintf ((char *) name, sizeof (name), "%.*s#%d",
                      base_len, (const char *) base, (int) n);
            name[LV_VC_NAME_MAX - 1] = 0;
        }

        if (lv_vc_count >= L1VM_BMC_VC_MAX)
        {
            return;
        }
        vc = &lv_vcs[lv_vc_count++];
        memset (vc, 0, sizeof (*vc));
        snprintf ((char *) vc->name, LV_VC_NAME_MAX, "%.159s",
                  (const char *) name);
        vc->name[LV_VC_NAME_MAX - 1] = 0;
        snprintf ((char *) vc->msg, LV_VC_MSG_MAX, "%s", (const char *) d->msg);
        vc->msg[LV_VC_MSG_MAX - 1] = 0;
        vc->func[0] = 0;
        vc->kind = 0;
        vc->status = LV_VC_FAIL;
        vc->rule = rule;
        vc->confidence = d->confidence;
        vc->reason = d->reason;
        vc->line = (S2) d->line;
        vc->unroll = -1;
        vc->source_file = d->file;
        vc->source_text = NULL;

        linter_bmc_vc_total++;
        linter_bmc_vc_fail++;
    }
}

static void vc_trace_capture (struct sv_ctx *c, Z3_model m,
                              struct lv_trace_step *steps, S2 *nsteps)
{
    S2 k;
    const char *num;
    U1 numbuf[48];

    if (m == NULL || c->vc_part == NULL || c->vc_env == NULL)
    {
        return;
    }
    for (k = 0; k < c->vc_part->nvars && *nsteps < LV_VC_TRACE_MAX; k++)
    {
        Z3_ast val = NULL;
        Z3_ast expr = c->vc_env->v[k];
        U1 fp_var = (U1) (c->vc_part->vars[k].type == DOUBLEFLOAT);

        if (c->vc_part->vars[k].modeled == 0 || expr == NULL)
        {
            continue;
        }
        if (fp_var == 1)
        {
            /* fp values render through their exact real image. */
            expr = Z3_mk_fpa_to_real (c->z3, expr);
        }
        if (Z3_model_eval (c->z3, m, expr, 1, &val) != Z3_L_TRUE)
        {
            continue;
        }
        num = Z3_get_numeral_string (c->z3, val);
        if (num != NULL)
        {
            if (fp_var == 1)
            {
                /* A real numeral is "p" or "p/q"; show the nearest
                 * double for a readable counterexample step. */
                char *slash = (char *) strchr ((const char *) num, '/');

                if (slash != NULL)
                {
                    double np = strtod ((const char *) num, NULL);
                    double dp = strtod (slash + 1, NULL);

                    if (dp != 0)
                    {
                        snprintf ((char *) numbuf, sizeof (numbuf), "%g",
                                  np / dp);
                        num = (const char *) numbuf;
                    }
                }
                else
                {
                    snprintf ((char *) numbuf, sizeof (numbuf), "%g",
                              strtod ((const char *) num, NULL));
                    num = (const char *) numbuf;
                }
            }
            else
            {
                /* Every modelled L1VM scalar is a signed 64-bit word, so
                 * render bit patterns with the top bit set as negative
                 * numbers instead of huge unsigned decimals. */
                unsigned long long u = strtoull (num, NULL, 10);

                if ((u >> 63) != 0ULL)
                {
                    snprintf ((char *) numbuf, sizeof (numbuf), "%lld",
                              (long long) (u - (1ULL << 63)) -
                              9223372036854775807LL - 1);
                    num = (const char *) numbuf;
                }
            }
        }
        snprintf ((char *) steps[*nsteps].text, LV_VC_TRACE_TEXT,
                  "#%d %.32s.%.32s = %.48s (%.56s:%lld, unwind %d)", *nsteps,
                  c->cur_func, c->vc_part->vars[k].name,
                  num == NULL ? "?" : num, sv_current_file (c),
                  (long long) c->cur_line, (int) c->cur_unroll);
        steps[*nsteps].text[LV_VC_TRACE_TEXT - 1] = 0;
        (*nsteps)++;
    }
}

/* Capture a witness trace for a structural (sv_report) FAIL such as division
 * by zero or an out-of-range shift. The finding is already proved from the
 * path constraints, so this is a best-effort extra query that renders the
 * modelled variable assignments of one feasible path. It never sets
 * c->truncated: the FAIL does not depend on this query. Mirrors the vc_check
 * trace lifecycle (fresh solver per query, nothing released by hand -- see
 * the note there). Returns the number of steps written. */
static S2 sv_struct_trace (struct sv_ctx *c, struct sv_part *p,
                           struct sv_env *e, struct lv_trace_step *steps,
                           S2 max)
{
    Z3_solver ts;
    Z3_model model = NULL;
    S2 nsteps = 0;
    Z3_lbool r;
    struct sv_part *saved_part = c->vc_part;
    struct sv_env *saved_env = c->vc_env;

    if (c->queries >= SV_MAX_QUERIES || e == NULL || e->pc == NULL)
    {
        return 0;
    }
    c->queries++;
    c->vc_part = p;
    c->vc_env = e;
    ts = Z3_mk_solver (c->z3);
    Z3_solver_inc_ref (c->z3, ts);
    Z3_solver_assert (c->z3, ts, e->pc);
    r = Z3_solver_check (c->z3, ts);
    if (r == Z3_L_TRUE)
    {
        model = Z3_solver_get_model (c->z3, ts);
        vc_trace_capture (c, model, steps, &nsteps);
    }
    Z3_solver_dec_ref (c->z3, ts);
    c->vc_part = saved_part;
    c->vc_env = saved_env;
    if (nsteps > max)
    {
        nsteps = max;
    }
    return nsteps;
}

/* Check "prop must hold under pc". SAT means a counterexample exists.
 * p/e describe the part and environment the query belongs to; they are
 * published to c->vc_part/c->vc_env so trace capture can read the
 * modelled variables, and restored afterwards. Returns the recorded VC
 * status (LV_VC_PASS, LV_VC_FAIL or LV_VC_UNKNOWN). */
static U1 vc_check (struct sv_ctx *c, struct sv_part *p, struct sv_env *e,
                    U1 kind, const char *short_name,
                    S2 line, Z3_ast pc, Z3_ast prop, const char *msg)
{
    struct lv_trace_step steps[LV_VC_TRACE_MAX];
    U1 name[LV_VC_NAME_MAX];
    Z3_model model = NULL;
    S2 nsteps = 0;
    S2 sat;
    U1 status;
    struct sv_part *saved_part = c->vc_part;
    struct sv_env *saved_env = c->vc_env;

    c->vc_part = p;
    c->vc_env = e;

    if (linter_bmc_cfg.trace == 1)
    {
        Z3_lbool r;

        if (c->queries >= SV_MAX_QUERIES)
        {
            c->truncated = 1;
            sat = -1;
        }
        else
        {
            Z3_solver ts;

            c->queries++;
            /* Trace queries run on a dedicated solver per query. Z3 solver
             * (and model) objects are reference-counted by the caller in this
             * API: without inc_ref a solver can be freed by Z3's internal
             * bookkeeping while still in use, which corrupts other live
             * solvers (segfault on the next push/check). Keep an explicit
             * ref for the lifetime of this local solver. */
            ts = Z3_mk_solver (c->z3);
            Z3_solver_inc_ref (c->z3, ts);
            if (pc != NULL)
            {
                Z3_solver_assert (c->z3, ts, pc);
            }
            Z3_solver_assert (c->z3, ts, Z3_mk_not (c->z3, prop));
            r = Z3_solver_check (c->z3, ts);
            if (r == Z3_L_TRUE)
            {
                model = Z3_solver_get_model (c->z3, ts);
                vc_trace_capture (c, model, steps, &nsteps);
                sat = 1;
            }
            else if (r == Z3_L_FALSE)
            {
                sat = 0;
            }
            else
            {
                sat = -1;
            }
            Z3_solver_dec_ref (c->z3, ts);
        }
    }
    else
    {
        sat = sv_check (c, pc, Z3_mk_not (c->z3, prop));
    }

    if (sat == 0)
    {
        status = LV_VC_PASS;
    }
    else if (sat < 0)
    {
        status = LV_VC_UNKNOWN;
    }
    else
    {
        status = (U1) ((kind == LV_VC_UNWIND &&
                        linter_bmc_cfg.unwind_fatal == 0) ?
                       LV_VC_UNKNOWN : LV_VC_FAIL);
    }

    if (c->cur_unroll >= 0 && linter_bmc_cfg.bmc == 1)
    {
        snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.%.40s.%d#%d",
                  c->cur_func, short_name, (int) line, (int) c->cur_unroll);
    }
    else
    {
        snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.%.40s.%d",
                  c->cur_func, short_name, (int) line);
    }
    name[LV_VC_NAME_MAX - 1] = 0;
    vc_add (c, kind, LV_REASON_SOLVER, (const char *) name, line,
            c->cur_unroll, status, msg, nsteps > 0 ? steps : NULL, nsteps);

    c->vc_part = saved_part;
    c->vc_env = saved_env;
    return (status);
}

/* Legacy diagnostic path, now recorded as a named FAIL verification
 * condition. Kept signature-compatible in output with the old sv_report.
 * The optional steps carry a structural witness trace (see sv_struct_trace)
 * for findings that are proved without a dedicated vc_check query. */
static void sv_report_steps (struct sv_ctx *c, U1 kind, U1 reason,
                             const char *short_name, const char *msg,
                             struct lv_trace_step *steps, S2 nsteps)
{
    U1 name[LV_VC_NAME_MAX];

    if (c->truncated == 1)
    {
        /* The model is incomplete, so no proof is trustworthy anymore. */
        return;
    }
    if (warn_line_marked (sv_warn_key (c)) == 1)
    {
        return;
    }
    if (c->cur_unroll >= 0 && linter_bmc_cfg.bmc == 1)
    {
        snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.%.40s.%lld#%d",
                  c->cur_func, short_name, (long long) c->cur_line,
                  (int) c->cur_unroll);
    }
    else
    {
        snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.%.40s.%lld",
                  c->cur_func, short_name, (long long) c->cur_line);
    }
    name[LV_VC_NAME_MAX - 1] = 0;

    vc_add (c, kind, reason, (const char *) name, (S2) c->cur_line,
            c->cur_unroll, LV_VC_FAIL, msg, steps, nsteps);
    warn_line_mark (sv_warn_key (c));
}

static void sv_report (struct sv_ctx *c, U1 kind, U1 reason,
                       const char *short_name, const char *msg)
{
    sv_report_steps (c, kind, reason, short_name, msg, NULL, 0);
}

static void sarif_string (FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *) s;

    fputc ('"', f);
    while (*p != 0)
    {
        if (*p == '"' || *p == '\\')
        {
            fputc ('\\', f);
            fputc (*p, f);
        }
        else if (*p == '\n')
        {
            fputs ("\\n", f);
        }
        else if (*p < 32)
        {
            fprintf (f, "\\u%04x", (unsigned int) *p);
        }
        else
        {
            fputc (*p, f);
        }
        p++;
    }
    fputc ('"', f);
}

/* SARIF artifactLocation.uri is a URI, not a plain path. */
static void sarif_uri (FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *) s;

    fputc ('\"', f);
    while (*p != 0)
    {
        unsigned char ch = *p;

        if (ch == '\\') ch = '/';
        if (ch == '\"' || ch == '%' || ch == ' ' || ch == '<' || ch == '>' ||
            ch == '?' || ch == '#' || ch < 32 || ch >= 127)
        {
            fprintf (f, "%%%02X", (unsigned int) ch);
        }
        else
        {
            fputc (ch, f);
        }
        p++;
    }
    fputc ('\"', f);
}

static U1 vc_rule_used (U1 rule)
{
    S2 i;

    for (i = 0; i < lv_vc_count; i++)
    {
        U1 r = lv_vcs[i].rule;

        if (r == 0 || r >= linter_rule_count)
        {
            r = vc_rule_for_kind (lv_vcs[i].kind);
        }
        if (r == rule)
        {
            return (1);
        }
    }
    return (0);
}

/* Machine readable CI output: one result per named verification condition.
 * Plain interval/logic diagnostics are promoted into the same VC table. */
static void bmc_write_sarif (const char *fname)
{
    U1 path[MAXSTRLEN + 16];
    FILE *f;
    S2 i;
    S2 j;
    S2 r;
    S2 rules_emitted = 0;

    if (linter_bmc_cfg.sarif == 0)
    {
        return;
    }
    snprintf ((char *) path, sizeof (path), "%s.sarif", fname);
    f = fopen ((const char *) path, "w");
    if (f == NULL)
    {
        return;
    }

    fputs ("{\n  \"version\": \"2.1.0\",\n", f);
    fputs ("  \"$schema\": \"https://json.schemastore.org/sarif-2.1.0.json\",\n", f);
    fputs ("  \"runs\": [\n    {\n      \"tool\": {\"driver\": {\"name\": \"l1vm-linter\", \"rules\": [\n", f);
    for (r = 0; r < linter_rule_count; r++)
    {
        if (vc_rule_used ((U1) r) == 0)
        {
            continue;
        }
        if (rules_emitted++) fputs (",\n", f);
        fputs ("        {\"id\": ", f);
        sarif_string (f, (const char *) linter_rules[r].id);
        fputs (", \"name\": ", f);
        sarif_string (f, (const char *) linter_rules[r].name);
        fputs (", \"shortDescription\": {\"text\": ", f);
        sarif_string (f, (const char *) linter_rules[r].description);
        fputs ("}, \"defaultConfiguration\": {\"level\": \"error\"}, "
               "\"helpUri\": ", f);
        sarif_string (f, "https://github.com/koder77/l1vm/blob/master/"
                         "linter/README.md#linter-rule-catalog");
        fputs (", \"properties\": {\"tags\": ", f);
        fputs ((const char *) linter_rules[r].tags, f);
        fputs ("}}", f);
    }
    if (rules_emitted > 0) fputc ('\n', f);
    fputs ("      ]}},\n      \"results\": [\n", f);

    for (i = 0; i < lv_vc_count; i++)
    {
        const char *level = "none";
        const char *rule_id = vc_rule_id (&lv_vcs[i]);

        if (lv_vcs[i].status == LV_VC_FAIL) level = "error";
        else if (lv_vcs[i].status == LV_VC_UNKNOWN) level = "warning";

        fputs ("        {\"ruleId\": ", f);
        sarif_string (f, rule_id);
        fprintf (f, ",\"level\": \"%s\",\"message\": {\"text\": ", level);
        sarif_string (f, (const char *) lv_vcs[i].msg);
        fputs ("},\"locations\": [{\"physicalLocation\": {\"artifactLocation\": {\"uri\": ", f);
        sarif_uri (f, lv_vcs[i].source_file == NULL ?
                   fname : (const char *) lv_vcs[i].source_file);
        fprintf (f, "},\"region\": {\"startLine\": %d}}}],",
                 (int) lv_vcs[i].line);
        fputs ("\"properties\": {\"vc\": ", f);
        sarif_string (f, (const char *) lv_vcs[i].name);
        fprintf (f, ", \"status\": \"%s\", \"function\": ",
                 vc_status_name (lv_vcs[i].status));
        sarif_string (f, (const char *) lv_vcs[i].func);
        fprintf (f, ", \"confidence\": \"%s\", \"reason\": \"%s\", \"bound\": %d}",
                 linter_confidence_name (lv_vcs[i].confidence),
                 linter_reason_name (lv_vcs[i].reason),
                 (int) lv_vcs[i].unroll);

        if (lv_vcs[i].nsteps > 0)
        {
            fputs (", \"codeFlows\": [{\"threadFlows\": [{\"locations\": [", f);
            for (j = 0; j < lv_vcs[i].nsteps; j++)
            {
                if (j > 0) fputc (',', f);
                fputs ("{\"message\": {\"text\": ", f);
                sarif_string (f, (const char *) lv_vcs[i].steps[j].text);
                fputs ("}}", f);
            }
            fputs ("]}]}]", f);
        }
        fputc ('}', f);
        if (i + 1 < lv_vc_count) fputs (",\n", f);
    }

    if (lv_vc_count > 0) fputc ('\n', f);
    fputs ("      ]\n    }\n  ]\n}\n", f);
    fclose (f);
}

static void sv_apply_group (struct sv_ctx *c, struct sv_part *p,
                            struct sv_env *e, S2 nt,
                            U1 toks[][MAXSTRLEN + 1],
                            S2 start, S2 end)
{
    S2 i;
    S2 op = -1;
    S2 dest;
    struct sv_val v;

    if (start < 0 || end < 0 || start > end || end >= nt)
    {
        return;
    }
    if (sv_is (toks[start], "(") == 1)
    {
        S2 close = find_close_paren (nt, toks, start);
        if (close == end)
        {
            start++;
            end--;
        }
    }
    if (start > end)
    {
        return;
    }

    for (i = start; i <= end; i++)
    {
        if (sv_is (toks[i], ":=") == 1 || sv_is (toks[i], "=") == 1)
        {
            op = i;
        }
    }
    if (op < 0 || op <= start)
    {
        return;
    }

    dest = op - 1;
    if (sv_is (toks[dest], "]") == 1)
    {
        /* Array or pointer element write. A store into a declared array
         * whose byte offset sv_bounds_check just proved to lie inside the
         * array's bytes stays within the array's own storage and cannot
         * alias modelled memory; the array content is not modelled, so
         * the environment stays precise and write-heavy loops keep
         * unrolling. Any other element write (a pointer store, or an
         * offset not proven in range) may clobber modelled memory and
         * marks the path imprecise. */
        if (c->bc_ok == 0)
        {
            e->precise = 0;
        }
        return;
    }
    if (is_ident_start (toks[dest][0]) == 0)
    {
        return;
    }

    {
        S2 expr_start = start;
        S2 expr_end = op - 2;
        S2 vi;

        if (expr_end < expr_start)
        {
            /* no right hand side */
            return;
        }
        v = sv_eval (c, p, e, nt, toks, expr_start, expr_end);
        if (v.ok == 0)
        {
            U1 has_sub = 0;
            S2 k;

            for (k = expr_start; k <= expr_end; k++)
            {
                if (sv_is (toks[k], "[") == 1)
                {
                    has_sub = 1;
                    break;
                }
            }
            vi = sv_find_var (p, toks[dest]);
            if (vi >= 0 && p->vars[vi].modeled == 1)
            {
                e->v[vi] = sv_fresh_var (c, p, e, vi);
                if (e->clean != NULL) e->clean[vi] = 0;
            }
            /* A failed read of "base [ idx ]" leaves the destination with
             * a fresh unconstrained value: a sound over-approximation of
             * the untracked array content, while every other variable
             * keeps its exact model. The environment therefore stays
             * precise in that case, so loops that read array elements can
             * still be unrolled and proven. Any other unevaluable
             * expression keeps the conservative imprecise marking. */
            if (has_sub == 0)
            {
                e->precise = 0;
            }
            return;
        }
        vi = sv_find_var (p, toks[dest]);
        if (vi < 0)
        {
            /* unknown (for example global) destination: not modeled */
            return;
        }
        if (p->vars[vi].is_const == 1)
        {
            /* the main linter reports assignment to constants */
            return;
        }
        if (p->vars[vi].modeled == 0)
        {
            e->precise = 0;
            return;
        }
        {
            Z3_ast bv = sv_store_val (c, p, vi, v);

            if (bv == NULL)
            {
                e->v[vi] = sv_fresh_var (c, p, e, vi);
                if (e->clean != NULL) e->clean[vi] = 0;
                e->precise = 0;
                return;
            }
            e->v[vi] = bv;
            if (e->clean != NULL) e->clean[vi] = v.clean;
        }
    }
}

/* The shared tokenizer splits hyphenated type names such as "const-int64"
 * into "const", "-i", "nt64". Reassemble the type name and return the index
 * of the size token, or -1 when the line is not a declaration.
 */
static S2 sv_decl_header (S2 nt, U1 toks[][MAXSTRLEN + 1], U1 *type_out)
{
    S2 ti = 2;
    S2 len = 0;

    if (nt < 4 || sv_is (toks[0], "(") == 0 || sv_is (toks[1], "set") == 0)
    {
        return (-1);
    }
    type_out[0] = '\0';
    while (ti < nt && is_number_token (toks[ti]) == 0)
    {
        S2 tlen = (S2) strlen ((const char *) toks[ti]);

        if (len + tlen >= MAXSTRLEN)
        {
            return (-1);
        }
        strcpy ((char *) type_out + len, (const char *) toks[ti]);
        len += tlen;
        ti++;
    }
    if (ti >= nt || is_number_token (toks[ti]) == 0)
    {
        return (-1);
    }
    return (ti);
}

/* Memory-bounds VCs for "base [ idx ]" array accesses. The runtime
 * memory_bounds check validates the byte offset idx * elem_size against
 * the region end and the element alignment; for typed arrays the
 * alignment holds by construction (the offset is a multiple of the
 * element size), so only the offset side is modelable here. The base
 * address is assigned by the assembler and invisible to the linter, so
 * a start + offset overflow is not checked. Accesses inside (unsafe)
 * regions are the program's explicit opt-out and are skipped.
 * After the check c->bc_ok reports whether the access offset is proven
 * to lie inside the array's own bytes (a concrete in-range index, or
 * both the negative and the range query PASS); the element-write path
 * uses this to keep the environment precise for in-range stores. */
static void sv_bounds_check (struct sv_ctx *c, struct sv_part *p,
                             struct sv_env *e, S2 line_idx, S2 nt,
                             U1 toks[][MAXSTRLEN + 1])
{
    U1 *line = p->lines[line_idx];
    S2 i;
    S2 open = -1;
    S2 close = -1;
    S2 vi;

    c->bc_ok = 0;
    if (p->region_tags != NULL && p->region_tags[line_idx] == SV_REGION_UNSAFE)
    {
        return;
    }
    /* String literals can contain brackets; keep clear of them. */
    for (i = 0; line[i] != '\0'; i++)
    {
        if (line[i] == '"')
        {
            return;
        }
    }
    for (i = 1; i + 1 < nt; i++)
    {
        S2 depth;
        S2 j;

        if (sv_is (toks[i], "[") != 1 ||
            is_ident_start (toks[i - 1][0]) != 1)
        {
            continue;
        }
        depth = 0;
        for (j = i; j < nt; j++)
        {
            if (sv_is (toks[j], "[") == 1)
            {
                depth++;
            }
            else if (sv_is (toks[j], "]") == 1)
            {
                depth--;
                if (depth == 0)
                {
                    open = i;
                    close = j;
                    break;
                }
            }
        }
        if (open >= 0)
        {
            break;
        }
    }
    if (open < 0 || close < open + 2)
    {
        return;
    }
    vi = sv_find_var (p, toks[open - 1]);
    if (vi < 0 || p->vars[vi].is_array == 0)
    {
        return;
    }

    /* Concrete single-number index: checked statically without a solver
     * query. A safe concrete access stays silent to keep reports small. */
    if (close - 1 == open + 1 && is_number_token (toks[open + 1]) == 1)
    {
        char *endptr = NULL;
        S8 idx = strtoll ((const char *) toks[open + 1], &endptr, 10);
        S8 array_bytes ALIGN =
            p->vars[vi].arr_count * (S8) p->vars[vi].elem_size;
        U1 msg[192];

        if (endptr == NULL || *endptr != '\0')
        {
            return;
        }
        /* A concrete offset inside the array's bytes cannot alias
         * modelled memory; the element-write path relies on this. */
        c->bc_ok = (idx >= 0 &&
                    idx <= array_bytes - (S8) p->vars[vi].elem_size) ? 1 : 0;
        if (idx < 0)
        {
            snprintf ((char *) msg, sizeof (msg),
                      "array index %lld of '%.100s' is negative",
                      (long long) idx, (const char *) toks[open - 1]);
            sv_report (c, LV_VC_BOUNDS, LV_REASON_STRUCTURAL, "bounds.neg",
                       (const char *) msg);
        }
        else if (idx > array_bytes - (S8) p->vars[vi].elem_size)
        {
            snprintf ((char *) msg, sizeof (msg),
                      "array index %lld of '%.100s' exceeds its %lld bytes",
                      (long long) idx, (const char *) toks[open - 1],
                      (long long) array_bytes);
            sv_report (c, LV_VC_BOUNDS, LV_REASON_STRUCTURAL, "bounds.range",
                       (const char *) msg);
        }
        else if (p->vars[vi].elem_size > 1 &&
                 (idx & ((S8) p->vars[vi].elem_size - 1)) != 0)
        {
            snprintf ((char *) msg, sizeof (msg),
                      "array index %lld of '%.100s' is not aligned to its "
                      "%u byte element",
                      (long long) idx, (const char *) toks[open - 1],
                      (unsigned int) p->vars[vi].elem_size);
            sv_report (c, LV_VC_BOUNDS, LV_REASON_STRUCTURAL, "bounds.align",
                       (const char *) msg);
        }
        return;
    }

    /* Symbolic index. The index of a "base [ idx ]" access is a byte
     * offset, exactly what the runtime memory_bounds() validates, so the
     * queries mirror its three checks: the offset is non-negative, it lies
     * within the array's byte range, and it is aligned to the element size. */
    {
        U1 prec_before = e->precise;
        struct sv_val v = sv_eval (c, p, e, nt, toks, open + 1, close - 1);
        U1 name[LV_VC_NAME_MAX];
        U1 msg[192];
        U1 sneg = 0;
        U1 srange = 0;
        S8 array_bytes ALIGN =
            p->vars[vi].arr_count * (S8) p->vars[vi].elem_size;

        if (v.ok == 0 || v.is_bool != 0 || v.is_fp != 0 || v.clean == 0 ||
            e->precise == 0)
        {
            /* Unmodeled or unprovable index: an honest UNKNOWN on an
             * otherwise precise path, no query. On paths already made
             * imprecise by opaque calls, stay silent to avoid flooding the
             * report with unverifiable obligations. */
            if (prec_before == 1)
            {
                snprintf ((char *) msg, sizeof (msg),
                          "bounds of the '%.100s' access cannot be proven",
                          (const char *) toks[open - 1]);
                snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.bounds.%lld",
                          c->cur_func, (long long) c->cur_line);
                name[LV_VC_NAME_MAX - 1] = 0;
                vc_add (c, LV_VC_BOUNDS, LV_REASON_STRUCTURAL,
                        (const char *) name, (S2) c->cur_line, c->cur_unroll,
                        LV_VC_UNKNOWN, (const char *) msg, NULL, 0);
            }
            return;
        }

        snprintf ((char *) msg, sizeof (msg),
                  "byte offset of array '%.100s' may be negative",
                  (const char *) toks[open - 1]);
        sneg = vc_check (c, p, e, LV_VC_BOUNDS, "bounds.neg",
                         (S2) c->cur_line, e->pc,
                         Z3_mk_bvsge (c->z3, v.ast, sv_num (c, 0)),
                         (const char *) msg);

        snprintf ((char *) msg, sizeof (msg),
                  "byte offset of array '%.100s' may exceed its %lld bytes",
                  (const char *) toks[open - 1],
                  (long long) array_bytes);
        srange = vc_check (c, p, e, LV_VC_BOUNDS, "bounds.range",
                           (S2) c->cur_line, e->pc,
                           Z3_mk_bvsle (c->z3, v.ast,
                                        sv_num (c, array_bytes -
                                                 (S8) p->vars[vi].elem_size)),
                           (const char *) msg);

        if (p->vars[vi].elem_size > 1)
        {
            snprintf ((char *) msg, sizeof (msg),
                      "byte offset of array '%.100s' may not be aligned to "
                      "its %u byte element",
                      (const char *) toks[open - 1],
                      (unsigned int) p->vars[vi].elem_size);
            vc_check (c, p, e, LV_VC_BOUNDS, "bounds.align",
                      (S2) c->cur_line, e->pc,
                      Z3_mk_eq (c->z3,
                          Z3_mk_bvand (c->z3, v.ast,
                              sv_num (c, (S8) p->vars[vi].elem_size - 1)),
                          sv_num (c, 0)),
                      (const char *) msg);
        }

        /* Both side queries PASS: the offset provably lies inside the
         * array's own bytes, so an element store there cannot alias
         * modelled memory. */
        c->bc_ok = (sneg == LV_VC_PASS && srange == LV_VC_PASS) ? 1 : 0;
    }
}

/* Operator precedence of the brace math syntax, matching
 * comp/parse-rpolish.c:precedence(). */
static S2 sv_infix_prec (const char *op)
{
    if (strcmp (op, "+") == 0 || strcmp (op, "-") == 0) return (2);
    if (strcmp (op, "*") == 0 || strcmp (op, "/") == 0 ||
        strcmp (op, "%") == 0) return (3);
    if (strcmp (op, "<|") == 0 || strcmp (op, ">|") == 0 ||
        strcmp (op, "$") == 0 || strcmp (op, "@") == 0) return (4);
    if (strcmp (op, "<") == 0 || strcmp (op, "<=") == 0 ||
        strcmp (op, ">") == 0 || strcmp (op, ">=") == 0 ||
        strcmp (op, "L") == 0 || strcmp (op, "G") == 0) return (5);
    if (strcmp (op, "==") == 0 || strcmp (op, "!=") == 0 ||
        strcmp (op, "E") == 0 || strcmp (op, "N") == 0) return (6);
    if (strcmp (op, "&") == 0) return (7);
    if (strcmp (op, "^") == 0) return (8);
    if (strcmp (op, "|") == 0) return (9);
    if (strcmp (op, "&&") == 0 || strcmp (op, "A") == 0) return (10);
    if (strcmp (op, "||") == 0 || strcmp (op, "O") == 0) return (11);
    return (0);
}

static U1 sv_infix_operand (U1 *tok)
{
    if (is_number_token (tok) == 1 || is_float_token (tok) == 1 ||
        is_ident_start (tok[0]) == 1)
    {
        return (1);
    }
    return (0);
}

/* Convert an infix brace expression token range to postfix (RPN) and
 * evaluate it with the normal expression evaluator. */
static struct sv_val sv_eval_infix (struct sv_ctx *c, struct sv_part *p,
                                    struct sv_env *e, S2 nt,
                                    U1 toks[][MAXSTRLEN + 1],
                                    S2 start, S2 end)
{
    U1 out[SV_MAXTOK][MAXSTRLEN + 1];
    U1 ops[SV_MAXTOK][MAXSTRLEN + 1];
    S2 nout = 0;
    S2 nops = 0;
    S2 i;

    /* Already postfix: two consecutive operands at the start. */
    if (start + 1 <= end &&
        sv_infix_operand (toks[start]) == 1 &&
        sv_infix_operand (toks[start + 1]) == 1)
    {
        return (sv_eval (c, p, e, nt, toks, start, end));
    }
    for (i = start; i <= end; i++)
    {
        U1 *t = toks[i];
        const char *b;

        if (sv_infix_operand (t) == 1)
        {
            if (nout >= SV_MAXTOK) return (sv_val_unknown ());
            strcpy ((char *) out[nout++], (const char *) t);
            continue;
        }
        if (i + 1 <= end && sv_is (t, "<") == 1 &&
            sv_is (toks[i + 1], "|") == 1)
        {
            strcpy ((char *) t, "<|");
            i++;
        }
        else if (i + 1 <= end && sv_is (t, ">") == 1 &&
                 sv_is (toks[i + 1], "|") == 1)
        {
            strcpy ((char *) t, ">|");
            i++;
        }
        b = sv_op_base (t);
        if (strcmp (b, "(") == 0)
        {
            if (nops >= SV_MAXTOK) return (sv_val_unknown ());
            strcpy ((char *) ops[nops++], "(");
            continue;
        }
        if (strcmp (b, ")") == 0)
        {
            while (nops > 0 && strcmp ((const char *) ops[nops - 1], "(") != 0)
            {
                if (nout >= SV_MAXTOK) return (sv_val_unknown ());
                strcpy ((char *) out[nout++], (const char *) ops[--nops]);
            }
            if (nops == 0) return (sv_val_unknown ());
            nops--;
            continue;
        }
        if (sv_infix_prec (b) == 0)
        {
            return (sv_val_unknown ());
        }
        while (nops > 0 && strcmp ((const char *) ops[nops - 1], "(") != 0 &&
               sv_infix_prec ((const char *) ops[nops - 1]) >= sv_infix_prec (b))
        {
            if (nout >= SV_MAXTOK) return (sv_val_unknown ());
            strcpy ((char *) out[nout++], (const char *) ops[--nops]);
        }
        if (nops >= SV_MAXTOK) return (sv_val_unknown ());
        strcpy ((char *) ops[nops++], b);
    }
    while (nops > 0)
    {
        if (strcmp ((const char *) ops[nops - 1], "(") == 0)
        {
            return (sv_val_unknown ());
        }
        if (nout >= SV_MAXTOK) return (sv_val_unknown ());
        strcpy ((char *) out[nout++], (const char *) ops[--nops]);
    }
    if (nout == 0) return (sv_val_unknown ());
    return (sv_eval (c, p, e, nout, out, 0, nout - 1));
}

static void sv_apply_stmt (struct sv_ctx *c, struct sv_part *p,
                           struct sv_env *e, S2 line_idx)
{
    U1 *line = p->lines[line_idx];
    S2 nt;
    S2 i;

    nt = tokenize_line (line, sv_tokens, SV_MAXTOK);
    if (nt == 0)
    {
        return;
    }
    sv_set_line (c, p, line_idx);

    /* memory-bounds verification conditions for "base [ idx ]" accesses,
     * checked with the pre-statement precision of the environment */
    sv_bounds_check (c, p, e, line_idx, nt, sv_tokens);

    /* declaration */
    if (nt > 3 && sv_is (sv_tokens[1], "set") == 1)
    {
        U1 type[MAXSTRLEN + 1];
        S2 size_idx;
        S2 name_idx;
        S2 vi;
        S8 size = 1;

        size_idx = sv_decl_header (nt, sv_tokens, type);
        if (size_idx < 0)
        {
            e->precise = 0;
            return;
        }
        name_idx = size_idx + 1;
        if (name_idx >= nt || is_ident_start (sv_tokens[name_idx][0]) == 0)
        {
            /* sv_scan_decls pre-registers every declaration, so the
             * environment is already sized for the variable table. A
             * declaration which is not in that table (for example a
             * syntactically odd line) is left unmodelled. */
            e->precise = 0;
            return;
        }
        if (is_number_token (sv_tokens[size_idx]) == 1)
        {
            size = (S8) strtoll ((const char *) sv_tokens[size_idx], NULL, 10);
        }
        vi = sv_find_var (p, sv_tokens[name_idx]);
        if (vi < 0)
        {
            e->precise = 0;
            return;
        }
        if (size > 1 || strstr ((const char *) type, "string") != NULL)
        {
            /* An array declaration reserves storage but does not change any
             * modelled scalar, so the environment stays precise. The array
             * variable itself is not modelled; reads of it (or of its
             * elements) yield unknown values downstream. */
            p->vars[vi].modeled = 0;
            return;
        }
        if (name_idx + 1 <= nt - 2)
        {
            struct sv_val v = sv_eval (c, p, e, nt, sv_tokens, name_idx + 1, nt - 2);
            if (v.ok == 0)
            {
                e->v[vi] = sv_fresh_var (c, p, e, vi);
                if (e->clean != NULL) e->clean[vi] = 0;
                e->precise = 0;
                return;
            }
            e->v[vi] = sv_store_val (c, p, vi, v);
            if (e->v[vi] == NULL)
            {
                e->v[vi] = sv_fresh_var (c, p, e, vi);
                if (e->clean != NULL) e->clean[vi] = 0;
                e->precise = 0;
            }
            else if (e->clean != NULL)
            {
                e->clean[vi] = v.clean;
            }
        }
        else
        {
            e->v[vi] = sv_fresh_var (c, p, e, vi);
        }
        return;
    }

    /* Brace math expression: "{dest = infix expression}" is translated by
     * the compiler into stack arithmetic, but appears verbatim in the
     * preprocessed source. Model it directly as an exact assignment so
     * downstream checks see the computed value. */
    if (nt >= 5 && sv_is (sv_tokens[0], "{") == 1 &&
        sv_is (sv_tokens[nt - 1], "}") == 1)
    {
        S2 op = -1;

        for (i = 1; i < nt - 1; i++)
        {
            if (sv_is (sv_tokens[i], "=") == 1 ||
                sv_is (sv_tokens[i], ":=") == 1)
            {
                op = i;
            }
        }
        if (op >= 2 && op + 1 <= nt - 2 &&
            is_ident_start (sv_tokens[op - 1][0]) == 1)
        {
            struct sv_val v = sv_eval_infix (c, p, e, nt, sv_tokens,
                                             op + 1, nt - 2);
            S2 vi = sv_find_var (p, sv_tokens[op - 1]);

            if (vi >= 0 && p->vars[vi].modeled == 1 &&
                p->vars[vi].is_const == 0 && v.ok == 1)
            {
                Z3_ast bv = sv_store_val (c, p, vi, v);

                if (bv != NULL)
                {
                    e->v[vi] = bv;
                    if (e->clean != NULL)
                    {
                        e->clean[vi] = v.clean;
                    }
                    return;
                }
            }
            if (vi >= 0 && p->vars[vi].modeled == 1 &&
                p->vars[vi].is_const == 0)
            {
                e->v[vi] = sv_fresh_var (c, p, e, vi);
            }
            e->precise = 0;
            return;
        }
    }

    /* stpush family: push evaluated operands onto the symbolic stack */
    for (i = 1; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "stpush") == 1 ||
            sv_is (sv_tokens[i], "stpushi") == 1 ||
            sv_is (sv_tokens[i], "stpushd") == 1 ||
            sv_is (sv_tokens[i], "stpushb") == 1)
        {
            S2 k;

            for (k = 1; k < i; k++)
            {
                struct sv_val v = sv_eval (c, p, e, nt, sv_tokens, k, k);

                if (v.ok == 1)
                {
                    if (sv_stack_push (e, v) == 0)
                    {
                        sv_stack_clear (e);
                        e->precise = 0;
                    }
                }
                else
                {
                    if (sv_stack_push (e, sv_val_unknown ()) == 0)
                    {
                        sv_stack_clear (e);
                        e->precise = 0;
                    }
                }
            }
            return;
        }
    }

    /* stpop family: pop a modelled stack value when available; an empty
     * stack (for example after an opaque call) yields a fresh tainted value. */
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "stpop") == 1 ||
            sv_is (sv_tokens[i], "stpopi") == 1 ||
            sv_is (sv_tokens[i], "stpopd") == 1 ||
            sv_is (sv_tokens[i], "stpopb") == 1)
        {
            S2 k;

            for (k = 1; k < i; k++)
            {
                S2 vi;

                if (is_ident_start (sv_tokens[k][0]) == 1 &&
                    token_is_keyword (sv_tokens[k]) == 0)
                {
                    struct sv_val popped = sv_stack_pop (e);

                    vi = sv_find_var (p, sv_tokens[k]);
                    if (vi >= 0 && p->vars[vi].modeled == 1 &&
                        p->vars[vi].is_const == 0)
                    {
                        if (popped.ok == 1)
                        {
                            Z3_ast bv = sv_store_val (c, p, vi, popped);

                            if (bv != NULL)
                            {
                                e->v[vi] = bv;
                                if (e->clean != NULL)
                                {
                                    e->clean[vi] = popped.clean;
                                }
                            }
                            else
                            {
                                e->v[vi] = sv_fresh_var (c, p, e, vi);
                            }
                        }
                        else
                        {
                            e->v[vi] = sv_fresh_var (c, p, e, vi);
                        }
                    }
                }
            }
            return;
        }
    }

    /* integer intrinsics: per-opcode effects (exit terminates the path) */
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "intr0") == 1 ||
            sv_is (sv_tokens[i], "intr1") == 1)
        {
            S2 op = -1;

            if (i >= 2 && is_number_token (sv_tokens[1]) == 1)
            {
                op = (S2) atoi ((const char *) sv_tokens[1]);
                if (op == 255)
                {
                    e->esc = SV_ESC_RETURN;
                }
            }
            /* side-effect-free intr0 ops (print family, delay, exit) keep
             * the environment precise; everything else havocs it */
            if (sv_is (sv_tokens[i], "intr0") == 1 &&
                sv_intr0_no_write (op) == 1)
            {
                return;
            }
            /* intr1 ops carry the vcpu scheduling, mutex and data-window
             * intrinsics; most of them write at most one operand, so the
             * environment stays precise around scheduling code */
            if (sv_is (sv_tokens[i], "intr1") == 1)
            {
                U1 kind = sv_intr1_kind (op);

                if (kind == SV_I1_NOWRITE)
                {
                    return;
                }
                if (kind == SV_I1_ESCAPE)
                {
                    e->esc = SV_ESC_RETURN;
                    return;
                }
                if (kind == SV_I1_TARGET)
                {
                    S2 ti = sv_intr1_target_idx (op);

                    if (ti < nt && is_ident_start (sv_tokens[ti][0]) == 1)
                    {
                        sv_env_havoc_target (c, p, e, sv_tokens[ti]);
                    }
                    else
                    {
                        sv_env_havoc_all (c, p, e, 1);
                    }
                    return;
                }
            }
            sv_env_havoc_all (c, p, e, 1);
            return;
        }
    }

    /* assignment (including "(a b +) x := ..." and "(x 1 =)") */
    {
        S2 op = -1;

        for (i = 0; i < nt; i++)
        {
            if (sv_is (sv_tokens[i], ":=") == 1 ||
                sv_is (sv_tokens[i], "=") == 1)
            {
                op = i;
            }
        }
        if (op > 1)
        {
            sv_apply_group (c, p, e, nt, sv_tokens, 0, nt - 1);
            return;
        }
    }

    /* pointer instruction: destination becomes an unknown value */
    for (i = 1; i + 1 < nt; i++)
    {
        if (sv_is (sv_tokens[i], "pointer") == 1)
        {
            S2 vi = sv_find_var (p, sv_tokens[i - 1]);

            if (vi >= 0 && p->vars[vi].modeled == 1 &&
                p->vars[vi].is_const == 0)
            {
                e->v[vi] = sv_fresh_var (c, p, e, vi);
            }
            return;
        }
    }

    /* function / library call */
    {
        S2 colon = -1;
        U1 *callee = NULL;
        U1 is_call = 0;

        (void) colon;

        for (i = 0; i < nt; i++)
        {
            if (sv_is (sv_tokens[i], "!") == 1 ||
                sv_is (sv_tokens[i], "call") == 1)
            {
                is_call = 1;
            }
            if (sv_is (sv_tokens[i], ":") == 1 && i + 1 < nt &&
                is_ident_start (sv_tokens[i + 1][0]) == 1)
            {
                colon = i;
                callee = sv_tokens[i + 1];
            }
        }
        if (is_call == 1 && callee != NULL)
        {
            const char *nm = (const char *) callee;

            if (strstr (nm, "print") != NULL || strcmp (nm, "exit") == 0 ||
                strcmp (nm, "check_pointer") == 0 ||
                strcmp (nm, "pointer_type") == 0 ||
                strcmp (nm, "get_size") == 0 ||
                /* The bounds-check toggles only flip a runtime flag; they
                 * never modify program variables, so keeping them
                 * side-effect free preserves precision inside (unsafe)
                 * regions. */
                strcmp (nm, "memory_bounds_off") == 0 ||
                strcmp (nm, "memory_bounds_on") == 0)
            {
                return;
            }
            /* A call may change any non-const variable. Havocing turns the
             * state into a sound over-approximation, but not into a precise
             * model, so no proof is based on it. */
            sv_env_havoc_all (c, p, e, 1);
            return;
        }
    }

    /* standalone push instructions have no effect on scalar values */
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "stpush") == 1 ||
            sv_is (sv_tokens[i], "stpushi") == 1 ||
            sv_is (sv_tokens[i], "stpushd") == 1 ||
            sv_is (sv_tokens[i], "stpushb") == 1 ||
            sv_is (sv_tokens[i], "loadreg") == 1 ||
            sv_is (sv_tokens[i], "rts") == 1)
        {
            return;
        }
    }

    /* old style calls such as "print_s (str)" and helper calls without the
     * colon notation. Anything unknown may write memory. */
    if (nt > 2 && is_ident_start (sv_tokens[1][0]) == 1 &&
        token_is_keyword (sv_tokens[1]) == 0)
    {
        if (strstr ((const char *) sv_tokens[1], "print") != NULL)
        {
            return;
        }
        e->precise = 0;
    }
}

/* ------------------------------------------------------------------------- */
/* annotation expressions                                                    */
/* ------------------------------------------------------------------------- */

static struct sv_val sv_annotation (struct sv_ctx *c, struct sv_part *p,
                                    struct sv_env *e, S2 line_idx,
                                    const char *keyword)
{
    U1 *line = p->lines[line_idx];
    S2 nt;
    S2 i;
    S2 start;
    S2 end;

    nt = tokenize_line (line, sv_tokens, SV_MAXTOK);
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], keyword) == 1)
        {
            break;
        }
    }
    if (i >= nt)
    {
        return (sv_val_unknown ());
    }
    start = i + 1;
    end = nt - 1;
    if (start > end)
    {
        return (sv_val_unknown ());
    }
    if (sv_is (sv_tokens[end], ")") == 1)
    {
        S2 open = find_open_paren (nt, sv_tokens, end);
        if (open == i - 1)
        {
            /* drop the closing ')' of the outer "(assert ...)" group */
            end--;
        }
    }
    if (start > end)
    {
        return (sv_val_unknown ());
    }
    return (sv_eval (c, p, e, nt, sv_tokens, start, end));
}

/* "(nondet x :=)" gives x a fresh unconstrained input of its declared
 * type — the CBMC nondet input. Nothing may be assumed about its value,
 * so any previous value of the variable is dropped. */
static void sv_apply_nondet (struct sv_ctx *c, struct sv_part *p,
                             struct sv_env *e, S2 line_idx)
{
    U1 *line = p->lines[line_idx];
    S2 nt;
    S2 i;
    S2 op = -1;
    U1 *target = NULL;
    S2 vi;

    nt = tokenize_line (line, sv_tokens, SV_MAXTOK);
    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], ":=") == 1 || sv_is (sv_tokens[i], "=") == 1)
        {
            op = i;
        }
    }
    if (op > 0 && sv_is (sv_tokens[op - 1], "nondet") != 1 &&
        is_ident_start (sv_tokens[op - 1][0]) == 1)
    {
        target = sv_tokens[op - 1];
    }
    else
    {
        for (i = 0; i + 1 < nt; i++)
        {
            if (sv_is (sv_tokens[i], "nondet") == 1 &&
                is_ident_start (sv_tokens[i + 1][0]) == 1)
            {
                target = sv_tokens[i + 1];
                break;
            }
        }
    }
    if (target == NULL)
    {
        e->precise = 0;
        return;
    }
    vi = sv_find_var (p, target);
    if (vi < 0 || p->vars[vi].modeled == 0)
    {
        /* unknown or unmodelled destination: nothing can be proved */
        e->precise = 0;
        return;
    }
    e->v[vi] = sv_fresh_var (c, p, e, vi);
    /* A nondet input is an exact unconstrained value of the declared type,
     * so checks depending on it are sound (assumptions constrain it). */
    if (e->clean != NULL)
    {
        e->clean[vi] = 1;
    }
}

/* ------------------------------------------------------------------------- */
/* control flow tree                                                         */
/* ------------------------------------------------------------------------- */

static struct sv_node *sv_new_node (S2 kind, S2 line)
{
    struct sv_node *n = (struct sv_node *) calloc (1, sizeof (struct sv_node));

    if (n == NULL)
    {
        return (NULL);
    }
    n->kind = kind;
    n->line = line;
    n->cond_line = -1;
    return (n);
}

/* ------------------------------------------------------------------------- */
/* hand-written loops                                                        */
/* ------------------------------------------------------------------------- */

/* Label name defined by a label-definition line, or NULL.  Mirrors the
 * SVN_LABEL classifier exactly: "(name :)" and "(:name)" (the latter
 * rejects keywords). */
static U1 *sv_label_def_name (struct sv_part *p, S2 line)
{
    S2 nt = tokenize_line (p->lines[line], sv_tokens, SV_MAXTOK);

    if (nt == 4 && sv_is (sv_tokens[2], ":") == 1 &&
        is_ident_start (sv_tokens[1][0]) == 1)
    {
        return (sv_tokens[1]);
    }
    if (nt == 4 && sv_is (sv_tokens[1], ":") == 1 &&
        is_ident_start (sv_tokens[2][0]) == 1 &&
        token_is_keyword (sv_tokens[2]) == 0)
    {
        return (sv_tokens[2]);
    }
    return (NULL);
}

/* Target label name of a jump line.  Accepted forms: "(:label jmp)",
 * "jmp :label", "(f :label jmpi)" — the name is the token after ":".
 * Returns NULL when the line holds no jmp/jmpi token or no label target. */
static U1 *sv_jmp_target_name (struct sv_part *p, S2 line)
{
    S2 nt = tokenize_line (p->lines[line], sv_tokens, SV_MAXTOK);
    S2 i;
    U1 has_jmp = 0;

    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "jmp") == 1 ||
            sv_is (sv_tokens[i], "jmpi") == 1)
        {
            has_jmp = 1;
        }
    }
    if (has_jmp == 0)
    {
        return (NULL);
    }
    for (i = 0; i + 1 < nt; i++)
    {
        if (sv_is (sv_tokens[i], ":") == 1 &&
            is_ident_start (sv_tokens[i + 1][0]) == 1 &&
            token_is_keyword (sv_tokens[i + 1]) == 0)
        {
            return (sv_tokens[i + 1]);
        }
    }
    return (NULL);
}

/* Number of lines mentioning the bare label token.  The hand-loop
 * transform only fires when the label is defined once and referenced once
 * (the back edge), so forward jumps, thread spawns and loadl references
 * keep the conservative imprecise-label behaviour. */
static S2 sv_label_ref_lines (struct sv_part *p, U1 *name)
{
    S2 i;
    S2 n = 0;

    for (i = 0; i < p->count; i++)
    {
        S2 nt = tokenize_line (p->lines[i], sv_tokens, SV_MAXTOK);
        S2 k;

        for (k = 0; k < nt; k++)
        {
            if (sv_is (sv_tokens[k], (const char *) name) == 1)
            {
                n++;
                break;
            }
        }
    }
    return (n);
}

/* True when the jump line is an unconditional "jmp" (no "jmpi" token). */
static U1 sv_line_is_jmp (struct sv_part *p, S2 line)
{
    S2 nt = tokenize_line (p->lines[line], sv_tokens, SV_MAXTOK);
    S2 i;

    for (i = 0; i < nt; i++)
    {
        if (sv_is (sv_tokens[i], "jmpi") == 1)
        {
            return (0);
        }
    }
    return (1);
}

/* Last statement of a node list, or NULL for an empty list. */
static struct sv_node *sv_list_last (struct sv_node *first)
{
    struct sv_node *n = first;

    while (n != NULL && n->next != NULL)
    {
        n = n->next;
    }
    return (n);
}

/* Try the IF-wrapped hand-written loop patterns around the current label
 * window and, on a match, return a structured loop node replacing the
 * label..IF span:
 *
 *   pre-test   (:L)  IF(cond){ body (:L jmp) }        -> SVN_FOR
 *   post-test  (:L)  body  IF(cond){ (:L jmp) }       -> SVN_DO
 *
 * The condition line is the IF line (marker "if"); the loop body excludes
 * the back-edge jump.  Returns NULL when the pattern does not match; the
 * caller then keeps the original nodes (labels stay imprecise, which is
 * sound).  On success *afterp receives the node following the span. */
static struct sv_node *sv_handloop_if (struct sv_part *p,
                                       struct sv_node *ifn,
                                       struct sv_node *lab,
                                       U1 *lab_name,
                                       struct sv_node *slice_first,
                                       struct sv_node *slice_last,
                                       struct sv_node **afterp)
{
    struct sv_node *last;
    struct sv_node *pred;
    struct sv_node *loop;
    U1 *target;

    *afterp = NULL;
    if (ifn->else_body != NULL || ifn->body == NULL)
    {
        return (NULL);
    }
    last = sv_list_last (ifn->body);
    if (last->kind != SVN_JMP || sv_line_is_jmp (p, last->line) == 0)
    {
        return (NULL);
    }
    target = sv_jmp_target_name (p, last->line);
    if (target == NULL || strcmp ((const char *) target,
                                  (const char *) lab_name) != 0)
    {
        return (NULL);
    }
    if (sv_label_ref_lines (p, lab_name) != 2)
    {
        return (NULL);
    }
    if (slice_first != NULL && ifn->body != last)
    {
        /* post-test with statements before the IF: the IF body must hold
         * the back edge only, otherwise the flow is not a clean loop */
        return (NULL);
    }
    loop = sv_new_node (slice_first == NULL ? SVN_FOR : SVN_DO, lab->line);
    if (loop == NULL)
    {
        return (NULL);
    }
    loop->cond_line = ifn->line;
    loop->cond_marker = "if";
    if (slice_first == NULL)
    {
        /* pre-test: the loop body is the IF body minus the back edge */
        if (ifn->body == last)
        {
            loop->body = NULL;
        }
        else
        {
            for (pred = ifn->body; pred->next != last; pred = pred->next)
                ;
            pred->next = NULL;
            loop->body = ifn->body;
        }
    }
    else
    {
        /* post-test: the statements between label and IF are the body.
         * The body chain must end at NULL — the successor of the whole
         * loop is reached through the loop node's own next pointer. */
        loop->body = slice_first;
        slice_last->next = NULL;
    }
    *afterp = ifn->next;
    return (loop);
}

/* Recognise hand-written loops in one statement list and replace the
 * supported idioms by structured loop nodes (see sv_handloop_if).  Runs
 * once per parsed block; nested blocks are handled by the nested
 * sv_parse_block calls.  Anything that does not match keeps the original
 * label/jump nodes, whose imprecise-label behaviour stays sound. */
static void sv_handloop_pass (struct sv_ctx *c, struct sv_part *p,
                              struct sv_node **headp)
{
    struct sv_node *prev = NULL;
    struct sv_node *n = *headp;
    struct sv_node *lab = NULL;        /* most recent label node */
    struct sv_node *lab_prev = NULL;   /* node before lab */
    struct sv_node *slice_first = NULL;
    struct sv_node *slice_last = NULL;
    U1 lab_name[MAXSTRLEN + 1];

    (void) c;
    lab_name[0] = 0;
    while (n != NULL)
    {
        struct sv_node *next = n->next;

        if (n->kind == SVN_LABEL)
        {
            U1 *nm = sv_label_def_name (p, n->line);

            if (nm != NULL)
            {
                S2 k;

                for (k = 0; nm[k] != 0 && k < MAXSTRLEN; k++)
                {
                    lab_name[k] = nm[k];
                }
                lab_name[k] = 0;
                lab = n;
                lab_prev = prev;
                slice_first = NULL;
                slice_last = NULL;
            }
            else
            {
                lab = NULL;
                lab_name[0] = 0;
            }
            prev = n;
            n = next;
            continue;
        }

        if (lab != NULL && lab_name[0] != 0)
        {
            struct sv_node *after = NULL;
            struct sv_node *loop = NULL;

            if (n->kind == SVN_IF)
            {
                loop = sv_handloop_if (p, n, lab, lab_name,
                                       slice_first, slice_last, &after);
            }
            else if (n->kind == SVN_JMP &&
                     sv_line_is_jmp (p, n->line) == 0)
            {
                /* conditional "(f :L jmpi)" back edge -> post-test loop */
                U1 *target = sv_jmp_target_name (p, n->line);

                if (target != NULL &&
                    strcmp ((const char *) target,
                            (const char *) lab_name) == 0 &&
                    sv_label_ref_lines (p, lab_name) == 2)
                {
                    loop = sv_new_node (SVN_DO, lab->line);
                    if (loop != NULL)
                    {
                        loop->cond_line = n->line;
                        loop->cond_marker = "jmpi";
                        loop->body = slice_first;
                        if (slice_last != NULL)
                        {
                            /* body chain ends at NULL; the successor is
                             * reached through the loop node's next */
                            slice_last->next = NULL;
                        }
                        after = n->next;
                    }
                }
            }
            if (loop != NULL)
            {
                loop->next = after;
                if (lab_prev != NULL)
                {
                    lab_prev->next = loop;
                }
                else
                {
                    *headp = loop;
                }
                n = loop->next;
                prev = loop;
                lab = NULL;
                lab_prev = NULL;
                slice_first = NULL;
                slice_last = NULL;
                continue;
            }
        }

        if (lab != NULL && lab_name[0] != 0 && n != lab)
        {
            if (slice_first == NULL)
            {
                slice_first = n;
            }
            slice_last = n;
        }
        prev = n;
        n = next;
    }
}

static struct sv_node *sv_parse_block (struct sv_ctx *c, struct sv_part *p,
                                       S2 *pos, S2 stops)
{
    struct sv_node *first = NULL;
    struct sv_node *last = NULL;

    (void) stops;
    if (c->nest_depth >= SV_MAX_NEST)
    {
        c->truncated = 1;
        return (NULL);
    }
    c->nest_depth++;
    while (*pos < p->count)
    {
        S2 kind = sv_classify (p->lines[*pos], NULL);
        struct sv_node *n;

        if (kind == SVSTOP_ELSE || kind == SVSTOP_ENDIF ||
            kind == SVSTOP_WHILE || kind == SVSTOP_NEXT ||
            kind == SVSTOP_CASE || kind == SVSTOP_SWITCHEND)
        {
            break;
        }
        if (kind == 0 || (kind >= SVSTOP_ELSE && kind <= SVSTOP_SWITCHEND))
        {
            (*pos)++;
            continue;
        }

        switch (kind)
        {
            case SVN_IF:
            {
                S2 here = *pos;

                n = sv_new_node (SVN_IF, here);
                if (n == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                (*pos)++;
                n->body = sv_parse_block (c, p, pos, SVSTOP_ELSE | SVSTOP_ENDIF);
                if (*pos < p->count &&
                    sv_classify (p->lines[*pos], NULL) == SVSTOP_ELSE)
                {
                    (*pos)++;
                    n->else_body = sv_parse_block (c, p, pos, SVSTOP_ENDIF);
                }
                if (*pos < p->count &&
                    sv_classify (p->lines[*pos], NULL) == SVSTOP_ENDIF)
                {
                    (*pos)++;
                }
                break;
            }
            case SVN_DO:
            {
                S2 here = *pos;

                n = sv_new_node (SVN_DO, here);
                if (n == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                (*pos)++;
                n->body = sv_parse_block (c, p, pos, SVSTOP_WHILE);
                if (*pos < p->count &&
                    sv_classify (p->lines[*pos], NULL) == SVSTOP_WHILE)
                {
                    n->cond_line = *pos;
                    (*pos)++;
                }
                break;
            }
            case SVN_FOR:
            {
                S2 here = *pos;

                /* the for-loop marker */
                if (sv_line_has (p->lines[here], "for-loop") == 1 ||
                    sv_line_has (p->lines[here], "for - loop") == 1 ||
                    (here + 2 < p->count &&
                     sv_line_has (p->lines[here], "(for - loop)") == 1))
                {
                    n = sv_new_node (SVN_FOR, here);
                    if (n == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                    (*pos)++;
                    if (*pos < p->count &&
                        sv_classify (p->lines[*pos], NULL) == SVN_FOR)
                    {
                        n->cond_line = *pos;
                        (*pos)++;
                    }
                    n->body = sv_parse_block (c, p, pos, SVSTOP_NEXT);
                    if (*pos < p->count &&
                        sv_classify (p->lines[*pos], NULL) == SVSTOP_NEXT)
                    {
                        (*pos)++;
                    }
                }
                else
                {
                    /* New syntax: the condition line is the loop itself,
                     * no "(for-loop)" marker needed. The body runs until
                     * the matching (next). */
                    n = sv_new_node (SVN_FOR, here);
                    if (n == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                    n->cond_line = here;
                    (*pos)++;
                    n->body = sv_parse_block (c, p, pos, SVSTOP_NEXT);
                    if (*pos < p->count &&
                        sv_classify (p->lines[*pos], NULL) == SVSTOP_NEXT)
                    {
                        (*pos)++;
                    }
                }
                break;
            }
            case SVN_SWITCH:
            {
                S2 here = *pos;

                n = sv_new_node (SVN_SWITCH, here);
                if (n == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                (*pos)++;
                n->cases = (struct sv_case *) calloc (SV_MAX_CASES, sizeof (struct sv_case));
                if (n->cases == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                while (*pos < p->count)
                {
                    S2 cls = sv_classify (p->lines[*pos], NULL);

                    if (cls == SVSTOP_SWITCHEND)
                    {
                        (*pos)++;
                        break;
                    }
                    if (cls == SVSTOP_CASE)
                    {
                        if (n->ncases >= SV_MAX_CASES)
                        {
                            c->truncated = 1;
                            (*pos)++;
                            continue;
                        }
                        n->cases[n->ncases].line = *pos;
                        (*pos)++;
                        n->cases[n->ncases].body = sv_parse_block (c, p, pos,
                                                                   SVSTOP_CASE | SVSTOP_SWITCHEND);
                        n->ncases++;
                    }
                    else
                    {
                        (*pos)++;
                    }
                }
                break;
            }
            default:
                n = sv_new_node (kind, *pos);
                if (n == NULL) { c->truncated = 1; c->nest_depth--; return (first); }
                (*pos)++;
                break;
        }

        if (n != NULL)
        {
            if (first == NULL)
            {
                first = n;
            }
            else
            {
                last->next = n;
            }
            last = n;
        }
    }
    sv_handloop_pass (c, p, &first);
    c->nest_depth--;
    return (first);
}

/* ------------------------------------------------------------------------- */
/* symbolic execution                                                        */
/* ------------------------------------------------------------------------- */

static struct sv_list sv_exec_block (struct sv_ctx *c, struct sv_part *p,
                                     struct sv_node *first, struct sv_list in);

static U1 sv_branch_possible (struct sv_ctx *c, struct sv_env *e,
                              Z3_ast cond, U1 want_true)
{
    Z3_ast q = want_true == 1 ? cond : sv_not (c, cond);
    Z3_ast pc = sv_and (c, e->pc, q);
    S2 r = sv_check (c, pc, NULL);

    if (r == 0)
    {
        return (0);
    }
    return (1);
}

static void sv_collect_paths (struct sv_ctx *c, struct sv_list *body_out,
                              struct sv_list *cont, struct sv_list *out)
{
    S2 i;

    for (i = 0; i < body_out->n; i++)
    {
        struct sv_env *e = body_out->e[i];

        if (e->esc == SV_ESC_NONE)
        {
            sv_list_add (c, cont, e);
        }
        else
        {
            sv_list_add (c, out, e);
        }
    }
    free (body_out->e);
    body_out->e = NULL;
    body_out->n = 0;
    body_out->cap = 0;
}

/* Contract guards: by L1VM convention the then branch of the guard if inside
 * a (precondition)/(postcondition) region is the abort-on-violation path.
 * A provably dead else branch means the guard always aborts, so the contract
 * can never be met (FAIL); a provably dead then branch means the contract
 * holds on every feasible path (PASS). Contract regions report
 * contract-specific VCs instead of the generic dead-branch diagnostic. */
static void sv_contract_check (struct sv_ctx *c, U1 region,
                               U1 then_ok, U1 else_ok)
{
    U1 name[LV_VC_NAME_MAX];
    U1 status;
    U1 kind;
    const char *short_name;
    const char *msg;

    if (then_ok == 1 && else_ok == 0)
    {
        status = LV_VC_FAIL;
    }
    else if (then_ok == 0 && else_ok == 1)
    {
        status = LV_VC_PASS;
    }
    else
    {
        return;             /* both branches possible: nothing to prove */
    }

    if (region == SV_REGION_PRE)
    {
        kind = LV_VC_PRE;
        short_name = "contract.pre";
        msg = (status == LV_VC_FAIL) ?
              "precondition violated on every feasible path" :
              "precondition holds on every feasible path";
    }
    else
    {
        kind = LV_VC_POST;
        short_name = "contract.post";
        msg = (status == LV_VC_FAIL) ?
              "postcondition violated on every feasible path" :
              "postcondition holds on every feasible path";
    }

    if (c->cur_unroll >= 0 && linter_bmc_cfg.bmc == 1)
    {
        snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.%.40s.%lld#%d",
                  c->cur_func, short_name, (long long) c->cur_line,
                  (int) c->cur_unroll);
    }
    else
    {
        snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.%.40s.%lld",
                  c->cur_func, short_name, (long long) c->cur_line);
    }
    name[LV_VC_NAME_MAX - 1] = 0;
    vc_add (c, kind, LV_REASON_SOLVER, (const char *) name,
            (S2) c->cur_line, c->cur_unroll, status, msg, NULL, 0);
}

static void sv_exec_if (struct sv_ctx *c, struct sv_part *p,
                        struct sv_node *n, struct sv_env *e,
                        struct sv_list *cont, struct sv_list *out)
{
    S2 nt;
    struct sv_val v;
    Z3_ast cond = NULL;
    U1 ok = 0;
    U1 then_ok = 1;
    U1 else_ok = 1;

    nt = tokenize_line (p->lines[n->line], sv_tokens, SV_MAXTOK);
    sv_set_line (c, p, n->line);
    v = sv_line_condition (c, p, e, nt, sv_tokens, "if");
    if (v.ok == 1)
    {
        cond = sv_to_bool (c, v);
        ok = (U1) (cond != NULL);
    }
    if (ok == 0)
    {
        e->precise = 0;
    }

    if (ok == 1 && e->precise == 1 && c->truncated == 0)
    {
        U1 region = sv_line_region (p, n->line);

        then_ok = sv_branch_possible (c, e, cond, 1);
        else_ok = sv_branch_possible (c, e, cond, 0);

        if (region == SV_REGION_PRE || region == SV_REGION_POST)
        {
            sv_contract_check (c, region, then_ok, else_ok);
        }
        else if (then_ok == 0 && else_ok == 1)
        {
            sv_report (c, LV_VC_DEAD_BRANCH, LV_REASON_SOLVER, "dead.then",
                       "condition is always false, the then branch is dead code");
        }
        else if (then_ok == 1 && else_ok == 0)
        {
            sv_report (c, LV_VC_DEAD_BRANCH, LV_REASON_SOLVER, "dead.else",
                       "condition is always true, the else branch is dead code");
        }
    }

    if (then_ok == 0 && else_ok == 0)
    {
        return;
    }

    /* then branch */
    if (then_ok == 1)
    {
        struct sv_env *te = sv_env_clone (c, p, e);
        struct sv_list branch;
        struct sv_list body_out;

        if (te != NULL)
        {
            if (ok == 1)
            {
                te->pc = sv_and (c, e->pc, cond);
            }
            else
            {
                te->precise = 0;
            }
            te->esc = SV_ESC_NONE;
            memset (&branch, 0, sizeof (branch));
            sv_list_add (c, &branch, te);
            body_out = sv_exec_block (c, p, n->body, branch);
            sv_collect_paths (c, &body_out, cont, out);
        }
    }

    /* else branch */
    if (else_ok == 1)
    {
        struct sv_env *ee = sv_env_clone (c, p, e);
        struct sv_list branch;
        struct sv_list body_out;

        if (ee != NULL)
        {
            if (ok == 1)
            {
                ee->pc = sv_and (c, e->pc, sv_not (c, cond));
            }
            else
            {
                ee->precise = 0;
            }
            ee->esc = SV_ESC_NONE;
            memset (&branch, 0, sizeof (branch));
            sv_list_add (c, &branch, ee);
            body_out = sv_exec_block (c, p, n->else_body, branch);
            sv_collect_paths (c, &body_out, cont, out);
        }
    }
}

static U1 sv_loop_condition (struct sv_ctx *c, struct sv_part *p,
                             struct sv_node *n, struct sv_env *e,
                             Z3_ast *cond_out)
{
    S2 nt;
    struct sv_val v;
    Z3_ast cond = NULL;
    U1 ok = 0;

    *cond_out = NULL;
    if (n->cond_line < 0 || n->cond_line >= p->count)
    {
        e->precise = 0;
        return (0);
    }
    nt = tokenize_line (p->lines[n->cond_line], sv_tokens, SV_MAXTOK);
    sv_set_line (c, p, n->cond_line);
    v = sv_line_condition (c, p, e, nt, sv_tokens,
                           n->cond_marker != NULL ? n->cond_marker
                                                  : (n->kind == SVN_DO ? "while"
                                                                       : "for"));
    if (v.ok == 1)
    {
        cond = sv_to_bool (c, v);
        ok = (U1) (cond != NULL);
    }
    if (ok == 0)
    {
        e->precise = 0;
        return (0);
    }
    *cond_out = cond;
    return (1);
}

/* CBMC-style unwinding assertion: at the last unrolled copy of a loop the
 * condition must be false. SAT means a longer trace exists, which is reported
 * as UNKNOWN unless --unwinding-assertions=fatal was requested. */
static void sv_unwind_check (struct sv_ctx *c, struct sv_part *p,
                             struct sv_node *n, struct sv_env *be,
                             Z3_ast cond)
{
    U1 name[64];
    S8 saved_line = c->cur_line;
    U1 *saved_text = c->cur_text;
    U1 saved_file = c->cur_file_index;
    S2 saved_unroll = c->cur_unroll;

    if (linter_bmc_cfg.bmc == 0 || be->precise == 0 || c->truncated == 1)
    {
        return;
    }
    if (c->cur_unroll != c->unroll - 1)
    {
        return;
    }
    if (n->cond_line >= 0)
    {
        sv_set_line (c, p, n->cond_line);
    }
    snprintf ((char *) name, sizeof (name), "unwinding");
    vc_check (c, p, be, LV_VC_UNWIND, (const char *) name,
              (S2) c->cur_line, be->pc, sv_not (c, cond),
              "loop unwinding bound exceeded");
    c->cur_line = saved_line;
    c->cur_text = saved_text;
    c->cur_file_index = saved_file;
    c->cur_unroll = saved_unroll;
}

/* ------------------------------------------------------------------------- */
/* loop-range tail check                                                     */
/* ------------------------------------------------------------------------- */

/* When the unroll budget is exhausted while the loop is still live, execute
 * the body once symbolically over the counter's full reachable range (loop
 * condition + monotonic +-1 step) instead of only reporting an unwinding
 * UNKNOWN. A FAIL there is a genuine violation at some iteration. Unrecognised
 * shapes bail out to the old UNKNOWN behaviour, so the analysis stays sound.
 * See the LOOP-RANGE TAIL CHECK plan in TODO.txt. */

#define SV_TAIL_MAX_REC   192
#define SV_TAIL_MAX_IDS   6
#define SV_TAIL_MAX_VARS  64

struct sv_tail_rec
{
    S2 is_assign;               /* line contains an assignment              */
    S2 is_access;               /* line contains a declared-array access    */
    S2 pos;                     /* index of the enclosing top-level node    */
    S2 direct;                  /* 1 = direct top-level statement           */
    S2 line;                    /* source line index                        */
    S2 dest_vi;                 /* assignment destination (-1 = unknown)    */
    S2 n_ids;                   /* number of identifiers in ids[]           */
    S2 ids[SV_TAIL_MAX_IDS];    /* identifier var indices (-1 = unknown)    */
};

struct sv_tail_scan
{
    S2 n;
    S2 bail;
    struct sv_tail_rec rec[SV_TAIL_MAX_REC];
};

/* Atomic condition operand: identifier (non-keyword) or number literal. */
static U1 sv_tail_atomic (U1 *tok)
{
    return (((is_ident_start (tok[0]) == 1 &&
              token_is_keyword (tok) == 0) ||
             is_number_token (tok) == 1) ? 1 : 0);
}

/* Find the single comparison operator within toks[start..end]. The operands
 * are the two tokens immediately before it (RPN "A B <" means "A < B") and
 * must both be atomic. Only <, <=, >, >= are accepted; ==/!= or several
 * comparisons cause a bail. Returns the operator position, or -1. */
static S2 sv_tail_find_cmp (S2 nt, U1 toks[][MAXSTRLEN + 1],
                            S2 start, S2 end)
{
    S2 i;
    S2 m = -1;
    S2 ncmp = 0;

    (void) nt;
    for (i = start; i <= end; i++)
    {
        if (sv_is (toks[i], "<") == 1 || sv_is (toks[i], "<=") == 1 ||
            sv_is (toks[i], ">") == 1 || sv_is (toks[i], ">=") == 1 ||
            sv_is (toks[i], "==") == 1 || sv_is (toks[i], "!=") == 1)
        {
            ncmp++;
            if (ncmp > 1)
            {
                return (-1);
            }
            m = i;
        }
    }
    if (ncmp != 1 || m < 0)
    {
        return (-1);
    }
    if (sv_is (toks[m], "==") == 1 || sv_is (toks[m], "!=") == 1)
    {
        return (-1);
    }
    if (m - 2 < start)
    {
        return (-1);
    }
    if (sv_tail_atomic (toks[m - 2]) == 0 ||
        sv_tail_atomic (toks[m - 1]) == 0)
    {
        return (-1);
    }
    return (m);
}

/* Scan one statement line and record assignments and array accesses,
 * mirroring sv_apply_group (assignment) and sv_bounds_check (access). */
static void sv_tail_stmt (struct sv_part *p, S2 line, S2 pos, S2 direct,
                          struct sv_tail_scan *sc)
{
    U1 *ln = p->lines[line];
    S2 nt;
    S2 i;
    S2 start;
    S2 end;
    S2 op = -1;
    S2 open = -1;
    S2 close = -1;
    struct sv_tail_rec *r;

    /* String literals can hide brackets; keep clear of them. */
    if (strchr ((const char *) ln, '"') != NULL &&
        (strchr ((const char *) ln, '[') != NULL ||
         strchr ((const char *) ln, '=') != NULL))
    {
        sc->bail = 1;
        return;
    }

    nt = tokenize_line (ln, sv_tokens, SV_MAXTOK);
    if (nt <= 0)
    {
        return;
    }

    /* First array access "name [ off ]" (mirror of sv_bounds_check). */
    for (i = 1; i + 1 < nt; i++)
    {
        S2 depth;
        S2 j;

        if (sv_is (sv_tokens[i], "[") != 1 ||
            is_ident_start (sv_tokens[i - 1][0]) != 1)
        {
            continue;
        }
        depth = 0;
        for (j = i; j < nt; j++)
        {
            if (sv_is (sv_tokens[j], "[") == 1)
            {
                depth++;
            }
            else if (sv_is (sv_tokens[j], "]") == 1)
            {
                depth--;
                if (depth == 0)
                {
                    open = i;
                    close = j;
                    break;
                }
            }
        }
        if (open >= 0)
        {
            break;
        }
    }

    /* Strip outer parens; the last "=" / ":=" is the assignment operator. */
    start = 0;
    end = nt - 1;
    if (sv_is (sv_tokens[start], "(") == 1 &&
        find_close_paren (nt, sv_tokens, start) == end)
    {
        start++;
        end--;
    }
    if (start <= end)
    {
        for (i = start; i <= end; i++)
        {
            if (sv_is (sv_tokens[i], ":=") == 1 ||
                sv_is (sv_tokens[i], "=") == 1)
            {
                op = i;
            }
        }
    }

    if (op <= start && open < 0)
    {
        return;                     /* nothing to record */
    }
    if (sc->n >= SV_TAIL_MAX_REC)
    {
        sc->bail = 1;
        return;
    }
    r = &sc->rec[sc->n++];
    memset (r, 0, sizeof (*r));
    r->pos = pos;
    r->direct = direct;
    r->line = line;

    if (op > start)
    {
        S2 dest = op - 1;
        S2 dest_vi = -1;

        if (sv_is (sv_tokens[dest], "]") == 1)
        {
            /* Element write: attribute it to the array/pointer variable. */
            S2 depth = 0;
            S2 o2 = -1;

            for (i = dest; i >= 0; i--)
            {
                if (sv_is (sv_tokens[i], "]") == 1)
                {
                    depth++;
                }
                else if (sv_is (sv_tokens[i], "[") == 1)
                {
                    depth--;
                    if (depth == 0)
                    {
                        o2 = i;
                        break;
                    }
                }
            }
            if (o2 >= 1)
            {
                dest_vi = sv_find_var (p, sv_tokens[o2 - 1]);
            }
        }
        else if (is_ident_start (sv_tokens[dest][0]) == 1)
        {
            dest_vi = sv_find_var (p, sv_tokens[dest]);
        }
        if (sv_is (sv_tokens[dest], "]") == 1 ||
            is_ident_start (sv_tokens[dest][0]) == 1)
        {
            S2 kk;

            r->is_assign = 1;
            r->dest_vi = dest_vi;
            for (kk = start; kk <= op - 2; kk++)
            {
                if (is_ident_start (sv_tokens[kk][0]) == 1 &&
                    token_is_keyword (sv_tokens[kk]) == 0 &&
                    is_number_token (sv_tokens[kk]) == 0)
                {
                    if (r->n_ids >= SV_TAIL_MAX_IDS)
                    {
                        sc->bail = 1;
                        return;
                    }
                    r->ids[r->n_ids] = sv_find_var (p, sv_tokens[kk]);
                    r->n_ids++;
                }
            }
        }
    }

    if (open >= 0 && close >= open + 2)
    {
        S2 vi = sv_find_var (p, sv_tokens[open - 1]);

        if (vi >= 0 && p->vars[vi].is_array == 1)
        {
            r->is_access = 1;
            for (i = open + 1; i <= close - 1; i++)
            {
                if (sv_is (sv_tokens[i], "[") == 1)
                {
                    sc->bail = 1;   /* nested access inside the offset */
                    return;
                }
                if (is_ident_start (sv_tokens[i][0]) == 1 &&
                    token_is_keyword (sv_tokens[i]) == 0 &&
                    is_number_token (sv_tokens[i]) == 0)
                {
                    if (r->n_ids >= SV_TAIL_MAX_IDS)
                    {
                        sc->bail = 1;
                        return;
                    }
                    r->ids[r->n_ids] = sv_find_var (p, sv_tokens[i]);
                    r->n_ids++;
                }
            }
        }
    }
}

/* Walk the whole body node tree, recording assignments and accesses.
 * pos = index of the enclosing top-level chain node (-1 at the top). */
static void sv_tail_walk (struct sv_part *p, struct sv_node *n, S2 pos,
                          struct sv_tail_scan *sc)
{
    S2 idx;

    for (idx = 0; n != NULL; n = n->next, idx++)
    {
        S2 here = (pos < 0) ? idx : pos;

        switch (n->kind)
        {
            case SVN_STMT:
                sv_tail_stmt (p, n->line, here, (pos < 0) ? 1 : 0, sc);
                break;
            case SVN_IF:
                sv_tail_walk (p, n->body, here, sc);
                sv_tail_walk (p, n->else_body, here, sc);
                break;
            case SVN_DO:
            case SVN_FOR:
                sv_tail_walk (p, n->body, here, sc);
                break;
            case SVN_SWITCH:
                {
                    S2 ci;

                    for (ci = 0; ci < n->ncases; ci++)
                    {
                        sv_tail_walk (p, n->cases[ci].body, here, sc);
                    }
                }
                break;
            case SVN_ASSERT:
            case SVN_ASSUME:
            case SVN_BREAK:
            case SVN_RETURN:
                break;
            default:
                /* JMP, LABEL, NONDET and unknown shapes: unstructured or
                 * writing — bail out conservatively. */
                sc->bail = 1;
                return;
        }
        if (sc->bail == 1)
        {
            return;
        }
    }
}

/* Extract the loop comparison "op1 OP op2" from the loop condition. Handles
 * direct comparison condition lines and the jmpi flag indirection
 * ("(f :L jmpi)" with a single "(cond) f =" assignment in the body).
 * Returns 1 on success. */
static S2 sv_tail_get_cond (struct sv_part *p, struct sv_node *n,
                            struct sv_tail_scan *sc,
                            U1 *op1, U1 *op2, U1 *opstr)
{
    S2 nt;
    S2 m;
    S2 i;
    S2 cnt;
    S2 only = -1;
    S2 start;
    S2 end;
    S2 aop;
    S2 flag_vi;

    if (n->cond_line < 0 || n->cond_line >= p->count)
    {
        return (0);
    }
    nt = tokenize_line (p->lines[n->cond_line], sv_tokens, SV_MAXTOK);
    if (nt <= 0)
    {
        return (0);
    }

    if (n->cond_marker != NULL &&
        strcmp (n->cond_marker, "jmpi") == 0)
    {
        /* "(f :L jmpi)": resolve the flag through its single body
         * assignment "(cond) f =". */
        if (nt < 3 || sv_is (sv_tokens[0], "(") != 1 ||
            sv_is (sv_tokens[2], ":") != 1 ||
            is_ident_start (sv_tokens[1][0]) != 1 ||
            token_is_keyword (sv_tokens[1]) == 1)
        {
            return (0);
        }
        flag_vi = sv_find_var (p, sv_tokens[1]);
        if (flag_vi < 0)
        {
            return (0);
        }
        cnt = 0;
        for (i = 0; i < sc->n; i++)
        {
            if (sc->rec[i].is_assign == 1 &&
                sc->rec[i].dest_vi == flag_vi)
            {
                cnt++;
                only = i;
            }
        }
        if (cnt != 1)
        {
            return (0);
        }
        nt = tokenize_line (p->lines[sc->rec[only].line],
                            sv_tokens, SV_MAXTOK);
        if (nt <= 0)
        {
            return (0);
        }
        start = 0;
        end = nt - 1;
        if (sv_is (sv_tokens[start], "(") == 1 &&
            find_close_paren (nt, sv_tokens, start) == end)
        {
            start++;
            end--;
        }
        aop = -1;
        for (i = start; i <= end; i++)
        {
            if (sv_is (sv_tokens[i], ":=") == 1 ||
                sv_is (sv_tokens[i], "=") == 1)
            {
                aop = i;
            }
        }
        if (aop <= start)
        {
            return (0);
        }
        m = sv_tail_find_cmp (nt, sv_tokens, start, aop - 2);
        if (m < 0)
        {
            return (0);
        }
        strncpy ((char *) op1, (const char *) sv_tokens[m - 2], MAXSTRLEN);
        op1[MAXSTRLEN] = '\0';
        strncpy ((char *) op2, (const char *) sv_tokens[m - 1], MAXSTRLEN);
        op2[MAXSTRLEN] = '\0';
        strncpy ((char *) opstr, (const char *) sv_tokens[m], 7);
        opstr[7] = '\0';
        return (1);
    }

    /* Direct comparison condition line. */
    m = sv_tail_find_cmp (nt, sv_tokens, 0, nt - 1);
    if (m < 0)
    {
        return (0);
    }
    strncpy ((char *) op1, (const char *) sv_tokens[m - 2], MAXSTRLEN);
    op1[MAXSTRLEN] = '\0';
    strncpy ((char *) op2, (const char *) sv_tokens[m - 1], MAXSTRLEN);
    op2[MAXSTRLEN] = '\0';
    strncpy ((char *) opstr, (const char *) sv_tokens[m], 7);
    opstr[7] = '\0';
    return (1);
}

/* Validate the single counter assignment "counter = counter +- X" (or the
 * commutative "counter = X + counter") and return the concrete step (+-1).
 * X must resolve to a numeral; anything else bails. Returns 1 on success. */
static S2 sv_tail_step (struct sv_ctx *c, struct sv_part *p,
                        struct sv_env *tail_base, S2 line,
                        U1 *counter, S2 *step_out)
{
    U1 *A;
    U1 *B;
    U1 *opr;
    U1 *X;
    S2 nt;
    S2 start;
    S2 end;
    S2 op = -1;
    S2 i;
    S2 sign;
    S8 xval;

    nt = tokenize_line (p->lines[line], sv_tokens, SV_MAXTOK);
    if (nt <= 0)
    {
        return (0);
    }
    start = 0;
    end = nt - 1;
    if (sv_is (sv_tokens[start], "(") == 1 &&
        find_close_paren (nt, sv_tokens, start) == end)
    {
        start++;
        end--;
    }
    if (start > end)
    {
        return (0);
    }
    for (i = start; i <= end; i++)
    {
        if (sv_is (sv_tokens[i], ":=") == 1 ||
            sv_is (sv_tokens[i], "=") == 1)
        {
            op = i;
        }
    }
    if (op <= start)
    {
        return (0);
    }
    /* Destination must be the counter. */
    if (sv_is (sv_tokens[op - 1], (const char *) counter) != 1)
    {
        return (0);
    }
    /* Expression range must be exactly "( A B +- )" or "A B +-". */
    {
        S2 s = start;
        S2 e2 = op - 2;
        S2 cnt = e2 - s + 1;

        if (e2 < s)
        {
            return (0);
        }
        if (cnt == 5 && sv_is (sv_tokens[s], "(") == 1 &&
            sv_is (sv_tokens[e2], ")") == 1)
        {
            A = sv_tokens[s + 1];
            B = sv_tokens[s + 2];
            opr = sv_tokens[s + 3];
        }
        else if (cnt == 3)
        {
            A = sv_tokens[s];
            B = sv_tokens[s + 1];
            opr = sv_tokens[s + 2];
        }
        else
        {
            return (0);
        }
        if (sv_is (opr, "+") == 1)
        {
            sign = 1;
        }
        else if (sv_is (opr, "-") == 1)
        {
            sign = -1;
        }
        else
        {
            return (0);
        }

        if (sv_is (A, (const char *) counter) == 1)
        {
            X = B;
        }
        else if (sv_is (B, (const char *) counter) == 1 && sign == 1)
        {
            X = A;
        }
        else
        {
            return (0);   /* "X - counter" overwrites, it does not increment */
        }
        if (sv_is (X, (const char *) counter) == 1)
        {
            return (0);   /* counter = counter + counter */
        }

        if (is_number_token (X) == 1)
        {
            char *endptr = NULL;

            xval = strtoll ((const char *) X, &endptr, 10);
            if (endptr == NULL || *endptr != '\0')
            {
                return (0);
            }
        }
        else if (is_ident_start (X[0]) == 1 &&
                 token_is_keyword (X) == 0)
        {
            S2 vix = sv_find_var (p, X);
            Z3_ast ax;
            int64_t v64;
            U1 ok64;

            if (vix < 0)
            {
                return (0);
            }
            ax = tail_base->v[vix];
            if (ax == NULL)
            {
                return (0);
            }
            if (Z3_get_ast_kind (c->z3, ax) != Z3_NUMERAL_AST)
            {
                return (0);
            }
            ok64 = (U1) Z3_get_numeral_int64 (c->z3, ax, &v64);
            if (ok64 == 0)
            {
                return (0);
            }
            xval = (S8) v64;
        }
        else
        {
            return (0);
        }
        *step_out = (S2) (sign * xval);
        return ((*step_out == 1 || *step_out == -1) ? 1 : 0);
    }
}

/* Build "lhs OP rhs" with OP reversed when flip is set (the source condition
 * had the counter as its right operand, i.e. "rhs OP lhs"). */
static Z3_ast sv_tail_cmp_ast (struct sv_ctx *c, U1 *op, U1 flip,
                               Z3_ast lhs, Z3_ast rhs)
{
    if (flip == 0)
    {
        if (sv_is (op, "<") == 1)
        {
            return (Z3_mk_bvslt (c->z3, lhs, rhs));
        }
        if (sv_is (op, "<=") == 1)
        {
            return (Z3_mk_bvsle (c->z3, lhs, rhs));
        }
        if (sv_is (op, ">") == 1)
        {
            return (Z3_mk_bvsgt (c->z3, lhs, rhs));
        }
        return (Z3_mk_bvsge (c->z3, lhs, rhs));
    }
    if (sv_is (op, "<") == 1)
    {
        return (Z3_mk_bvsgt (c->z3, lhs, rhs));
    }
    if (sv_is (op, "<=") == 1)
    {
        return (Z3_mk_bvsge (c->z3, lhs, rhs));
    }
    if (sv_is (op, ">") == 1)
    {
        return (Z3_mk_bvslt (c->z3, lhs, rhs));
    }
    return (Z3_mk_bvsle (c->z3, lhs, rhs));
}

static U1 sv_loop_tail_check (struct sv_ctx *c, struct sv_part *p,
                                struct sv_node *n, struct sv_env *tail_base)
{
    U1 op1[MAXSTRLEN + 1];
    U1 op2[MAXSTRLEN + 1];
    U1 opstr[8];
    U1 counter[MAXSTRLEN + 1];
    U1 bound[MAXSTRLEN + 1];
    S2 v1;
    S2 v2;
    S2 counter_vi = -1;
    S2 bound_vi = -1;
    S2 self1 = 0;
    S2 self2 = 0;
    S2 step = 0;
    S2 i;
    S2 j;
    S2 wi;
    S2 ci;
    S2 nwrite;
    S2 nvars_w = 0;
    S2 num_bound = 0;
    S2 found;
    S8 bnd_val = 0;
    U1 flip = 0;
    U1 pr = 1;
    Z3_ast c_sym;
    Z3_ast e_ast;
    Z3_ast bnd_ast = NULL;
    Z3_ast cons = NULL;
    struct sv_env *tail;
    struct sv_list tin;
    struct sv_list tout;
    S8 saved_line = c->cur_line;
    U1 *saved_text = c->cur_text;
    U1 saved_file = c->cur_file_index;
    S2 saved_unroll = c->cur_unroll;
    struct sv_tail_scan sc;
    S2 wvi[SV_TAIL_MAX_VARS];
    U1 dflag[SV_TAIL_MAX_VARS];
    S2 drec[SV_TAIL_MAX_VARS];
    S2 nt2;

    memset (&sc, 0, sizeof (sc));
    sv_tail_walk (p, n->body, -1, &sc);
    if (sc.bail == 1 || sc.n == 0)
    {
        return (0);
    }
    if (sv_tail_get_cond (p, n, &sc, op1, op2, opstr) == 0)
    {
        return (0);
    }

    /* The condition variable (flag of the indirect forms) must not be read
     * anywhere in the body: it is recomputed by the condition line, which
     * the tail execution does not run. */
    {
        const char *marker = (n->cond_marker != NULL)
                                 ? n->cond_marker
                                 : ((n->kind == SVN_DO) ? "while" : "for");
        S2 m2 = -1;
        S2 cvar_vi = -2;

        nt2 = tokenize_line (p->lines[n->cond_line], sv_tokens, SV_MAXTOK);
        for (i = 0; i < nt2; i++)
        {
            if (sv_is (sv_tokens[i], marker) == 1)
            {
                m2 = i;
            }
        }
        if (m2 < 0)
        {
            return (0);
        }
        if (strcmp (marker, "jmpi") == 0)
        {
            if (nt2 >= 2 && is_ident_start (sv_tokens[1][0]) == 1 &&
                token_is_keyword (sv_tokens[1]) == 0)
            {
                cvar_vi = sv_find_var (p, sv_tokens[1]);
            }
        }
        else if (m2 >= 1 && is_ident_start (sv_tokens[m2 - 1][0]) == 1 &&
                 token_is_keyword (sv_tokens[m2 - 1]) == 0)
        {
            cvar_vi = sv_find_var (p, sv_tokens[m2 - 1]);
        }
        if (cvar_vi >= 0)
        {
            for (i = 0; i < sc.n; i++)
            {
                for (j = 0; j < sc.rec[i].n_ids; j++)
                {
                    if (sc.rec[i].ids[j] == cvar_vi)
                    {
                        return (0);
                    }
                }
            }
        }
    }

    /* Counter = the condition operand the body self-assigns
     * ("counter = counter +- X"). */
    v1 = sv_find_var (p, op1);
    v2 = sv_find_var (p, op2);
    for (i = 0; i < sc.n; i++)
    {
        if (sc.rec[i].is_assign == 0)
        {
            continue;
        }
        if (sc.rec[i].dest_vi == v1 && v1 >= 0)
        {
            for (j = 0; j < sc.rec[i].n_ids; j++)
            {
                if (sc.rec[i].ids[j] == v1)
                {
                    self1 = 1;
                }
            }
        }
        else if (sc.rec[i].dest_vi == v2 && v2 >= 0)
        {
            for (j = 0; j < sc.rec[i].n_ids; j++)
            {
                if (sc.rec[i].ids[j] == v2)
                {
                    self2 = 1;
                }
            }
        }
    }
    if (self1 == 1 && self2 == 0)
    {
        counter_vi = v1;
    }
    else if (self2 == 1 && self1 == 0)
    {
        counter_vi = v2;
    }
    else
    {
        return (0); /* neither operand self-assigns, or both do */
    }
    if (p->vars[counter_vi].modeled == 0 ||
        p->vars[counter_vi].is_array == 1)
    {
        return (0);
    }
    strncpy ((char *) counter, (const char *) p->vars[counter_vi].name,
             MAXSTRLEN);
    counter[MAXSTRLEN] = '\0';

    /* Bound = the other operand: a number, or a modelled non-array variable
     * that the body does not write. */
    if (counter_vi == v1)
    {
        num_bound = (is_number_token (op2) == 1) ? 1 : 0;
        bound_vi = (num_bound == 0) ? v2 : -1;
        strncpy ((char *) bound, (const char *) op2, MAXSTRLEN);
        bound[MAXSTRLEN] = '\0';
    }
    else
    {
        num_bound = (is_number_token (op1) == 1) ? 1 : 0;
        bound_vi = (num_bound == 0) ? v1 : -1;
        strncpy ((char *) bound, (const char *) op1, MAXSTRLEN);
        bound[MAXSTRLEN] = '\0';
    }
    if (num_bound == 0)
    {
        if (bound_vi < 0 || bound_vi == counter_vi)
        {
            return (0);
        }
        for (i = 0; i < sc.n; i++)
        {
            if (sc.rec[i].is_assign == 1 &&
                sc.rec[i].dest_vi == bound_vi)
            {
                return (0); /* bound written inside the body */
            }
        }
    }

    /* The counter must be written exactly once in the body: the increment. */
    nwrite = 0;
    ci = -1;
    for (i = 0; i < sc.n; i++)
    {
        if (sc.rec[i].is_assign == 1 &&
            sc.rec[i].dest_vi == counter_vi)
        {
            nwrite++;
            ci = i;
        }
    }
    if (nwrite != 1)
    {
        return (0);
    }
    if (sv_tail_step (c, p, tail_base, sc.rec[ci].line, counter,
                      &step) == 0)
    {
        return (0);
    }
    e_ast = tail_base->v[counter_vi];
    if (e_ast == NULL)
    {
        return (0);
    }

    /* W = every variable the body assigns (known destinations only). */
    for (i = 0; i < sc.n; i++)
    {
        if (sc.rec[i].is_assign == 0 || sc.rec[i].dest_vi < 0)
        {
            continue;
        }
        for (wi = 0; wi < nvars_w; wi++)
        {
            if (wvi[wi] == sc.rec[i].dest_vi)
            {
                break;
            }
        }
        if (wi == nvars_w)
        {
            if (nvars_w >= SV_TAIL_MAX_VARS)
            {
                return (0);
            }
            wvi[nvars_w++] = sc.rec[i].dest_vi;
        }
    }

    /* D = the W members written exactly once, reading only the counter and
     * non-written variables: their value is a function of the counter alone,
     * so the first symbolic body execution represents every iteration. */
    for (wi = 0; wi < nvars_w; wi++)
    {
        S2 w = wvi[wi];
        S2 cnt = 0;
        S2 rec_i = -1;
        S2 ok = 1;
        S2 kk;
        S2 jj;

        for (i = 0; i < sc.n; i++)
        {
            if (sc.rec[i].is_assign == 1 &&
                sc.rec[i].dest_vi == w)
            {
                cnt++;
                rec_i = i;
            }
        }
        if (cnt != 1)
        {
            dflag[wi] = 0;
            drec[wi] = -1;
            continue;
        }
        for (kk = 0; kk < sc.rec[rec_i].n_ids; kk++)
        {
            S2 id = sc.rec[rec_i].ids[kk];

            if (id == counter_vi || id < 0)
            {
                continue;
            }
            for (jj = 0; jj < nvars_w; jj++)
            {
                if (wvi[jj] == id)
                {
                    ok = 0;   /* expression reads another written variable */
                    break;
                }
            }
            if (ok == 0)
            {
                break;
            }
        }
        dflag[wi] = ok;
        drec[wi] = rec_i;
    }

    /* Every access offset may read only the counter, non-written variables,
     * and D members; a D member must be written by a direct top-level
     * statement before the access. */
    for (i = 0; i < sc.n; i++)
    {
        if (sc.rec[i].is_access == 0)
        {
            continue;
        }
        for (j = 0; j < sc.rec[i].n_ids; j++)
        {
            S2 id = sc.rec[i].ids[j];

            if (id == counter_vi || id < 0)
            {
                continue;
            }
            found = -1;
            for (wi = 0; wi < nvars_w; wi++)
            {
                if (wvi[wi] == id)
                {
                    found = wi;
                    break;
                }
            }
            if (found < 0)
            {
                continue;           /* invariant: entry value */
            }
            if (dflag[found] == 0)
            {
                return (0); /* impure or multi-written offset input */
            }
            if (sc.rec[drec[found]].direct == 0)
            {
                return (0);
            }
            if (sc.rec[drec[found]].pos >= sc.rec[i].pos)
            {
                return (0);
            }
        }
    }

    /* The bound must be a concrete numeral. */
    if (num_bound == 1)
    {
        char *endptr = NULL;

        bnd_val = strtoll ((const char *) bound, &endptr, 10);
        if (endptr == NULL || *endptr != '\0')
        {
            return (0);
        }
    }
    else
    {
        int64_t v64;
        U1 ok64;
        U1 cln = 0;

        bnd_ast = sv_lookup (c, p, tail_base, bound, &pr, &cln);
        if (pr == 0 || bnd_ast == NULL)
        {
            return (0);
        }
        if (Z3_get_ast_kind (c->z3, bnd_ast) != Z3_NUMERAL_AST)
        {
            return (0);
        }
        ok64 = (U1) Z3_get_numeral_int64 (c->z3, bnd_ast, &v64);
        if (ok64 == 0)
        {
            return (0);
        }
        bnd_val = (S8) v64;
    }
    bnd_ast = sv_num (c, bnd_val);

    /* Counter range: condition holds, and the monotonic +-1 step reaches
     * every value between the entry value and the bound. */
    flip = (counter_vi == v2) ? 1 : 0;
    c_sym = sv_fresh (c, p, (U1 *) "tail_ctr");
    cons = sv_tail_cmp_ast (c, opstr, flip, c_sym, bnd_ast);
    if (step == 1)
    {
        cons = sv_and (c, cons, Z3_mk_bvsge (c->z3, c_sym, e_ast));
    }
    else
    {
        cons = sv_and (c, cons, Z3_mk_bvsle (c->z3, c_sym, e_ast));
    }

    tail = sv_env_clone (c, p, tail_base);
    if (tail == NULL)
    {
        return (0);
    }
    tail->pc = sv_and (c, tail->pc, cons);
    tail->v[counter_vi] = c_sym;
    tail->precise = 1;
    tail->esc = SV_ESC_NONE;

    memset (&tin, 0, sizeof (tin));
    sv_list_add (c, &tin, tail);
    c->cur_unroll = -1;
    tout = sv_exec_block (c, p, n->body, tin);
    free (tout.e);
    c->cur_unroll = saved_unroll;
    c->cur_line = saved_line;
    c->cur_text = saved_text;
    c->cur_file_index = saved_file;
    return (1);
}

static void sv_exec_loop (struct sv_ctx *c, struct sv_part *p,
                          struct sv_node *n, struct sv_env *e,
                          struct sv_list *cont, struct sv_list *out)
{
    struct sv_list current;
    struct sv_list final;
    struct sv_env *tail_base = NULL;
    S2 iter;
    S2 saved_unroll = c->cur_unroll;

    memset (&current, 0, sizeof (current));
    memset (&final, 0, sizeof (final));
    if (linter_bmc_cfg.bmc == 1 &&
        (n->kind == SVN_FOR || n->kind == SVN_DO) &&
        e->precise == 1)
    {
        /* Entry state for the loop-range tail check (see sv_loop_tail_check). */
        tail_base = sv_env_clone (c, p, e);
    }
    {
        struct sv_env *copy = sv_env_clone (c, p, e);

        if (copy == NULL)
        {
            return;
        }
        sv_list_add (c, &current, copy);
    }

    for (iter = 0; iter < c->unroll && current.n > 0 && c->truncated == 0; iter++)
    {
        struct sv_list body_out;
        struct sv_list next;
        S2 i;

        memset (&next, 0, sizeof (next));
        c->cur_unroll = iter;

        if (n->kind == SVN_FOR)
        {
            struct sv_list body_in;

            memset (&body_in, 0, sizeof (body_in));

            /* A for-loop checks the condition before the body. */
            for (i = 0; i < current.n; i++)
            {
                struct sv_env *be = current.e[i];
                Z3_ast cond = NULL;

                if (be->esc != SV_ESC_NONE)
                {
                    sv_list_add (c, &final, be);
                    continue;
                }
                if (sv_loop_condition (c, p, n, be, &cond) == 0 ||
                    be->precise == 0 || c->truncated == 1)
                {
                    struct sv_env *cp = sv_env_clone (c, p, be);

                    if (cp != NULL)
                    {
                        cp->precise = 0;
                        sv_list_add (c, &final, cp);
                    }
                    continue;
                }
                {
                    U1 t = sv_branch_possible (c, be, cond, 1);
                    U1 f = sv_branch_possible (c, be, cond, 0);

                    if (tail_base == NULL || t == 0)
                    {
                        sv_unwind_check (c, p, n, be, cond);
                    }
                    if (iter == 0 && t == 0 && f == 1 && be->precise == 1)
                    {
                        sv_report (c, LV_VC_DEAD_LOOP, LV_REASON_SOLVER,
                                   "dead.loop",
                                   "loop condition is always false, the loop body is dead code");
                    }
                    if (t == 1)
                    {
                        struct sv_env *tc = sv_env_clone (c, p, be);

                        if (tc != NULL)
                        {
                            tc->pc = sv_and (c, be->pc, cond);
                            sv_list_add (c, &body_in, tc);
                        }
                    }
                    if (f == 1)
                    {
                        struct sv_env *fc = sv_env_clone (c, p, be);

                        if (fc != NULL)
                        {
                            fc->pc = sv_and (c, be->pc, sv_not (c, cond));
                            sv_list_add (c, &final, fc);
                        }
                    }
                }
            }
            free (current.e);
            current = body_in;
            if (current.n == 0)
            {
                break;
            }
        }

        body_out = sv_exec_block (c, p, n->body, current);
        memset (&current, 0, sizeof (current));

        for (i = 0; i < body_out.n; i++)
        {
            struct sv_env *be = body_out.e[i];

            if (be->esc == SV_ESC_BREAK)
            {
                be->esc = SV_ESC_NONE;
                sv_list_add (c, &final, be);
            }
            else if (be->esc != SV_ESC_NONE)
            {
                sv_list_add (c, &final, be);
            }
            else if (n->kind == SVN_DO)
            {
                Z3_ast cond = NULL;

                /* A do-loop checks the condition after the body. */
                if (sv_loop_condition (c, p, n, be, &cond) == 0 ||
                    be->precise == 0 || c->truncated == 1)
                {
                    struct sv_env *cp = sv_env_clone (c, p, be);

                    if (cp != NULL)
                    {
                        cp->precise = 0;
                        sv_list_add (c, &final, cp);
                    }
                }
                else
                {
                    U1 t = sv_branch_possible (c, be, cond, 1);
                    U1 f = sv_branch_possible (c, be, cond, 0);

                    if (tail_base == NULL || t == 0)
                    {
                        sv_unwind_check (c, p, n, be, cond);
                    }
                    if (t == 1)
                    {
                        struct sv_env *tc = sv_env_clone (c, p, be);

                        if (tc != NULL)
                        {
                            tc->pc = sv_and (c, be->pc, cond);
                            sv_list_add (c, &next, tc);
                        }
                    }
                    if (f == 1)
                    {
                        struct sv_env *fc = sv_env_clone (c, p, be);

                        if (fc != NULL)
                        {
                            fc->pc = sv_and (c, be->pc, sv_not (c, cond));
                            sv_list_add (c, &final, fc);
                        }
                    }
                }
            }
            else
            {
                sv_list_add (c, &next, be);
            }
        }
        free (body_out.e);
        current = next;
    }
    c->cur_unroll = saved_unroll;

    /* Loop-range tail check: when the unroll budget ran out with the loop
     * still live on a single path, execute the body once symbolically over
     * the counter's full reachable range. Unrecognised shapes bail out and
     * keep the unwinding UNKNOWN below. */
    {
        S2 tail_handled = 0;

        if (tail_base != NULL && c->truncated == 0 && current.n == 1)
        {
            tail_handled = (S2) sv_loop_tail_check (c, p, n, tail_base);
        }
        /* If the tail check did not handle a still-live loop that exhausted
         * the unroll budget, keep the unwinding UNKNOWN (deferred from the
         * last iteration so a successful tail check can suppress it). */
        if (tail_base != NULL && tail_handled == 0 && c->truncated == 0 &&
            current.n > 0)
        {
            S2 i;

            for (i = 0; i < current.n; i++)
            {
                struct sv_env *be = current.e[i];
                Z3_ast cond = NULL;

                if (be->esc != SV_ESC_NONE || be->precise == 0)
                {
                    continue;
                }
                if (sv_loop_condition (c, p, n, be, &cond) == 0)
                {
                    continue;
                }
                if (sv_branch_possible (c, be, cond, 1) == 1)
                {
                    S2 saved_unroll2 = c->cur_unroll;

                    c->cur_unroll = c->unroll - 1;
                    sv_unwind_check (c, p, n, be, cond);
                    c->cur_unroll = saved_unroll2;
                    break;
                }
            }
        }
    }

    /* After the unroll bound the remaining state is unknown. */
    {
        S2 i;

        for (i = 0; i < current.n; i++)
        {
            sv_env_havoc_all (c, p, current.e[i], 1);
            sv_list_add (c, &final, current.e[i]);
        }
        free (current.e);
    }

    /* split break/return/jump results from normal continuation */
    {
        S2 i;

        for (i = 0; i < final.n; i++)
        {
            if (final.e[i]->esc == SV_ESC_NONE)
            {
                sv_list_add (c, cont, final.e[i]);
            }
            else
            {
                sv_list_add (c, out, final.e[i]);
            }
        }
        free (final.e);
    }
}

static void sv_exec_switch (struct sv_ctx *c, struct sv_part *p,
                            struct sv_node *n, struct sv_env *e,
                            struct sv_list *cont, struct sv_list *out)
{
    struct sv_val subject;
    S2 nt;
    S2 ci;
    U1 subject_ok = 0;
    Z3_ast subject_ast = NULL;
    Z3_ast prev = NULL;

    nt = tokenize_line (p->lines[n->cases[0].line], sv_tokens, SV_MAXTOK);
    sv_set_line (c, p, n->cases[0].line);
    subject = sv_eval (c, p, e, nt, sv_tokens, 1, 1);
    if (subject.ok == 1)
    {
        subject_ast = sv_to_bv (c, subject);
        subject_ok = (U1) (subject_ast != NULL);
    }
    if (subject_ok == 0)
    {
        e->precise = 0;
        sv_list_add (c, cont, e);
        return;
    }

    for (ci = 0; ci < n->ncases; ci++)
    {
        S2 nt2 = tokenize_line (p->lines[n->cases[ci].line], sv_tokens, SV_MAXTOK);
        struct sv_val cv;
        Z3_ast val = NULL;
        Z3_ast guard;
        Z3_ast entry_pc;
        struct sv_list cur;
        S2 j;

        sv_set_line (c, p, n->cases[ci].line);
        cv = sv_eval (c, p, e, nt2, sv_tokens, 2, 2);
        if (cv.ok == 1)
        {
            val = sv_to_bv (c, cv);
        }
        if (val == NULL)
        {
            /* unknown case value: cannot model this switch precisely */
            e->precise = 0;
            continue;
        }
        guard = sv_eq (c, subject_ast, val);
        if (prev != NULL)
        {
            guard = sv_and (c, guard, sv_not (c, prev));
        }
        prev = sv_or (c, prev, sv_eq (c, subject_ast, val));
        entry_pc = sv_and (c, e->pc, guard);

        if (sv_check (c, entry_pc, NULL) == 0)
        {
            continue;
        }

        memset (&cur, 0, sizeof (cur));
        {
            struct sv_env *ce = sv_env_clone (c, p, e);
            if (ce == NULL) return;
            ce->pc = entry_pc;
            sv_list_add (c, &cur, ce);
        }

        for (j = ci; j < n->ncases; j++)
        {
            struct sv_list body_out;
            struct sv_list next;
            S2 k;

            body_out = sv_exec_block (c, p, n->cases[j].body, cur);
            memset (&next, 0, sizeof (next));
            for (k = 0; k < body_out.n; k++)
            {
                struct sv_env *be = body_out.e[k];

                if (be->esc == SV_ESC_BREAK)
                {
                    be->esc = SV_ESC_NONE;
                    sv_list_add (c, cont, be);
                }
                else if (be->esc != SV_ESC_NONE)
                {
                    sv_list_add (c, out, be);
                }
                else
                {
                    sv_list_add (c, &next, be);
                }
            }
            free (body_out.e);
            cur = next;
            if (cur.n == 0)
            {
                break;
            }
        }
        /* fall through to the code after the switch */
        {
            S2 k;
            for (k = 0; k < cur.n; k++)
            {
                sv_list_add (c, cont, cur.e[k]);
            }
            free (cur.e);
        }
    }

    /* no case matched */
    if (prev != NULL)
    {
        Z3_ast nomatch = sv_and (c, e->pc, sv_not (c, prev));
        if (sv_check (c, nomatch, NULL) != 0)
        {
            struct sv_env *ne = sv_env_clone (c, p, e);
            if (ne != NULL)
            {
                ne->pc = nomatch;
                sv_list_add (c, cont, ne);
            }
        }
    }
    else
    {
        sv_list_add (c, cont, e);
    }
}

static struct sv_list sv_exec_block (struct sv_ctx *c, struct sv_part *p,
                                     struct sv_node *first, struct sv_list in)
{
    struct sv_list out;
    struct sv_list cur;
    struct sv_node *n;

    memset (&out, 0, sizeof (out));
    cur = in;
    if (c->nest_depth >= SV_MAX_NEST)
    {
        S2 i;

        c->truncated = 1;
        for (i = 0; i < cur.n; i++)
        {
            sv_list_add (c, &out, cur.e[i]);
        }
        free (cur.e);
        return (out);
    }
    c->nest_depth++;

    for (n = first; n != NULL; n = n->next)
    {
        struct sv_list next;
        S2 i;

        if (cur.n == 0)
        {
            break;
        }
        memset (&next, 0, sizeof (next));

        for (i = 0; i < cur.n; i++)
        {
            struct sv_env *e = cur.e[i];

            if (++c->steps > SV_MAX_STEPS)
            {
                c->truncated = 1;
                sv_list_add (c, &out, e);
                continue;
            }

            switch (n->kind)
            {
                case SVN_STMT:
                    sv_set_line (c, p, n->line);
                    sv_apply_stmt (c, p, e, n->line);
                    if (e->esc == SV_ESC_NONE) sv_list_add (c, &next, e);
                    else sv_list_add (c, &out, e);
                    break;

                case SVN_ASSERT:
                {
                    struct sv_val v;
                    Z3_ast a;

                    sv_set_line (c, p, n->line);
                    v = sv_annotation (c, p, e, n->line, "assert");
                    a = sv_to_bool (c, v);
                    if (a != NULL && e->precise == 1 && c->truncated == 0)
                    {
                        Z3_ast fail = sv_and (c, e->pc, sv_not (c, a));
                        S2 r = sv_check (c, fail, NULL);

                        if (r == 1)
                        {
                            S2 never = sv_check (c, e->pc, a);
                            if (never == 0)
                            {
                                sv_report (c, LV_VC_ASSERT, LV_REASON_SOLVER,
                                           "assert",
                                           "assertion is always false at this point");
                            }
                        }
                        else if (r == -1)
                        {
                            e->precise = 0;
                        }
                    }
                    else if (a == NULL)
                    {
                        e->precise = 0;
                    }
                    sv_list_add (c, &next, e);
                    break;
                }

                case SVN_ASSUME:
                {
                    struct sv_val v;
                    Z3_ast a;

                    sv_set_line (c, p, n->line);
                    v = sv_annotation (c, p, e, n->line, "assume");
                    a = sv_to_bool (c, v);
                    if (a != NULL)
                    {
                        Z3_ast hold = sv_and (c, e->pc, a);
                        S2 r = sv_check (c, hold, NULL);

                        if (r == 0 && e->precise == 1 && c->truncated == 0)
                        {
                            sv_report (c, LV_VC_ASSUME, LV_REASON_SOLVER,
                                       "assume",
                                       "assumption can never hold at this point");
                        }
                        e->pc = hold;
                        if (r == 0 && e->precise == 1)
                        {
                            /* the path is infeasible, do not continue it */
                            break;
                        }
                    }
                    else
                    {
                        e->precise = 0;
                    }
                    sv_list_add (c, &next, e);
                    break;
                }

                case SVN_NONDET:
                    sv_set_line (c, p, n->line);
                    sv_apply_nondet (c, p, e, n->line);
                    sv_list_add (c, &next, e);
                    break;

                case SVN_IF:
                    sv_exec_if (c, p, n, e, &next, &out);
                    break;

                case SVN_DO:
                case SVN_FOR:
                    sv_exec_loop (c, p, n, e, &next, &out);
                    break;

                case SVN_SWITCH:
                    if (n->ncases == 0)
                    {
                        sv_list_add (c, &next, e);
                    }
                    else
                    {
                        sv_exec_switch (c, p, n, e, &next, &out);
                    }
                    break;

                case SVN_BREAK:
                    e->esc = SV_ESC_BREAK;
                    sv_list_add (c, &out, e);
                    break;

                case SVN_RETURN:
                    e->esc = SV_ESC_RETURN;
                    sv_list_add (c, &out, e);
                    break;

                case SVN_JMP:
                    /* An unconditional jump leaves this block. A conditional
                     * "jmpi" may also fall through; keep that path, but it is
                     * imprecise because the jump state is not propagated.
                     * Labels below are marked imprecise as well, so a missing
                     * predecessor can never make a later check look provable. */
                    if (sv_line_has (p->lines[n->line], "jmpi") == 1)
                    {
                        e->precise = 0;
                        sv_list_add (c, &next, e);
                    }
                    else
                    {
                        e->esc = SV_ESC_JUMP;
                        sv_list_add (c, &out, e);
                    }
                    break;

                case SVN_LABEL:
                    /* A label can be the target of a forward or backward
                     * jump. The jump predecessor states are not merged here,
                     * so code after a label must not produce solver proofs. */
                    e->precise = 0;
                    sv_list_add (c, &next, e);
                    break;

                default:
                    sv_list_add (c, &next, e);
                    break;
            }
        }
        free (cur.e);
        cur = next;
    }

    /* whatever is still active falls out of the block */
    {
        S2 i;
        for (i = 0; i < cur.n; i++)
        {
            sv_list_add (c, &out, cur.e[i]);
        }
        free (cur.e);
    }
    c->nest_depth--;
    return (out);
}

/* ------------------------------------------------------------------------- */
/* parts, declarations and file handling                                     */
/* ------------------------------------------------------------------------- */

static void sv_part_add_line (struct sv_ctx *c, struct sv_part *p,
                              U1 *line, S8 line_no, U1 file_index)
{
    U1 **nl;
    S8 *nn;
    U1 *nf;
    S2 cap;

    if (p->count >= p->cap)
    {
        cap = p->cap == 0 ? 64 : p->cap * 2;
        nl = (U1 **) realloc (p->lines, (size_t) cap * sizeof (U1 *));
        nn = (S8 *) realloc (p->line_nums, (size_t) cap * sizeof (S8));
        nf = (U1 *) realloc (p->file_nums, (size_t) cap * sizeof (U1));
        if (nl == NULL || nn == NULL || nf == NULL)
        {
            free (nl);
            free (nn);
            free (nf);
            c->truncated = 1;
            return;
        }
        p->lines = nl;
        p->line_nums = nn;
        p->file_nums = nf;
        p->cap = cap;
    }
    p->lines[p->count] = (U1 *) strdup ((const char *) line);
    if (p->lines[p->count] == NULL)
    {
        c->truncated = 1;
        return;
    }
    p->line_nums[p->count] = line_no;
    p->file_nums[p->count] = file_index;
    p->count++;
}

static U1 sv_is_include_start (U1 *line)
{
    S2 p;

    sv_trim (line, &p);
    return (U1) (strncmp ((const char *) &line[p], "FILE:", 5) == 0);
}

static U1 sv_is_include_end (U1 *line)
{
    S2 p;

    sv_trim (line, &p);
    return (U1) (strncmp ((const char *) &line[p], "FILE END", 8) == 0);
}

static S2 sv_read_parts (struct sv_ctx *c, const char *fname,
                         struct sv_part **parts_out)
{
    FILE *f;
    U1 rbuf[MAXLINELEN + 1];
    U1 buf[MAXLINELEN + 1];
    char *read;
    struct sv_part *parts = NULL;
    S2 nparts = 0;
    S2 cap = 0;
    S2 cur = -1;
    S2 globals_idx = -1;
    U1 inside_include = 0;
    U1 cur_file_index = 0;
    U1 file_stack[SV_FILE_MAX];
    S8 line_stack[SV_FILE_MAX];
    S8 line_no = 0;             /* main program line (as in print_lint_location) */
    S8 include_line_no = 0;     /* per-FILE: line number */
    S2 depth = 0;

    f = fopen (fname, "r");
    if (f == NULL)
    {
        return (0);
    }
    /* Top-level declarations (outside any function) define global data and
     * constants shared by all functions. Keep them in a dedicated part so
     * their metadata can be propagated into every analysed part. */
    parts = (struct sv_part *) calloc (1, sizeof (struct sv_part));
    if (parts == NULL)
    {
        fclose (f);
        c->truncated = 1;
        return (0);
    }
    strcpy ((char *) parts[0].name, "__globals");
    nparts = 1;
    cap = 1;
    globals_idx = 0;

    while (1)
    {
        U1 name[MAXSTRLEN + 1];

        read = fgets_uni ((char *) rbuf, MAXLINELEN, f);
        if (read == NULL)
        {
            break;
        }
        /* line_no counts main-region lines the same way print_lint_location
         * numbers them in linter-main.c (include contents are counted per
         * include file via include_line_no instead). */
        if (inside_include == 0)
        {
            line_no++;
        }
        else
        {
            include_line_no++;
        }
        strcpy ((char *) buf, (const char *) rbuf);
        {
            S2 i = 0;
            while (buf[i] != '\0')
            {
                if (buf[i] == '\t') buf[i] = ' ';
                i++;
            }
        }

        if (sv_is_include_start (buf) == 1)
        {
            U1 marker[MAXSTRLEN + 1];

            sv_marker_name (buf, marker, sizeof (marker));
            if (depth < SV_FILE_MAX)
            {
                file_stack[depth] = cur_file_index;
                line_stack[depth] = include_line_no;
                depth++;
            }
            cur_file_index = sv_file_slot ((const char *) marker);
            inside_include = 1;
            include_line_no = 0;
            continue;
        }
        if (sv_is_include_end (buf) == 1)
        {
            if (depth > 0)
            {
                depth--;
                cur_file_index = file_stack[depth];
                include_line_no = line_stack[depth];
            }
            else
            {
                cur_file_index = 0;
                include_line_no = 0;
            }
            inside_include = (U1) (depth > 0);
            continue;
        }

        if (ip_is_funcend (buf) == 1)
        {
            cur = -1;
            continue;
        }
        if (ip_extract_func_start (buf, name) == 1)
        {
            if (nparts >= cap)
            {
                S2 nc = cap == 0 ? 16 : cap * 2;
                struct sv_part *np = (struct sv_part *) realloc (parts, (size_t) nc * sizeof (struct sv_part));
                if (np == NULL)
                {
                    break;
                }
                memset (&np[cap], 0, (size_t) (nc - cap) * sizeof (struct sv_part));
                parts = np;
                cap = nc;
            }
            memset (&parts[nparts], 0, sizeof (struct sv_part));
            strncpy ((char *) parts[nparts].name, (const char *) name, MAXSTRLEN);
            parts[nparts].name[MAXSTRLEN] = '\0';
            cur = nparts;
            nparts++;
            continue;
        }
        if (cur >= 0)
        {
            S8 part_line = inside_include == 1 ? include_line_no : line_no;
            U1 part_file = inside_include == 1 ? cur_file_index : 0;

            sv_part_add_line (c, &parts[cur], buf, part_line, part_file);
        }
        else if (globals_idx >= 0 &&
                 strncmp ((const char *) buf, "(set ", 5) == 0)
        {
            S8 part_line = inside_include == 1 ? include_line_no : line_no;
            U1 part_file = inside_include == 1 ? cur_file_index : 0;

            sv_part_add_line (c, &parts[globals_idx], buf, part_line, part_file);
        }
    }
    fclose (f);
    *parts_out = parts;
    return (nparts);
}

static void sv_scan_decls (struct sv_part *p);

#define SV_MAX_GLOBALS 256

struct sv_global_const
{
    U1 name[MAXSTRLEN + 1];
    Z3_ast ast;
    U1 is_fp;
    U1 clean;
};

static struct sv_global_const sv_globals[SV_MAX_GLOBALS];
static S2 sv_nglobals = 0;

/* L1VM global data declared outside functions (and in main) is shared by
 * every function. Propagate array dimensions so bounds checks can reach
 * accesses in functions that do not repeat the declaration, and record the
 * exact values of global constants declared in included headers. */
static void sv_propagate_globals (struct sv_ctx *c, struct sv_part *parts,
                                  S2 nparts)
{
    S2 i;
    S2 j;
    S2 g;
    S2 k;
    struct sv_part *glob = NULL;

    for (i = 0; i < nparts; i++)
    {
        struct sv_part *p = &parts[i];

        sv_scan_decls (p);
        if (strcmp ((const char *) p->name, "__globals") == 0)
        {
            glob = p;
        }
    }
    if (glob == NULL)
    {
        return;
    }

    /* Evaluate top-level constant initializers once into a global env. */
    if (glob->count > 0)
    {
        struct sv_env *ge = sv_env_new (c, glob);

        if (ge != NULL)
        {
            for (k = 0; k < glob->count; k++)
            {
                S2 nt;

                if (sv_line_is_comment (glob->lines[k]) == 1)
                {
                    continue;
                }
                nt = tokenize_line (glob->lines[k], sv_tokens, SV_MAXTOK);
                if (nt < 4 || sv_is (sv_tokens[1], "set") == 0)
                {
                    continue;
                }
                {
                    U1 type[MAXSTRLEN + 1];
                    S2 size_idx = sv_decl_header (nt, sv_tokens, type);
                    S2 name_idx = size_idx + 1;
                    S2 vi;

                    if (size_idx < 0 || name_idx >= nt) continue;
                    sv_apply_stmt (c, glob, ge, k);
                    vi = sv_find_var (glob, sv_tokens[name_idx]);

                    if (vi < 0 || glob->vars[vi].is_const == 0 ||
                        glob->vars[vi].is_array == 1 ||
                        ge->v[vi] == NULL || ge->clean[vi] != 1)
                    {
                        continue;
                    }
                    for (g = 0; g < sv_nglobals; g++)
                    {
                        if (strcmp ((const char *) sv_globals[g].name,
                                    (const char *) glob->vars[vi].name) == 0)
                        {
                            break;
                        }
                    }
                    if (g >= sv_nglobals && sv_nglobals < SV_MAX_GLOBALS)
                    {
                        struct sv_global_const *gc = &sv_globals[sv_nglobals++];

                        strncpy ((char *) gc->name,
                                 (const char *) glob->vars[vi].name, MAXSTRLEN);
                        gc->name[MAXSTRLEN] = 0;
                        gc->ast = ge->v[vi];
                        gc->is_fp = (U1) (glob->vars[vi].type == DOUBLEFLOAT);
                        gc->clean = 1;
                    }
                }
            }
        }
    }

    /* Propagate array declarations from __globals and main. */
    for (i = 0; i < nparts; i++)
    {
        struct sv_part *src = &parts[i];

        if (strcmp ((const char *) src->name, "__globals") != 0 &&
            strcmp ((const char *) src->name, "main") != 0)
        {
            continue;
        }
        for (j = 0; j < src->nvars; j++)
        {
            struct sv_var *gv = &src->vars[j];

            if (gv->is_array == 0)
            {
                continue;
            }
            for (g = 0; g < nparts; g++)
            {
                struct sv_part *tp = &parts[g];
                S2 vi;

                if (strcmp ((const char *) tp->name, "__globals") == 0 ||
                    sv_find_var (tp, gv->name) >= 0 ||
                    tp->nvars >= SV_MAX_VARS)
                {
                    continue;
                }
                vi = sv_add_var (tp, gv->name, gv->type, gv->is_const);
                if (vi < 0)
                {
                    continue;
                }
                tp->vars[vi].is_array = 1;
                tp->vars[vi].arr_count = gv->arr_count;
                tp->vars[vi].elem_size = gv->elem_size;
                tp->vars[vi].modeled = 0;
            }
        }
    }
}

static void sv_scan_decls (struct sv_part *p)
{
    S2 li;

    for (li = 0; li < p->count; li++)
    {
        S2 nt;

        if (sv_line_is_comment (p->lines[li]) == 1)
        {
            continue;
        }
        nt = tokenize_line (p->lines[li], sv_tokens, SV_MAXTOK);
        if (nt > 3 && sv_is (sv_tokens[1], "set") == 1)
        {
            U1 type[MAXSTRLEN + 1];
            S2 size_idx = sv_decl_header (nt, sv_tokens, type);
            S2 name_idx = size_idx + 1;

            if (size_idx < 0 || name_idx >= nt ||
                is_ident_start (sv_tokens[name_idx][0]) == 0)
            {
                continue;
            }
            {
                U1 vartype = getvartype (type);
                U1 is_const = (U1) (strncmp ((const char *) type, "const-", 6) == 0);
                S8 size = 1;

                if (is_number_token (sv_tokens[size_idx]) == 1)
                {
                    size = (S8) strtoll ((const char *) sv_tokens[size_idx], NULL, 10);
                }
                {
                    S2 vi = sv_add_var (p, sv_tokens[name_idx], vartype, is_const);
                    if (vi >= 0 && (size > 1 ||
                        strstr ((const char *) type, "string") != NULL))
                    {
                        p->vars[vi].modeled = 0;
                        p->vars[vi].is_array = 1;
                        p->vars[vi].arr_count = (size < 1) ? 1 : size;
                        p->vars[vi].elem_size =
                            (U1) (vartype == BYTE ? 1 :
                                  vartype == WORD ? 2 :
                                  vartype == DOUBLEWORD ? 4 :
                                  vartype == STRING ? 1 : 8);
                    }
                }
            }
        }
    }
}

/* Tag every line of a part with its contract/unsafe region. Markers open and
 * close regions; the marker lines themselves belong to the region they name,
 * so VC attribution on a guard or on "(unsafe)" names the right source line. */
static void sv_scan_regions (struct sv_part *p)
{
    S2 li;
    S2 region = SV_REGION_NONE;

    if (p->count <= 0)
    {
        return;
    }
    p->region_tags = (U1 *) calloc ((size_t) p->count, sizeof (U1));
    if (p->region_tags == NULL)
    {
        return;
    }
    for (li = 0; li < p->count; li++)
    {
        S2 mark = sv_marker_kind (p->lines[li]);

        switch (mark)
        {
            case SV_MARK_PRE:
                p->region_tags[li] = SV_REGION_PRE;
                region = SV_REGION_PRE;
                break;
            case SV_MARK_PRE_END:
                p->region_tags[li] = SV_REGION_PRE;
                region = SV_REGION_NONE;
                break;
            case SV_MARK_POST:
                p->region_tags[li] = SV_REGION_POST;
                region = SV_REGION_POST;
                break;
            case SV_MARK_POST_END:
                p->region_tags[li] = SV_REGION_POST;
                region = SV_REGION_NONE;
                break;
            case SV_MARK_UNSAFE:
                p->region_tags[li] = SV_REGION_UNSAFE;
                region = SV_REGION_UNSAFE;
                break;
            case SV_MARK_UNSAFE_END:
                p->region_tags[li] = SV_REGION_UNSAFE;
                region = SV_REGION_NONE;
                break;
            default:
                p->region_tags[li] = (U1) region;
                break;
        }
    }
}

/* Audit obligation for every (unsafe) ... (unsafe-end) region: these disable
 * the runtime memory bounds checks, so they are trust boundaries. A region
 * is PASS (audited) when a "// unsafe-audit ..." comment justifies it inside
 * the region; otherwise it is recorded as UNKNOWN so CI can require an audit
 * with --unknown-exit. No solver query is needed for this VC. */
static void sv_unsafe_audit (struct sv_ctx *c, struct sv_part *p)
{
    S2 li;

    if (p->region_tags == NULL)
    {
        return;
    }
    li = 0;
    while (li < p->count)
    {
        if (p->region_tags[li] == SV_REGION_UNSAFE)
        {
            S2 start = li;
            S2 end = li;
            S2 audited = 0;
            U1 name[LV_VC_NAME_MAX];
            U1 status;
            const char *msg;

            while (end < p->count && p->region_tags[end] == SV_REGION_UNSAFE)
            {
                if (sv_line_is_comment (p->lines[end]) == 1 &&
                    sv_line_has (p->lines[end], "unsafe-audit") == 1)
                {
                    audited = 1;
                }
                end++;
            }
            sv_set_line (c, p, start);
            if (audited == 1)
            {
                status = LV_VC_PASS;
                msg = "unsafe region audited";
            }
            else
            {
                status = LV_VC_UNKNOWN;
                msg = "unsafe region disables memory bounds checks (audit required)";
            }
            snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.unsafe.%lld",
                      c->cur_func, (long long) c->cur_line);
            name[LV_VC_NAME_MAX - 1] = 0;
            vc_add (c, LV_VC_BOUNDS, LV_REASON_STRUCTURAL,
                    (const char *) name, (S2) c->cur_line, c->cur_unroll,
                    status, msg, NULL, 0);
            li = end;
        }
        else
        {
            li++;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* concurrency: shared-state and data-race hazards                            */
/* ------------------------------------------------------------------------- */

/* Structural analysis of the L1VM thread model:
 *   - a function is a thread entry when its label is loaded with
 *     "(:func label loadl)" and the label is spawned with
 *     "(label :thread !)", "(label, vcpu :vcpu_RUN !)" or "thread (label)";
 *   - names ending in "~" are the thread-local variables of
 *     "#var ~ func"; every other name is shared state;
 *   - ":globallock !"/":globalunlock !" (old form "globallock (x)") bracket
 *     synchronized access to shared state.
 *
 * Hazards are grouped by thread entry: the entry plus the functions it
 * calls (both call syntaxes, bounded by --depth call levels) form one
 * sequential context; only accesses of different contexts can race.
 * Three rules produce FAIL verification conditions:
 *   R1  a shared variable written without lock from the contexts of two
 *       or more thread entries (write/write data race);
 *   R3  a shared variable written without lock in one entry's context and
 *       read without lock in another entry's context (read/write hazard);
 *   R2  main writing a variable that thread contexts also write while
 *       threads may still run (after a spawn, before the next join).
 *
 * Known limitations: array element accesses (lines with "[") are skipped
 * for both reads and writes, main reads while threads run are not flagged
 * (legitimate polling), and the call graph uses direct calls only. */

#define SV_RACE_PARTS  256
#define SV_RACE_LABS   256

struct sv_lab_ref
{
    U1 func[MAXSTRLEN + 1];      /* the function the label names */
    U1 label[MAXSTRLEN + 1];     /* the label variable loaded with it */
};

struct sv_shared_access
{
    U1 var[MAXSTRLEN + 1];
    S2 part;
    S2 li;
    U1 locked;                /* inside a globallock/globalunlock region */
    U1 is_write;              /* 1 = assignment target, 0 = read */
};

/* Parts inside a thread context: a thread entry or a direct callee of one,
 * reached within the --depth call graph bound. */
#define SV_RACE_ENTRIES  64
#define SV_RACE_CALLEES  16
#define SV_RACE_ACCESSES 768
#define SV_RACE_READS    32

static U1 sv_race_in_thread_ctx[SV_RACE_PARTS];

/* The preprocessor expands the thread intrinsics to raw intr1 opcodes:
 * "vcpu_RUN (label, v)" -> "(19 label v 0 intr1)", "globallock (x)" ->
 * "(6 x 0 0 intr1)", "globalunlock (x)" -> "(7 x 0 0 intr1)" and
 * "vcpu_JOIN (x)" -> "(22 x 0 0 intr1)". sv_intr1_op returns the opcode
 * of an expanded intr1 line and -1 for everything else, so the structural
 * thread analysis also sees programs whose source used the macro forms. */
static S2 sv_intr1_op (S2 nt, U1 toks[][MAXSTRLEN + 1])
{
    S2 i;

    if (nt < 3 || is_number_token (toks[1]) != 1)
    {
        return (-1);
    }
    for (i = 2; i < nt; i++)
    {
        if (sv_is (toks[i], "intr1") == 1)
        {
            return (atoi ((const char *) toks[1]));
        }
        if (sv_is (toks[i], "intr0") == 1)
        {
            return (-1);
        }
    }
    return (-1);
}

/* Spawn forms: "(label :thread !)", "(label, vcpu :vcpu_RUN !)" and the
 * old syntax "thread (label)". */
static U1 sv_spawn_label (S2 nt, U1 toks[][MAXSTRLEN + 1], U1 *label)
{
    S2 i;

    for (i = 0; i + 1 < nt; i++)
    {
        if (sv_is (toks[i], ":") == 1)
        {
            if (sv_is (toks[i + 1], "thread") == 1 && i >= 2 &&
                is_ident_start (toks[i - 1][0]) == 1)
            {
                strcpy ((char *) label, (const char *) toks[i - 1]);
                return (1);
            }
            if (sv_is (toks[i + 1], "vcpu_RUN") == 1 && nt >= 2 &&
                is_ident_start (toks[1][0]) == 1)
            {
                strcpy ((char *) label, (const char *) toks[1]);
                return (1);
            }
        }
    }
    if (nt >= 3 && sv_is (toks[0], "thread") == 1 &&
        sv_is (toks[1], "(") == 1 && is_ident_start (toks[2][0]) == 1)
    {
        strcpy ((char *) label, (const char *) toks[2]);
        return (1);
    }
    /* the expanded "vcpu_RUN (label, v)": the first operand is the label
     * variable whose loadl mapping names the thread entry */
    if (sv_intr1_op (nt, toks) == 19 && nt > 2 &&
        is_ident_start (toks[2][0]) == 1)
    {
        strcpy ((char *) label, (const char *) toks[2]);
        return (1);
    }
    return (0);
}

/* "(:func label loadl)" maps a label variable to the function it names. */
static U1 sv_loadl_pair (S2 nt, U1 toks[][MAXSTRLEN + 1], U1 *func, U1 *label)
{
    S2 i;

    for (i = 0; i + 3 < nt; i++)
    {
        if (sv_is (toks[i], ":") == 1 && sv_is (toks[i + 3], "loadl") == 1 &&
            is_ident_start (toks[i + 1][0]) == 1 &&
            is_ident_start (toks[i + 2][0]) == 1)
        {
            strcpy ((char *) func, (const char *) toks[i + 1]);
            strcpy ((char *) label, (const char *) toks[i + 2]);
            return (1);
        }
    }
    return (0);
}

/* "(:join !)", "(run :vcpu_JOIN !)" and the old "join (x)" end the run of
 * all spawned threads. */
static U1 sv_is_join_call (S2 nt, U1 toks[][MAXSTRLEN + 1])
{
    S2 i;

    for (i = 0; i + 1 < nt; i++)
    {
        if (sv_is (toks[i], ":") == 1 &&
            (sv_is (toks[i + 1], "join") == 1 ||
             sv_is (toks[i + 1], "vcpu_JOIN") == 1))
        {
            return (1);
        }
    }
    if (nt >= 2 && sv_is (toks[0], "join") == 1 && sv_is (toks[1], "(") == 1)
    {
        return (1);
    }
    /* the expanded "vcpu_JOIN (x)": intr1 op 22 */
    if (sv_intr1_op (nt, toks) == 22)
    {
        return (1);
    }
    return (0);
}

/* +1 when the line takes the global lock, -1 when it releases it. */
static S2 sv_lock_event (S2 nt, U1 toks[][MAXSTRLEN + 1])
{
    S2 i;
    S2 op;

    for (i = 0; i < nt; i++)
    {
        if (sv_is (toks[i], "globallock") == 1)
        {
            return (1);
        }
        if (sv_is (toks[i], "globalunlock") == 1)
        {
            return (-1);
        }
    }
    /* the expanded forms: intr1 op 6 takes the global mutex, op 7
     * releases it; both carry the mutex index in their first operand */
    op = sv_intr1_op (nt, toks);
    if (op == 6)
    {
        return (1);
    }
    if (op == 7)
    {
        return (-1);
    }
    return (0);
}

/* Assignment target of a shared variable: the token before ":=" or "=".
 * Thread-local names (trailing "~") and array element writes (the target
 * cannot be derived reliably) are ignored. */
static U1 sv_shared_target (S2 nt, U1 toks[][MAXSTRLEN + 1], U1 *target)
{
    S2 i;
    U1 has_bracket = 0;

    for (i = 0; i < nt; i++)
    {
        if (sv_is (toks[i], "[") == 1 || sv_is (toks[i], "]") == 1)
        {
            has_bracket = 1;
        }
    }
    if (has_bracket == 1)
    {
        return (0);
    }
    for (i = 1; i < nt; i++)
    {
        S2 len;

        if ((sv_is (toks[i], ":=") == 1 || sv_is (toks[i], "=") == 1) &&
            is_ident_start (toks[i - 1][0]) == 1)
        {
            len = (S2) strlen ((const char *) toks[i - 1]);
            if (len == 0 || toks[i - 1][len - 1] != '~')
            {
                strcpy ((char *) target, (const char *) toks[i - 1]);
                return (1);
            }
        }
    }
    return (0);
}

/* Reads of shared variables in one executable line. Mirrors the conservatism
 * of sv_shared_target: array element lines and declarations are skipped, and
 * call targets, assignment destinations, keywords, numbers, "#" directives
 * and "~"-suffixed thread-local names are not reads of shared state. */
static S2 sv_shared_reads (S2 nt, U1 toks[][MAXSTRLEN + 1],
                           U1 out[][MAXSTRLEN + 1], S2 max)
{
    S2 i;
    S2 n = 0;

    if (nt < 2)
    {
        return (0);
    }
    if (sv_is (toks[0], "(") == 1 && sv_is (toks[1], "set") == 1)
    {
        return (0);           /* declaration: initialisation, not a race */
    }
    for (i = 0; i < nt; i++)
    {
        if (sv_is (toks[i], "[") == 1 || sv_is (toks[i], "]") == 1)
        {
            return (0);       /* element access: target not derivable */
        }
    }
    for (i = 1; i < nt; i++)
    {
        U1 *t = toks[i];
        S2 len;

        if (is_ident_start (t[0]) == 0)
        {
            continue;
        }
        if (is_number_token (t) == 1 || token_is_keyword (t) == 1)
        {
            continue;
        }
        len = (S2) strlen ((const char *) t);
        if (len == 0 || t[len - 1] == '~' || t[0] == '~')
        {
            continue;
        }
        if (i > 0 && (t[0] == '#' ||
                      (is_ident_start (toks[i - 1][0]) == 1 &&
                       toks[i - 1][0] == '~')))
        {
            continue;         /* "#var ~ name" directive lines */
        }
        /* assignment destination: tracked as a write instead */
        if (i + 1 < nt && (sv_is (toks[i + 1], ":=") == 1 ||
                           sv_is (toks[i + 1], "=") == 1))
        {
            continue;
        }
        /* modern call/spawn target: "(value :name !)" */
        if (i + 1 < nt && sv_is (toks[i + 1], ":") == 1)
        {
            continue;
        }
        /* the name after ":" is a function, not a variable */
        if (sv_is (toks[i - 1], ":") == 1)
        {
            continue;
        }
        /* old style call "name (args)" */
        if (i + 1 < nt && sv_is (toks[i + 1], "(") == 1)
        {
            continue;
        }
        /* function definition header "(name func)" */
        if (i + 1 < nt && sv_is (toks[i + 1], "func") == 1)
        {
            continue;
        }
        if (n < max)
        {
            strcpy ((char *) out[n], (const char *) t);
            n++;
        }
    }
    return (n);
}

/* One direct call edge, deduplicated and bounded. */
static void sv_race_add_callee (S2 race_callees[][SV_RACE_CALLEES],
                                S2 race_ncallees[], S2 from, S2 to)
{
    S2 k;

    if (from == to || from < 0 || to < 0)
    {
        return;
    }
    if (race_ncallees[from] >= SV_RACE_CALLEES)
    {
        return;
    }
    for (k = 0; k < race_ncallees[from]; k++)
    {
        if (race_callees[from][k] == to)
        {
            return;
        }
    }
    race_callees[from][race_ncallees[from]++] = to;
}

/* Quoted, comma separated function name list of the selected parts, in part
 * order, at most six names. */
static S2 sv_race_name_list (struct sv_part *parts, S2 nparts,
                             const U1 *select, U1 *out, S2 max)
{
    S2 p;
    S2 fl = 0;
    S2 n = 0;

    out[0] = '\0';
    for (p = 0; p < nparts && n < 6; p++)
    {
        S2 nlen;

        if (select[p] == 0)
        {
            continue;
        }
        nlen = (S2) strlen ((const char *) parts[p].name);
        if (fl + nlen + 8 >= max)
        {
            break;
        }
        if (n > 0)
        {
            out[fl++] = ',';
            out[fl++] = ' ';
        }
        out[fl++] = '\'';
        memcpy (&out[fl], parts[p].name, (size_t) nlen);
        fl += nlen;
        out[fl++] = '\'';
        out[fl] = '\0';
        n++;
    }
    return (n);
}

/* Structural witness trace for a data-race hazard. Unlike the value traces
 * of vc_trace_capture there is no SMT model here: the conflicting unlocked
 * accesses themselves are the counterexample. One step is emitted per
 * selected part (first_li names the witness access of each part), in
 * access-table order. Returns the number of steps written. */
static S2 sv_race_trace (struct sv_ctx *c, struct sv_part *parts,
                         const struct sv_shared_access *accs, S2 naccs,
                         const U1 *var, const U1 *part_sel,
                         const S2 *first_li,
                         struct lv_trace_step *steps, S2 max)
{
    S2 n = 0;
    S2 j;

    for (j = 0; j < naccs && n < max; j++)
    {
        struct sv_part *p = &parts[accs[j].part];
        S2 li = accs[j].li;
        U1 file[MAXSTRLEN + 1];
        S2 line;

        if (strcmp ((const char *) accs[j].var, (const char *) var) != 0)
        {
            continue;
        }
        if (accs[j].locked == 1)
        {
            continue;
        }
        if (part_sel != NULL && part_sel[accs[j].part] == 0)
        {
            continue;
        }
        /* One witness per part: exactly the selected first access. */
        if (first_li != NULL && accs[j].li != first_li[accs[j].part])
        {
            continue;
        }
        sv_set_line (c, p, li);
        snprintf ((char *) file, sizeof (file), "%s", sv_current_file (c));
        line = (li >= 0 && li < p->count) ? p->line_nums[li] : 0;
        snprintf ((char *) steps[n].text, LV_VC_TRACE_TEXT,
                  "#%d %.40s %s shared variable '%.40s' (%.56s:%lld)",
                  (int) n, (const char *) p->name,
                  accs[j].is_write == 1 ? "writes" : "reads",
                  (const char *) var, (const char *) file,
                  (long long) line);
        steps[n].text[LV_VC_TRACE_TEXT - 1] = 0;
        n++;
    }
    return n;
}

static void sv_race_check (struct sv_ctx *c, struct sv_part *parts, S2 nparts)
{
    static struct sv_lab_ref labs[SV_RACE_LABS];
    static struct sv_shared_access accs[SV_RACE_ACCESSES];
    static U1 part_in_reach[SV_RACE_ENTRIES][SV_RACE_PARTS];
    static S2 race_callees[SV_RACE_PARTS][SV_RACE_CALLEES];
    static S2 race_ncallees[SV_RACE_PARTS];
    static U1 reads_buf[SV_RACE_READS][MAXSTRLEN + 1];
    U1 entries[SV_RACE_ENTRIES];
    S2 nlabs = 0;
    S2 naccs = 0;
    S2 nentries = 0;
    S2 pi;
    S2 li;
    S2 ei;
    S2 depth;

    if (nparts <= 0 || nparts > SV_RACE_PARTS)
    {
        return;
    }
    memset (sv_race_in_thread_ctx, 0, sizeof (sv_race_in_thread_ctx));
    memset (part_in_reach, 0, sizeof (part_in_reach));
    memset (race_ncallees, 0, sizeof (race_ncallees));

    /* pass 1: label -> function map from "(:func label loadl)". The label
     * variable lives in the loading function (usually main), but the thread
     * entry is the function the label names. */
    for (pi = 0; pi < nparts; pi++)
    {
        for (li = 0; li < parts[pi].count; li++)
        {
            S2 nt;
            U1 func[MAXSTRLEN + 1];
            U1 label[MAXSTRLEN + 1];

            if (sv_line_is_comment (parts[pi].lines[li]) == 1)
            {
                continue;
            }
            nt = tokenize_line (parts[pi].lines[li], sv_tokens, SV_MAXTOK);
            if (sv_loadl_pair (nt, sv_tokens, func, label) == 1 &&
                nlabs < SV_RACE_LABS)
            {
                strcpy ((char *) labs[nlabs].func, (const char *) func);
                strcpy ((char *) labs[nlabs].label, (const char *) label);
                nlabs++;
            }
        }
    }

    /* pass 2: collect the thread entry functions whose label was spawned */
    for (pi = 0; pi < nparts; pi++)
    {
        for (li = 0; li < parts[pi].count; li++)
        {
            S2 nt;
            S2 k;
            S2 pj;
            U1 label[MAXSTRLEN + 1];
            U1 already = 0;

            if (sv_line_is_comment (parts[pi].lines[li]) == 1)
            {
                continue;
            }
            nt = tokenize_line (parts[pi].lines[li], sv_tokens, SV_MAXTOK);
            if (sv_spawn_label (nt, sv_tokens, label) == 1)
            {
                for (k = 0; k < nlabs; k++)
                {
                    if (strcmp ((const char *) labs[k].label,
                                (const char *) label) == 0)
                    {
                        for (pj = 0; pj < nparts; pj++)
                        {
                            if (strcmp ((const char *) parts[pj].name,
                                        (const char *) labs[k].func) == 0)
                            {
                                for (ei = 0; ei < nentries; ei++)
                                {
                                    if (entries[ei] == pj)
                                    {
                                        already = 1;
                                    }
                                }
                                if (already == 0 && nentries < SV_RACE_ENTRIES)
                                {
                                    entries[nentries++] = pj;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* pass 2b: direct call edges between parts, both call syntaxes */
    for (pi = 0; pi < nparts; pi++)
    {
        for (li = 0; li < parts[pi].count; li++)
        {
            S2 nt;
            S2 i;
            S2 pj;

            if (sv_line_is_comment (parts[pi].lines[li]) == 1)
            {
                continue;
            }
            nt = tokenize_line (parts[pi].lines[li], sv_tokens, SV_MAXTOK);
            /* modern form: "(value :name !)" calls a local function when the
             * name matches a part; intrinsics match no part and drop out. */
            for (i = 0; i + 2 < nt; i++)
            {
                if (sv_is (sv_tokens[i], ":") == 1 &&
                    sv_is (sv_tokens[i + 2], "!") == 1 &&
                    is_ident_start (sv_tokens[i + 1][0]) == 1)
                {
                    for (pj = 0; pj < nparts; pj++)
                    {
                        if (strcmp ((const char *) parts[pj].name,
                                    (const char *) sv_tokens[i + 1]) == 0)
                        {
                            sv_race_add_callee (race_callees, race_ncallees,
                                                pi, pj);
                        }
                    }
                }
            }
            /* old style form: "name (args)" */
            if (nt > 1 && is_ident_start (sv_tokens[0][0]) == 1 &&
                sv_is (sv_tokens[1], "(") == 1)
            {
                for (pj = 0; pj < nparts; pj++)
                {
                    if (strcmp ((const char *) parts[pj].name,
                                (const char *) sv_tokens[0]) == 0)
                    {
                        sv_race_add_callee (race_callees, race_ncallees,
                                            pi, pj);
                    }
                }
            }
        }
    }

    /* pass 2c: BFS from every thread entry over the call graph. The entry
     * itself is level 0, direct callees level 1, up to --depth levels. Two
     * functions of the same entry run sequentially, so only accesses of
     * different entries can race. */
    depth = (linter_bmc_cfg.depth > 0) ? linter_bmc_cfg.depth : 4;
    if (depth > 16)
    {
        depth = 16;
    }
    for (ei = 0; ei < nentries; ei++)
    {
        S2 queue[SV_RACE_PARTS];
        S2 qlevel[SV_RACE_PARTS];
        S2 head = 0;
        S2 qn = 0;
        S2 k;

        part_in_reach[ei][entries[ei]] = 1;
        queue[qn] = entries[ei];
        qlevel[qn] = 0;
        qn++;
        while (head < qn)
        {
            S2 cur = queue[head];
            S2 lv = qlevel[head];

            head++;
            if (lv >= depth)
            {
                continue;
            }
            for (k = 0; k < race_ncallees[cur]; k++)
            {
                S2 nxt = race_callees[cur][k];

                if (part_in_reach[ei][nxt] == 0 && qn < SV_RACE_PARTS)
                {
                    part_in_reach[ei][nxt] = 1;
                    queue[qn] = nxt;
                    qlevel[qn] = lv + 1;
                    qn++;
                }
            }
        }
    }
    for (pi = 0; pi < nparts; pi++)
    {
        for (ei = 0; ei < nentries; ei++)
        {
            if (part_in_reach[ei][pi] == 1)
            {
                sv_race_in_thread_ctx[pi] = 1;
                break;
            }
        }
    }

    /* pass 3: shared writes and reads inside the thread contexts */
    for (pi = 0; pi < nparts; pi++)
    {
        S2 locked = 0;

        if (sv_race_in_thread_ctx[pi] == 0)
        {
            continue;
        }
        for (li = 0; li < parts[pi].count; li++)
        {
            S2 nt;
            S2 ev;
            S2 nr;
            S2 rk;
            U1 target[MAXSTRLEN + 1];

            if (sv_line_is_comment (parts[pi].lines[li]) == 1)
            {
                continue;
            }
            nt = tokenize_line (parts[pi].lines[li], sv_tokens, SV_MAXTOK);
            ev = sv_lock_event (nt, sv_tokens);
            if (ev > 0)
            {
                locked = 1;
            }
            else if (ev < 0)
            {
                locked = 0;
            }
            if (sv_shared_target (nt, sv_tokens, target) == 1 &&
                naccs < SV_RACE_ACCESSES)
            {
                strcpy ((char *) accs[naccs].var, (const char *) target);
                accs[naccs].part = (S2) pi;
                accs[naccs].li = li;
                accs[naccs].locked = (U1) locked;
                accs[naccs].is_write = 1;
                naccs++;
            }
            nr = sv_shared_reads (nt, sv_tokens, reads_buf, SV_RACE_READS);
            for (rk = 0; rk < nr && naccs < SV_RACE_ACCESSES; rk++)
            {
                strcpy ((char *) accs[naccs].var,
                        (const char *) reads_buf[rk]);
                accs[naccs].part = (S2) pi;
                accs[naccs].li = li;
                accs[naccs].locked = (U1) locked;
                accs[naccs].is_write = 0;
                naccs++;
            }
        }
    }

    /* Per-variable hazard analysis over the access table. R1 reports a
     * shared variable written without lock from the contexts of two or more
     * thread entries; R3 reports an unlocked write in one entry's context
     * combined with an unlocked read in another entry's context. Accesses
     * of the same entry (entry plus its callees) run sequentially, so only
     * cross-entry pairs are hazards. */
    {
        U1 done[SV_RACE_ACCESSES];
        S2 vi;

        memset (done, 0, sizeof (done));
        for (vi = 0; vi < naccs; vi++)
        {
            U1 var[MAXSTRLEN + 1];
            U1 entry_w[SV_RACE_ENTRIES];
            U1 entry_r[SV_RACE_ENTRIES];
            S2 n_w = 0;
            S2 e;
            S2 j;

            if (done[vi] == 1)
            {
                continue;
            }
            strcpy ((char *) var, (const char *) accs[vi].var);
            for (j = 0; j < naccs; j++)
            {
                if (strcmp ((const char *) accs[j].var,
                            (const char *) var) == 0)
                {
                    done[j] = 1;
                }
            }
            for (e = 0; e < nentries; e++)
            {
                entry_w[e] = 0;
                entry_r[e] = 0;
                for (j = 0; j < naccs; j++)
                {
                    if (strcmp ((const char *) accs[j].var,
                                (const char *) var) != 0 ||
                        accs[j].locked == 1)
                    {
                        continue;
                    }
                    if (part_in_reach[e][accs[j].part] == 0)
                    {
                        continue;
                    }
                    if (accs[j].is_write == 1)
                    {
                        entry_w[e] = 1;
                    }
                    else
                    {
                        entry_r[e] = 1;
                    }
                }
                if (entry_w[e] == 1)
                {
                    n_w++;
                }
            }

            if (n_w >= 2)
            {
                /* R1: write/write between different thread entries. One
                 * FAIL per writing function, at its first unlocked write. */
                U1 fnlist[4 * (MAXSTRLEN + 8)];
                U1 name[LV_VC_NAME_MAX];
                U1 msg[LV_VC_MSG_MAX];
                U1 part_sel[SV_RACE_PARTS];
                S2 first_li[SV_RACE_PARTS];
                struct lv_trace_step steps[LV_VC_TRACE_MAX];
                S2 nsteps;
                S2 p2;

                memset (part_sel, 0, sizeof (part_sel));
                for (j = 0; j < naccs; j++)
                {
                    if (strcmp ((const char *) accs[j].var,
                                (const char *) var) != 0 ||
                        accs[j].locked == 1 || accs[j].is_write == 0)
                    {
                        continue;
                    }
                    if (part_sel[accs[j].part] == 0 ||
                        accs[j].li < first_li[accs[j].part])
                    {
                        part_sel[accs[j].part] = 1;
                        first_li[accs[j].part] = accs[j].li;
                    }
                }
                sv_race_name_list (parts, nparts, part_sel, fnlist,
                                   (S2) sizeof (fnlist));
                snprintf ((char *) msg, sizeof (msg),
                          "data race hazard: shared variable '%.200s' is written by "
                          "thread functions %.200s without synchronization",
                          (const char *) var, (const char *) fnlist);
                nsteps = 0;
                if (linter_bmc_cfg.trace == 1 || linter_bmc_cfg.sarif == 1)
                {
                    nsteps = sv_race_trace (c, parts, accs, naccs, var,
                                            part_sel, first_li, steps,
                                            LV_VC_TRACE_MAX);
                }

                for (p2 = 0; p2 < nparts; p2++)
                {
                    if (part_sel[p2] == 0)
                    {
                        continue;
                    }
                    snprintf ((char *) c->cur_func, MAXSTRLEN + 1, "%s",
                              (const char *) parts[p2].name);
                    c->cur_func[MAXSTRLEN] = 0;
                    sv_set_line (c, &parts[p2], first_li[p2]);
                    snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.race.%lld",
                              c->cur_func, (long long) c->cur_line);
                    name[LV_VC_NAME_MAX - 1] = 0;
                    vc_add (c, LV_VC_RACE, LV_REASON_STRUCTURAL,
                            (const char *) name, (S2) c->cur_line,
                            c->cur_unroll, LV_VC_FAIL, (const char *) msg,
                            steps, nsteps);
                }
                continue;
            }

            /* R3: unlocked read/write hazard between different entries. */
            {
                U1 wlist[2 * (MAXSTRLEN + 8)];
                U1 rlist[2 * (MAXSTRLEN + 8)];
                U1 name[LV_VC_NAME_MAX];
                U1 msg[LV_VC_MSG_MAX];
                U1 part_sel[SV_RACE_PARTS];
                U1 part_w[SV_RACE_PARTS];
                U1 part_r[SV_RACE_PARTS];
                S2 first_li[SV_RACE_PARTS];
                struct lv_trace_step steps[LV_VC_TRACE_MAX];
                S2 nsteps;
                S2 conflict = 0;
                S2 e1;
                S2 e2;
                S2 p2;

                for (e1 = 0; e1 < nentries && conflict == 0; e1++)
                {
                    for (e2 = 0; e2 < nentries; e2++)
                    {
                        if (e1 != e2 && entry_w[e1] == 1 &&
                            entry_r[e2] == 1)
                        {
                            conflict = 1;
                            break;
                        }
                    }
                }
                if (conflict == 0)
                {
                    continue;
                }
                memset (part_sel, 0, sizeof (part_sel));
                memset (part_w, 0, sizeof (part_w));
                memset (part_r, 0, sizeof (part_r));
                for (j = 0; j < naccs; j++)
                {
                    if (strcmp ((const char *) accs[j].var,
                                (const char *) var) != 0 ||
                        accs[j].locked == 1)
                    {
                        continue;
                    }
                    if (part_sel[accs[j].part] == 0 ||
                        accs[j].li < first_li[accs[j].part])
                    {
                        part_sel[accs[j].part] = 1;
                        first_li[accs[j].part] = accs[j].li;
                    }
                    if (accs[j].is_write == 1)
                    {
                        part_w[accs[j].part] = 1;
                    }
                    else
                    {
                        part_r[accs[j].part] = 1;
                    }
                }
                sv_race_name_list (parts, nparts, part_w, wlist,
                                   (S2) sizeof (wlist));
                sv_race_name_list (parts, nparts, part_r, rlist,
                                   (S2) sizeof (rlist));
                snprintf ((char *) msg, sizeof (msg),
                          "data race hazard: shared variable '%.200s' is "
                          "written by %.100s and read by %.100s without "
                          "synchronization",
                          (const char *) var, (const char *) wlist,
                          (const char *) rlist);
                nsteps = 0;
                if (linter_bmc_cfg.trace == 1 || linter_bmc_cfg.sarif == 1)
                {
                    nsteps = sv_race_trace (c, parts, accs, naccs, var,
                                            part_sel, first_li, steps,
                                            LV_VC_TRACE_MAX);
                }

                for (p2 = 0; p2 < nparts; p2++)
                {
                    if (part_sel[p2] == 0)
                    {
                        continue;
                    }
                    snprintf ((char *) c->cur_func, MAXSTRLEN + 1, "%s",
                              (const char *) parts[p2].name);
                    c->cur_func[MAXSTRLEN] = 0;
                    sv_set_line (c, &parts[p2], first_li[p2]);
                    snprintf ((char *) name, LV_VC_NAME_MAX, "%.80s.race.%lld",
                              c->cur_func, (long long) c->cur_line);
                    name[LV_VC_NAME_MAX - 1] = 0;
                    vc_add (c, LV_VC_RACE, LV_REASON_STRUCTURAL,
                            (const char *) name, (S2) c->cur_line,
                            c->cur_unroll, LV_VC_FAIL, (const char *) msg,
                            steps, nsteps);
                }
            }
        }
    }

    /* R2: main modifies a thread-shared variable while threads may still
     * run: after a spawn, before the next join, and without the lock. */
    {
        S2 main_pi = -1;

        for (pi = 0; pi < nparts; pi++)
        {
            if (sv_is (parts[pi].name, "main") == 1)
            {
                main_pi = (S2) pi;
                break;
            }
        }
        if (main_pi >= 0)
        {
            U1 pending = 0;
            U1 locked = 0;

            for (li = 0; li < parts[main_pi].count; li++)
            {
                S2 nt;
                S2 ev;
                S2 k;
                U1 label[MAXSTRLEN + 1];
                U1 target[MAXSTRLEN + 1];
                U1 name[LV_VC_NAME_MAX];
                U1 msg[LV_VC_MSG_MAX];
                struct lv_trace_step steps[LV_VC_TRACE_MAX];
                S2 nsteps;

                if (sv_line_is_comment (parts[main_pi].lines[li]) == 1)
                {
                    continue;
                }
                nt = tokenize_line (parts[main_pi].lines[li], sv_tokens,
                                    SV_MAXTOK);
                if (sv_spawn_label (nt, sv_tokens, label) == 1)
                {
                    pending = 1;
                }
                if (sv_is_join_call (nt, sv_tokens) == 1)
                {
                    pending = 0;
                }
                ev = sv_lock_event (nt, sv_tokens);
                if (ev > 0)
                {
                    locked = 1;
                }
                else if (ev < 0)
                {
                    locked = 0;
                }
                if (pending == 0 || locked == 1)
                {
                    continue;
                }
                if (sv_shared_target (nt, sv_tokens, target) == 0)
                {
                    continue;
                }
                for (k = 0; k < naccs; k++)
                {
                    if (strcmp ((const char *) accs[k].var,
                                (const char *) target) != 0 ||
                        accs[k].is_write == 0)
                    {
                        continue;
                    }
                    /* Structural witness: main's write plus the first
                     * conflicting thread write. */
                    nsteps = 0;
                    if (linter_bmc_cfg.trace == 1 || linter_bmc_cfg.sarif == 1)
                    {
                        struct sv_part *tp;
                        U1 file[MAXSTRLEN + 1];

                        sv_set_line (c, &parts[main_pi], li);
                        snprintf ((char *) file, sizeof (file), "%s",
                                  sv_current_file (c));
                        snprintf ((char *) steps[nsteps].text,
                                  LV_VC_TRACE_TEXT,
                                  "#0 main writes shared variable '%.40s' "
                                  "(%.56s:%lld)",
                                  (const char *) target,
                                  (const char *) file,
                                  (long long) parts[main_pi].line_nums[li]);
                        steps[nsteps].text[LV_VC_TRACE_TEXT - 1] = 0;
                        nsteps = 1;
                        tp = &parts[accs[k].part];
                        sv_set_line (c, tp, accs[k].li);
                        snprintf ((char *) file, sizeof (file), "%s",
                                  sv_current_file (c));
                        snprintf ((char *) steps[nsteps].text,
                                  LV_VC_TRACE_TEXT,
                                  "#%d %.40s writes shared variable '%.40s' "
                                  "(%.56s:%lld)",
                                  (int) nsteps, (const char *) tp->name,
                                  (const char *) target,
                                  (const char *) file,
                                  (long long) tp->line_nums[accs[k].li]);
                        steps[nsteps].text[LV_VC_TRACE_TEXT - 1] = 0;
                        nsteps = 2;
                    }
                    snprintf ((char *) c->cur_func, MAXSTRLEN + 1, "%s",
                              (const char *) parts[main_pi].name);
                    c->cur_func[MAXSTRLEN] = 0;
                    sv_set_line (c, &parts[main_pi], li);
                    snprintf ((char *) msg, sizeof (msg),
                              "shared variable '%.240s' is written in main while "
                              "threads may still run (data race hazard)",
                              (const char *) target);
                    snprintf ((char *) name, LV_VC_NAME_MAX,
                              "%.80s.race.%lld", c->cur_func,
                              (long long) c->cur_line);
                    name[LV_VC_NAME_MAX - 1] = 0;
                    vc_add (c, LV_VC_RACE, LV_REASON_STRUCTURAL,
                            (const char *) name, (S2) c->cur_line,
                            c->cur_unroll, LV_VC_FAIL, (const char *) msg,
                            steps, nsteps);
                    break;
                }
            }
        }
    }
}

static void sv_free_node (struct sv_node *n)
{
    while (n != NULL)
    {
        struct sv_node *next = n->next;
        S2 i;

        sv_free_node (n->body);
        sv_free_node (n->else_body);
        for (i = 0; i < n->ncases; i++)
        {
            sv_free_node (n->cases[i].body);
        }
        free (n->cases);
        free (n);
        n = next;
    }
}

static void sv_free_part (struct sv_part *p)
{
    S2 i;

    for (i = 0; i < p->count; i++)
    {
        free (p->lines[i]);
    }
    free (p->lines);
    free (p->line_nums);
    free (p->file_nums);
    free (p->region_tags);
    sv_free_node (p->body);
}

/* ------------------------------------------------------------------------- */
/* public entry point                                                        */
/* ------------------------------------------------------------------------- */

void linter_solver_file (const char *fname)
{
    struct sv_ctx c;
    struct sv_part *parts = NULL;
    S2 nparts;
    S2 i;
    S2 g;

    printf ("Z3 bounded model check.\n");

    sv_nglobals = 0;
    memset (&c, 0, sizeof (c));
    snprintf ((char *) c.fname, MAXSTRLEN + 1, "%s", fname);
    c.fname[MAXSTRLEN] = 0;

    /* Slot 0 is the main program; FILE: markers allocate the other slots. */
    sv_nfiles = 1;
    snprintf ((char *) sv_files[0].name, MAXSTRLEN + 1, "%s", fname);
    sv_files[0].name[MAXSTRLEN] = 0;

    c.unroll = (S2) ((linter_bmc_cfg.unroll > 0) ?
                     linter_bmc_cfg.unroll : SV_MAX_UNROLL);
    c.cur_unroll = -1;
    lv_vc_count = 0;
    linter_bmc_vc_total = 0;
    linter_bmc_vc_pass = 0;
    linter_bmc_vc_fail = 0;
    linter_bmc_vc_unknown = 0;

    Z3_config cfg = Z3_mk_config ();
    Z3_set_param_value (cfg, "model",
                        (linter_bmc_cfg.bmc == 1 || linter_bmc_cfg.trace == 1) ?
                        "true" : "false");
    c.z3 = Z3_mk_context (cfg);
    Z3_del_config (cfg);
    if (c.z3 == NULL)
    {
        return;
    }
    c.solver = Z3_mk_solver (c.z3);
    Z3_solver_inc_ref (c.z3, c.solver);
    c.bv64 = Z3_mk_bv_sort (c.z3, 64);
    c.fp64 = Z3_mk_fpa_sort_64 (c.z3);
    c.rne = Z3_mk_fpa_rne (c.z3);
    if (linter_bmc_cfg.timeout_ms > 0)
    {
        Z3_params zparams = Z3_mk_params (c.z3);

        Z3_params_set_uint (c.z3, zparams,
                            Z3_mk_string_symbol (c.z3, "timeout"),
                            (unsigned int) linter_bmc_cfg.timeout_ms);
        Z3_solver_set_params (c.z3, c.solver, zparams);
    }

    nparts = sv_read_parts (&c, fname, &parts);
    sv_propagate_globals (&c, parts, nparts);

    /* structural thread analysis: shared-state and data-race hazards */
    sv_race_check (&c, parts, nparts);

    for (i = 0; i < nparts && c.truncated == 0; i++)
    {
        struct sv_part *p = &parts[i];
        struct sv_env *e;
        struct sv_list in;
        struct sv_list out;
        S2 pos = 0;
        S2 k;

        if (strcmp ((const char *) p->name, "__globals") == 0)
        {
            continue;
        }
        snprintf ((char *) c.cur_func, MAXSTRLEN + 1, "%s", p->name);
        c.cur_func[MAXSTRLEN] = 0;
        sv_scan_regions (p);
        sv_unsafe_audit (&c, p);
        p->body = sv_parse_block (&c, p, &pos, 0);
        if (p->body == NULL)
        {
            continue;
        }

        e = sv_env_new (&c, p);
        if (e == NULL)
        {
            break;
        }
        for (g = 0; g < sv_nglobals; g++)
        {
            S2 vi = sv_find_var (p, sv_globals[g].name);

            if (vi >= 0 && p->vars[vi].is_const == 1 &&
                p->vars[vi].is_array == 0 &&
                ((p->vars[vi].type == DOUBLEFLOAT) == sv_globals[g].is_fp))
            {
                e->v[vi] = sv_globals[g].ast;
                if (e->clean != NULL) e->clean[vi] = sv_globals[g].clean;
            }
        }
        for (k = 0; k < p->nvars; k++)
        {
            if (p->vars[k].modeled == 1)
            {
                e->v[k] = sv_fresh_var (&c, p, e, k);
            }
        }
        memset (&in, 0, sizeof (in));
        sv_list_add (&c, &in, e);
        out = sv_exec_block (&c, p, p->body, in);
        free (out.e);
    }

    for (i = 0; i < nparts; i++)
    {
        sv_free_part (&parts[i]);
    }
    free (parts);

    /* Promote interval/logic diagnostics into named VCs before reporting. */
    vc_add_plain_diags ();

    if (linter_bmc_cfg.bmc == 1)
    {
        printf ("bmc: %lli named verification condition(s): %lli PASS, %lli FAIL, %lli UNKNOWN (k=%d)\n",
                linter_bmc_vc_total, linter_bmc_vc_pass, linter_bmc_vc_fail,
                linter_bmc_vc_unknown, (int) c.unroll);
    }
    bmc_write_sarif (fname);
    Z3_solver_dec_ref (c.z3, c.solver);
    Z3_del_context (c.z3);
}

#else

void linter_solver_file (const char *fname)
{
    (void) fname;
}

#endif
