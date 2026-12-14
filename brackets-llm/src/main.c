/*
 * This file main.c is part of L1vm.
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
 * brackets-llm - an opencode-like Brackets (L1VM) code environment.
 *
 * Talks to any OpenAI-compatible REST backend (llama-server, Ollama, vLLM,
 * LM Studio, a local opencode model server ...) through the provider layer in
 * provider.h, feeds the L1VM system prompt, then lets the user chat. The
 * model can autonomously use file tools (read_file, write_file, edit_file,
 * list_files) and fetch web pages (web_fetch) like opencode, and Brackets
 * (.l1com) code in the answer is checked/auto-corrected with the l1vm-lsp
 * language server, then can be built and run.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "config.h"
#include "http.h"
#include "inputline.h"
#include "intr.h"
#include "json.h"
#include "lspclient.h"
#include "sb.h"
#include "tools.h"

/* ANSI terminal colors. The "You> " prompt and everything the user types
 * are shown in a different color than the Assistant> side. */
#define COLOR_USER    "\033[1;36m"   /* bright cyan */
#define COLOR_RESET   "\033[0m"

/* ================== conversation ================== */

typedef struct {
    char *role;     /* "system" | "user" | "assistant" */
    char *content;
} Msg;

typedef struct {
    Msg *items;
    size_t len, cap;
} Hist;

static void hist_push(Hist *h, const char *role, const char *content)
{
    if (h->len == h->cap) {
        size_t nc = h->cap ? h->cap * 2 : 16;
        h->items = realloc(h->items, nc * sizeof(Msg));
        h->cap = nc;
    }
    h->items[h->len].role = strdup(role);
    h->items[h->len].content = strdup(content);
    h->len++;
}

/* Remove the newest message (used for one-shot prompts that must not pollute
 * the conversation, e.g. the individual rounds of the auto-fix loop). */
static void hist_pop(Hist *h)
{
    if (h->len == 0)
        return;
    h->len--;
    free(h->items[h->len].role);
    free(h->items[h->len].content);
    h->items[h->len].role = NULL;
    h->items[h->len].content = NULL;
}

static void hist_free(Hist *h)
{
    size_t i;
    for (i = 0; i < h->len; i++) {
        free(h->items[i].role);
        free(h->items[i].content);
    }
    free(h->items);
    memset(h, 0, sizeof(*h));
}

/* ================== file helpers ================== */

/* Read up to `limit` lines of a file starting at 1-based line `offset`.
 * limit < 0 reads everything. Returns a heap-allocated NUL-terminated
 * string, or NULL if the file cannot be opened. */
static char *read_file_part(const char *path, long limit, long offset)
{
    FILE *f = fopen(path, "rb");
    SB b;
    long lineno = 0, emitted = 0;
    char buf[32768];
    char *r;

    if (!f)
        return NULL;
    sb_init(&b);
    while (fgets(buf, sizeof(buf), f) != NULL) {
        lineno++;
        if (offset > 1 && lineno < offset)
            continue;
        if (limit >= 0 && emitted >= limit)
            break;
        sb_add(&b, buf);
        emitted++;
    }
    fclose(f);
    r = strdup(sb_cstr(&b));
    sb_free(&b);
    return r;
}

/* Read a whole file (private: whole-file form of read_file_part). */
static char *read_file(const char *path)
{
    return read_file_part(path, -1, 1);
}

/* Return a heap-allocated copy of lines `offset`..`offset+limit-1`
 * (1-based) of `text`. limit < 0 keeps everything from offsets on.
 * Preserves the original line endings. */
static char *slice_lines(const char *text, long limit, long offset)
{
    SB b;
    long lineno = 0, emitted = 0;
    const char *p = text;

    sb_init(&b);
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) + 1 : strlen(p);
        lineno++;
        if (offset > 1 && lineno < offset) {
            p += n;
            continue;
        }
        if (limit >= 0 && emitted >= limit)
            break;
        sb_addn(&b, p, n);
        emitted++;
        if (!e)
            break;
        p = e + 1;
    }
    {
        char *r = strdup(sb_cstr(&b));
        sb_free(&b);
        return r;
    }
}

/* Parse a signed integer after optional whitespace/'+'/'-'. */
static long parse_read_int(const char *s)
{
    long v = 0;
    int neg = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return neg ? -v : v;
}

/* Parse an optional trailing "[limit=N, offset=M]" spec appended to a
 * /read argument. Writes the file path (without the spec) into `path`.
 * limit is stored non-negative when given (default -1 = unlimited);
 * offset is 1-based (default 1). */
static void parse_read_spec(const char *arg, char *path, size_t path_sz,
                            long *limit, long *offset)
{
    const char *b = strchr(arg, '[');
    size_t plen = b ? (size_t)(b - arg) : strlen(arg);
    const char *q;

    *limit = -1;
    *offset = 1;
    while (plen > 0 && (arg[plen - 1] == ' ' || arg[plen - 1] == '\t'))
        plen--;
    if (plen >= path_sz)
        plen = path_sz - 1;
    memcpy(path, arg, plen);
    path[plen] = '\0';
    if (!b)
        return;

    q = b + 1;
    while (q && *q && *q != ']') {
        const char *eq;
        size_t keylen;
        while (*q == ' ' || *q == '\t')
            q++;
        eq = strchr(q, '=');
        if (!eq)
            break;
        keylen = (size_t)(eq - q);
        if (keylen == 5 && strncmp(q, "limit", 5) == 0)
            *limit = parse_read_int(eq + 1);
        else if (keylen == 6 && strncmp(q, "offset", 6) == 0)
            *offset = parse_read_int(eq + 1);
        q = strchr(eq, ',');
        if (q)
            q++;
    }
}

static int write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    size_t n = strlen(content);
    if (!f)
        return -1;
    if (fwrite(content, 1, n, f) != n) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

/* ================== model backend (provider) ================== */

/* rough budget in characters for history beyond the (large) system prompt.
   Server context is 65536 tokens; system prompt ~18k tokens stays under that,
   leaving room for a bounded conversation + the generated response. */
#define LLM_HISTORY_CHAR_BUDGET 150000

/* Streaming sink: the provider hands every content fragment to this, and the
 * flag tells the caller that the answer was already printed while it arrived
 * (so it must not be printed a second time). */
typedef struct {
    int printed;
} Echo;

static void on_delta(const char *text, void *ud)
{
    Echo *e = ud;
    fputs(text, stdout);
    fflush(stdout);
    e->printed = 1;
}

/* Copy the in-memory conversation into the provider-neutral request. The
 * history budget lives in the provider, so this only adapts the storage. */
static void chat_from_hist(LlmChat *chat, const Hist *hist,
                           const char *tools_json)
{
    LlmMsg *msgs;
    size_t i;

    llm_chat_init(chat, tools_json);
    if (hist->len == 0)
        return;
    msgs = malloc(hist->len * sizeof(LlmMsg));
    if (!msgs)
        return;
    for (i = 0; i < hist->len; i++) {
        msgs[i].role = hist->items[i].role;
        msgs[i].content = hist->items[i].content;
    }
    llm_chat_add_history(chat, msgs, hist->len, LLM_HISTORY_CHAR_BUDGET);
    free(msgs);
}

/*
 * Send the conversation to the configured backend. On success the assistant's
 * raw JSON answer is stored in *out_raw (heap, caller frees) - it always has
 * the OpenAI shape (choices[0].message.content / .tool_calls), whether the
 * backend answered in one piece or as a stream of deltas.
 */
static int llm_call(Hist *hist, LlmProvider *prov, const char *tools_json,
                    Echo *echo, char **out_raw, long *out_in_tok,
                    long *out_out_tok, char **errmsg)
{
    LlmChat chat;
    LlmReply rep;
    LlmStatus rc;

    *out_raw = NULL;
    if (errmsg)
        *errmsg = NULL;
    if (out_in_tok)
        *out_in_tok = -1;
    if (out_out_tok)
        *out_out_tok = -1;

    chat_from_hist(&chat, hist, tools_json);
    if (chat.nmsgs == 0) {
        llm_chat_free(&chat);
        if (errmsg)
            *errmsg = strdup("nothing to send to the model");
        return -1;
    }
    if (echo)
        chat.on_delta = on_delta;
    chat.on_delta_ud = echo;

    llm_reply_init(&rep);
    rc = prov->complete(prov, &chat, &rep, errmsg);
    llm_chat_free(&chat);

    if (rc != LLM_OK) {
        llm_reply_clear(&rep);
        if (errmsg && !*errmsg && rc == LLM_ERR_INTERRUPTED)
            *errmsg = strdup("interrupted");
        return -1;
    }
    *out_raw = rep.raw;             /* ownership moves to the caller */
    rep.raw = NULL;
    if (out_in_tok)
        *out_in_tok = rep.in_tokens;
    if (out_out_tok)
        *out_out_tok = rep.out_tokens;
    llm_reply_clear(&rep);
    return 0;
}

/*
 * Convenience wrapper used by the auto-correction loop and /compact:
 * returns just the assistant's text reply (first choice), not tool calls.
 */
static int llm_text(Hist *hist, LlmProvider *prov, const char *tools_json,
                    char **out_text, long *out_in_tok, long *out_out_tok,
                    char **errmsg)
{
    char *raw = NULL;
    int rc = llm_call(hist, prov, tools_json, NULL, &raw,
                      out_in_tok, out_out_tok, errmsg);
    JVal *r;
    const JVal *choices, *msg, *content;

    *out_text = NULL;
    if (rc != 0 || !raw)
        return rc;
    r = j_parse(raw);
    choices = r ? j_get(r, "choices") : NULL;
    msg = (choices && j_len(choices) > 0) ? j_at(choices, 0) : NULL;
    msg = msg ? j_get(msg, "message") : NULL;
    content = msg ? j_get(msg, "content") : NULL;
    if (content && j_is(content, J_STR) && j_str(content))
        *out_text = strdup(j_str(content));
    if (r)
        j_free(r);
    free(raw);
    return rc;
}

/* Show token usage when the server reports it (OpenAI-compatible "usage"). */
static void print_token_usage(long in_tok, long out_tok)
{
    if (in_tok < 0 && out_tok < 0)
        return;
    printf("[tokens in: %ld, out: %ld]\n",
           in_tok < 0 ? 0 : in_tok, out_tok < 0 ? 0 : out_tok);
}

#define COMPACT_KEEP_RECENT 8

/* Fold the older part of the conversation into a single summary message so
 * fewer context tokens are sent to the server. Keeps the system prompt and
 * the COMPACT_KEEP_RECENT most recent messages. Returns the number of
 * messages removed, or -1 when there was nothing to compact. */
static int compact_history(Hist *h, LlmProvider *prov)
{
    size_t lsys = 0;
    size_t i, old_start, old_end, keep;
    SB transcript, p;
    char *summary = NULL;
    long tin = -1, tout = -1;
    int rc;

    for (i = 0; i < h->len; i++)
        if (h->items[i].role && strcmp(h->items[i].role, "system") == 0)
            lsys = i;

    keep = COMPACT_KEEP_RECENT;
    old_start = lsys + 1;
    if (h->len - old_start <= keep) {
        printf("not enough conversation to compact.\n");
        return -1;
    }
    old_end = h->len - keep;

    sb_init(&transcript);
    for (i = old_start; i < old_end; i++)
        sb_printf(&transcript, "%s: %s\n",
                  h->items[i].role ? h->items[i].role : "?",
                  h->items[i].content);

    sb_init(&p);
    sb_printf(&p,
        "This is a Brackets (L1VM) coding session. Summarize the whole "
        "conversation below into a concise summary that keeps every file name, "
        "code decision, error that was found and fixed, and the current task. "
        "Output only the summary.\n\n%s", sb_cstr(&transcript));
    sb_free(&transcript);

    {
        Hist tmp = {0};
        char *cerr = NULL;
        hist_push(&tmp, "system", h->items[lsys].content);
        hist_push(&tmp, "user", sb_cstr(&p));
        rc = llm_text(&tmp, prov, NULL, &summary, &tin, &tout, &cerr);
        hist_free(&tmp);
        if (rc != 0 && cerr)
            fprintf(stderr, "[compact] %s\n", cerr);
        free(cerr);
    }
    print_token_usage(tin, tout);
    if (rc != 0 || !summary || !*summary) {
        free(summary);
        printf("[compact] model summary failed; keeping history.\n");
        return -1;
    }

    /* rebuild history: system prompt(s) + summary + most recent messages */
    {
        size_t n = (lsys + 1) + 1 + keep;
        Msg *ni = calloc(n, sizeof(Msg));
        SB s;
        if (!ni) {
            free(summary);
            return -1;
        }
        for (i = 0; i <= lsys; i++) {
            ni[i].role = h->items[i].role;
            ni[i].content = h->items[i].content;
        }
        for (i = old_start; i < old_end; i++) {
            free(h->items[i].role);
            free(h->items[i].content);
        }
        for (i = old_end; i < h->len; i++) {
            ni[lsys + 2 + (i - old_end)].role = h->items[i].role;
            ni[lsys + 2 + (i - old_end)].content = h->items[i].content;
        }
        ni[lsys + 1].role = strdup("user");
        sb_init(&s);
        sb_printf(&s, "Summary of the previous conversation:\n%s", summary);
        ni[lsys + 1].content = strdup(sb_cstr(&s));
        sb_free(&s);
        free(h->items);
        h->items = ni;
        h->len = n;
        h->cap = n;
    }
    free(summary);
    printf("[compact] collapsed %zu messages; history is now %zu messages.\n",
           old_end - old_start, h->len);
    return (int)(old_end - old_start);
}

