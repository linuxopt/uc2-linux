// Run-time library exports (Task 7): counted strings, memory compares, time
// conversion, NTSTATUS -> Win32 errors, and the exception exports: SEH
// dispatch and unwinding (C++ continuations: cpu/eh.cpp).
#include <dlfcn.h>
#include <execinfo.h>

#include <cstring>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cpu/thread.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

using namespace uc2rt;
using namespace uc2rt::kernel;

namespace uc2rt::kernel {
uint32_t pool_alloc(uint32_t bytes);
}

namespace {

// STRING / ANSI_STRING / UNICODE_STRING: {USHORT Length, MaximumLength; PCHAR Buffer}.
uint16_t s_len(uint32_t s) { return M16(s); }
uint16_t s_max(uint32_t s) { return M16(s + 2); }
uint32_t s_buf(uint32_t s) { return M32(s + 4); }

int cmp_chars(uint8_t a, uint8_t b, bool ci) {
  if (ci) {
    a = uint8_t(std::toupper(a));
    b = uint8_t(std::toupper(b));
  }
  return int(a) - int(b);
}

int32_t compare_strings(uint32_t s1, uint32_t s2, bool ci) {
  const uint16_t n1 = s_len(s1), n2 = s_len(s2);
  const uint32_t b1 = s_buf(s1), b2 = s_buf(s2);
  for (uint16_t i = 0; i < std::min(n1, n2); i++) {
    const int d = cmp_chars(uc2_mem[b1 + i], uc2_mem[b2 + i], ci);
    if (d) return d;
  }
  return int32_t(n1) - int32_t(n2);
}

// 100-ns NT time <-> calendar fields (proleptic Gregorian, from 1601).
constexpr int64_t TICKS_PER_DAY = 864000000000LL;
bool leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
const int kMonthDays[2][12] = {{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31},
                               {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31}};

[[noreturn]] void exception_report(GuestContext &c, const char *what, uint32_t record) {
  std::string msg = what;
  char line[160];
  if (record) {
    std::snprintf(line, sizeof line, "\n  ExceptionCode 0x%08x  Flags 0x%08x  Address 0x%08x  Parameters %u:",
                  M32(record), M32(record + 4), M32(record + 0xC), M32(record + 0x10));
    msg += line;
    const uint32_t n = std::min<uint32_t>(M32(record + 0x10), 15);
    for (uint32_t i = 0; i < n; i++) {
      std::snprintf(line, sizeof line, " 0x%08x", M32(record + 0x14 + 4 * i));
      msg += line;
    }
    // An MSVC C++ throw: name the thrown types (ThrowInfo -> CatchableTypeArray
    // -> TypeDescriptor names) and show a string object's text.
    if (M32(record) == 0xE06D7363u && M32(record + 0x10) >= 3) {
      const uint32_t obj = M32(record + 0x18), info = M32(record + 0x1C);
      const uint32_t cta = info ? M32(info + 0xC) : 0;
      const uint32_t n_types = cta ? std::min<uint32_t>(M32(cta), 8) : 0;
      for (uint32_t i = 0; i < n_types; i++) {
        const uint32_t td = M32(M32(cta + 4 + 4 * i) + 4);
        std::string name;
        for (uint32_t k = 0; td && k < 120 && uc2_mem[td + 8 + k]; k++) name += char(uc2_mem[td + 8 + k]);
        msg += "\n  C++ type " + name;
        // char* / wchar_t* objects: the thrown pointer is stored at obj.
        const uint32_t str = obj ? M32(obj) : 0;
        if (str && (name == ".PAD" || name == ".PBD")) {
          std::string t;
          for (uint32_t k = 0; k < 200 && uc2_mem[str + k]; k++) t += char(uc2_mem[str + k]);
          msg += " = \"" + t + "\"";
        } else if (str && (name == ".PA_W" || name == ".PB_W" || name == ".PAG" || name == ".PBG")) {
          std::string t;
          for (uint32_t k = 0; k < 200 && M16(str + 2 * k); k++) t += char(M16(str + 2 * k) & 0x7F);
          msg += " = L\"" + t + "\"";
        }
      }
    }
  }
  // The guest call stack, from the host frames of lifted functions.
  {
    void *frames[64];
    const int n = backtrace(frames, 64);
    msg += "\n  guest call stack:";
    for (int i = 0; i < n; i++) {
      Dl_info fi{};
      if (dladdr(frames[i], &fi) && fi.dli_sname && std::strncmp(fi.dli_sname, "f_", 2) == 0) {
        msg += ' ';
        msg += fi.dli_sname;
      }
    }
  }
  msg += "\n  SEH chain (fs:[0]):";
  uint32_t reg = c.fs_base ? M32(c.fs_base) : 0xFFFFFFFFu;
  for (int i = 0; i < 32 && reg != 0xFFFFFFFFu && reg; i++) {
    std::snprintf(line, sizeof line, "\n    frame 0x%08x handler f_%08x", reg, M32(reg + 4));
    msg += line;
    reg = M32(reg);
  }
  fatal(74, msg);
}

}  // namespace

