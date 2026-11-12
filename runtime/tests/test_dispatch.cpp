#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <regex>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <uc2rt/uc2fs.h>

#include "repo_root.h"
#include "config.h"
#include "cpu/fpu_guard.h"
#include "cpu/indirect.h"
#include "kernel/dispatch.h"
#include "mem/guest_memory.h"
#include "mem/xbe_loader.h"

namespace fs = std::filesystem;
using namespace uc2rt;
using namespace uc2rt::kernel;

// ---- environment -----------------------------------------------------------

namespace {
mem::PhysAlloc *g_phys = nullptr;
uint32_t g_stack = 0;  // guest VA of a 16 KiB scratch area in the kernel window

void env() {
  static bool done = false;
  if (done) return;
  REQUIRE(mem::init());
  static mem::PhysAlloc phys;
  g_phys = &phys;
  kernel::init(phys);
  uint32_t pa = phys.alloc(0x4000, 0, mem::phys_bytes(), mem::PAGE_SIZE);
  REQUIRE(pa != mem::UNMAPPED);
  g_stack = mem::KERNEL_WINDOW + pa;
  done = true;
}

// A context whose ESP points at a fresh stack of `words` (the first is the
// return address).
GuestContext make_ctx(std::initializer_list<uint32_t> words, uint32_t ecx = 0, uint32_t edx = 0) {
  env();
  GuestContext c;
  std::memset(&c, 0, sizeof c);
  uint32_t esp = g_stack + 0x1000;
  uint32_t i = 0;
  for (uint32_t w : words) M32(esp + 4 * i++) = w;
  c.r[ESP] = esp;
  c.r[ECX] = ecx;
  c.r[EDX] = edx;
  return c;
}

struct Child {
  int status = 0;
  std::string err;
  bool exited_with(int code) const { return WIFEXITED(status) && WEXITSTATUS(status) == code; }
};

// Runs f in a forked child with stderr captured; the child exits 0 if f returns.
template <class F>
Child run_child(F f) {
  env();
  int fds[2];
  REQUIRE(pipe(fds) == 0);
  fflush(nullptr);
  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    close(fds[0]);
    dup2(fds[1], 2);
    f();
    _exit(0);
  }
  close(fds[1]);
  Child r;
  char buf[512];
  ssize_t n;
  while ((n = read(fds[0], buf, sizeof buf)) > 0) r.err.append(buf, size_t(n));
  close(fds[0]);
  REQUIRE(waitpid(pid, &r.status, 0) == pid);
  return r;
}

// ---- fake exports (handlers are registered by name at static init) ----------

uint32_t g_args[4];
unsigned g_calls = 0;

}  // namespace

UC2_KERNEL(KeInitializeEvent) {  // STD, 3 args (ordinal 108; not a UC2 import, so the runtime has no handler)
  g_args[0] = a[0]; g_args[1] = a[1]; g_args[2] = a[2];
  g_calls++;
  return 0x1234;
}
UC2_KERNEL(InterlockedCompareExchange) {  // FAST, 3 args
  g_args[0] = a[0]; g_args[1] = a[1]; g_args[2] = a[2];
  return 0x55;
}
UC2_KERNEL(RtlSnprintf) {  // CDECL (ordinal 361), not a UC2 import
  g_args[0] = a[0]; g_args[1] = a[1];
  return 7;
}
UC2_KERNEL(KeQueryInterruptTime) { return 0x1122334455667788ull; }  // STD, 0 args
UC2_KERNEL(IoBuildAsynchronousFsdRequest) {  // ordinal 60, STD 6, not a UC2 import
  g_calls++;
  return 0x77;
}