/* ================== code extraction ================== */

/*
 * Derive "name.l1com" (without .l1com) from a leading "// name.l1com"
 * comment near the start of `text`. Stores into out_name (may stay empty).
 */
static void derive_name(const char *text, char *out_name, size_t outname_sz)
{
    const char *dot = strstr(text, ".l1com");
    const char *ln, *fn;
    size_t n;
    out_name[0] = '\0';
    if (!dot)
        return;
    /* walk back to the beginning of the line that holds ".l1com" */
    ln = dot;
    while (ln > text && ln > dot - 512 && *ln != '\n')
        ln--;
    if (*ln == '\n')
        ln++;
    /* strip comment/indent markers */
    fn = ln;
    while (*fn == '/' || *fn == '*' || *fn == ' ' || *fn == '\t')
        fn++;
    n = (size_t)(dot - fn);
    if (n > 0 && n < outname_sz) {
        memcpy(out_name, fn, n);
        out_name[n] = '\0';
    }
}

/*
 * A quick completeness score for an extracted Brackets block. Higher is
 * better. This lets us prefer a full program over a fragment when a reply
 * contains several fenced blocks.
 */
static int code_completeness(const char *code)
{
    int score = 0;
    if (!code)
        return -1;
    if (strstr(code, "(main func)"))
        score += 4;
    if (strstr(code, "(:main jmp)"))
        score += 2;
    if (strstr(code, "#include"))
        score += 1;
    if (strstr(code, "(funcend)"))
        score += 2;
    if (strstr(code, ":exit"))
        score += 1;
    return score;
}

/* True when a fenced block looks like Brackets/L1VM code. */
static int looks_like_l1com(const char *block, const char *tag, size_t taglen)
{
    if (!block)
        return 0;
    if (tag && taglen > 0) {
        if ((taglen == 5 && strncmp(tag, "l1com", 5) == 0) ||
            (taglen == 8 && strncmp(tag, "brackets", 8) == 0) ||
            (taglen == 2 && strncmp(tag, "l1", 2) == 0) ||
            (taglen == 3 && strncmp(tag, "l1c", 3) == 0))
            return 1;
    }
    if (strstr(block, "(main func)") || strstr(block, "(main function"))
        return 1;
    if (strstr(block, "(:main jmp)") && strstr(block, "(funcend)"))
        return 1;
    if (strstr(block, "#include <intr-func.l1h>") && strstr(block, "(funcend)"))
        return 1;
    return 0;
}

/*
 * Extract the Brackets program from the model's response text.
 * Recognizes fenced blocks (```l1com/```brackets/```l1 or plain ```) that
 * contain Brackets code. Returns a heap string or NULL. If out_name != NULL,
 * "name.l1com" is derived from a leading "// name.l1com" comment if present.
 *
 * When a reply contains several fenced blocks (for example a model that
 * echoes the old program before the corrected one), the *last* most-complete
 * valid block wins. The answer is normally at the end, and preferring it
 * prevents an echoed current version from being mistaken for the fix.
 */
static char *extract_code(const char *text, char *out_name, size_t outname_sz)
{
    const char *p = text;
    char *best = NULL;
    int best_score = -1;

    if (out_name)
        out_name[0] = '\0';

    if (!text)
        return NULL;

    while ((p = strstr(p, "```")) != NULL) {
        const char *tag = p + 3;
        const char *nl = strchr(tag, '\n');
        const char *end;
        const char *start;
        size_t n, taglen;
        char *block;

        if (!nl)
            break;              /* unterminated fence info line */
        /* trim whitespace from tag */
        while (tag < nl && (*tag == ' ' || *tag == '\t'))
            tag++;
        taglen = (size_t)(nl - tag);
        while (taglen > 0 && (tag[taglen - 1] == ' ' || tag[taglen - 1] == '\t' ||
                              tag[taglen - 1] == '\r'))
            taglen--;

        start = nl + 1;         /* fence info line ends at newline */
        end = strstr(start, "```");
        if (!end)
            break;              /* unterminated block */

        n = (size_t)(end - start);
        block = malloc(n + 1);
        if (block) {
            memcpy(block, start, n);
            block[n] = '\0';
            if (looks_like_l1com(block, tag, taglen)) {
                int score = code_completeness(block);
                /* prefer higher completeness; for equal score prefer the
                 * later block (the fix/answer is usually last) */
                if (!best || score >= best_score) {
                    free(best);
                    best = block;
                    best_score = score;
                    if (out_name)
                        derive_name(block, out_name, outname_sz);
                } else {
                    free(block);
                }
            } else {
                free(block);
            }
        }
        p = end + 3;
    }
    if (best) {
        if (out_name && out_name[0] == '\0')
            derive_name(text, out_name, outname_sz);
        return best;
    }

    /* fallback: find "(main func)" and take to end of file (best-effort) */
    p = strstr(text, "(main func)");
    if (!p)
        p = strstr(text, "(:main jmp)");
    if (p) {
        char *block = strdup(p);
        if (block) {
            /* trim trailing markdown prose after the last (funcend) */
            char *last_end = NULL;
            char *q = block;
            while ((q = strstr(q, "(funcend)")) != NULL) {
                last_end = q;
                q += 9;
            }
            if (last_end) {
                char *after = last_end + 9;
                /* keep the line ending after the last funcend, but drop
                 * obvious trailing prose/markdown */
                char *nl2 = strchr(after, '\n');
                if (nl2) {
                    /* if there is more non-code text after, truncate */
                    char *rest = nl2 + 1;
                    while (*rest == '\n' || *rest == '\r')
                        rest++;
                    if (*rest && *rest != '(' && *rest != '#' && *rest != '/' &&
                        strncmp(rest, "```", 3) != 0) {
                        nl2[1] = '\0';
                    }
                }
            }
            if (out_name)
                derive_name(text, out_name, outname_sz);
        }
        return block;
    }
    return NULL;
}

/* ================== diagnostics formatting ================== */

static int diag_effective_line(const LspDiag *d);

static char *format_diags(const LspDiagVec *v, const char *label,
                          int errors_only)
{
    SB b;
    size_t i, n = 0;
    char *out;
    for (i = 0; i < v->len; i++)
        if (!errors_only || v->items[i].severity == 1)
            n++;
    sb_init(&b);
    sb_printf(&b, "%s (%zu):\n", label, n);
    for (i = 0; i < v->len; i++) {
        if (errors_only && v->items[i].severity != 1)
            continue;
        sb_printf(&b, "  line %d [%s]: %s\n",
                  diag_effective_line(&v->items[i]) + 1,
                  v->items[i].source ? v->items[i].source : "lsp",
                  v->items[i].message);
    }
    out = strdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

/* ================== build / run ================== */

static int run_cmd_capture(const char *cmd, char **out)
{
    FILE *fp = popen(cmd, "r");
    SB b;
    char line[4096];
    size_t total;
    *out = NULL;
    if (!fp)
        return -1;
    sb_init(&b);
    while (fgets(line, sizeof(line), fp))
        sb_add(&b, line);
    total = sb_len(&b);
    *out = total ? strdup(sb_cstr(&b)) : strdup("");
    sb_free(&b);
    return pclose(fp);
}

/* ================== LSP check + auto-correct ================== */

#define MAX_FIX_ITERS 5
#define FIX_MAX_CONTEXT_ERRORS 12   /* errors shown with source context */
#define FIX_DEFAULT_STALLS 3        /* failed attempts without improvement */
#define MAX_NO_CODE_REPLIES 2       /* replies without a code block */
#define MAX_SAME_CODE_REPLIES 2     /* byte-identical "fixes" in a row */

/* session-wide counter so every LSP check opens a genuinely fresh document:
 * l1vm-lsp ignores didOpen for an already-open URI (publishing nothing). A
 * fresh URI per check keeps each document's state independent and cheap. */
static unsigned long g_check_seq = 0;

/* Let the user tune the correction loop. A value <= 0 keeps the default. */
static int fix_max_iters(void)
{
    long v = cfg_long("BRACKETS_LLM_MAX_FIX_ITERS", MAX_FIX_ITERS);
    if (v < 1)
        v = MAX_FIX_ITERS;
    if (v > 100)
        v = 100;
    return (int)v;
}

static int fix_stall_limit(void)
{
    long v = cfg_long("BRACKETS_LLM_FIX_STALLS", FIX_DEFAULT_STALLS);
    if (v < 1)
        v = FIX_DEFAULT_STALLS;
    if (v > 50)
        v = 50;
    return (int)v;
}

/* Number of real errors (severity 1) in a diagnostics vector. */
static int diag_error_count(const LspDiagVec *v)
{
    size_t i;
    int n = 0;
    if (!v)
        return 0;
    for (i = 0; i < v->len; i++)
        if (v->items[i].severity == 1)
            n++;
    return n;
}

static int cmp_strptr(const void *a, const void *b)
{
    const char *const *sa = a;
    const char *const *sb = b;
    return strcmp(*sa, *sb);
}

/* Compiler diagnostics often carry only "line: N" inside the message while
 * the LSP range points at line 1. Prefer the line written by the compiler so
 * the source context shown to the model is the offending line. */
static int diag_effective_line(const LspDiag *d)
{
    const char *p;
    long n = 0;
    if (!d)
        return 0;
    p = d->message ? strstr(d->message, "line:") : NULL;
    if (!p)
        return d->line;
    p += 5;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!isdigit((unsigned char)*p))
        return d->line;
    while (isdigit((unsigned char)*p)) {
        n = n * 10 + (*p - '0');
        p++;
    }
    return n > 0 && n < 1000000 ? (int)n - 1 : d->line;
}

/*
 * A stable signature of the error set. Line numbers are left out on purpose:
 * they change when code is inserted or removed, but that does not mean an
 * error was fixed. Sorting makes the signature independent of the compiler's
 * message order. Two equal signatures mean "exactly the same bugs remain".
 */
