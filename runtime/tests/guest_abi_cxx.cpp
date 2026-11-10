#include <uc2rt/guest.h>
#include <cstdio>
/* M2 runtime is C++: definitions must get C linkage from the header's declarations. */
void uc2_unimpl(GuestContext *, uint32_t, const char *) { std::puts("unimpl"); }
uint8_t *uc2_mem;