namespace {
uint16_t g_fcw_in;
uint32_t g_mxcsr_in, g_fsw_in;
}
UC2_KERNEL(DbgBreakPointWithStatus) {  // STD 1 (ordinal 6), not a UC2 import
  uint16_t fcw, fsw;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  __asm__ volatile("fnstsw %0" : "=m"(fsw));
  g_fcw_in = fcw;
  g_fsw_in = fsw & 0x3F;
  g_mxcsr_in = _mm_getcsr();
  volatile double x = 1.0, y = 3.0;
  volatile double q = x / y;  // inexact: sets PE in MXCSR
  volatile long double lx = 1.0L, ly = 3.0L;
  volatile long double lq = lx / ly;  // inexact: sets PE in the host FSW
  (void)q; (void)lq;
  return 0;
}

namespace {
uint16_t g_seen_saved_fcw;
uint32_t g_seen_saved_mxcsr;
bool g_have_guard;
}
UC2_KERNEL(HalReadSMCTrayState) {  // writes the guest FP state through the guard
  FpuGuard *g = FpuGuard::current();
  g_have_guard = g != nullptr;
  g->set_saved_fcw(0x027F);
  g->set_saved_mxcsr(0x1FC0);
  return 0;
}
UC2_KERNEL(HalReadSMBusValue) {  // reads the guest FP state through the guard
  FpuGuard *g = FpuGuard::current();
  g_have_guard = g != nullptr;
  g_seen_saved_fcw = g->saved_fcw();
  g_seen_saved_mxcsr = g->saved_mxcsr();
  return 0;
}

// ---- tests -------------------------------------------------------------------

TEST_CASE("stdcall_pop", "[dispatch]") {
  GuestContext c = make_ctx({0xAAAA0001, 11, 22, 33});
  uint32_t esp = c.r[ESP];
  uc2_kernel_call(&c, 108);
  REQUIRE(c.r[ESP] == esp + 16);
  REQUIRE(c.eip == 0xAAAA0001);
  REQUIRE(c.r[EAX] == 0x1234);
  REQUIRE(c.r[EDX] == 0);
  REQUIRE(g_args[0] == 11);
  REQUIRE(g_args[1] == 22);
  REQUIRE(g_args[2] == 33);
}

TEST_CASE("fastcall_args", "[dispatch]") {
  GuestContext c = make_ctx({0xBBBB0002, 33}, 11, 22);
  uint32_t esp = c.r[ESP];
  uc2_kernel_call(&c, 51);
  REQUIRE(g_args[0] == 11);  // ECX
  REQUIRE(g_args[1] == 22);  // EDX
  REQUIRE(g_args[2] == 33);  // first stack argument
  REQUIRE(c.r[ESP] == esp + 8);  // return address + one stack argument
  REQUIRE(c.eip == 0xBBBB0002);
  REQUIRE(c.r[EAX] == 0x55);
}

TEST_CASE("cdecl_pop", "[dispatch]") {
  GuestContext c = make_ctx({0xCCCC0003, 5, 6});
  uint32_t esp = c.r[ESP];
  uc2_kernel_call(&c, 361);
  REQUIRE(c.r[ESP] == esp + 4);
  REQUIRE(c.eip == 0xCCCC0003);
  REQUIRE(g_args[0] == 5);
  REQUIRE(g_args[1] == 6);
  REQUIRE(c.r[EAX] == 7);
}

TEST_CASE("u64_return", "[dispatch]") {
  GuestContext c = make_ctx({0xDDDD0004});
  uc2_kernel_call(&c, 125);
  REQUIRE(c.r[EAX] == 0x55667788);
  REQUIRE(c.r[EDX] == 0x11223344);
}

TEST_CASE("unimplemented_export", "[dispatch]") {
  GuestContext c = make_ctx({0xEEEE0005});
  Child r = run_child([&] { uc2_kernel_call(&c, 5); });  // DbgBreakPoint: no handler
  REQUIRE(r.exited_with(70));
  REQUIRE(r.err.find("DbgBreakPoint") != std::string::npos);

  // A data export called as a function, and an ordinal outside the table.
  Child d = run_child([&] { uc2_kernel_call(&c, 156); });  // KeTickCount
  REQUIRE(d.exited_with(70));
  REQUIRE(d.err.find("KeTickCount") != std::string::npos);
  Child o = run_child([&] { uc2_kernel_call(&c, 999); });
  REQUIRE(o.exited_with(70));
}

