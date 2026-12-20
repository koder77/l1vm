/*
 * linter-bmc.h - shared configuration and result codes for the optional
 * CBMC-style bounded model checking pass of l1vm-linter.
 *
 * This header is included by both linter-main.c and linter-solver.c. It is
 * intentionally C-friendly: plain structs, fixed-size tables and no C++.
 */

#ifndef L1VM_LINTER_BMC_H
#define L1VM_LINTER_BMC_H

#define L1VM_BMC_VC_MAX 4096

/* Verification condition classes. */
enum
{
    LV_VC_DIVERGENCE = 1,
    LV_VC_DEAD_BRANCH,
    LV_VC_DEAD_LOOP,
    LV_VC_ASSERT,
    LV_VC_ASSUME,
    LV_VC_DIV0,
    LV_VC_SHIFT,
    LV_VC_UNWIND,
    LV_VC_BOUNDS,
    LV_VC_ALIGN,
    LV_VC_CONST_WRITE,
    LV_VC_ADDR_OVF,
    LV_VC_STACK,
    LV_VC_PRE,
    LV_VC_POST,
    LV_VC_CONTRACT,
    LV_VC_RACE
};

/* Verification results. */
enum
{
    LV_VC_PASS = 1,
    LV_VC_FAIL = 2,
    LV_VC_UNKNOWN = 3,
    LV_VC_SUPPRESSED = 4
};

struct linter_bmc_cfg
{
    U1 bmc;             /* -bmc: named VCs + unwinding assertions */
    U1 trace;           /* print counterexample traces on FAIL */
    U1 sarif;           /* write <program>.sarif */
    U1 unwind_fatal;    /* treat an exceeded unwinding bound as FAIL */
    S2 unroll;          /* loop bound k (default 8) */
    S2 depth;           /* call graph bound (default 4, reserved) */
    S4 timeout_ms;      /* per-VC Z3 timeout, 0 = none */
    S2 unknown_exit;    /* CI exit code for UNKNOWN VCs, 0 = do not fail */
};

extern struct linter_bmc_cfg linter_bmc_cfg;

extern S8 linter_bmc_vc_total;
extern S8 linter_bmc_vc_pass;
extern S8 linter_bmc_vc_fail;
extern S8 linter_bmc_vc_unknown;

/* Stable rule catalog shared by the interval pass, solver pass and SARIF. */
enum
{
    LINTER_RULE_OTHER = 0,
    LINTER_RULE_UNINIT_READ,
    LINTER_RULE_DEAD_BRANCH,
    LINTER_RULE_UNREACHABLE,
    LINTER_RULE_STRICT_CALL,
    LINTER_RULE_DIV_ZERO,
    LINTER_RULE_BOUNDS,
    LINTER_RULE_DATA_RACE,
    LINTER_RULE_PRECONDITION,
    LINTER_RULE_POSTCONDITION,
    LINTER_RULE_ASSERTION,
    LINTER_RULE_UNWIND,
    LINTER_RULE_SHIFT,
    LINTER_RULE_CONST_WRITE,
    LINTER_RULE_ADDRESS,
    LINTER_RULE_STACK,
    LINTER_RULE_DUP_DECL
};

enum
{
    LV_CONF_HIGH = 1,
    LV_CONF_MEDIUM = 2,
    LV_CONF_LOW = 3
};

enum
{
    LV_REASON_SOLVER = 1,
    LV_REASON_INTERVAL = 2,
    LV_REASON_STRICT = 3,
    LV_REASON_CONTRACT = 4,
    LV_REASON_HEURISTIC = 5,
    LV_REASON_UNMODELLED = 6,
    LV_REASON_STRUCTURAL = 7
};

#define LINTER_RULE_ID_MAX    16
#define LINTER_RULE_NAME_MAX  40
#define LINTER_RULE_DESC_MAX  160
#define LINTER_RULE_TAGS_MAX  64

struct linter_rule
{
    U1 id[LINTER_RULE_ID_MAX];
    U1 name[LINTER_RULE_NAME_MAX];
    U1 description[LINTER_RULE_DESC_MAX];
    U1 tags[LINTER_RULE_TAGS_MAX]; /* raw JSON array, e.g. ["correctness"] */
};

extern const struct linter_rule linter_rules[];
extern const S2 linter_rule_count;

const char *linter_confidence_name (U1 confidence);
const char *linter_reason_name (U1 reason);

/* Plain interval/logic diagnostics captured for the unified finding table. */
#define LINTER_DIAG_MAX 4096
#define LINTER_DIAG_MSG 512
#define LINTER_DIAG_FILE (MAXSTRLEN + 1)

struct linter_diag
{
    U1 msg[LINTER_DIAG_MSG];
    U1 file[LINTER_DIAG_FILE];
    S8 line;
    U1 rule;
    U1 confidence;
    U1 reason;
};

extern struct linter_diag linter_diags[LINTER_DIAG_MAX];
extern S8 linter_diag_count;

void linter_bmc_config_reset (void);

#endif
