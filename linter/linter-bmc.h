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

/* Plain interval/logic diagnostics captured for SARIF output. */
#define LINTER_DIAG_MAX 4096
#define LINTER_DIAG_MSG 512
#define LINTER_DIAG_FILE (MAXSTRLEN + 1)

struct linter_diag
{
    U1 msg[LINTER_DIAG_MSG];
    U1 file[LINTER_DIAG_FILE];
    S8 line;
};

extern struct linter_diag linter_diags[LINTER_DIAG_MAX];
extern S8 linter_diag_count;

void linter_bmc_config_reset (void);

#endif