TEST_CASE("fpu_restored", "[dispatch]") {
  GuestContext c = make_ctx({0xFFFF0006, 1});
  uc2_set_host_fcw(0x027F);
  uc2_set_host_mxcsr(0x1F80 | 0x40);  // DAZ
  // Pending guest flags: PE in the host FSW and in the host MXCSR.
  volatile long double a = 1.0L, b = 3.0L;
  volatile long double q = a / b;
  volatile float f = 1.0f, g = 3.0f;
  volatile float fq = f / g;
  (void)q; (void)fq;
  const uint32_t mxcsr_before = _mm_getcsr();
  const uint16_t fsw_before = uc2_fpu_fnstsw() & 0x3F;
  REQUIRE((fsw_before & 0x20) != 0);
  REQUIRE((mxcsr_before & 0x20) != 0);

  uc2_kernel_call(&c, 6);

  uint16_t fcw;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  const uint16_t fsw_after = uc2_fpu_fnstsw() & 0x3F;
  const uint32_t mxcsr_after = _mm_getcsr();
  // Restore the defaults before any Catch2 assertion uses floating point.
  uc2_fpu_fnclex();
  uc2_set_host_fcw(0x037F);
  uc2_set_host_mxcsr(0x1F80);

  REQUIRE(g_fcw_in == 0x037F);  // the handler ran with the runtime defaults...
  REQUIRE(g_mxcsr_in == 0x1F80);
  REQUIRE(g_fsw_in == fsw_before);  // the guest's pending x87 flags stay set (all masked)
  REQUIRE(fcw == 0x027F);  // ...and the guest state is back, flags included
  REQUIRE(mxcsr_after == mxcsr_before);
  REQUIRE(fsw_after == fsw_before);
}

TEST_CASE("fpu_restored_when_the_runtime_raises_flags", "[dispatch]") {
  // The guest has no pending x87 flags; the handler raises PE (inexact
  // long double division). The guard's exact path must take it away again.
  GuestContext c = make_ctx({0xFFFF0007, 1});
  uc2_fpu_fnclex();
  uc2_set_host_fcw(0x027F);
  const uint16_t fsw_before = uc2_fpu_fnstsw();
  REQUIRE((fsw_before & 0x3F) == 0);

  uc2_kernel_call(&c, 6);

  uint16_t fcw;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  const uint16_t fsw_after = uc2_fpu_fnstsw();
  uc2_fpu_fnclex();
  uc2_set_host_fcw(0x037F);
  uc2_set_host_mxcsr(0x1F80);

  REQUIRE(fcw == 0x027F);
  REQUIRE(fsw_after == fsw_before);  // flags, condition codes and TOP exactly as before
}

TEST_CASE("fpu_guard_accessors", "[dispatch]") {
  REQUIRE(FpuGuard::current() == nullptr);
  GuestContext c = make_ctx({0x33330009, 1, 2});
  // Reading: the handler sees the guest's FCW/MXCSR, not the runtime defaults.
  uc2_set_host_fcw(0x067F);
  uc2_set_host_mxcsr(0x1F80 | 0x40);
  uc2_kernel_call(&c, 45);  // HalReadSMBusValue
  uc2_set_host_fcw(0x037F);
  uc2_set_host_mxcsr(0x1F80);
  REQUIRE(g_have_guard);
  REQUIRE(g_seen_saved_fcw == 0x067F);
  REQUIRE((g_seen_saved_mxcsr & 0xFFC0) == 0x1FC0);
  REQUIRE(FpuGuard::current() == nullptr);

  // Writing: what the handler stores is what the guest sees afterwards.
  GuestContext w = make_ctx({0x4444000A, 1, 2});
  uc2_set_host_fcw(0x037F);
  uc2_kernel_call(&w, 9);  // HalReadSMCTrayState
  uint16_t fcw;
  __asm__ volatile("fnstcw %0" : "=m"(fcw));
  const uint32_t mxcsr = _mm_getcsr();
  uc2_set_host_fcw(0x037F);
  uc2_set_host_mxcsr(0x1F80);
  REQUIRE(g_have_guard);
  REQUIRE(fcw == 0x027F);
  REQUIRE(mxcsr == 0x1FC0);
}