static char *diag_error_signature(const LspDiagVec *v)
{
    char **keys;
    size_t i, n = 0;
    SB b;
    char *out;

    if (!v || v->len == 0)
        return strdup("");
    keys = calloc(v->len, sizeof(*keys));
    if (!keys)
        return strdup("");
    for (i = 0; i < v->len; i++) {
        const char *src, *msg;
        size_t need;
        char *k;
        if (v->items[i].severity != 1)
            continue;
        src = v->items[i].source ? v->items[i].source : "lsp";
        msg = v->items[i].message ? v->items[i].message : "";
        need = strlen(src) + strlen(msg) + 2;
        k = malloc(need);
        if (!k)
            continue;
        snprintf(k, need, "%s|%s", src, msg);
        keys[n++] = k;
    }
    qsort(keys, n, sizeof(*keys), cmp_strptr);
    sb_init(&b);
    for (i = 0; i < n; i++) {
        sb_add(&b, keys[i]);
        sb_addc(&b, '\n');
        free(keys[i]);
    }
    free(keys);
    out = strdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

/* ================== targeted repair hints ================== */

/* Function names the language server accepts as built-ins, grouped by the
 * header that provides them. This is the same set l1vm-lsp knows, so a name
 * listed here will not be reported as "undefined" by the LSP. Used only when
 * a check fails: the most common failure is an invented function name (or a
 * library function whose header/include was forgotten). */
static const char *const g_builtin_function_reference =
    "  intr-func.l1h:    print_i print_d print_s print_n print_lni print_lnd\n"
    "                    print_lns printf_d input_i input_d input_s exit detime\n"
    "                    time date epochms start_timer stop_timer shell_args\n"
    "                    get_shell_arg\n"
    "  string.l1h:       string_init string_cat string_len string_copy\n"
    "                    string_compare string_left string_right string_mid\n"
    "                    string_search string_replace string_int64tostring\n"
    "                    string_doubletostring string_bytetohexstring string_padd\n"
    "                    string_regex string_verify string_to_array array_to_string\n"
    "                    get_env set_env free_mod\n"
    "  file-lib.l1h:     file_init file_open file_close file_get_int64\n"
    "                    file_get_double file_get_string file_put_int64\n"
    "                    file_put_double file_put_string file_getc file_putc\n"
    "                    file_seek file_flush file_free_mem\n"
    "  mem-lib.l1h:      mem_init alloc_byte alloc_int16 alloc_int32 alloc_int64\n"
    "                    alloc_double alloc_int64_vect alloc_double_vect dealloc\n"
    "                    int_to_array double_to_array array_to_int array_to_double\n"
    "                    int_to_vect vect_to_int vect_erase get_vect_size free_mem\n"
    "  mem-obj-lib.l1h:  mem_obj_init alloc_obj_memobj save_obj_memobj\n"
    "                    load_obj_memobj load_obj_string_memobj free_obj_memobj\n"
    "  math-lib.l1h:     math_init math_randinit math_randint math_not\n"
    "                    math_degree_to_rad math_sindouble\n"
    "  process-lib.l1h:  process_init run_shell\n"
    "  net-lib.l1h:      net_init get_hostbyname open_server_socket\n"
    "                    open_accept_server socket_read_string close_server_socket\n"
    "  sdl-lib.l1h:      sdl_open_screen sdl_font_ttf sdl_rectangle_fill\n"
    "                    sdl_text_ttf sdl_update set_gadget_button set_gadget_string\n"
    "  crypto.l1h:       crypto_init encrypt\n"
    "  json.l1h:         parse_json create_json\n"
    "  messages-lib.l1h: msg_init msg_put_message msg_wait_message\n"
    "  host.l1h:         get_host_cpu get_host_os\n"
    "  misc-macros.l1h:  pull_int64_var pull_double_var pull_byte_var inc dec\n";

/* True when the diagnostic message contains `needle`. */
static int diag_msg_has(const char *msg, const char *needle)
{
    return msg && needle && strstr(msg, needle) != NULL;
}

/* Copy the text between the first two single quotes at/after `marker` from
 * `msg` into `out`. Returns 1 on success, 0 when the pattern is absent. */
static int quoted_after(const char *msg, const char *marker,
                        char *out, size_t outsz)
{
    const char *p, *a, *b;
    size_t n;

    if (!msg || !marker || !out || outsz == 0)
        return 0;
    p = strstr(msg, marker);
    if (!p)
        return 0;
    a = strchr(p, '\'');
    if (!a)
        return 0;
    b = strchr(a + 1, '\'');
    if (!b || b == a + 1)
        return 0;
    n = (size_t)(b - (a + 1));
    if (n >= outsz)
        n = outsz - 1;
    memcpy(out, a + 1, n);
    out[n] = '\0';
    return 1;
}

/* Extract the missing symbol name from every supported diagnostic dialect:
 *   l1vm-lsp static: "undefined function or label 'foo'"
 *                    "undefined label 'bar'"
 *   l1com compiler:  "ERROR: line: 7, label: ':foo' not defined!"
 */
static int undefined_symbol_name(const char *msg, char *out, size_t outsz)
{
    if (quoted_after(msg, "undefined function or label", out, outsz))
        return 1;
    if (quoted_after(msg, "undefined label", out, outsz))
        return 1;
    if (diag_msg_has(msg, "not defined") &&
        quoted_after(msg, "label", out, outsz))
        return 1;
    return 0;
}

/*
 * Lightweight static sanity checks for common Brackets mistakes. This is not
 * a compiler; it catches high-confidence structural issues so the fix prompt
 * can point at them even when l1vm-lsp is unavailable or gives vague errors.
 * Returns a heap string with findings, or NULL when nothing obvious is wrong.
 */
static char *static_sanity_hints(const char *code)
{
    SB b;
    const char *p;
    int has_main_jmp = 0, has_main = 0, has_funcend = 0, has_var_main = 0;
    int has_intr = 0, has_exit = 0, has_zero = 0;
    int bad_call = 0, bad_old_macro = 0, bad_trailing_comment = 0;
    int bad_url_comment = 0, bad_set_no_tilde = 0;
    char *out;
    int line_no = 0;

    if (!code || !*code)
        return NULL;

    has_main_jmp = (strstr(code, "(:main jmp)") != NULL);
    has_main = (strstr(code, "(main func)") != NULL);
    has_funcend = (strstr(code, "(funcend)") != NULL);
    has_var_main = (strstr(code, "#var ~ main") != NULL);
    has_intr = (strstr(code, "intr-func.l1h") != NULL || strstr(code, "intr.l1h") != NULL);
    has_exit = (strstr(code, ":exit") != NULL);
    /* global zero: (set ... zero 0) without ~ */
    has_zero = (strstr(code, "(set int64 1 zero 0)") != NULL ||
                strstr(code, "(set const-int64 1 zero 0)") != NULL);
    bad_call = (strstr(code, "call)") != NULL);

    /* line-based heuristics */
    p = code;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[2048];
        size_t n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        const char *trim;
        memcpy(line, p, n);
        line[n] = '\0';
        line_no++;
        trim = line;
        while (*trim == ' ' || *trim == '\t' || *trim == '\r')
            trim++;

        /* old macro style: print_s (var) / exit (zero) at start of line */
        if (strncmp(trim, "print_", 6) == 0 || strncmp(trim, "exit (", 6) == 0 ||
            strncmp(trim, "exit(", 5) == 0) {
            /* allow the function-style "(... :print_s !)" form */
            if (trim[0] != '(')
                bad_old_macro = 1;
        }

        /* trailing // after code (not a comment-only line) */
        if (trim[0] != '\0' && strncmp(trim, "//", 2) != 0) {
            const char *sl = strstr(trim, "//");
            if (sl && sl != trim) {
                /* ignore if it's inside quotes (rough heuristic) */
                int inq = 0;
                const char *q;
                int in_quotes = 0;
                for (q = trim; q < sl; q++) {
                    if (*q == '"') inq = !inq;
                }
                in_quotes = inq;
                if (!in_quotes)
                    bad_trailing_comment = 1;
                else
                    bad_url_comment = 1; /* // inside string literal */
            }
        }

        /* set declaration without ~ (except zero) */
        if (strncmp(trim, "(set ", 5) == 0 && !strstr(trim, " zero ") &&
            !strstr(trim, " zero\t")) {
            /* crude parse: (set TYPE SIZE NAME ... ) */
            char type[64], name[256];
            int size = 0;
            if (sscanf(trim, "(set %63s %d %255s", type, &size, name) == 3) {
                size_t nn = strlen(name);
                /* strip trailing ) if captured */
                while (nn > 0 && (name[nn - 1] == ')' || name[nn - 1] == '\r'))
                    name[--nn] = '\0';
                if (nn > 0 && name[nn - 1] != '~' && strcmp(name, "zero") != 0) {
                    /* allow const names that may be globals in some styles? be conservative:
                     * flag only obvious local-like names without ~ */
                    bad_set_no_tilde = 1;
                }
            }
        }

        if (!eol)
            break;
        p = eol + 1;
    }

    sb_init(&b);
    if (!has_main_jmp)
        sb_add(&b, "  - Missing (:main jmp) as the first code line.\n");
    if (!has_intr)
        sb_add(&b, "  - Missing #include <intr-func.l1h> near the top.\n");
    if (!has_main)
        sb_add(&b, "  - Missing (main func) entry point.\n");
    if (has_main && !has_var_main)
        sb_add(&b, "  - Missing #var ~ main as the first line inside (main func).\n");
    if (!has_funcend)
        sb_add(&b, "  - Missing (funcend) terminator.\n");
    if (!has_zero)
        sb_add(&b, "  - Missing global (set int64 1 zero 0) declaration in main.\n");
    if (!has_exit)
        sb_add(&b, "  - Missing (zero :exit !) program exit.\n");
    if (bad_call)
        sb_add(&b, "  - Uses old call syntax 'call)'; use '!)' for function calls.\n");
    if (bad_old_macro)
        sb_add(&b, "  - Uses old macro style like 'print_s (x~)'; use '(x~ :print_s !)'.\n");
    if (bad_trailing_comment)
        sb_add(&b, "  - Has '//' trailing after code on a line; '//' comments out the WHOLE line. Move comments to their own line.\n");
    if (bad_url_comment)
        sb_add(&b, "  - Has '//' inside a string literal (e.g. a URL); this comments out the whole line. Build such strings from parts.\n");
    if (bad_set_no_tilde)
        sb_add(&b, "  - A (set ...) variable is declared without the required '~' suffix (except zero).\n");

    if (sb_len(&b) == 0) {
        sb_free(&b);
        return NULL;
    }
    out = strdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

/*
 * Build a short, error-specific explanation to attach to the correction
 * prompt. A bare diagnostic ("undefined label 'foo'") does not tell a model
 * what to do; this turns the diagnostic family into an actionable rule and,
 * for undefined functions, lists the names that really exist. Returns a
 * heap string, or NULL when no targeted hint applies.
 */
static char *build_repair_hint(const LspDiagVec *v)
{
    SB hints;
    char seen[32][256];
    int nseen = 0;
    size_t i;
    int undef = 0, unknown_var = 0, tilde = 0, no_end = 0, block = 0;
    int const_expr = 0, bad_op = 0, slot_conflict = 0, str_overflow = 0;
    int preproc = 0, bad_call = 0;
    char *out;

    if (!v || v->len == 0)
        return NULL;

    sb_init(&hints);
    for (i = 0; i < v->len; i++) {
        const char *msg = v->items[i].message;
        char name[256];

        if (undefined_symbol_name(msg, name, sizeof(name))) {
            const char *disp = name[0] == ':' ? name + 1 : name;
            int j, dup = 0;
            for (j = 0; j < nseen; j++) {
                if (strcmp(seen[j], disp) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup && nseen < (int)(sizeof(seen) / sizeof(seen[0])))
                snprintf(seen[nseen++], sizeof(seen[0]), "%s", disp);
            undef = 1;
        }
        if (diag_msg_has(msg, "unknown variable"))
            unknown_var = 1;
        if (diag_msg_has(msg, "without the '~' suffix"))
            tilde = 1;
        if (diag_msg_has(msg, "missing (funcend)") ||
            diag_msg_has(msg, "missing (objectend)"))
            no_end = 1;
        if (diag_msg_has(msg, "without endif") ||
            diag_msg_has(msg, "without else") ||
            diag_msg_has(msg, "without next") ||
            diag_msg_has(msg, "without while") ||
            diag_msg_has(msg, "without switchend") ||
            diag_msg_has(msg, "without precondition-end") ||
            diag_msg_has(msg, "without postcondition-end"))
            block = 1;
        /* preprocessor/compiler "variable: '42' not defined!" or similar */
        if (diag_msg_has(msg, "not defined") &&
            (diag_msg_has(msg, "variable") || diag_msg_has(msg, "Variable")))
            const_expr = 1;
        if (diag_msg_has(msg, "unknown operator") || diag_msg_has(msg, "unknown opcode"))
            bad_op = 1;
        if (diag_msg_has(msg, "index already in use"))
            slot_conflict = 1;
        if (diag_msg_has(msg, "string overflow") || diag_msg_has(msg, "dest string overflow"))
            str_overflow = 1;
        if (diag_msg_has(msg, "checkdef") || diag_msg_has(msg, "preprocessor"))
            preproc = 1;
        if (diag_msg_has(msg, "call)"))
            bad_call = 1;
    }

    if (undef) {
        int j;
        sb_add(&hints,
            "\n--- DIAGNOSIS: undefined function/label ---\n"
            "The program calls one or more labels that do not exist:\n");
        for (j = 0; j < nseen; j++)
            sb_printf(&hints, "  - :%s\n", seen[j]);
        sb_add(&hints,
            "\nA call of the form (args... :name !) is valid ONLY when ':name' is\n"
            "  (1) a built-in function from an included .l1h header, or\n"
            "  (2) a function defined in this same .l1com file, or\n"
            "  (3) a label defined in this same .l1com file.\n"
            "Fix each missing label in exactly one way:\n"
            "  a) replace it with an existing built-in that does the job, or\n"
            "  b) define it yourself AFTER main's (funcend):\n"
            "         (name func)\n"
            "             #var ~ name\n"
            "             ...\n"
            "         (funcend)\n"
            "     (declare its argument/result variables, pop arguments with\n"
            "     stpopi/stpopd, push the result with stpush/stpushd), or\n"
            "  c) if the call is unnecessary, remove the call AND the value\n"
            "     pushes that existed only for it.\n"
            "Do not invent function names and do not leave any call to an\n"
            "undefined label in the corrected program.\n"
            "\nRecognised built-in function names (the .l1h header must be\n"
            "included, e.g. #include <string.l1h>, and library modules usually\n"
            "need an init call such as (zero :string_init !)):\n");
        sb_add(&hints, g_builtin_function_reference);
    }
    if (const_expr) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: constant/bare value used where a variable is required ---\n"
            "Brackets does not allow bare numeric/string constants in expressions or\n"
            "function calls. Declare the value with (set ...) and use the variable.\n"
            "Example: (set int64 1 c42~ 42) then use c42~ (never '42' directly).\n");
    }
    if (tilde) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: missing '~' suffix ---\n"
            "Every variable declared with (set TYPE SIZE name ...) must carry the\n"
            "'~' suffix, e.g. (set int64 1 count~ 0). The only exceptions are the\n"
            "global 'zero' variable and global constants. Rename the variable to\n"
            "name~ in its declaration AND in every use.\n");
    }
    if (unknown_var) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: unknown variable ---\n"
            "Every variable must be declared with (set TYPE SIZE name~ value)\n"
            "before it is used, in the same scope (main or the function). Check\n"
            "the spelling and the '~' suffix; a function-local name~ is not\n"
            "visible outside its function.\n");
    }
    if (no_end) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: missing block end ---\n"
            "Every (name func) needs a matching (funcend), and every\n"
            "(name object) needs (objectend). Add the missing terminator.\n");
    }
    if (block) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: unbalanced control flow ---\n"
            "Every (if) needs (endif), (if+) needs (else) and (endif),\n"
            "(for) needs (next), (do) needs (while-cond), (switch) needs\n"
            "(switchend). Add the missing terminator; do not delete the opener.\n");
    }
    if (bad_op) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: unknown operator / syntax form ---\n"
            "Check expression and array syntax. Math is infix: (x~ + y~ z~ :=).\n"
            "Array read: (array~ [ off~ ] dest~ =)  Array write: (v~ array~ [ off~ ] =)\n"
            "Use only variables (no bare constants) and keep := at the end of math.\n");
    }
    if (slot_conflict) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: module slot conflict ---\n"
            "Each library uses its OWN module slot number as the first init/open arg.\n"
            "Example: (zero :math_init !) and (one width~ height~ bit~ zero :sdl_open_screen !).\n"
            "Never reuse the same slot for two different libraries.\n");
    }
    if (str_overflow) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: string destination too small ---\n"
            "Declare the destination string with an explicit size large enough for the\n"
            "combined result, e.g. (set string 64 dest~ \"Hello\") before string_cat.\n");
    }
    if (preproc) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: preprocessor/include issue ---\n"
            "Macro/intrinsic headers go at the TOP (before main). Library function\n"
            "headers go at the END of the file, after main's (funcend).\n");
    }
    if (bad_call) {
        sb_add(&hints,
            "\n--- DIAGNOSIS: wrong call syntax ---\n"
            "Use (args :func !) for calls. Never use call).\n");
    }

    if (sb_len(&hints) == 0) {
        sb_free(&hints);
        return NULL;
    }
    out = strdup(sb_cstr(&hints));
    sb_free(&hints);
    return out;
}

