/* A two-function stand-in for a generated game library (uc2-run --info test). */
#include <uc2rt/guest.h>

static void f_00011000(GuestContext *ctx) { (void)ctx; }
static void f_00011010(GuestContext *ctx) { (void)ctx; }

const UC2FuncEntry uc2_func_table[] = {{0x11000u, f_00011000}, {0x11010u, f_00011010}};
const uint32_t uc2_func_count = 2;
const uint32_t uc2_eh_continuations[] = {0};
const uint32_t uc2_eh_continuation_count = 0;
#ifndef FAKE_NO_ABI_SYMBOL
#ifndef FAKE_ABI
#define FAKE_ABI UC2RT_ABI_VERSION
#endif
const uint32_t uc2_game_abi_version = FAKE_ABI;
#endif
