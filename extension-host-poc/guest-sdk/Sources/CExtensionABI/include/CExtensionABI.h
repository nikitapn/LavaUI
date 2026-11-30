#include <stdint.h>

__attribute__((import_module("host_v1"), import_name("log")))
int32_t guest_log(const void *bytes, uint32_t length);

__attribute__((import_module("host_v1"), import_name("emit_result")))
int32_t guest_emit(const void *bytes, uint32_t length);

__attribute__((import_module("host_v1"), import_name("read_document")))
int32_t guest_read_document(void *bytes, uint32_t capacity);
