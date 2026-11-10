/* Shared by the native (-m32) and lifted (64-bit) difftest runners: the
 * fixed guest layout, the case/result file formats, the initial memory
 * pattern, and a driver that runs each case in a forked child.
 *
 * Case file (little-endian):
 *   "UC2DTC02", u32 ncases, then per case:
 *   u32 regs[8] (EAX ECX EDX EBX ESP EBP ESI EDI), u32 eflags, u8 fx[512]
 *   (FXSAVE image), u32 fs_base (0: FS untouched), u32 code_len,
 *   u8 code[code_len], u32 nmem, then nmem x (u32 addr, u32 len,
 *   u8 bytes[len]) written over the data/stack pattern.
 * Result file:
 *   "UC2DTR01", u32 ncases, then per case:
 *   u32 status (DT_OK, DT_SIGNAL+signo, DT_EXIT+code), u32 regs[8],
 *   u32 eflags, u8 fx[512], u32 ndiff, then ndiff x (u32 addr, u32 before,
 *   u32 after): every aligned dword of the data and stack pages whose final
 *   value differs from its initial one (pattern + overrides), in address
 *   order. Fields after status are zero (ndiff 0) unless status == DT_OK. */
#ifndef UC2_DIFFTEST_H
#define UC2_DIFFTEST_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define DT_DATA 0x00100000u
#define DT_STACK 0x00200000u
#define DT_CODE 0x00300000u
#define DT_PAGE 0x10000u

#define DT_OK 0u
#define DT_SIGNAL 0x100u
#define DT_EXIT 0x200u
#define DT_TIMEOUT_S 10

typedef struct {
  uint32_t regs[8];
  uint32_t eflags;
  uint8_t fx[512];
} dt_cpu;

typedef struct {
  uint32_t addr, len;
  uint8_t *bytes;
} dt_mem;

typedef struct {
  dt_cpu cpu;
  uint32_t fs_base;
  uint32_t code_len;
  uint8_t *code;
  uint32_t nmem;
  dt_mem *mem;
} dt_case;

typedef struct {
  uint32_t addr, before, after;
} dt_diff;

#define DT_MAX_DIFFS (2u * DT_PAGE / 4u)

typedef struct {
  uint32_t status;
  dt_cpu cpu;
  uint32_t ndiff;
  dt_diff diffs[DT_MAX_DIFFS];
} dt_result;

/* Initial contents of the data and stack pages, kept by the child to diff
 * against after the run. */
typedef struct {
  uint8_t data[DT_PAGE];
  uint8_t stack[DT_PAGE];
} dt_snapshot;

static inline void dt_die(const char *what) {
  perror(what);
  exit(2);
}

static inline void dt_read(FILE *f, void *p, size_t n) {
  if (n && fread(p, 1, n, f) != n) {
    fprintf(stderr, "difftest: truncated case file\n");
    exit(2);
  }
}

static inline uint32_t dt_read32(FILE *f) {
  uint8_t b[4];
  dt_read(f, b, 4);
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline void *dt_alloc(size_t n) {
  void *p = malloc(n ? n : 1);
  if (!p) dt_die("malloc");
  return p;
}

static inline void dt_write(FILE *f, const void *p, size_t n) {
  if (n && fwrite(p, 1, n, f) != n) dt_die("write results");
}

static inline void dt_write32(FILE *f, uint32_t v) {
  uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
  dt_write(f, b, 4);
}

static inline void dt_read_cpu(FILE *f, dt_cpu *c) {
  for (int i = 0; i < 8; i++) c->regs[i] = dt_read32(f);
  c->eflags = dt_read32(f);
  dt_read(f, c->fx, 512);
}

static inline dt_case *dt_read_cases(const char *path, uint32_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) dt_die(path);
  char magic[8];
  dt_read(f, magic, 8);
  if (memcmp(magic, "UC2DTC02", 8) != 0) {
    fprintf(stderr, "difftest: bad case file magic\n");
    exit(2);
  }
  *n = dt_read32(f);
  dt_case *cs = dt_alloc(sizeof(dt_case) * *n);
  for (uint32_t k = 0; k < *n; k++) {
    dt_case *c = &cs[k];
    dt_read_cpu(f, &c->cpu);
    c->fs_base = dt_read32(f);
    c->code_len = dt_read32(f);
    c->code = dt_alloc(c->code_len);
    dt_read(f, c->code, c->code_len);
    c->nmem = dt_read32(f);
    c->mem = dt_alloc(sizeof(dt_mem) * c->nmem);
    for (uint32_t m = 0; m < c->nmem; m++) {
      c->mem[m].addr = dt_read32(f);
      c->mem[m].len = dt_read32(f);
      c->mem[m].bytes = dt_alloc(c->mem[m].len);
      dt_read(f, c->mem[m].bytes, c->mem[m].len);
    }
  }
  fclose(f);
  return cs;
}