TEST_CASE("uc2_import_signatures", "[dispatch]") {
  // Entries whose calling convention / argument count were wrong in the first
  // draft; the nxdk .def and UC2's original call sites agree on these.
  struct Sig { uint32_t ord; const char *name; Conv conv; unsigned nargs; };
  const Sig sigs[] = {
      {65, "IoCreateDevice", Conv::STD, 6},
      {83, "IoStartPacket", Conv::STD, 3},
      {113, "KeInitializeTimerEx", Conv::STD, 2},
      {150, "KeSetTimerEx", Conv::STD, 5},
      {203, "NtOpenSymbolicLinkObject", Conv::STD, 2},
      {217, "NtQueryVirtualMemory", Conv::STD, 2},
      {219, "NtReadFile", Conv::STD, 8},
      {236, "NtWriteFile", Conv::STD, 8},
      {308, "RtlUnicodeStringToAnsiString", Conv::STD, 3},
      {349, "XcBlockCryptCBC", Conv::STD, 7},
  };
  for (const Sig &s : sigs) {
    const ExportInfo *e = find_export(s.ord);
    REQUIRE(e != nullptr);
    REQUIRE(std::string(e->name) == s.name);
    REQUIRE_FALSE(e->is_data);
    REQUIRE(e->conv == s.conv);
    REQUIRE(e->nargs == s.nargs);
  }
}

TEST_CASE("sentinel_call", "[dispatch]") {
  GuestContext c = make_ctx({0x11110007, 1, 2, 3, 4, 5, 6});
  uint32_t esp = c.r[ESP];
  g_calls = 0;
  uc2_call_indirect(&c, KSENTINEL_BASE + 60 * 4);
  REQUIRE(g_calls == 1);
  REQUIRE(c.r[EAX] == 0x77);
  REQUIRE(c.eip == 0x11110007);
  REQUIRE(c.r[ESP] == esp + 4 + 6 * 4);

  GuestContext j = make_ctx({0x22220008, 1, 2, 3, 4, 5, 6});
  uc2_jump_indirect(&j, KSENTINEL_BASE + 60 * 4);
  REQUIRE(g_calls == 2);
  REQUIRE(j.eip == 0x22220008);
}

namespace {
unsigned g_hit_a = 0, g_hit_b = 0;
void fn_a(GuestContext *) { g_hit_a++; }
void fn_b(GuestContext *) { g_hit_b++; }
const UC2FuncEntry kTable[] = {{0x11000, fn_a}, {0x11010, fn_b}, {0x12000, fn_a}};
}  // namespace

TEST_CASE("indirect_dispatch", "[dispatch]") {
  GuestContext c = make_ctx({1});
  set_func_table(kTable, 3);
  uc2_call_indirect(&c, 0x11010);
  uc2_jump_indirect(&c, 0x12000);
  uc2_call_indirect(&c, 0x11000);
  REQUIRE(g_hit_a == 2);
  REQUIRE(g_hit_b == 1);
  REQUIRE(find_func(0x11008) == nullptr);
  REQUIRE(find_func(0x10000) == nullptr);
  REQUIRE(find_func(0x13000) == nullptr);
}