// RtlInitAnsiString(OUT PANSI_STRING DestinationString, PCSZ SourceString)
UC2_KERNEL(RtlInitAnsiString) {
  const uint32_t d = a[0], s = a[1];
  uint32_t n = 0;
  if (s)
    while (uc2_mem[s + n] && n < 0xFFFE) n++;
  M16(d) = uint16_t(n);
  M16(d + 2) = uint16_t(s ? n + 1 : 0);
  M32(d + 4) = s;
  return 0;
}

// RtlAnsiStringToUnicodeString(OUT PUNICODE_STRING Dest, PSTRING Source, BOOLEAN Allocate)
UC2_KERNEL(RtlAnsiStringToUnicodeString) {
  const uint32_t d = a[0], s = a[1];
  const uint32_t n = s_len(s);
  const uint32_t bytes = n * 2;
  if (bytes > 0xFFFC) return STATUS_INVALID_PARAMETER;
  if (a[2] & 0xFF) {
    const uint32_t buf = pool_alloc(bytes + 2);
    if (!buf) return 0xC0000017u;  // STATUS_NO_MEMORY
    M32(d + 4) = buf;
    M16(d + 2) = uint16_t(bytes + 2);
  } else if (s_max(d) < bytes) {
    return STATUS_BUFFER_OVERFLOW;
  }
  const uint32_t src = s_buf(s), dst = s_buf(d);
  for (uint32_t i = 0; i < n; i++) M16(dst + 2 * i) = uc2_mem[src + i];  // Latin-1 code page
  M16(d) = uint16_t(bytes);
  if (s_max(d) >= bytes + 2) M16(dst + bytes) = 0;
  return STATUS_SUCCESS;
}

// RtlUnicodeStringToAnsiString(OUT PSTRING Dest, PUNICODE_STRING Source, BOOLEAN Allocate)
UC2_KERNEL(RtlUnicodeStringToAnsiString) {
  const uint32_t d = a[0], s = a[1];
  const uint32_t n = s_len(s) / 2;
  if (a[2] & 0xFF) {
    const uint32_t buf = pool_alloc(n + 1);
    if (!buf) return 0xC0000017u;
    M32(d + 4) = buf;
    M16(d + 2) = uint16_t(n + 1);
  } else if (s_max(d) < n) {
    return STATUS_BUFFER_OVERFLOW;
  }
  const uint32_t src = s_buf(s), dst = s_buf(d);
  for (uint32_t i = 0; i < n; i++) {
    const uint16_t ch = M16(src + 2 * i);
    uc2_mem[dst + i] = ch < 0x100 ? uint8_t(ch) : uint8_t('?');
  }
  M16(d) = uint16_t(n);
  if (s_max(d) > n) uc2_mem[dst + n] = 0;
  return STATUS_SUCCESS;
}

// RtlCompareString(PSTRING String1, PSTRING String2, BOOLEAN CaseInSensitive)
UC2_KERNEL(RtlCompareString) { return uint32_t(compare_strings(a[0], a[1], a[2] & 0xFF)); }

// RtlEqualString(PSTRING String1, PSTRING String2, BOOLEAN CaseInSensitive)
UC2_KERNEL(RtlEqualString) {
  return s_len(a[0]) == s_len(a[1]) && compare_strings(a[0], a[1], a[2] & 0xFF) == 0;
}

// RtlCompareMemoryUlong(PVOID Source, SIZE_T Length, ULONG Pattern): bytes that match, in ULONGs.
UC2_KERNEL(RtlCompareMemoryUlong) {
  const uint32_t src = a[0], n = a[1] & ~3u;
  uint32_t i = 0;
  while (i < n && M32(src + i) == a[2]) i += 4;
  return i;
}