/* Deterministic initial contents of the data and stack pages. */
static inline uint8_t dt_pattern(uint32_t page, uint32_t off) {
  uint32_t x = (page ^ off) * 0x9E3779B1u;
  return (uint8_t)(x >> 24);
}

/* Fills data/stack (host pointers to the guest pages) with the pattern,
 * applies the case's memory overrides, copies the code to `code`, and
 * records the initial pages in `snap`. The case writer guarantees every
 * override lies within data or stack. */
static inline void dt_setup_memory(uint8_t *data, uint8_t *stack, uint8_t *code, const dt_case *c,
                                   dt_snapshot *snap) {
  for (uint32_t i = 0; i < DT_PAGE; i++) {
    data[i] = dt_pattern(DT_DATA, i);
    stack[i] = dt_pattern(DT_STACK, i);
  }
  for (uint32_t m = 0; m < c->nmem; m++) {
    const dt_mem *mm = &c->mem[m];
    uint8_t *dst = mm->addr >= DT_STACK ? stack + (mm->addr - DT_STACK) : data + (mm->addr - DT_DATA);
    memcpy(dst, mm->bytes, mm->len);
  }
  memcpy(code, c->code, c->code_len);
  memcpy(snap->data, data, DT_PAGE);
  memcpy(snap->stack, stack, DT_PAGE);
}

static inline void dt_diff_page(dt_result *r, uint32_t base, const uint8_t *now, const uint8_t *init) {
  for (uint32_t off = 0; off < DT_PAGE; off += 4) {
    if (memcmp(now + off, init + off, 4) == 0) continue;
    dt_diff *d = &r->diffs[r->ndiff++];
    d->addr = base + off;
    memcpy(&d->before, init + off, 4);
    memcpy(&d->after, now + off, 4);
  }
}

/* Records every changed dword of the data and stack pages in r->diffs. */
static inline void dt_record_diffs(dt_result *r, const uint8_t *data, const uint8_t *stack,
                                   const dt_snapshot *snap) {
  r->ndiff = 0;
  dt_diff_page(r, DT_DATA, data, snap->data);
  dt_diff_page(r, DT_STACK, stack, snap->stack);
}

/* Runs one case in the child; fills r->cpu (status is set by the driver). */
typedef void (*dt_run_fn)(const dt_case *c, uint32_t index, dt_result *r);

/* main() of both runners: argv[1] = case file, argv[2] = result file. Each
 * case runs in a forked child (so a crash or hang affects only that case)
 * that writes its result into a shared mapping. The child never dumps
 * core: expected crashes must not flood the system's core dump store. */
static inline int dt_main(int argc, char **argv, dt_run_fn run) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s CASES RESULTS\n", argv[0]);
    return 2;
  }
  uint32_t n;
  dt_case *cs = dt_read_cases(argv[1], &n);
  dt_result *shared = mmap(NULL, sizeof(dt_result), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared == MAP_FAILED) dt_die("mmap result");
  FILE *out = fopen(argv[2], "wb");
  if (!out) dt_die(argv[2]);
  dt_write(out, "UC2DTR01", 8);
  dt_write32(out, n);
  for (uint32_t k = 0; k < n; k++) {
    /* Only the header: the diff array is bounded by ndiff. */
    memset(shared, 0, offsetof(dt_result, diffs));
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) dt_die("fork");
    if (pid == 0) {
      struct rlimit no_core = {0, 0};
      if (setrlimit(RLIMIT_CORE, &no_core) != 0) dt_die("setrlimit");
      if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) dt_die("prctl");
      alarm(DT_TIMEOUT_S);
      run(&cs[k], k, shared);
      _exit(0);
    }
    int st;
    if (waitpid(pid, &st, 0) != pid) dt_die("waitpid");
    uint32_t status = WIFSIGNALED(st) ? DT_SIGNAL + (uint32_t)WTERMSIG(st)
                      : WEXITSTATUS(st) ? DT_EXIT + (uint32_t)WEXITSTATUS(st)
                                        : DT_OK;
    if (status != DT_OK) memset(shared, 0, offsetof(dt_result, diffs));
    dt_write32(out, status);
    for (int i = 0; i < 8; i++) dt_write32(out, shared->cpu.regs[i]);
    dt_write32(out, shared->cpu.eflags);
    dt_write(out, shared->cpu.fx, 512);
    dt_write32(out, shared->ndiff);
    for (uint32_t d = 0; d < shared->ndiff; d++) {
      dt_write32(out, shared->diffs[d].addr);
      dt_write32(out, shared->diffs[d].before);
      dt_write32(out, shared->diffs[d].after);
    }
  }
  if (fclose(out) != 0) dt_die("close results");
  return 0;
}

#endif