TEST_CASE("indirect_miss", "[dispatch]") {
  GuestContext c = make_ctx({1});
  set_func_table(kTable, 3);
  fs::path dir = fs::temp_directory_path() / ("uc2rt-miss-" + std::to_string(getpid())) / "x (y), z";
  fs::remove_all(dir.parent_path());
  config().data_dir = dir.string();
  Child r = run_child([&] { uc2_call_indirect(&c, 0x12345); });
  REQUIRE(r.exited_with(71));
  REQUIRE(r.err.find("indirect miss at 0x00012345") != std::string::npos);
  REQUIRE(r.err.find("from unknown") != std::string::npos);
  std::ifstream in(dir / "build" / "hints.txt");
  REQUIRE(in.good());
  std::stringstream ss;
  ss << in.rdbuf();
  REQUIRE(ss.str() == "0x00012345\n");
  // A second miss at the same target is not appended again; another one is.
  Child r2 = run_child([&] { uc2_jump_indirect(&c, 0x12345); });
  REQUIRE(r2.exited_with(71));
  Child r3 = run_child([&] { uc2_jump_indirect(&c, 0x40000); });
  REQUIRE(r3.exited_with(71));
  std::ifstream in2(dir / "build" / "hints.txt");
  std::stringstream s2;
  s2 << in2.rdbuf();
  REQUIRE(s2.str() == "0x00012345\n0x00040000\n");
  // A hints file whose last line has no newline gets one before the next hint.
  {
    std::ofstream out(dir / "build" / "hints.txt", std::ios::binary | std::ios::trunc);
    out << "0x00000010";
  }
  Child r4 = run_child([&] { uc2_jump_indirect(&c, 0x50000); });
  REQUIRE(r4.exited_with(71));
  std::ifstream in3(dir / "build" / "hints.txt");
  std::stringstream s3;
  s3 << in3.rdbuf();
  REQUIRE(s3.str() == "0x00000010\n0x00050000\n");
  fs::remove_all(dir.parent_path());
}

extern "C" __attribute__((visibility("default"), used)) void f_deadbeef() {}

TEST_CASE("caller_name", "[dispatch]") {
  REQUIRE(caller_name(reinterpret_cast<const void *>(&f_deadbeef)) == "f_deadbeef");
  REQUIRE(caller_name(reinterpret_cast<const void *>(&env)) == "unknown");
  REQUIRE(caller_name(nullptr) == "unknown");
}

TEST_CASE("table_complete", "[dispatch]") {
  size_t n = 0;
  const ExportInfo *t = exports(&n);
  REQUIRE(n == MAX_ORDINAL);
  std::set<std::string> names;
  for (size_t i = 0; i < n; i++) {
    REQUIRE(t[i].ord == i + 1);  // contiguous from 1
    REQUIRE(names.insert(t[i].name).second);  // no duplicate names
    if (t[i].is_data) REQUIRE(t[i].bytes > 0);
    else REQUIRE(t[i].nargs <= 10);
    REQUIRE(find_export(t[i].ord) == &t[i]);
    REQUIRE(find_export(t[i].name) == &t[i]);
  }
  REQUIRE(find_export(0u) == nullptr);
  REQUIRE(find_export(uint32_t(MAX_ORDINAL + 1)) == nullptr);
  // Anchors from the public export lists.
  REQUIRE(std::string(find_export(1u)->name) == "AvGetSavedDataAddress");
  REQUIRE(std::string(find_export(8u)->name) == "DbgPrint");
  REQUIRE(find_export(8u)->conv == Conv::CDECL);
  REQUIRE(std::string(find_export(156u)->name) == "KeTickCount");
  REQUIRE(find_export(156u)->is_data);
  REQUIRE(std::string(find_export(160u)->name) == "KfRaiseIrql");
  REQUIRE(find_export(160u)->conv == Conv::FAST);
  REQUIRE(std::string(find_export(187u)->name) == "NtClose");
  REQUIRE(std::string(find_export(324u)->name) == "XboxKrnlVersion");
  REQUIRE(find_export(324u)->bytes == 8);
  REQUIRE(std::string(find_export(366u)->name) == "HalWriteSMCScratchRegister");
  // Fastcall exports named by the brief.
  for (const char *nm : {"KfRaiseIrql", "KfLowerIrql", "ObfDereferenceObject", "ObfReferenceObject",
                         "IofCallDriver", "IofCompleteRequest", "KiUnlockDispatcherDatabase",
                         "HalRequestSoftwareInterrupt", "InterlockedIncrement",
                         "InterlockedCompareExchange", "ExInterlockedAddLargeStatistic",
                         "ExfInterlockedInsertHeadList"})
    REQUIRE(find_export(nm)->conv == Conv::FAST);
}