/* Copy one 0-based source line out of `text` (NULL when it does not exist). */
static char *text_line_at(const char *text, int lineno)
{
    const char *p = text, *e;
    size_t n;
    char *r;
    int i = 0;

    if (!text || lineno < 0)
        return NULL;
    while (i < lineno) {
        e = strchr(p, '\n');
        if (!e)
            return NULL;
        p = e + 1;
        i++;
    }
    e = strchr(p, '\n');
    n = e ? (size_t)(e - p) : strlen(p);
    while (n > 0 && (p[n - 1] == '\r' || p[n - 1] == '\n'))
        n--;
    r = malloc(n + 1);
    if (!r)
        return NULL;
    memcpy(r, p, n);
    r[n] = '\0';
    return r;
}

/*
 * Format the errors together with one line of source context around each.
 * A model can fix "line 42: undefined symbol" much more reliably when it
 * also sees the actual line, especially when the same text occurs often.
 */
static char *format_errors_with_context(const LspDiagVec *v,
                                        const char *code, const char *label,
                                        size_t max_errors)
{
    SB b;
    size_t i, shown = 0;
    int total = diag_error_count(v);
    char *out;

    sb_init(&b);
    sb_printf(&b, "%s (%d):\n", label, total);
    for (i = 0; i < v->len; i++) {
        int ln, d;
        if (v->items[i].severity != 1)
            continue;
        if (shown >= max_errors) {
            sb_printf(&b, "  ... (%d more error%s; they will be shown after "
                          "these are fixed)\n",
                      total - (int)shown, total - (int)shown == 1 ? "" : "s");
            break;
        }
        ln = diag_effective_line(&v->items[i]);
        sb_printf(&b, "  line %d [%s]: %s\n", ln + 1,
                  v->items[i].source ? v->items[i].source : "lsp",
                  v->items[i].message ? v->items[i].message : "");
        for (d = -1; d <= 1; d++) {
            char *src = text_line_at(code, ln + d);
            if (!src)
                continue;
            if (d == 0)
                sb_printf(&b, "      > %5d | %s\n", ln + d + 1, src);
            else
                sb_printf(&b, "        %5d | %s\n", ln + d + 1, src);
            free(src);
        }
        shown++;
    }
    out = strdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

/* A warning/hint that explains where a line-less compiler error comes from. */
static int is_location_warning(const LspDiag *d)
{
    const char *m;

    if (!d || d->severity == 1)
        return 0;
    m = d->message;
    return diag_msg_has(m, "unknown variable") ||
           diag_msg_has(m, "undefined") ||
           diag_msg_has(m, "without the '~' suffix") ||
           diag_msg_has(m, "out of range") ||
           diag_msg_has(m, "already defined");
}

/* Two diagnostics carry the same message at the same effective source line. */
static int diag_same_location(const LspDiag *a, const LspDiag *b)
{
    return diag_effective_line(a) == diag_effective_line(b) &&
           strcmp(a->message ? a->message : "",
                  b->message ? b->message : "") == 0;
}

/*
 * Compiler diagnostics sometimes lose the line number (e.g. a bad macro
 * argument produces "ERROR: macro variable type mismatch"), which leaves the
 * model looking at line 1. The static LSP pass usually still knows the real
 * line and reports it as a warning ("unknown variable 'y~'"). Show those
 * warnings/hints with source context, skipping any line that an error already
 * covers so the output stays short and non-redundant.
 */
static char *format_location_warnings(const LspDiagVec *v, const char *code,
                                      size_t max_items)
{
    SB b;
    size_t i, k, shown = 0;
    int total = 0;
    int errlines[256];
    int nerrlines = 0;
    char *out;

    if (!v || v->len == 0)
        return NULL;

    for (i = 0; i < v->len; i++) {
        if (v->items[i].severity == 1 && nerrlines < 256)
            errlines[nerrlines++] = diag_effective_line(&v->items[i]);
    }
    for (i = 0; i < v->len; i++) {
        const LspDiag *d = &v->items[i];
        int j, dup = 0;

        if (!is_location_warning(d))
            continue;
        for (j = 0; j < nerrlines; j++) {
            if (errlines[j] == diag_effective_line(d)) {
                dup = 1;
                break;
            }
        }
        for (k = 0; !dup && k < i; k++) {
            if (is_location_warning(&v->items[k]) &&
                diag_same_location(&v->items[k], d))
                dup = 1;
        }
        if (!dup)
            total++;
    }
    if (total == 0)
        return NULL;

    sb_init(&b);
    sb_printf(&b, "Related warnings/hints that locate the problem (%d):\n",
              total);
    for (i = 0; i < v->len; i++) {
        const LspDiag *d = &v->items[i];
        int ln, j, dup = 0;

        if (!is_location_warning(d))
            continue;
        ln = diag_effective_line(d);
        for (j = 0; j < nerrlines; j++) {
            if (errlines[j] == ln) {
                dup = 1;
                break;
            }
        }
        for (k = 0; !dup && k < i; k++) {
            if (is_location_warning(&v->items[k]) &&
                diag_same_location(&v->items[k], d))
                dup = 1;
        }
        if (dup)
            continue;
        if (shown >= max_items) {
            sb_printf(&b, "  ... (%d more)\n", total - (int)shown);
            break;
        }
        sb_printf(&b, "  line %d: %s\n", ln + 1,
                  d->message ? d->message : "");
        for (j = -1; j <= 1; j++) {
            char *src = text_line_at(code, ln + j);
            if (!src)
                continue;
            if (j == 0)
                sb_printf(&b, "      > %5d | %s\n", ln + j + 1, src);
            else
                sb_printf(&b, "        %5d | %s\n", ln + j + 1, src);
            free(src);
        }
        shown++;
    }
    out = strdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

/* Run exactly one LSP check on `code` via a fresh temporary document. */
static int check_code_once(LspClient *lsp, const char *cwd, const char *code,
                           LspDiagVec *diags)
{
    char checkpath[131072];
    char uri[262144];
    char *diskcode;
    int ck;

    snprintf(checkpath, sizeof(checkpath),
             "%s/.brackets-check-%d-%lu.l1com", cwd, (int)getpid(),
             ++g_check_seq);
    snprintf(uri, sizeof(uri), "file://%s", checkpath);
    write_file(checkpath, code);
    diskcode = read_file_part(checkpath, -1, 1);
    ck = lsp_check(lsp, uri, checkpath, diskcode ? diskcode : code, diags);
    free(diskcode);
    unlink(checkpath);
    return ck;
}

/*
 * Save `code` to path `name.l1com`, check with the LSP. If errors are found,
 * iterate: present the *current* code and diagnostics to the LLM and ask for
 * a complete corrected program. The loop stops when the code is clean, when
 * the user aborts it, or when it detects that it is not converging (same
 * errors, identical answer, or no improvement). On failure the best attempt
 * (fewest errors) is kept, not simply the last one.
 */
static int is_l1com_file(const char *p)
{
    size_t n = p ? strlen(p) : 0;
    return (n >= 6 && strcmp(p + n - 6, ".l1com") == 0);
}

/*
 * After the model writes a .l1com via the write_file tool, verify the saved
 * file with l1vm-lsp. Returns a heap-allocated one-line (or few-line)
 * summary, or NULL when there is nothing to check.
 */
static char *lsp_summary_for_write(LspClient *lsp, const char *path)
{
    char *exp;
    FILE *f;
    long sz;
    char *buf, *summary;
    LspDiagVec diags = {0};
    char checkpath[131072];
    char uri[262144];
    SB b;
    int ck;
    size_t i;
    int nerr = 0;

    if (!lsp || !path || !is_l1com_file(path))
        return NULL;
    exp = tool_expand_path(path);
    if (!exp)
        return NULL;
    f = fopen(exp, "rb");
    if (!f) {
        free(exp);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > (1024L * 1024L)) {
        fclose(f);
        free(exp);
        return NULL;
    }
    buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        free(exp);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        free(exp);
        return NULL;
    }
    fclose(f);
    buf[sz] = '\0';

    sb_init(&b);
    {
        char cwd[4096];
        if (!getcwd(cwd, sizeof(cwd)))
            strcpy(cwd, ".");
        snprintf(checkpath, sizeof(checkpath),
                 "%s/.brackets-check-%d-%lu.l1com", cwd, (int)getpid(),
                 ++g_check_seq);
    }
    snprintf(uri, sizeof(uri), "file://%s", checkpath);
    write_file(checkpath, buf);
    ck = lsp_check(lsp, uri, checkpath, buf, &diags);
    unlink(checkpath);

    if (ck != 0) {
        char *sanity = static_sanity_hints(buf);
        sb_add(&b, "LSP check: FAILED (l1vm-lsp not available or timed out)");
        if (sanity) {
            sb_add(&b, "\nStatic sanity checks (no LSP, but these issues look wrong):\n");
            sb_add(&b, sanity);
            free(sanity);
        }
    } else {
        for (i = 0; i < diags.len; i++)
            if (diags.items[i].severity == 1)
                nerr++;
        if (nerr == 0) {
            sb_printf(&b, "LSP check: OK (%zu diagnostic%s, no errors)",
                      diags.len, diags.len == 1 ? "" : "s");
        } else {
            char *ctx = format_errors_with_context(&diags, buf, "LSP errors",
                                                  8);
            char *wtext = format_location_warnings(&diags, buf, 8);
            char *hint = build_repair_hint(&diags);
            char *sanity = static_sanity_hints(buf);
            sb_printf(&b, "LSP check: %d error%s. Fix the listed lines with "
                          "edit_file (or write_file) before continuing:\n%s%s%s",
                      nerr, nerr == 1 ? "" : "s", ctx ? ctx : "",
                      wtext ? wtext : "", hint ? hint : "");
            if (sanity) {
                sb_add(&b, "Static sanity checks:\n");
                sb_add(&b, sanity);
                free(sanity);
            }
            free(ctx);
            free(wtext);
            free(hint);
        }
    }
    free(buf);
    free(exp);
    lsp_diagvec_free(&diags);
    summary = strdup(sb_cstr(&b));
    sb_free(&b);
    return summary;
}

/* ask the user whether to continue the auto-fix loop. Returns 1 to
 * continue, 0 to abort. Non-interactive sessions are never interrupted. */
static int ask_continue(void)
{
    return input_confirm("Continue? [y/N] ", 1);
}

/* Keep the conversation in sync with the version on disk: after a correction
 * run the latest code - not the first answer - is what the user refers to. */
static void hist_record_program(Hist *hist, const char *filename,
                                const char *code, int clean)
{
    SB s;
    size_t n = code ? strlen(code) : 0;
    int need_nl = (n == 0 || code[n - 1] != '\n');

    sb_init(&s);
    sb_printf(&s,
              "Automatic correction: the %s version of %s is now:\n"
              "```l1com\n%s%s```",
              clean ? "verified" : "current (still not error-free)",
              filename, code ? code : "", need_nl ? "\n" : "");
    hist_push(hist, "assistant", sb_cstr(&s));
    sb_free(&s);
}

/* Replace `code` with the best attempt kept by the correction loop. */
static void take_best_code(char **code, char **best_code)
{
    if (*best_code) {
        free(*code);
        *code = *best_code;
        *best_code = NULL;
    }
}

/* check + auto-correct a program. Returns 0 when the saved file is clean,
 * 1 when it was saved but still has errors (max_iters reached),
 * 2 when the LSP could not verify it, -2 when the user aborted the
 * auto-fix loop (the file is NOT saved), -1 on early check failure. On every
 * return >= -1 the caller owns *final_code; *final_diags (if len > 0)
 * describes the last state.
 *
 * `max_iters` > 0 bounds the check/fix iterations and asks "Continue?" after
 * each failed iteration (the /lsp behaviour); `max_iters` <= 0 loops
 * repeatedly until the code is clean, prompting nothing and aborting
 * immediately on Ctrl+C (the /loop command). */
static int code_workflow(LspClient *lsp, Hist *hist, LlmProvider *prov,
                         const char *filename,
                         const char *initial_code, int max_iters,
                         char **final_code, LspDiagVec *final_diags)
{
    char *code = initial_code ? strdup(initial_code) : NULL;
    char *best_code = NULL;
    char **seen_sigs = NULL;
    size_t seen_len = 0, seen_cap = 0;
    int best_errors = -1;
    int prev_errors = -1;
    int stall = 0, no_code_replies = 0, same_code_replies = 0;
    int max_stalls = fix_stall_limit();
    char cwd[4096];
    int iter, ret = 0;

    if (!code)
        code = strdup("");
    getcwd(cwd, sizeof(cwd));

    *final_code = NULL;
    *final_diags = (LspDiagVec){0};

    /* no language server available (start/restart failed): never crash on a
     * NULL client. Save the code unverified and let the caller report it. */
    if (!lsp) {
        *final_code = code;
        write_file(filename, code);
        return 2;
    }

    for (iter = 0; max_iters <= 0 || iter < max_iters; iter++) {
        LspDiagVec diags = {0};
        char *sig = NULL;
        char *dtext = NULL;
        int errors, ck, cycle = 0;
        size_t j;

        printf("\n[checking with l1vm-lsp...]\n");
        fflush(stdout);
        ck = check_code_once(lsp, cwd, code, &diags);
        if (ck != 0) {
            fprintf(stderr, "LSP check failed (is l1vm-lsp built/installed?)\n");
            lsp_diagvec_free(&diags);
            take_best_code(&code, &best_code);
            *final_code = code;
            ret = -1;
            goto done;
        }

        errors = diag_error_count(&diags);
        if (errors == 0) {
            char *d = format_diags(&diags, "no errors, diagnostics", 0);
            printf("%s", d);
            free(d);
            lsp_diagvec_free(&diags);
            write_file(filename, code);
            *final_code = code;
            hist_record_program(hist, filename, code, 1);
            ret = 0;
            goto done;
        }

        sig = diag_error_signature(&diags);

        /* Have we seen exactly this error set before? */
        for (j = 0; j < seen_len; j++) {
            if (strcmp(seen_sigs[j], sig) == 0) {
                cycle = 1;
                break;
            }
        }

        /* Remember the attempt with the fewest errors. On failure this is
         * what gets saved, so a bad last rewrite cannot throw away earlier
         * progress. */
        if (best_errors < 0 || errors < best_errors) {
            best_errors = errors;
            free(best_code);
            best_code = strdup(code);
            stall = 0;
        } else {
            stall++;
        }

        if (seen_len == seen_cap) {
            size_t nc = seen_cap ? seen_cap * 2 : 8;
            char **ns = realloc(seen_sigs, nc * sizeof(*ns));
            if (ns) {
                seen_sigs = ns;
                seen_cap = nc;
            }
        }
        if (seen_len < seen_cap) {
            seen_sigs[seen_len++] = sig;
        } else {
            free(sig);
        }
        sig = NULL;

        if (stall >= max_stalls) {
            printf("\n[fix] no progress for %d attempts (still %d error%s); "
                   "stopping to avoid an endless loop.\n",
                   stall, errors, errors == 1 ? "" : "s");
            lsp_diagvec_free(&diags);
            break;
        }

        /* report errors and ask the model to correct */
        dtext = format_errors_with_context(&diags, code, "LSP errors",
                                           FIX_MAX_CONTEXT_ERRORS);
        if (max_iters > 0)
            printf("Found errors; asking the model to fix (iteration %d/%d)...\n",
                   iter + 1, max_iters);
        else
            printf("Found errors; asking the model to fix (iteration %d, "
                   "unlimited loop; Ctrl+C to stop)...\n", iter + 1);
        printf("%s", dtext);

        {
            SB fix;
            size_t nl = strlen(code);
            int need_nl = (nl == 0 || code[nl - 1] != '\n');

            sb_init(&fix);
            sb_printf(&fix,
                "The Brackets program below is the CURRENT version of %s. "
                "l1vm-lsp reports %d error%s. Fix the program and output the "
                "COMPLETE corrected .l1com program as a single fenced block "
                "```l1com ... ```.\n"
                "\n"
                "Current program (authoritative; this supersedes every earlier "
                "version in this conversation):\n"
                "```l1com\n%s%s```\n"
                "\n"
                "%s",
                filename, errors, errors == 1 ? "" : "s",
                code, need_nl ? "\n" : "", dtext);

            {
                char *wtext = format_location_warnings(&diags, code, 8);
                if (wtext) {
                    printf("%s", wtext);
                    sb_add(&fix, wtext);
                    free(wtext);
                }
            }

            if (iter > 0) {
                sb_printf(&fix,
                    "\nProgress: the previous attempt had %d error%s, the "
                    "current version has %d. Best so far: %d.\n",
                    prev_errors < 0 ? 0 : prev_errors,
                    prev_errors == 1 ? "" : "s", errors, best_errors);
                if (errors > prev_errors && prev_errors >= 0)
                    sb_add(&fix,
                        "The last attempt made things worse. Revert the part "
                        "that introduced the new errors instead of piling more "
                        "changes on top.\n");
                else if (errors >= prev_errors && prev_errors >= 0)
                    sb_add(&fix,
                        "The last attempt did not fix anything. Do not repeat "
                        "the same change; rethink the cause from the source "
                        "lines shown above.\n");
            }
            if (cycle)
                sb_add(&fix,
                    "WARNING: this exact set of errors already occurred in an "
                    "earlier attempt. You are cycling. Try a different fix "
                    "strategy rather than reproducing the previous program.\n");
            if (stall > 0)
                sb_printf(&fix,
                    "WARNING: %d attempt%s in a row did not reduce the number "
                    "of errors. Make the smallest possible correction to the "
                    "lines shown above.\n",
                    stall, stall == 1 ? "" : "s");
            if (same_code_replies > 0)
                sb_add(&fix,
                    "Your previous answer was byte-identical to the current "
                    "program, so it changed nothing. You MUST actually change "
                    "the code this time.\n");

            /* Diagnostic-specific guidance: turn "undefined label 'foo'" into
             * an actionable rule and list the functions that really exist. */
            {
                char *hint = build_repair_hint(&diags);
                if (hint) {
                    sb_add(&fix, hint);
                    free(hint);
                }
            }
            {
                char *sanity = static_sanity_hints(code);
                if (sanity) {
                    sb_add(&fix,
                        "\n--- STATIC SANITY CHECKS (high-confidence issues) ---\n");
                    sb_add(&fix, sanity);
                    free(sanity);
                }
            }

            sb_printf(&fix,
                "\nRules for the fix:\n"
                "- Keep the parts that already work; change only what is needed.\n"
                "- Fix every listed error and do not introduce new ones.\n"
                "- Keep the same filename comment and the same program structure.\n"
                "- The corrected program MUST differ from the current version.\n"
                "- Use only variables (no bare constants) in expressions/calls.\n"
                "- Use '!)' for calls (never call)), and '(x~ :print_s !)' style.\n"
                "- Comments '//' must be on their own line (never trailing, never inside strings).\n"
                "- Output only the complete corrected program in one ```l1com "
                "block.\n");

            hist_push(hist, "user", sb_cstr(&fix));
            sb_free(&fix);
        }
        free(dtext);
        dtext = NULL;

        {
            char *reply = NULL;
            long tin = -1, tout = -1;
            char *cerr = NULL;
            int mrc;

            printf("[asking model to fix...]\n");
            fflush(stdout);
            mrc = llm_text(hist, prov, NULL, &reply, &tin, &tout, &cerr);
            /* The per-round prompt carries the complete current code, so it
             * must not stay in the conversation and go stale. */
            hist_pop(hist);
            if (mrc == 0 && reply) {
                char fixedname[256];
                char *newcode = extract_code(reply, fixedname,
                                             sizeof(fixedname));
                print_token_usage(tin, tout);
                if (newcode) {
                    if (strcmp(newcode, code) == 0) {
                        same_code_replies++;
                        no_code_replies = 0;
                        free(newcode);
                        printf("[fix] the model returned the unchanged program; "
                               "not counting it as a fix.\n");
                    } else {
                        free(code);
                        code = newcode;
                        same_code_replies = 0;
                        no_code_replies = 0;
                    }
                } else {
                    no_code_replies++;
                    same_code_replies = 0;
                    printf("[fix] the reply did not contain a complete ```l1com "
                           "code block.\n");
                }
            } else {
                no_code_replies++;
                if (mrc != 0 && cerr)
                    fprintf(stderr, "[model] %s\n", cerr);
            }
            free(cerr);
            free(reply);
        }
        lsp_diagvec_free(&diags);
        prev_errors = errors;

        if (same_code_replies >= MAX_SAME_CODE_REPLIES) {
            printf("\n[fix] the model returned an identical program twice; "
                   "stopping to avoid an endless loop.\n");
            break;
        }
        if (no_code_replies >= MAX_NO_CODE_REPLIES) {
            printf("\n[fix] the model produced no code twice; stopping to "
                   "avoid an endless loop.\n");
            break;
        }

        if (max_iters > 0) {
            if (!ask_continue()) {
                printf("\nAuto-fix aborted by user; %s was NOT saved.\n", filename);
                take_best_code(&code, &best_code);
                *final_code = code;   /* caller still owns the last code */
                ret = -2;
                goto done;
            }
        } else if (g_intr_request) {
            /* /loop mode: a Ctrl+C stops the loop without asking */
            printf("\nAuto-fix aborted by user; %s was NOT saved.\n", filename);
            take_best_code(&code, &best_code);
            *final_code = code;   /* caller still owns the last code */
            ret = -2;
            goto done;
        }
    }

    /* Stopped because of the iteration limit or a stall. Check the latest
     * code first: the last fix may have made it clean even though the loop
     * ended before checking it. Only fall back to the best earlier attempt
     * when it really has fewer errors. Save that version and report its
     * diagnostics. */
    {
        LspDiagVec diags = {0};
        int ck;
        int nerr = 0;

        ck = check_code_once(lsp, cwd, code, &diags);
        if (ck == 0) {
            nerr = diag_error_count(&diags);
            if (best_code && best_errors >= 0 && nerr > best_errors) {
                lsp_diagvec_free(&diags);
                memset(&diags, 0, sizeof(diags));
                take_best_code(&code, &best_code);
                ck = check_code_once(lsp, cwd, code, &diags);
            }
        } else if (best_code) {
            lsp_diagvec_free(&diags);
            memset(&diags, 0, sizeof(diags));
            take_best_code(&code, &best_code);
            ck = check_code_once(lsp, cwd, code, &diags);
        }

        write_file(filename, code);
        *final_code = code;
        *final_diags = diags;
        if (ck != 0) {
            fprintf(stderr, "\n[WARNING] LSP check failed on the final "
                            "attempt; %s was saved without verification.\n",
                    filename);
            ret = 2;
        } else {
            nerr = diag_error_count(&diags);
            hist_record_program(hist, filename, code, nerr == 0);
            ret = nerr > 0 ? 1 : 0;
        }
    }

done:
    free(best_code);
    {
        size_t j;
        for (j = 0; j < seen_len; j++)
            free(seen_sigs[j]);
    }
    free(seen_sigs);
    return ret;
}

/* ================== code diff display ================== */

/* Count the lines (newlines + optional final unterminated line) in `s`. */
static long line_count(const char *s)
{
    long n = 0;
    if (!s || !*s)
        return 0;
    for (; *s; s++)
        if (*s == '\n')
            n++;
    if (s[-1] != '\n')
        n++;
    return n;
}

/* Number width needed to right-align `n` (>= 1). */
static int num_width(long n)
{
    int w = 1;
    while (n >= 10) {
        n /= 10;
        w++;
    }
    return w;
}

/* Print a NUL-terminated string as a numbered listing, one line at a time
 * with a "+" added marker, like opencode shows a newly created file. */
static void print_added_numbered(const char *content, int width)
{
    long ln = 0;
    const char *q = content ? content : "";
    while (*q) {
        const char *nl = strchr(q, '\n');
        size_t n = nl ? (size_t)(nl - q) : strlen(q);
        ln++;
        printf("%*ld +%.*s\n", width, ln, (int)n, q);
        if (!nl)
            break;
        q = nl + 1;
    }
}

/* Parse a unified diff hunk header "  @@ -old[,cnt] +new[,cnt] @@" and set
 * the old/new start line numbers. Returns 0 on success, -1 otherwise. */
static int parse_hunk_header(const char *s, long *o_start, long *n_start)
{
    long o = 0, n = 0;
    const char *p = s;
    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, "@@ -", 4) != 0)
        return -1;
    p += 4;
    if (*p < '0' || *p > '9')
        return -1;
    o = 0;
    while (*p >= '0' && *p <= '9') o = o * 10 + (*p++ - '0');
    if (*p == ',') {
        p++;
        while (*p >= '0' && *p <= '9') p++;
    }
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != '+')
        return -1;
    p++;
    if (*p < '0' || *p > '9')
        return -1;
    n = 0;
    while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
    *o_start = o;
    *n_start = n;
    return 0;
}

