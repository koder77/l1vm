/*
 * jit_stub.c - stands in for the JIT compiler (vm/jit.cpp, needs asmjit)
 *
 * The embedded VM is also built with JIT_COMPILER 1 by the tests, to cover the
 * VM's own code inside "#if JIT_COMPILER" (allocation and cleanup of the
 * JIT_code table). Nothing is compiled: these functions do nothing.
 */
#include "../../../include/global.h"

struct JIT_code;

int jit_compiler (U1 *code, U1 *data, S8 *jumpoffs, S8 *regi, F8 *regd, U1 *sp, U1 *sp_top, U1 *sp_bottom, S8 start, S8 end, struct JIT_code *JIT_code, S8 JIT_code_ind, S8 code_size)
{
	return (1);
}

int run_jit (S8 code, struct JIT_code *JIT_code)
{
	return (1);
}

int free_jit_code (struct JIT_code *JIT_code)
{
	return (0);
}

void get_jit_compiler_type (void)
{
}