// RtlNtStatusToDosError(NTSTATUS Status)
UC2_KERNEL(RtlNtStatusToDosError) {
  struct Map { uint32_t st, err; };
  static const Map kMap[] = {
      {0x00000000, 0},    {0x00000103, 997},  {0x00000102, 258},  {0x80000005, 234},  {0x80000006, 18},
      {0xC0000001, 31},   {0xC0000002, 1},    {0xC0000003, 87},   {0xC0000004, 24},   {0xC0000008, 6},
      {0xC000000D, 87},   {0xC000000F, 2},    {0xC0000010, 1},    {0xC0000011, 38},   {0xC0000017, 8},
      {0xC0000018, 487},  {0xC0000022, 5},    {0xC0000023, 122},  {0xC0000024, 6},    {0xC0000032, 1393},
      {0xC0000033, 123},  {0xC0000034, 2},    {0xC0000035, 183},  {0xC000003A, 3},    {0xC000003E, 23},
      {0xC000003F, 23},   {0xC0000045, 87},   {0xC000007F, 112},  {0xC000009A, 1450}, {0xC000009D, 1167},
      {0xC00000A0, 487},  {0xC00000A2, 19},   {0xC00000A3, 21},   {0xC00000BA, 5},    {0xC0000101, 145},
      {0xC0000102, 1392}, {0xC0000103, 267},  {0xC0000121, 5},    {0xC0000178, 21},
  };
  const uint32_t st = a[0];
  for (const Map &m : kMap)
    if (m.st == st) return m.err;
  if ((st & 0xFFFF0000u) == 0x80070000u || (st & 0xFFFF0000u) == 0xC0070000u) return st & 0xFFFF;
  if ((st >> 30) < 2) return 0;  // success and informational codes
  log("RtlNtStatusToDosError: no mapping for 0x%08x", st);
  return 317;  // ERROR_MR_MID_NOT_FOUND, as NT returns for unknown codes
}

// RtlTimeToTimeFields(PLARGE_INTEGER Time, OUT PTIME_FIELDS TimeFields)
UC2_KERNEL(RtlTimeToTimeFields) {
  int64_t t = int64_t(uint64_t(M32(a[0])) | (uint64_t(M32(a[0] + 4)) << 32));
  int64_t days = t / TICKS_PER_DAY;
  int64_t rem = t % TICKS_PER_DAY;
  const uint32_t f = a[1];
  M16(f + 14) = uint16_t((days + 1) % 7);  // 1601-01-01 was a Monday
  M16(f + 12) = uint16_t((rem / 10000) % 1000);
  rem /= 10000000;
  M16(f + 10) = uint16_t(rem % 60);
  M16(f + 8) = uint16_t((rem / 60) % 60);
  M16(f + 6) = uint16_t(rem / 3600);
  int y = 1601;
  for (;;) {
    const int64_t yd = leap(y) ? 366 : 365;
    if (days < yd) break;
    days -= yd;
    y++;
  }
  int m = 0;
  while (days >= kMonthDays[leap(y)][m]) days -= kMonthDays[leap(y)][m++];
  M16(f + 0) = uint16_t(y);
  M16(f + 2) = uint16_t(m + 1);
  M16(f + 4) = uint16_t(days + 1);
  return 0;
}

// RtlTimeFieldsToTime(PTIME_FIELDS TimeFields, OUT PLARGE_INTEGER Time): FALSE on invalid fields.
UC2_KERNEL(RtlTimeFieldsToTime) {
  const uint32_t f = a[0];
  const int y = int16_t(M16(f)), mo = int16_t(M16(f + 2)), d = int16_t(M16(f + 4)), h = int16_t(M16(f + 6)),
            mi = int16_t(M16(f + 8)), s = int16_t(M16(f + 10)), ms = int16_t(M16(f + 12));
  if (y < 1601 || mo < 1 || mo > 12 || d < 1 || d > kMonthDays[leap(y)][mo - 1] || h < 0 || h > 23 || mi < 0 ||
      mi > 59 || s < 0 || s > 59 || ms < 0 || ms > 999)
    return 0;
  int64_t days = 0;
  for (int yy = 1601; yy < y; yy++) days += leap(yy) ? 366 : 365;
  for (int m = 0; m < mo - 1; m++) days += kMonthDays[leap(y)][m];
  days += d - 1;
  const int64_t t = days * TICKS_PER_DAY + ((int64_t(h) * 3600 + mi * 60 + s) * 1000 + ms) * 10000;
  M32(a[1]) = uint32_t(t);
  M32(a[1] + 4) = uint32_t(uint64_t(t) >> 32);
  return 1;
}

