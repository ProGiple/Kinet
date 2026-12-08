#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*kn_rt_output_fn)(const char* line, void* user_data);

void kn_rt_set_output_sink(kn_rt_output_fn fn, void* user_data);

void kn_rt_print_i64(int64_t value);
void kn_rt_print_f64(double value);
void kn_rt_print_bool(int32_t value);
void kn_rt_print_cstr(const char* value);

int64_t kn_rt_pow_i64(int64_t base, int64_t exp);
int64_t kn_rt_now_nanos(void);
void kn_rt_trap_div0(void);
void kn_rt_trap_stack_overflow(void);

int32_t kn_rt_exec_kbc(const uint8_t* kbc_bytes, size_t kbc_len, const char* entry_name);

#ifdef __cplusplus
}
#endif