TEST_CASE("sentinels", "[dispatch]") {
  REQUIRE(sentinel_for(3) == 0xFFFE000C);
  REQUIRE(is_sentinel(sentinel_for(1)));
  REQUIRE(is_sentinel(sentinel_for(MAX_ORDINAL)));
  REQUIRE_FALSE(is_sentinel(KSENTINEL_BASE - 4));
  REQUIRE_FALSE(is_sentinel(sentinel_for(MAX_ORDINAL) + 4));
  REQUIRE_FALSE(is_sentinel(KSENTINEL_BASE + 2));
  REQUIRE(sentinel_ordinal(sentinel_for(250)) == 250);
}

// ---- KDATA and the thunk table ------------------------------------------------

namespace {
void init_hw(uint8_t *host, uint32_t va, uint32_t bytes) {
  REQUIRE(bytes == 16);
  REQUIRE(host == uc2_mem + va);
  REQUIRE(kdata_va(321) == va);  // initializers run outside the kernel lock
  std::memcpy(host, "EEPROMKEY-TEST!!", 16);
}
void init_big(uint8_t *host, uint32_t, uint32_t bytes) {
  REQUIRE(bytes == 64);  // size override of KiBugCheckData (20 bytes documented)
  host[63] = 0x5A;
}
}  // namespace
UC2_KDATA(XboxEEPROMKey, 0, init_hw);  // not a UC2 import: no runtime initializer
UC2_KDATA(KiBugCheckData, 64, init_big);

TEST_CASE("kdata_thunks", "[dispatch]") {
  env();
  REQUIRE(kdata_has_initializer(321));   // XboxEEPROMKey
  REQUIRE(kdata_has_initializer(162));   // KiBugCheckData
  REQUIRE_FALSE(kdata_has_initializer(31));   // ExTimerObjectType: none registered
  REQUIRE_FALSE(kdata_has_initializer(160));  // a function export
  REQUIRE_FALSE(kdata_has_initializer(5000));

  // Slot i imports ords[i]: a function, three data exports (one twice), a function.
  const uint32_t ords[] = {160, 321, 31, 162, 321, 187};
  const uint32_t thunk = g_stack + 0x2000;
  std::memset(uc2_mem + thunk, 0xEE, sizeof ords);
  init_thunks(thunk, ords, 6);
  REQUIRE(M32(thunk + 0) == 0xFFFE0000u + 160 * 4);
  REQUIRE(M32(thunk + 20) == 0xFFFE0000u + 187 * 4);
  const uint32_t hw = M32(thunk + 4), tick = M32(thunk + 8), bug = M32(thunk + 12);
  REQUIRE(M32(thunk + 16) == hw);  // one object per export
  for (uint32_t v : {hw, tick, bug}) {
    REQUIRE(v >= mem::KERNEL_WINDOW);
    REQUIRE(mem::va_to_pa(v) != mem::UNMAPPED);
  }
  REQUIRE(kdata_va(321) == hw);
  REQUIRE(kdata_va(160) == 0);
  REQUIRE(std::memcmp(uc2_mem + hw, "EEPROMKEY-TEST!!", 16) == 0);
  for (uint32_t i = 0; i < 28; i++) REQUIRE(uc2_mem[tick + i] == 0);  // no initializer: zero-filled (28 bytes)
  REQUIRE(uc2_mem[bug + 63] == 0x5A);
  for (uint32_t i = 0; i < 63; i++) REQUIRE(uc2_mem[bug + i] == 0);
  // The objects do not overlap.
  REQUIRE((tick >= hw + 16 || hw >= tick + 28));
  REQUIRE((bug >= hw + 16 || hw >= bug + 64));
  REQUIRE((bug >= tick + 28 || tick >= bug + 64));
  // Calling it again keeps the same objects.
  init_thunks(thunk, ords, 6);
  REQUIRE(M32(thunk + 4) == hw);
}

