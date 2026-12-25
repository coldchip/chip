/*
	Arithmetic helpers, in their own file so that only programs using them
	link libm.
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