// ---- Exception dispatch (x86 SEH) ------------------------------------------
// The registration chain at fs:[0]: {Next, Handler} nodes on the guest stack,
// ending in 0xFFFFFFFF. Handlers are guest code (MSVC's __CxxFrameHandler
// thunks, _except_handler3), called as
//   EXCEPTION_DISPOSITION Handler(EXCEPTION_RECORD *, void *frame, CONTEXT *, void *dispatcher)
// A C++ catch never returns here: its handler unwinds (RtlUnwind), runs the
// catch block and jumps to the continuation (cpu/eh.cpp).
namespace {

constexpr uint32_t CHAIN_END = 0xFFFFFFFFu;
constexpr uint32_t EXCEPTION_NONCONTINUABLE = 1, EXCEPTION_UNWINDING = 2, EXCEPTION_EXIT_UNWIND = 4;
constexpr uint32_t STATUS_UNWIND = 0xC0000027u;
enum Disposition : uint32_t { ContinueExecution = 0, ContinueSearch = 1, NestedException = 2, CollidedUnwind = 3 };

// The Xbox CONTEXT: ContextFlags, the 516-byte FX save area, then the
// integer and control registers.
constexpr uint32_t CONTEXT_BYTES = 0x238, CX_EDI = 0x208, CX_EBP = 0x220, CX_EIP = 0x224, CX_ESP = 0x230;
// Room reserved below ESP for the dispatch's CONTEXT, record and dispatcher word.
constexpr uint32_t DISPATCH_FRAME = 0x300;

bool chain_node(uint32_t rn) { return rn != CHAIN_END && rn >= 0x10000u && (rn & 3) == 0; }

// NT runs each handler with a registration node of its own on top of the
// chain (RtlpExecuteHandlerForException / ForUnwind). MSVC relies on it:
// _UnwindNestedFrames saves the chain head (that node) around RtlUnwind,
// which removes it, and links it back afterwards. Its handler is this
// marker, which the dispatch loops skip (NT's handler for it reports a
// nested exception or a collided unwind; either way the search goes on).
constexpr uint32_t DISPATCHER_NODE_HANDLER = 0xFEE1DEADu;

// Calls `handler` with the dispatcher node at `node` on top of the chain.
uint32_t call_handler(GuestContext &c, uint32_t node, uint32_t handler, uint32_t rec, uint32_t rn, uint32_t ctx,
                      uint32_t dispatcher) {
  M32(node) = M32(c.fs_base);
  M32(node + 4) = DISPATCHER_NODE_HANDLER;
  M32(c.fs_base) = node;
  M32(dispatcher) = 0;
  static const bool trace = std::getenv("UC2_EH_LOG") != nullptr;
  if (trace) log("eh: handler 0x%08x for frame 0x%08x (flags %x, next 0x%08x)", handler, rn, M32(rec + 4), M32(rn));
  const uint32_t d = call_guest(c, handler, {rec, rn, ctx, dispatcher}, true);
  if (trace) log("eh: handler 0x%08x for frame 0x%08x returned %u", handler, rn, d);
  M32(c.fs_base) = M32(node);
  return d;
}

bool eh_trace() {
  static const bool t = std::getenv("UC2_EH_LOG") != nullptr;
  return t;
}

// A CONTEXT of the caller of the kernel call at `ctx` (Eip: the return address).
void capture_context(GuestContext &c, uint32_t ctx, uint32_t caller_esp) {
  std::memset(uc2_mem + ctx, 0, CONTEXT_BYTES);
  M32(ctx) = 0x10007u;  // CONTEXT_FULL
  static const int order[] = {EDI, ESI, EBX, EDX, ECX, EAX};
  for (int i = 0; i < 6; i++) M32(ctx + CX_EDI + 4 * i) = c.r[order[i]];
  M32(ctx + CX_EBP) = c.r[EBP];
  M32(ctx + CX_EIP) = M32(caller_esp);
  M32(ctx + CX_EIP + 4) = 0x08;      // SegCs
  M32(ctx + CX_EIP + 8) = 0x202;     // EFlags
  M32(ctx + CX_ESP) = caller_esp + 4;
  M32(ctx + CX_ESP + 4) = 0x10;      // SegSs
}

}  // namespace