TEST_CASE("thunk_unknown_ordinal", "[dispatch]") {
  const uint32_t ords[] = {160, 9999};
  Child r = run_child([&] { init_thunks(g_stack + 0x2100, ords, 2); });
  REQUIRE(r.exited_with(73));
  REQUIRE(r.err.find("9999") != std::string::npos);
}

TEST_CASE("bad_registration", "[dispatch]") {
  env();
  Child a = run_child([] { register_handler("NoSuchExport", nullptr); });
  REQUIRE(a.exited_with(72));
  Child b = run_child([] { register_handler("KeTickCount", nullptr); });
  REQUIRE(b.exited_with(72));
  Child c = run_child([] { register_kdata("NtClose", 0, nullptr); });
  REQUIRE(c.exited_with(72));
}

// ---- gated on the real disc -----------------------------------------------------

namespace {
// $UC2_ISO, with a relative path resolved against the repository root (R13),
// or "" when unset.
std::string iso_path() {
  const char *e = std::getenv("UC2_ISO");
  if (!e || !*e) return "";
  fs::path p(e);
  return (p.is_relative() ? fs::path(UC2_REPO_ROOT_STR) / p : p).string();
}
}  // namespace

TEST_CASE("uc2_imports_named", "[dispatch][iso]") {
  const std::string iso_s = iso_path();
  if (iso_s.empty()) SKIP("UC2_ISO not set");
  const char *iso = iso_s.c_str();
  env();
  char err[512];
  Uc2Disc *d = uc2fs_open(iso, err, sizeof err);
  REQUIRE(d != nullptr);
  Uc2Xbe *x = uc2xbe_load(d, err, sizeof err);
  REQUIRE(x != nullptr);
  Uc2XbeInfo info;
  uc2xbe_info(x, &info);
  REQUIRE(info.n_imports == 156);
  std::set<uint32_t> seen;
  for (uint32_t i = 0; i < info.n_imports; i++) {
    uint32_t ord = uc2xbe_import(x, i);
    const ExportInfo *e = find_export(ord);
    REQUIRE(e != nullptr);
    REQUIRE(e->name[0] != 0);
    seen.insert(ord);
    if (std::getenv("UC2_PRINT_IMPORTS"))
      std::printf("IMPORT %u %s %s %u\n", ord, e->name, e->is_data ? "data" : "fn",
                  e->is_data ? e->bytes : e->nargs);
  }
  REQUIRE(seen.size() == 156);  // no ordinal imported twice

  // Thunk table of the real image.
  mem::PhysAlloc phys;
  REQUIRE(mem::load_xbe(x, phys) != mem::UNMAPPED);
  kernel::init(phys);
  init_thunks(x);
  for (uint32_t i = 0; i < info.n_imports; i++) {
    const ExportInfo *e = find_export(uc2xbe_import(x, i));
    uint32_t slot = M32(info.kernel_thunk + 4 * i);
    if (e->is_data) {
      REQUIRE(slot >= mem::KERNEL_WINDOW);
      REQUIRE(slot < mem::KERNEL_WINDOW + mem::phys_bytes());
    } else {
      REQUIRE(slot == sentinel_for(e->ord));
    }
  }
  kernel::init(*g_phys);  // later tests keep using the shared allocator
  uc2xbe_free(x);
  uc2fs_close(d);
}