/* Show a generated/changed file in the shell with line numbers and "+"/"-"
 * marks, like opencode does. When old_content is NULL the file is new/created
 * and every line is shown as added ("+"). Otherwise a unified diff (removed
 * lines "-", added lines "+") is produced with diff(1). Never crashes: on any
 * temp-file or diff(1) failure it falls back to printing the new content as
 * added. */
static void print_file_diff(const char *path, const char *old_content,
                            const char *new_content)
{
    char new_f[64] = "/tmp/brackets-new-XXXXXX";
    int fd;
    FILE *f;
    char cmd[4096];
    char *out = NULL;
    char *p;
    int width;

    if (!new_content || !*new_content)
        return;

    /* number width so all line numbers right-align */
    width = num_width(line_count(new_content));
    if (old_content && line_count(old_content) > width)
        width = num_width(line_count(old_content));
    if (width < 5)
        width = 5;

    /* new file: nothing to compare against, show everything as added */
    if (!old_content) {
        printf("--- %s\n", path);
        printf("+++ %s\n", path);
        print_added_numbered(new_content, width);
        return;
    }

    fd = mkstemp(new_f);
    if (fd < 0)
        goto fallback;
    f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(new_f);
        goto fallback;
    }
    fputs(new_content, f);
    fclose(f);

    {
        char old_f[64] = "/tmp/brackets-old-XXXXXX";
        fd = mkstemp(old_f);
        if (fd < 0) {
            unlink(new_f);
            goto fallback;
        }
        f = fdopen(fd, "w");
        if (!f) {
            close(fd);
            unlink(old_f);
            unlink(new_f);
            goto fallback;
        }
        fputs(old_content, f);
        fclose(f);

        snprintf(cmd, sizeof(cmd), "diff -u \"%s\" \"%s\"", old_f, new_f);
        run_cmd_capture(cmd, &out);

        printf("--- %s\n", path);
        printf("+++ %s\n", path);

        if (out && *out) {
            /* walk the diff body line by line and add line numbers:
             * skip the two temp-file header lines first, then track the
             * old/new line numbers via the @@ hunk headers */
            long oln = 0, nln = 0;
            p = out;
            {
                int skipped = 0;
                while (skipped < 2 && *p) {
                    char *nl = strchr(p, '\n');
                    if (!nl)
                        break;
                    p = nl + 1;
                    skipped++;
                }
            }
            while (*p) {
                char *nl = strchr(p, '\n');
                size_t len = nl ? (size_t)(nl - p) : strlen(p);
                if (parse_hunk_header(p, &oln, &nln) == 0 ||
                    strncmp(p, "@@ ", 3) == 0) {
                    printf("%*s %.*s\n", width, "", (int)len, p);
                } else if (p[0] == '-') {
                    printf("%*ld -%.*s\n", width, oln, (int)(len - 1), p + 1);
                    oln++;
                } else if (p[0] == '+') {
                    printf("%*ld +%.*s\n", width, nln, (int)(len - 1), p + 1);
                    nln++;
                } else if (p[0] == '\\') {
                    /* "no newline at end of file" marker */
                    printf("%*s %.*s\n", width, "", (int)len, p);
                } else {
                    /* context line: keep the leading space of the diff */
                    printf("%*ld %.*s\n", width, nln, (int)len, p);
                    oln++;
                    nln++;
                }
                if (!nl)
                    break;
                p = nl + 1;
            }
            free(out);
        } else {
            /* diff(1) missing or failed: show the new content as added */
            free(out);
            print_added_numbered(new_content, width);
        }
        unlink(new_f);
        unlink(old_f);
        return;
    }