// RtlRaiseException(PEXCEPTION_RECORD ExceptionRecord)
UC2_KERNEL(RtlRaiseException) {
  const uint32_t rec = a[0];
  const uint32_t esp = c.r[ESP];
  const uint32_t frame = (esp - DISPATCH_FRAME) & ~15u;
  const uint32_t ctx = frame, dispatcher = frame + CONTEXT_BYTES, node = frame + CONTEXT_BYTES + 8;
  capture_context(c, ctx, esp);
  M32(rec + 0xC) = M32(esp);  // ExceptionAddress: the caller
  static int raised = 0;
  if (raised++ < 20)
    log("exception 0x%08x raised from 0x%08x: dispatching", M32(rec), M32(esp));
  const GuestContext saved = c;
  c.r[ESP] = frame;
  for (uint32_t rn = M32(c.fs_base); chain_node(rn); rn = M32(rn)) {
    if (M32(rn + 4) == DISPATCHER_NODE_HANDLER) continue;  // an outer dispatch's node
    const uint32_t d = call_handler(c, node, M32(rn + 4), rec, rn, ctx, dispatcher);
    if (d == ContinueExecution) {
      if (M32(rec + 4) & EXCEPTION_NONCONTINUABLE) break;
      // A filter may have edited the context: resume with its registers.
      static const int order[] = {EDI, ESI, EBX, EDX, ECX, EAX};
      const GuestContext now = c;
      c = saved;
      c.fs_base = now.fs_base;
      for (int i = 0; i < 6; i++) c.r[order[i]] = M32(ctx + CX_EDI + 4 * i);
      c.r[EBP] = M32(ctx + CX_EBP);
      return c.r[EAX];
    }
    if (d != ContinueSearch && d != NestedException) break;
  }
  c = saved;
  exception_report(c, "RtlRaiseException: unhandled exception", rec);
}

// RtlUnwind(PVOID TargetFrame, PVOID TargetIp, PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue):
// calls the handler of every frame above TargetFrame with EXCEPTION_UNWINDING
// (destructors run) and unlinks it, then continues at TargetIp, which every
// caller (MSVC's _UnwindNestedFrames, _global_unwind2) makes the return
// address of this call: returning is the same thing.
UC2_KERNEL(RtlUnwind) {
  const uint32_t target = a[0], esp = c.r[ESP];
  const uint32_t frame = (esp - DISPATCH_FRAME) & ~15u;
  const uint32_t ctx = frame, dispatcher = frame + CONTEXT_BYTES, node = frame + CONTEXT_BYTES + 8,
                 own_rec = frame + CONTEXT_BYTES + 16;
  uint32_t rec = a[2];
  if (!rec) {
    rec = own_rec;
    std::memset(uc2_mem + rec, 0, 0x50);
    M32(rec) = STATUS_UNWIND;
    M32(rec + 0xC) = a[1];
  }
  M32(rec + 4) |= EXCEPTION_UNWINDING | (target ? 0 : EXCEPTION_EXIT_UNWIND);
  if (eh_trace()) log("eh: RtlUnwind to frame 0x%08x, ip 0x%08x, chain head 0x%08x", target, a[1], M32(c.fs_base));
  capture_context(c, ctx, esp);
  const GuestContext saved = c;
  c.r[ESP] = frame;
  uint32_t rn = M32(c.fs_base);
  while (chain_node(rn) && rn != target) {
    if (M32(rn + 4) != DISPATCHER_NODE_HANDLER) call_handler(c, node, M32(rn + 4), rec, rn, ctx, dispatcher);
    rn = M32(rn);
    M32(c.fs_base) = rn;  // unlinked
  }
  const uint32_t fs = c.fs_base;
  c = saved;
  c.fs_base = fs;
  if (target && rn != target) exception_report(c, "RtlUnwind: the target frame is not on the chain", rec);
  return a[3];
}

// KeBugCheck(ULONG BugCheckCode)
UC2_KERNEL(KeBugCheck) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "KeBugCheck(0x%08x): the game stopped the system", a[0]);
  fatal(74, buf);
}
