/* Native difftest runner: executes each case's guest code on the real CPU in
 * a 32-bit process. Build: clang -m32 -O1 -no-pie -fno-pic (the trampoline
 * uses absolute addresses). See difftest.h for the file formats.
 *
 * A case with a non-zero fs_base runs with FS loaded from LDT entry 0, a
 * 32-bit data segment of that base (installed with modify_ldt in the
 * case's child). `native32 --probe-ldt` exits 0 iff that is possible. */
#define _GNU_SOURCE
#include "difftest.h"
#include <asm/ldt.h>
#include <errno.h>
#include <sys/syscall.h>

/* Trampoline interface (native32_tramp.S). */
uint32_t uc2dt_in_regs[8], uc2dt_in_eflags;
uint32_t uc2dt_out_regs[8], uc2dt_out_eflags;
uint8_t uc2dt_in_fx[512] __attribute__((aligned(16)));
uint8_t uc2dt_out_fx[512] __attribute__((aligned(16)));
uint32_t uc2dt_code_ptr;
uint16_t uc2dt_in_fs; /* selector loaded into FS for the case; 0: FS untouched */
void uc2dt_enter(void);
void uc2dt_exit(void);

/* Status flags and DF from the case; bit 1 set; never TF/AC/ID. */
#define DT_EFLAGS_IN_MASK 0xCD5u

static void map_fixed(uint32_t addr, int prot) {
  void *want = (void *)(uintptr_t)addr;
  void *p = mmap(want, DT_PAGE, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (p == MAP_FAILED) dt_die("mmap fixed");
  if (p != want) {
    fprintf(stderr, "difftest: mmap at 0x%08x landed at %p\n", addr, p);
    exit(2);
  }
}

/* LDT entry 0 := 32-bit writable data segment at `base`, 4 GiB limit;
 * returns its selector (TI=1, RPL=3), or 0 with errno set. */
static uint16_t install_fs(uint32_t base) {
  struct user_desc d;
  memset(&d, 0, sizeof d);
  d.entry_number = 0;
  d.base_addr = base;
  d.limit = 0xFFFFF;
  d.seg_32bit = 1;
  d.limit_in_pages = 1;
  d.useable = 1;
  if (syscall(SYS_modify_ldt, 1, &d, sizeof d) != 0) return 0;
  return (uint16_t)((0 << 3) | 4 | 3);
}

static void run(const dt_case *c, uint32_t index, dt_result *r) {
  (void)index;
  uint8_t *data = (uint8_t *)(uintptr_t)DT_DATA;
  uint8_t *stack = (uint8_t *)(uintptr_t)DT_STACK;
  uint8_t *code = (uint8_t *)(uintptr_t)DT_CODE;
  if (c->code_len > DT_PAGE - 5) {
    fprintf(stderr, "difftest: code too long\n");
    _exit(3);
  }
  static dt_snapshot snap;
  dt_setup_memory(data, stack, code, c, &snap);
  /* jmp rel32 to the exit stub. */
  uint32_t at = DT_CODE + c->code_len;
  int32_t rel = (int32_t)((uint32_t)(uintptr_t)&uc2dt_exit - (at + 5));
  code[c->code_len] = 0xE9;
  memcpy(code + c->code_len + 1, &rel, 4);
  if (mprotect(code, DT_PAGE, PROT_READ | PROT_EXEC) != 0) dt_die("mprotect code");

  memcpy(uc2dt_in_regs, c->cpu.regs, sizeof uc2dt_in_regs);
  uc2dt_in_eflags = (c->cpu.eflags & DT_EFLAGS_IN_MASK) | 0x2u;
  memcpy(uc2dt_in_fx, c->cpu.fx, 512);
  uc2dt_code_ptr = DT_CODE;
  uc2dt_in_fs = 0;
  if (c->fs_base) {
    uc2dt_in_fs = install_fs(c->fs_base);
    if (!uc2dt_in_fs) {
      perror("difftest: modify_ldt");
      _exit(4);
    }
  }
  uc2dt_enter();

  memcpy(r->cpu.regs, uc2dt_out_regs, sizeof r->cpu.regs);
  r->cpu.eflags = uc2dt_out_eflags;
  memcpy(r->cpu.fx, uc2dt_out_fx, 512);
  dt_record_diffs(r, data, stack, &snap);
}

int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "--probe-ldt") == 0) {
    if (install_fs(DT_DATA)) return 0;
    fprintf(stderr, "modify_ldt: %s\n", strerror(errno));
    return 1;
  }
  map_fixed(DT_DATA, PROT_READ | PROT_WRITE);
  map_fixed(DT_STACK, PROT_READ | PROT_WRITE);
  map_fixed(DT_CODE, PROT_READ | PROT_WRITE);
  return dt_main(argc, argv, run);
}