fallback:
    /* could not diff: show the new content as added lines */
    if (strlen(new_f) > 0 && access(new_f, R_OK) == 0)
        unlink(new_f);
    {
        int w = num_width(line_count(new_content));
        if (w < 5)
            w = 5;
        printf("--- %s\n", path);
        printf("+++ %s\n", path);
        print_added_numbered(new_content, w);
    }
}

/* ================== agentic tool use ================== */

#define MAX_TOOL_ITERS 8

static int tool_calls_emitted(const JVal *r)
{
    const JVal *choices, *msg, *tc;
    if (!r)
        return 0;
    choices = j_get(r, "choices");
    if (!choices || j_len(choices) == 0)
        return 0;
    msg = j_at(choices, 0);
    if (!msg)
        return 0;
    msg = j_get(msg, "message");
    if (!msg)
        return 0;
    tc = j_get(msg, "tool_calls");
    return (tc && j_is(tc, J_ARR) && j_len(tc) > 0) ? 1 : 0;
}

/* Canonical name+arguments text of all tool calls in a reply, used to detect
 * a model that keeps issuing exactly the same request instead of making
 * progress. */
static char *tool_calls_fingerprint(const JVal *r)
{
    const JVal *choices = j_get(r, "choices");
    const JVal *msg = (choices && j_len(choices) > 0) ? j_at(choices, 0) : NULL;
    const JVal *tc = msg ? j_get(j_get(msg, "message"), "tool_calls") : NULL;
    SB b;
    size_t i;
    char *out;

    if (!tc || !j_is(tc, J_ARR))
        return NULL;
    sb_init(&b);
    for (i = 0; i < j_len(tc); i++) {
        const JVal *call = j_at(tc, i);
        const JVal *fn = call ? j_get(call, "function") : NULL;
        const char *name = fn ? j_str(j_get(fn, "name")) : NULL;
        const char *args = fn ? j_str(j_get(fn, "arguments")) : NULL;
        sb_printf(&b, "%s|%s\n", name ? name : "", args ? args : "");
    }
    out = strdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

/*
 * Process a list of tool_calls from the model: run each tool, keep the
 * assistant's function-call message in the conversation, and append one
 * "tool" result message per call. Returns 0 if at least one call was handled.
 */
static int handle_tool_calls(Hist *hist, const JVal *r, LspClient *lsp,
                             char **last_code, char *last_name,
                             size_t last_name_sz, int content_echoed)
{
    const JVal *choices = j_get(r, "choices");
    const JVal *msg = (choices && j_len(choices) > 0)
                          ? j_at(choices, 0) : NULL;
    const JVal *msgv = msg ? j_get(msg, "message") : NULL;
    const JVal *tc = msgv ? j_get(msgv, "tool_calls") : NULL;
    const char *c = msgv ? j_str(j_get(msgv, "content")) : NULL;
    size_t i;
    int count = 0;

    if (!tc || !j_is(tc, J_ARR))
        return 0;

    /* keep the assistant's natural-language text (often explains the plan);
     * with streaming it was already printed while it arrived */
    if (c && *c) {
        if (!content_echoed)
            printf("%s\n", c);
        hist_push(hist, "assistant", c);
    }

    for (i = 0; i < j_len(tc); i++) {
        const JVal *call = j_at(tc, i);
        const JVal *fn, *fnv, *argv;
        const char *name, *args;
        char *result = NULL;
        char *lspnote = NULL;

        fn = call ? j_get(call, "function") : NULL;
        fnv = fn ? j_get(fn, "name") : NULL;
        argv = fn ? j_get(fn, "arguments") : NULL;
        name = fnv ? j_str(fnv) : NULL;
        args = argv ? j_str(argv) : NULL;

        if (name) {
            int is_fwrite = (strcmp(name, "write_file") == 0 ||
                             strcmp(name, "edit_file") == 0);
            char *old_content = NULL;
            char *path = NULL;   /* expanded path of the file being written */

            /* For write_file / edit_file, capture the old file content before
             * the tool runs so the change can be shown as a diff. */
            if (is_fwrite && args) {
                JVal *aj = j_parse(args);
                const JVal *pv = aj ? j_get(aj, "path") : NULL;
                const char *pp = pv ? j_str(pv) : NULL;
                char *exp = pp ? tool_expand_path(pp) : NULL;
                if (exp) {
                    path = exp;
                    old_content = read_file(path);
                }
                if (aj)
                    j_free(aj);
            }

            tool_run(name, args, &result);
            if (!result)
                result = strdup("tool execution produced no result");

            /* after a successful write/edit, show the code change with
             * "+"/"-" marks in the shell, like opencode does */
            if (is_fwrite && path && result &&
                strncmp(result, "ok:", 3) == 0) {
                char *new_content = read_file(path);
                if (new_content) {
                    print_file_diff(path, old_content, new_content);
                    free(new_content);
                }
            }
            free(old_content);

            /* a request to the internet is visible: show the status line.
             * The line is built from the URL and the redirect target, both
             * chosen by the model/server, so it is sanitized before it goes
             * to the terminal. */
            if (result && strcmp(name ? name : "", "web_fetch") == 0) {
                const char *nl = strchr(result, '\n');
                int l = nl ? (int)(nl - result) : (int)strlen(result);
                char *line;
                if (l > 160)
                    l = 160;
                line = malloc((size_t)l + 1);
                if (line) {
                    tool_sanitize_display(line, (size_t)l + 1, result);
                    printf("[fetch] %s\n", line);
                    free(line);
                    fflush(stdout);
                }
            }

            /* verify a freshly written .l1com file with l1vm-lsp and keep it
             * as the "last code" so that /lsp and /code work on it */
            if (lsp && path && strstr(path, ".l1com") &&
                result && strncmp(result, "ok:", 3) == 0) {
                char *fc = read_file(path);
                if (fc) {
                    free(*last_code);
                    *last_code = fc;
                    snprintf(last_name, last_name_sz, "%s", path);
                }
                lspnote = lsp_summary_for_write(lsp, path);
            }
            free(path);
        }
        {
            SB t;
            sb_init(&t);
            if (name) {
                sb_printf(&t, "Tool result for %s(%s):\n%s",
                          name, args ? args : "{}",
                          result ? result : "(no result)");
            } else {
                sb_add(&t, "Tool call had no function name");
            }
            if (lspnote) {
                sb_printf(&t, "\n%s", lspnote);
                printf("%s\n", lspnote);
                fflush(stdout);
                free(lspnote);
            }
            sb_add(&t, "\n");
            /* Inject as a user turn: portable across servers (no strict
             * ordering of an OpenAI "tool" role or tool_call_id needed). */
            hist_push(hist, "user", sb_cstr(&t));
            sb_free(&t);
        }
        free(result);
        count++;
    }
    return count > 0 ? 0 : -1;
}

/*
 * Extract any Brackets program from a final text reply, save it, check it
 * with the LSP and auto-correct it. Preserves the newest code + its name.
 */
static void process_code_reply(const char *text, LspClient *lsp, Hist *hist,
                               LlmProvider *prov,
                               char **last_code, char *last_name,
                               size_t last_name_sz)
{
    char fname[256] = "";
    char *code = extract_code(text, fname, sizeof(fname));
    if (!code)
        return;
    if (fname[0] == '\0')
        snprintf(fname, sizeof(fname), "program-%lu.l1com",
                 (unsigned long)hist->len);
    else if (strstr(fname, ".l1com") == NULL) {
        size_t fl = strlen(fname);
        if (fl + 7 < sizeof(fname))
            snprintf(fname + fl, sizeof(fname) - fl, ".l1com");
    }
    free(*last_code);
    *last_code = NULL;
    if (last_name[0])
        last_name[0] = '\0';

    printf("\n--- code artifact detected (%s) ---\n", fname);
    print_file_diff(fname, NULL, code);
    {
        char *final = NULL;
        LspDiagVec diags = {0};
        int maxfix = fix_max_iters();
        int rc = code_workflow(lsp, hist, prov, fname, code,
                               maxfix, &final, &diags);
        if (final) {
            *last_code = strdup(final);
            free(final);
            snprintf(last_name, last_name_sz, "%s", fname);
        }
        if (rc == 0) {
            printf("saved %s (LSP check OK)\n", fname);
        } else if (rc == 1) {
            size_t i;
            int nerr = 0;
            for (i = 0; i < diags.len; i++)
                if (diags.items[i].severity == 1)
                    nerr++;
            fprintf(stderr,
                    "\n========================================================\n"
                    "WARNING: %s was SAVED but still contains %d error(s).\n"
                    "The automatic correction stopped; the best attempt "
                    "(fewest errors) was kept.\n",
                    fname, nerr);
            if (diags.len > 0) {
                char *d = format_diags(&diags, "remaining errors", 1);
                fprintf(stderr, "%s", d);
                free(d);
            }
            fprintf(stderr,
                    "========================================================\n");
        } else if (rc == 2) {
            fprintf(stderr,
                    "\n[WARNING] %s was saved but could not be verified by "
                    "the LSP; build it with /build to check for errors.\n",
                    fname);
        }
        lsp_diagvec_free(&diags);
    }
    free(code);
}

/* ================== slash commands ================== */

static int run_build(const char *progname)
{
    char cmd[131072];
    char *out = NULL;
    char *home = getenv("HOME");
    snprintf(cmd, sizeof(cmd), "%s/l1vm/bin/l1vm-build.sh %s >build.txt 2>&1",
             home ? home : "", progname);
    printf("[building %s...]\n", progname);
    fflush(stdout);
    run_cmd_capture(cmd, &out);
    printf("\n----- build output -----\n");
    if (out) {
        printf("%s", out);
        free(out);
    }
    printf("------------------------\n");
    {
        char *bt = read_file("build.txt");
        if (bt) {
            if (strstr(bt, "error") || strstr(bt, "Error") ||
                strstr(bt, "failed") || strstr(bt, "failed!")) {
                free(bt);
                return -1;
            }
            free(bt);
        }
    }
    return 0;
}

static int run_program(const char *progname)
{
    char cmd[131072];
    char *home = getenv("HOME");
    snprintf(cmd, sizeof(cmd), "%s/l1vm/bin/l1vm %s; echo; echo \"[exit:] $?\"",
             home ? home : "", progname);
    printf("[running %s...]\n", progname);
    fflush(stdout);
    system(cmd);
    return 0;
}

static void print_help(void)
{
    printf(
        "\n"
        "brackets-llm - opencode-like Brackets (L1VM) environment\n"
        "\n"
        "  Just type a request. The model can use tools (read_file,\n"
        "  write_file, edit_file, list_files, web_fetch) to create and\n"
        "  modify files and to read web pages on its own, like opencode.\n"
        "  Brackets code in the answer is checked with l1vm-lsp and\n"
        "  auto-corrected before it is saved to disk.\n"
        "\n"
        "Commands:\n"
        "  /read <file> [limit=N, offset=M]\n"
        "                 show file contents (optional line range)\n"
        "  /write <file> [limit=N, offset=M]\n"
        "                 write the last generated code (or a line range) to <file>\n"
        "  /list            list files in the working directory\n"
        "  /lsp             re-run the LSP on the last code; any errors are\n"
        "                  sent to the model to fix (auto-correct loop)\n"
        "  /loop            check + auto-fix the last code repeatedly until\n"
        "                  all errors are fixed (unlimited; Ctrl+C stops)\n"
        "  /build <name>    build <name.l1com> with l1vm-build.sh\n"
        "  /run <name>      run <name> with l1vm\n"
        "  /code            re-extract/re-check the last code block\n"
        "  /save <name> [limit=N, offset=M]\n"
        "                 save the last code block (or a line range) to <name>.l1com\n"
        "  /compact         summarize + collapse old messages in the context\n"
        "  /status          show the backend config and the server's models\n"
        "  /backend [name]  show or switch the backend (openai, llamacpp,\n"
        "                  auto)\n"
        "  /new             reset the conversation\n"
        "  /help            this help\n"
        "  /quit            exit\n"
        "\n"
        "The model backend is any OpenAI-compatible server (Ollama, vLLM,\n"
        "LM Studio, llama-server, a local opencode server). Configure it with\n"
        "BRACKETS_LLM_BASE_URL, BRACKETS_LLM_MODEL, BRACKETS_LLM_API_KEY,\n"
        "BRACKETS_LLM_TEMPERATURE, BRACKETS_LLM_TOP_P, BRACKETS_LLM_MAX_TOKENS\n"
        "and BRACKETS_LLM_STREAM=1; see section 4 of README.txt.\n"
        "\n"
        "When the model (or /read, /write, /save) wants to access a path\n"
        "OUTSIDE the current directory, you are asked for permission first.\n"
        "\n"
        "When the model uses web_fetch, you are asked before every download;\n"
        "answer y to allow it, anything else refuses it. Set\n"
        "BRACKETS_LLM_NET_CONFIRM=0 to switch the question off.\n"
        "\n");
}

/* Print the effective backend configuration and ask the server for its
 * model ids - the quickest way to find out whether base_url/model match. */
static void print_backend_status(LlmProvider *prov)
{
    const LlmConfig *c = prov->cfg;
    char *models;

    printf("backend   : %s\n", prov->name);
    printf("base_url  : %s\n", c->base_url);
    printf("endpoint  : %s\n", prov->endpoint);
    printf("model     : %s\n", c->model);
    printf("api_key   : %s\n", c->api_key[0] ? "(set)" : "(none)");
    printf("temperature: %.2f%s\n", c->temperature,
           c->temperature < 0 ? " (server default)" : "");
    printf("top_p     : %.2f%s\n", c->top_p,
           c->top_p < 0 ? " (server default)" : "");
    printf("max_tokens: %s\n", c->max_tokens > 0 ? "set" : "(server default)");
    printf("stream    : %s\n", c->stream ? "yes (SSE)" : "no");
    fflush(stdout);

    printf("models    :\n");
    models = llm_provider_list_models(prov);
    if (models) {
        fputs(models, stdout);
        free(models);
    } else {
        printf("  (the server did not answer)\n");
    }
    fflush(stdout);
}

/* ================== interrupt (Ctrl+C) support ================== */

/* Ctrl+C: request a graceful abort of whatever is running (model call, LSP
 * check, tool call). Blocking calls get EINTR, notice the flag and unwind
 * normally (all heap state stays consistent); the REPL then prints
 * "(interrupted)", restarts the LSP and continues. We never siglongjmp from
 * a signal handler: jumping out of a malloc/realloc would corrupt glibc's
 * heap ("double free or corruption"). */
static void sigint_handler(int sig)
{
    (void)sig;
    g_intr_request = 1;
}

/* Restart the LSP after an interrupt: an aborted LSP exchange can leave the
 * server out of sync, so a fresh child process is the safe state. */
static void lsp_restart(LspClient **lsp, const char *lsp_path,
                        const char *l1com_path, const char *include_dir)
{
    if (*lsp) {
        lsp_stop(*lsp);
        *lsp = NULL;
    }
    *lsp = lsp_start(lsp_path, 1, l1com_path, include_dir);
    if (!*lsp)
        fprintf(stderr, "warning: could not restart l1vm-lsp (%s); code "
                        "checking disabled.\n", lsp_path);
}

/* Remove leftover .brackets-check-*.l1com temp files from an interrupted
 * LSP check. */
static void cleanup_check_files(void)
{
    DIR *d = opendir(".");
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, ".brackets-check-", 16) == 0 &&
            strstr(e->d_name, ".l1com") != NULL)
            unlink(e->d_name);
    }
    closedir(d);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char *volatile lsp_path = cfg_lsp_path();
    const char *volatile l1com_path = cfg_l1com_path();
    const char *volatile sysprompt_path = cfg_system_prompt_path();
    LlmConfig llmcfg;
    LlmProvider *prov;
    char *perr = NULL;
    char *sysprompt = read_file(sysprompt_path);
    char *last_code = NULL;
    char last_name[256] = "";
    Hist hist = {0};
    LspClient *lsp;
    char line[65536];
    int running = 1;

    if (!sysprompt) {
        fprintf(stderr, "brackets-llm: cannot read system prompt: %s\n",
                sysprompt_path);
        return 1;
    }

    /* one provider for the whole session: the prompt hand-over no longer
     * knows which model executor is behind it */
    cfg_llm(&llmcfg);
    prov = llm_provider_create(&llmcfg, cfg_backend(), &perr);
    if (!prov) {
        fprintf(stderr, "brackets-llm: %s\n",
                perr ? perr : "no usable model backend");
        fprintf(stderr, "  set BRACKETS_LLM_BASE_URL (e.g. "
                "http://localhost:11434/v1) and BRACKETS_LLM_MODEL\n");
        free(perr);
        free(sysprompt);
        return 1;
    }
    free(perr);

    hist_push(&hist, "system", sysprompt);
    printf("brackets-llm v%s\n", BRACKETS_LLM_VERSION);
    printf("  backend : %s\n", prov->name);
    printf("  server  : %s\n", prov->endpoint);
    printf("  model   : %s\n", llmcfg.model);
    if (llmcfg.stream)
        printf("  stream  : yes (SSE deltas printed while generating)\n");
    printf("  lsp     : %s\n", lsp_path);
    printf("  prompt  : %s (%zu bytes)\n\n", sysprompt_path, strlen(sysprompt));

    lsp = lsp_start(lsp_path, 1, l1com_path, cfg_include_dir());
    if (!lsp) {
        fprintf(stderr, "warning: could not start l1vm-lsp (%s); code "
                "checking disabled.\n"
                "(is it built/installed? point L1VM_LSP at it, or rebuild "
                "from ~/develop/l1vm/l1vm-lsp)\n",
                lsp_path);
        lsp = NULL;
    }

    print_help();

    /* Ctrl+C never kills the app: it aborts whatever is running and jumps
     * back to the "You> " prompt. Installed with no SA_RESTART so blocking
     * calls are interruptible. */
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = sigint_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGINT, &sa, NULL);
    }

    /* A Ctrl+C is delivered to the whole foreground process group, so a
     * child (l1vm-lsp) may be killed by it. Writing the next LSP message to
     * that child's pipe would then raise SIGPIPE and silently terminate the
     * program (the "kicked back to your shell" symptom). Writes to pipes and
     * sockets must instead fail with EPIPE so the error paths underneath
     * (lsp_restart etc.) can recover. */
    signal(SIGPIPE, SIG_IGN);

    while (running) {
        if (g_intr_request) {
            /* an operation was aborted by Ctrl+C: the flag was set, the
             * blocking calls returned early and unwound normally */
            g_intr_request = 0;
            printf("\n(interrupted)\n");
            lsp_restart(&lsp, lsp_path, l1com_path, cfg_include_dir());
            cleanup_check_files();
            continue;   /* back to the "You> " prompt */
        }
        {
            char youprom[128];
            char *ln;
            int tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
            if (tty)
                /* \001/\002 wrap the invisible escape so readline counts
                 * the prompt width correctly; the trailing color (no reset)
                 * also colors everything the user types */
                snprintf(youprom, sizeof(youprom),
                         "\n\001" COLOR_USER "\002You> ");
            else
                snprintf(youprom, sizeof(youprom), "\nYou> ");
            g_intr_request = 0;   /* a stray signal between operations must
                                   * not abort the next model call */
            ln = input_line(youprom);
            if (tty)
                printf(COLOR_RESET);   /* back to plain for Assistant> */
            if (!ln) {
                /* readline returns NULL only on EOF (Ctrl+D). A Ctrl+C at
                 * the prompt is consumed by readline itself, and during any
                 * blocking I/O our handler sets g_intr_request so the loop
                 * above reprompts. Never exit on a signal: even if a
                 * readline/stdio build fails to report the interrupt through
                 * g_intr_request, an EINTR-driven NULL is not end of input
                 * (stdin is not at EOF), so keep the program running. */
                if (g_intr_request || (errno == EINTR && !feof(stdin))) {
                    errno = 0;   /* a stale EINTR must not trap a later
                                  * genuine Ctrl+D (EOF) into re-prompting */
                    clearerr(stdin);
                    continue;   /* Ctrl+C during the prompt read: the top of
                                 * the loop sees g_intr_request and prints
                                 * "(interrupted)" if a signal was involved */
                }
                break;          /* EOF (Ctrl+D or closed pipe) */
            }
            /* A Ctrl+C while the prompt was being edited is consumed by the
             * line editor itself; readline re-raises it into our handler, so
             * g_intr_request is set even though nothing was running. Clear it
             * here, otherwise the very next message the user submits would be
             * silently discarded as "(interrupted)". */
            g_intr_request = 0;
            snprintf(line, sizeof(line), "%s", ln);
            free(ln);
        }

        if (line[0] == '\0')
            continue;

        /* slash commands */
        if (line[0] == '/') {
            if (strncmp(line, "/quit", 5) == 0 ||
                strncmp(line, "/exit", 5) == 0) {
                running = 0;
                break;
            } else if (strncmp(line, "/help", 5) == 0) {
                print_help();
                continue;
            } else if (strncmp(line, "/new", 4) == 0) {
                hist_free(&hist);
                hist_push(&hist, "system", sysprompt);
                free(last_code);
                last_code = NULL;
                last_name[0] = '\0';
                printf("new session started.\n");
                continue;
            } else if (strncmp(line, "/list", 5) == 0) {
                DIR *d = opendir(".");
                struct dirent *e;
                if (d) {
                    while ((e = readdir(d)) != NULL)
                        printf("  %s\n", e->d_name);
                    closedir(d);
                }
                continue;
            } else if (strncmp(line, "/read ", 6) == 0) {
                {
                    char path[1024];
                    long limit, offset;
                    parse_read_spec(line + 6, path, sizeof(path), &limit, &offset);
                    if (!tool_path_inside_cwd(path)) {
                        if (!tool_ask_permission(path)) {
                            printf("denied: %s is outside the current "
                                   "directory.\n", path);
                            continue;
                        }
                    }
                    {
                        char *f = read_file_part(path, limit, offset);
                        if (f) {
                            if (limit >= 0)
                                printf("----- %s (lines %ld-%ld) -----\n%s\n",
                                       path, offset, offset + limit - 1, f);
                            else
                                printf("----- %s -----\n%s\n", path, f);
                            free(f);
                        } else {
                            printf("cannot read: %s\n", path);
                        }
                    }
                }
                continue;
            } else if (strncmp(line, "/write ", 7) == 0) {
                if (!last_code) {
                    printf("no code to write yet.\n");
                    continue;
                }
                {
                    char path[1024];
                    long limit, offset;
                    char *part = NULL;
                    parse_read_spec(line + 6, path, sizeof(path),
                                    &limit, &offset);
                    if (!tool_path_inside_cwd(path)) {
                        if (!tool_ask_permission(path)) {
                            printf("denied: %s is outside the current "
                                   "directory.\n", path);
                            continue;
                        }
                    }
                    if (limit >= 0 || offset > 1)
                        part = slice_lines(last_code, limit, offset);
                    if (write_file(path, part ? part : last_code) == 0) {
                        if (part)
                            printf("wrote %s (lines %ld-%ld)\n",
                                   path, offset, offset + limit - 1);
                        else
                            printf("wrote %s\n", path);
                        if (lsp && strstr(path, ".l1com")) {
                            char *note = lsp_summary_for_write(lsp, path);
                            if (note) {
                                if (strstr(note, "LSP check: OK") == NULL)
                                    printf("WARNING: %s has syntax errors (saved anyway):\n%s\n",
                                           path, note);
                                else
                                    printf("%s\n", note);
                                free(note);
                            }
                        }
                    } else {
                        printf("write failed.\n");
                    }
                    free(part);
                }
                continue;
            } else if (strncmp(line, "/save ", 6) == 0) {
                if (!last_code) {
                    printf("no code to save yet.\n");
                    continue;
                }
                {
                    char fname[131072];
                    char path[1024];
                    long limit, offset;
                    char *part = NULL;
                    parse_read_spec(line + 6, path, sizeof(path),
                                    &limit, &offset);
                    snprintf(fname, sizeof(fname), "%s.l1com", path);
                    if (!tool_path_inside_cwd(path)) {
                        if (!tool_ask_permission(path)) {
                            printf("denied: %s is outside the current "
                                   "directory.\n", path);
                            continue;
                        }
                    }
                    if (limit >= 0 || offset > 1)
                        part = slice_lines(last_code, limit, offset);
                    if (write_file(fname, part ? part : last_code) == 0) {
                        if (part)
                            printf("saved %s (lines %ld-%ld)\n",
                                   fname, offset, offset + limit - 1);
                        else
                            printf("saved %s\n", fname);
                        if (lsp) {
                            char *note = lsp_summary_for_write(lsp, fname);
                            if (note) {
                                if (strstr(note, "LSP check: OK") == NULL)
                                    printf("WARNING: %s has syntax errors (saved anyway):\n%s\n",
                                           fname, note);
                                else
                                    printf("%s\n", note);
                                free(note);
                            }
                        }
                    } else {
                        printf("save failed.\n");
                    }
                    free(part);
                }
                continue;
            } else if (strcmp(line, "/lsp") == 0 || strncmp(line, "/lsp ", 5) == 0) {
                if (!lsp) {
                    printf("l1vm-lsp is not available (code checking "
                           "disabled).\n");
                    continue;
                }
                if (!last_code) {
                    printf("no code to check yet.\n");
                    continue;
                }
                {
                    char fname[256];
                    char *final = NULL;
                    LspDiagVec diags = {0};
                    int maxfix = fix_max_iters();
                    int rc;
                    if (last_name[0])
                        snprintf(fname, sizeof(fname), "%s", last_name);
                    else
                        snprintf(fname, sizeof(fname), "program-%lu.l1com",
                                 (unsigned long)hist.len);
                    rc = code_workflow(lsp, &hist, prov, fname,
                                       last_code, maxfix, &final, &diags);
                    if (final) {
                        free(last_code);
                        last_code = strdup(final);
                        free(final);
                        snprintf(last_name, sizeof(last_name), "%s", fname);
                    }
                    if (rc == 0) {
                        printf("saved %s (LSP check OK)\n", fname);
                    } else if (rc == 1) {
                        size_t i;
                        int nerr = 0;
                        for (i = 0; i < diags.len; i++)
                            if (diags.items[i].severity == 1)
                                nerr++;
                        fprintf(stderr,
                                "WARNING: %s still contains %d error(s). "
                                "The best attempt was kept.\n",
                                fname, nerr);
                        if (diags.len > 0) {
                            char *d = format_diags(&diags, "remaining errors", 1);
                            fprintf(stderr, "%s", d);
                            free(d);
                        }
                    } else if (rc == 2) {
                        fprintf(stderr,
                                "[WARNING] %s could not be verified by the "
                                "LSP; build it with /build to check for "
                                "errors.\n",
                                fname);
                    }
                    lsp_diagvec_free(&diags);
                }
                continue;
            } else if (strcmp(line, "/loop") == 0 || strncmp(line, "/loop ", 6) == 0) {
                /* same as /lsp but unlimited: check + auto-fix again and
                 * again until the LSP reports no errors (or Ctrl+C aborts) */
                if (!lsp) {
                    printf("l1vm-lsp is not available (code checking "
                           "disabled).\n");
                    continue;
                }
                if (!last_code) {
                    printf("no code to check yet.\n");
                    continue;
                }
                {
                    char fname[256];
                    char *final = NULL;
                    LspDiagVec diags = {0};
                    int rc;
                    if (last_name[0])
                        snprintf(fname, sizeof(fname), "%s", last_name);
                    else
                        snprintf(fname, sizeof(fname), "program-%lu.l1com",
                                 (unsigned long)hist.len);
                    rc = code_workflow(lsp, &hist, prov, fname,
                                       last_code, -1, &final, &diags);
                    if (final) {
                        free(last_code);
                        last_code = strdup(final);
                        free(final);
                        snprintf(last_name, sizeof(last_name), "%s", fname);
                    }
                    if (rc == 0) {
                        printf("saved %s (LSP check OK)\n", fname);
                    } else if (rc == 1) {
                        size_t i;
                        int nerr = 0;
                        for (i = 0; i < diags.len; i++)
                            if (diags.items[i].severity == 1)
                                nerr++;
                        fprintf(stderr,
                                "/loop stopped: %s still contains %d error(s). "
                                "The best attempt was kept.\n",
                                fname, nerr);
                        if (diags.len > 0) {
                            char *d = format_diags(&diags, "remaining errors", 1);
                            fprintf(stderr, "%s", d);
                            free(d);
                        }
                    } else if (rc == -1) {
                        fprintf(stderr, "/loop aborted (LSP check failed).\n");
                    }
                    lsp_diagvec_free(&diags);
                }
                continue;
            } else if (strncmp(line, "/build ", 7) == 0) {
                run_build(line + 7);
                continue;
            } else if (strncmp(line, "/run ", 5) == 0) {
                run_program(line + 5);
                continue;
            } else if (strncmp(line, "/code", 5) == 0) {
                if (last_code) {
                    printf("----- last code -----\n%s\n", last_code);
                } else {
                    printf("no code yet.\n");
                }
                continue;
            } else if (strncmp(line, "/compact", 8) == 0) {
                compact_history(&hist, prov);
                continue;
            } else if (strcmp(line, "/status") == 0 ||
                       strncmp(line, "/status ", 8) == 0) {
                print_backend_status(prov);
                continue;
            } else if (strcmp(line, "/backend") == 0 ||
                       strncmp(line, "/backend ", 9) == 0) {
                const char *arg = line + 8;
                while (*arg == ' ')
                    arg++;
                if (!*arg) {
                    printf("backend: %s (%s)\n", prov->name, prov->endpoint);
                    printf("use /backend openai|llamacpp|auto to switch.\n");
                    continue;
                }
                {
                    char *cerr = NULL;
                    LlmProvider *np = llm_provider_create(&llmcfg, arg, &cerr);
                    if (!np) {
                        printf("%s\n", cerr ? cerr : "cannot switch backend");
                        free(cerr);
                        continue;
                    }
                    free(cerr);
                    llm_provider_free(prov);
                    prov = np;
                    printf("backend switched to: %s (%s)\n", prov->name,
                           prov->endpoint);
                }
                continue;
            } else {
                printf("unknown command: %s (try /help)\n", line);
                continue;
            }
        }

        /* ordinary chat message */
        hist_push(&hist, "user", line);

        printf("Assistant> ");
        fflush(stdout);
        {
            char *tools = tools_definitions_json();
            char *prev_tool_sig = NULL;
            int repeated_tool_rounds = 0;
            int iter;

            for (iter = 0; iter <= MAX_TOOL_ITERS; iter++) {
                char *reply = NULL;
                long tin = -1, tout = -1;
                char *cerr = NULL;
                Echo echo = {0};
                int rc;
                if (g_intr_request)
                    break;   /* Ctrl+C during a tool call */
                rc = llm_call(&hist, prov, tools, &echo, &reply,
                              &tin, &tout, &cerr);
                if (echo.printed)
                    printf("\n");   /* close the streamed line */
                print_token_usage(tin, tout);
                if (g_intr_request) {
                    free(reply);
                    free(cerr);
                    break;   /* Ctrl+C during the model call */
                }
                if (rc != 0 || !reply) {
                    fprintf(stderr, "<error: %s>\n",
                            cerr ? cerr : "the model backend failed");
                    if (!cerr)
                        fprintf(stderr, "  (%s: %s - is it running?)\n",
                                prov->name, prov->endpoint);
                    free(cerr);
                    break;
                }
                free(cerr);
                {
                    JVal *r = j_parse(reply);
                    if (r && tool_calls_emitted(r)) {
                        char *sig = tool_calls_fingerprint(r);
                        int repeated = (sig && prev_tool_sig &&
                                        strcmp(sig, prev_tool_sig) == 0);
                        if (repeated)
                            repeated_tool_rounds++;
                        else
                            repeated_tool_rounds = 0;
                        free(prev_tool_sig);
                        prev_tool_sig = sig;
                        if (repeated_tool_rounds >= 2) {
                            printf("\n[tool] the model repeated exactly the "
                                   "same tool request %d times; stopping to "
                                   "avoid a loop.\n",
                                   repeated_tool_rounds + 1);
                            hist_push(&hist, "user",
                                "Automatic stop: you sent exactly the same "
                                "tool request several times in a row. Running "
                                "it again cannot change anything. Explain the "
                                "remaining LSP errors and make a different, "
                                "targeted change instead.");
                            j_free(r);
                            free(reply);
                            break;
                        }
                        if (iter >= MAX_TOOL_ITERS) {
                            printf("(tool call limit reached, giving up)\n");
                            j_free(r);
                            free(reply);
                            break;
                        }
                        printf("[tool] ");
                        fflush(stdout);
                        if (handle_tool_calls(&hist, r, lsp, &last_code,
                                              last_name, sizeof(last_name),
                                              echo.printed) == 0) {
                            if (repeated_tool_rounds == 1)
                                hist_push(&hist, "user",
                                    "WARNING: that tool call was exactly the "
                                    "same as the previous round. Repeating it "
                                    "will not fix the Brackets errors. Change "
                                    "the code itself, or stop and explain what "
                                    "is blocking you.");
                            j_free(r);
                            free(reply);
                            continue;   /* loop: run the model again */
                        }
                        j_free(r);
                        free(reply);
                        break;
                    }
                    {
                        const JVal *c;
                        const char *text;
                        c = r ? j_get(j_at(j_get(r, "choices"), 0),
                                      "message") : NULL;
                        text = c ? j_str(j_get(c, "content")) : NULL;
                        if (text && *text) {
                            /* with streaming the deltas were already printed
                             * as they arrived (and the line was closed above) */
                            if (!echo.printed)
                                printf("%s\n", text);
                            hist_push(&hist, "assistant", text);
                            process_code_reply(text, lsp, &hist, prov,
                                               &last_code, last_name,
                                               sizeof(last_name));
                        }
                        j_free(r);
                    }
                    free(reply);
                    break;
                }
            }
            free(prev_tool_sig);
            free(tools);
        }
    }

    hist_free(&hist);
    llm_provider_free(prov);
    free(last_code);
    free(sysprompt);
    input_shutdown();
    if (lsp)
        lsp_stop(lsp);
    return 0;
}