// The table's argument counts against the original x86 call sites: xrecomp's
// report.json lists every kernel call with the pushes before it (R7). Uses the
// lift in $UC2_LIFT_DIR if given, else lifts the disc with $UC2_XRECOMP (default
// <repo>/target/release/xrecomp) into a temporary directory.
TEST_CASE("kernel_call_sites", "[dispatch][iso]") {
  const std::string iso_s = iso_path();
  if (iso_s.empty()) SKIP("UC2_ISO not set");
  const char *iso = iso_s.c_str();
  fs::path dir;
  bool temp = false;
  if (const char *ld = std::getenv("UC2_LIFT_DIR"); ld && *ld) {
    dir = ld;
  } else {
    const char *xr = std::getenv("UC2_XRECOMP");
    std::string exe = xr && *xr ? xr : (fs::path(UC2_REPO_ROOT_STR) / "target/release/xrecomp").string();
    REQUIRE(fs::exists(exe));
    dir = fs::temp_directory_path() / ("uc2rt-lift-" + std::to_string(getpid()));
    temp = true;
    fflush(nullptr);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      int null = open("/dev/null", O_WRONLY);
      dup2(null, 1);
      dup2(null, 2);
      std::string d = dir.string();
      execl(exe.c_str(), exe.c_str(), "lift", iso, "-o", d.c_str(), (char *)nullptr);
      _exit(127);
    }
    int st = 0;
    REQUIRE(waitpid(pid, &st, 0) == pid);
    REQUIRE(WIFEXITED(st));  // 0, or 3 when some instructions are unimplemented (output is still written)
    REQUIRE((WEXITSTATUS(st) == 0 || WEXITSTATUS(st) == 3));
  }
  std::ifstream in(dir / "report.json");
  REQUIRE(in.good());
  std::stringstream ss;
  ss << in.rdbuf();
  const std::string json = ss.str();
  if (temp) fs::remove_all(dir);
  const size_t at = json.find("\"kernel_call_sites\"");
  REQUIRE(at != std::string::npos);
  const size_t end = json.find(']', at);
  const std::string body = json.substr(at, end - at);

  std::map<uint32_t, std::map<int, unsigned>> hist;  // ordinal -> pushes -> sites
  std::map<uint32_t, unsigned> sites;
  std::regex re("\"ord\":\\s*(\\d+),\\s*\"site\":\\s*\"[^\"]*\",\\s*\"pushes\":\\s*(-?\\d+)");
  for (auto it = std::sregex_iterator(body.begin(), body.end(), re); it != std::sregex_iterator(); ++it) {
    uint32_t ord = uint32_t(std::stoul((*it)[1]));
    hist[ord][std::stoi((*it)[2])]++;
    sites[ord]++;
  }
  REQUIRE(!sites.empty());

  char err[512];
  Uc2Disc *d = uc2fs_open(iso, err, sizeof err);
  REQUIRE(d != nullptr);
  Uc2Xbe *x = uc2xbe_load(d, err, sizeof err);
  REQUIRE(x != nullptr);
  Uc2XbeInfo info;
  uc2xbe_info(x, &info);
  std::printf("%5s %-34s %6s %6s %6s\n", "ord", "name", "modal", "table", "sites");
  unsigned checked = 0;
  std::vector<std::string> bad;
  for (uint32_t i = 0; i < info.n_imports; i++) {
    const ExportInfo *e = find_export(uc2xbe_import(x, i));
    REQUIRE(e != nullptr);
    if (e->is_data || e->conv == Conv::CDECL || sites[e->ord] < 2) continue;
    int expect = e->conv == Conv::FAST ? std::max(int(e->nargs) - 2, 0) : int(e->nargs);
    int modal = 0;
    unsigned best = 0;
    for (auto &[p, n] : hist[e->ord])
      if (n > best) { best = n; modal = p; }  // ties: the smaller push count (map order)
    std::printf("%5u %-34s %6d %6d %6u\n", e->ord, e->name, modal, expect, sites[e->ord]);
    checked++;
    if (modal != expect) bad.push_back(std::string(e->name) + " modal " + std::to_string(modal) + " table " + std::to_string(expect));
  }
  uc2xbe_free(x);
  uc2fs_close(d);
  for (auto &b : bad) std::printf("MISMATCH %s\n", b.c_str());
  REQUIRE(checked > 50);
  REQUIRE(bad.empty());
}
