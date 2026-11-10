// Placeholder guest hooks: every one reports its name and exits. Later tasks
// replace them with real implementations. Compiled with -fvisibility=default
// (see CMakeLists.txt) so the guest library can resolve them; the C linkage
// comes from the declarations in <uc2rt/guest.h>.
#include <uc2rt/guest.h>

#include "log.h"

uint8_t *uc2_mem = nullptr;

void uc2_call_indirect(GuestContext *, uint32_t) {
  uc2rt::fatal(77, "uc2_call_indirect not implemented yet");
}
void uc2_jump_indirect(GuestContext *, uint32_t) {
  uc2rt::fatal(77, "uc2_jump_indirect not implemented yet");
}
void uc2_kernel_call(GuestContext *, uint32_t) {
  uc2rt::fatal(77, "uc2_kernel_call not implemented yet");
}
void uc2_unimpl(GuestContext *, uint32_t, const char *) {
  uc2rt::fatal(77, "uc2_unimpl not implemented yet");
}
void uc2_privileged(GuestContext *, uint32_t, const char *) {
  uc2rt::fatal(77, "uc2_privileged not implemented yet");
}
void uc2_port_in(GuestContext *, uint32_t, uint16_t, int) {
  uc2rt::fatal(77, "uc2_port_in not implemented yet");
}
void uc2_port_out(GuestContext *, uint32_t, uint16_t, int) {
  uc2rt::fatal(77, "uc2_port_out not implemented yet");
}
void uc2_store_table(GuestContext *, uint32_t, uint32_t, int) {
  uc2rt::fatal(77, "uc2_store_table not implemented yet");
}
void uc2_interrupt(GuestContext *, uint32_t, uint8_t) {
  uc2rt::fatal(77, "uc2_interrupt not implemented yet");
}
void uc2_cpuid(GuestContext *) {
  uc2rt::fatal(77, "uc2_cpuid not implemented yet");
}
uint64_t uc2_rdtsc(GuestContext *) {
  uc2rt::fatal(77, "uc2_rdtsc not implemented yet");
}
void uc2_ret_mismatch(GuestContext *, uint32_t, uint32_t) {
  uc2rt::fatal(77, "uc2_ret_mismatch not implemented yet");
}
void uc2_hle(GuestContext *, uint32_t, const char *) {
  uc2rt::fatal(77, "uc2_hle not implemented yet");
}
void uc2_set_if(GuestContext *, uint32_t, uint32_t) {
  uc2rt::fatal(77, "uc2_set_if not implemented yet");
}
