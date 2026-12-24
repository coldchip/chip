/*
	Arithmetic helpers and the math syscalls, in their own file so that
	only programs using them link libm.
*/

#include <math.h>
#include "runtime.h"

double chip_rt_fmod(double a, double b) {
	return fmod(a, b);
}

/* same result as x86-64 cvttsd2si: truncate toward zero, NaN and out of range give INT64_MIN */
int64_t chip_rt_f2i(double value) {
	if(value >= -9223372036854775808.0 && value < 9223372036854775808.0) {
		return (int64_t)value;
	}
	return INT64_MIN;
}

static void result_float(slot_t *args, double value) {
	args[0].f      = value;
	args[0].is_ref = 0;
}

void chip_sys_sqrt(slot_t *args, slot_t *top)  { result_float(args, sqrt(args[0].f)); }
void chip_sys_sin(slot_t *args, slot_t *top)   { result_float(args, sin(args[0].f)); }
void chip_sys_cos(slot_t *args, slot_t *top)   { result_float(args, cos(args[0].f)); }
void chip_sys_atan2(slot_t *args, slot_t *top) { result_float(args, atan2(args[0].f, args[1].f)); }
void chip_sys_exp(slot_t *args, slot_t *top)   { result_float(args, exp(args[0].f)); }
void chip_sys_log(slot_t *args, slot_t *top)   { result_float(args, log(args[0].f)); }
void chip_sys_pow(slot_t *args, slot_t *top)   { result_float(args, pow(args[0].f, args[1].f)); }
void chip_sys_floor(slot_t *args, slot_t *top) { result_float(args, floor(args[0].f)); }
