// The object manager: the handle table, reference counts, named objects,
// runtime-created objects, and ObReferenceObjectByHandle / NtClose /
// NtDuplicateObject.
//
// - Handles are the values the game sees: multiples of 4 from 4, the lowest
//   free value first (NT's handle table reuses freed entries the same way).
//   NtCurrentThread() (-2) is the calling thread's pseudo-handle.
// - Each object has a pointer count (references, a handle included) and a
//   handle count. Objects the runtime creates (NtCreateEvent, ...) live in
//   64-byte kernel-window slots: OBJECT_HEADER (counts mirrored, Type = the
//   type-object export) then the body, and are freed with their last
//   reference. Thread objects are the ETHREADs, owned by cpu/thread.cpp.
// - Its own mutex, never held together with the dispatcher lock or across
//   a wait, a yield or guest code.
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "kernel/dispatch.h"
#include "kernel/objects.h"
#include "mem/guest_memory.h"

namespace uc2rt::kernel {
namespace {

constexpr uint32_t SLOT = 0x40, CHUNK = 0x10000;
constexpr uint32_t DUPLICATE_CLOSE_SOURCE = 1;

struct Obj {
  ObKind kind;
  bool owned;  // runtime-created: freed with the last reference
  uint32_t refs = 0, handles = 0;
  std::string name;
};

// Never destroyed: guest threads may still close handles after main returns.
std::mutex &g_mu = *new std::mutex;
std::map<uint32_t, Obj> &g_objs = *new std::map<uint32_t, Obj>;              // body VA -> object
std::map<uint32_t, uint32_t> &g_handles = *new std::map<uint32_t, uint32_t>;  // handle -> body VA
std::set<uint32_t> &g_free_handles = *new std::set<uint32_t>;
uint32_t g_next_handle = 4;
std::map<std::string, uint32_t> &g_names = *new std::map<std::string, uint32_t>;  // lower-cased name -> body VA
std::vector<uint32_t> &g_free_slots = *new std::vector<uint32_t>;

uint32_t type_ordinal(ObKind k) {
  switch (k) {
    case ObKind::Event: return 16;      // ExEventObjectType
    case ObKind::Mutant: return 22;     // ExMutantObjectType
    case ObKind::Semaphore: return 30;  // ExSemaphoreObjectType
    case ObKind::Timer: return 31;      // ExTimerObjectType
    case ObKind::Thread: return 259;    // PsThreadObjectType
    case ObKind::File: return 71;       // IoFileObjectType
    case ObKind::SymLink: return 0;     // ObSymbolicLinkObjectType is not imported
  }
  return 0;
}

void mirror(uint32_t va, const Obj &o) {
  if (!o.owned) return;
  M32(va - objhdr::BODY + objhdr::PointerCount) = o.refs;
  M32(va - objhdr::BODY + objhdr::HandleCount) = o.handles;
}

uint32_t alloc_slot() {
  if (g_free_slots.empty()) {
    mem::PhysAlloc *phys = phys_alloc();
    if (!phys) fatal(74, "kernel object created before kernel::init");
    const uint32_t pa = phys->alloc(CHUNK, 0, mem::phys_bytes(), mem::PAGE_SIZE);
    if (pa == mem::UNMAPPED) return 0;
    for (uint32_t off = CHUNK; off > 0; off -= SLOT) g_free_slots.push_back(mem::KERNEL_WINDOW + pa + off - SLOT);
  }
  const uint32_t s = g_free_slots.back();
  g_free_slots.pop_back();
  return s;
}

void (*g_delete_hooks[8])(uint32_t) = {};

void maybe_delete(std::map<uint32_t, Obj>::iterator it) {
  Obj &o = it->second;
  if (o.refs || !o.owned) return;
  if (auto hook = g_delete_hooks[size_t(o.kind)]) hook(it->first);
  if (!o.name.empty()) g_names.erase(o.name);
  const uint32_t slot = it->first - objhdr::BODY;
  std::memset(uc2_mem + slot, 0, SLOT);
  g_free_slots.push_back(slot);
  g_objs.erase(it);
}

uint32_t new_handle(uint32_t va) {
  uint32_t h;
  if (!g_free_handles.empty()) {
    h = *g_free_handles.begin();
    g_free_handles.erase(g_free_handles.begin());
  } else {
    if (g_next_handle >= 0x7FFFFFFCu) return 0;
    h = g_next_handle;
    g_next_handle += 4;
  }
  g_handles[h] = va;
  Obj &o = g_objs.at(va);
  o.refs++;
  o.handles++;
  mirror(va, o);
  return h;
}

// The calling thread's object (NtCurrentThread), entered on first use.
uint32_t current_thread_object() {
  GuestThread *t = thread::current();
  if (!t) return 0;
  g_objs.try_emplace(t->ethread, Obj{ObKind::Thread, false, 0, 0, {}});
  return t->ethread;
}

}  // namespace

uint32_t type_object(ObKind k) {
  const uint32_t ord = type_ordinal(k);
  return ord ? kdata_va(ord) : 0;
}

void set_delete_hook(ObKind k, void (*fn)(uint32_t va)) { g_delete_hooks[size_t(k)] = fn; }

uint32_t ob_create(ObKind k, uint32_t body_size, const std::string &name, bool *existing) {
  if (body_size > SLOT - objhdr::BODY) fatal(74, "kernel object body larger than its slot");
  std::string key = name;
  for (char &ch : key) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  std::lock_guard<std::mutex> lk(g_mu);
  if (existing) *existing = false;
  if (!key.empty()) {
    auto n = g_names.find(key);
    if (n != g_names.end()) {
      if (existing) *existing = true;
      return g_objs.at(n->second).kind == k ? n->second : 0;
    }
  }
  const uint32_t slot = alloc_slot();
  if (!slot) return 0;
  std::memset(uc2_mem + slot, 0, SLOT);
  const uint32_t va = slot + objhdr::BODY;
  M32(slot + objhdr::Type) = type_object(k);
  g_objs[va] = Obj{k, true, 0, 0, key};
  if (!key.empty()) g_names[key] = va;
  return va;
}

uint32_t ob_open(uint32_t va) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_objs.count(va)) return 0;
  return new_handle(va);
}

uint32_t ob_reference_by_handle(uint32_t h, uint32_t type_va, uint32_t *va, ObKind *kind) {
  std::lock_guard<std::mutex> lk(g_mu);
  uint32_t v;
  if (h == CURRENT_THREAD_HANDLE) {
    v = current_thread_object();
    if (!v) return STATUS_INVALID_HANDLE;
  } else {
    auto it = g_handles.find(h);
    if (it == g_handles.end()) return STATUS_INVALID_HANDLE;
    v = it->second;
  }
  Obj &o = g_objs.at(v);
  if (type_va && type_va != type_object(o.kind)) return STATUS_OBJECT_TYPE_MISMATCH;
  o.refs++;
  mirror(v, o);
  *va = v;
  if (kind) *kind = o.kind;
  return STATUS_SUCCESS;
}

void ob_reference(uint32_t va) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_objs.find(va);
  if (it == g_objs.end()) return;
  it->second.refs++;
  mirror(va, it->second);
}

void ob_dereference(uint32_t va) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_objs.find(va);
  if (it == g_objs.end() || it->second.refs == 0) return;
  it->second.refs--;
  mirror(va, it->second);
  maybe_delete(it);
}

uint32_t ob_reference_by_name(const std::string &name, uint32_t type_va, uint32_t *va) {
  std::string key = name;
  for (char &ch : key) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  std::lock_guard<std::mutex> lk(g_mu);
  auto n = g_names.find(key);
  if (n == g_names.end()) return STATUS_OBJECT_NAME_NOT_FOUND;
  Obj &o = g_objs.at(n->second);
  if (type_va && type_va != type_object(o.kind)) return STATUS_OBJECT_TYPE_MISMATCH;
  o.refs++;
  mirror(n->second, o);
  *va = n->second;
  return STATUS_SUCCESS;
}

uint32_t ob_close(uint32_t h) {
  // Closing the pseudo-handle is a no-op, as in NT.
  if (h == CURRENT_THREAD_HANDLE) return STATUS_SUCCESS;
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_handles.find(h);
  if (it == g_handles.end()) return STATUS_INVALID_HANDLE;
  const uint32_t va = it->second;
  g_handles.erase(it);
  g_free_handles.insert(h);
  auto o = g_objs.find(va);
  o->second.handles--;
  o->second.refs--;
  mirror(va, o->second);
  maybe_delete(o);
  return STATUS_SUCCESS;
}

uint32_t thread_handle_create(GuestThread &t) {
  std::lock_guard<std::mutex> lk(g_mu);
  // A new thread may reuse the KTHREAD address of an ended one.
  g_objs[t.ethread] = Obj{ObKind::Thread, false, 0, 0, {}};
  return new_handle(t.ethread);
}

GuestThread *thread_from_handle(uint32_t h) {
  uint32_t va;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_handles.find(h);
    if (it == g_handles.end() || g_objs.at(it->second).kind != ObKind::Thread) return nullptr;
    va = it->second;
  }
  return thread::from_kthread(va);
}

}  // namespace uc2rt::kernel

// ---- Kernel exports ------------------------------------------------------------

using namespace uc2rt;
using namespace uc2rt::kernel;

namespace {

// OBJECT_TYPE contents of the type-object exports the game imports
// (ObReferenceObjectByHandle's ObjectType argument; only their addresses
// matter to the runtime). The procedures are kernel-internal; PoolTag is
// NT's tag for the type.
void init_type(uint8_t *host, uint32_t tag) { std::memcpy(host + objtype::PoolTag, &tag, 4); }
void init_event_type(uint8_t *host, uint32_t, uint32_t) { init_type(host, 0x6E657645); }   // 'Even'
void init_thread_type(uint8_t *host, uint32_t, uint32_t) { init_type(host, 0x65726854); }  // 'Thre'

}  // namespace

UC2_KDATA(ExEventObjectType, 0, init_event_type);
UC2_KDATA(PsThreadObjectType, 0, init_thread_type);

// ObReferenceObjectByHandle(HANDLE Handle, POBJECT_TYPE ObjectType OPTIONAL,
//   OUT PVOID *ReturnedObject)
UC2_KERNEL(ObReferenceObjectByHandle) {
  uint32_t va = 0;
  const uint32_t st = ob_reference_by_handle(a[0], a[1], &va, nullptr);
  M32(a[2]) = st == STATUS_SUCCESS ? va : 0;
  return st;
}

// NtClose(HANDLE Handle)
UC2_KERNEL(NtClose) { return ob_close(a[0]); }

// NtDuplicateObject(HANDLE SourceHandle, OUT PHANDLE TargetHandle, ULONG Options)
UC2_KERNEL(NtDuplicateObject) {
  uint32_t va = 0;
  const uint32_t st = ob_reference_by_handle(a[0], 0, &va, nullptr);
  if (st != STATUS_SUCCESS) return st;
  const uint32_t h = ob_open(va);
  ob_dereference(va);
  if (!h) return STATUS_INSUFFICIENT_RESOURCES;
  M32(a[1]) = h;
  if (a[2] & DUPLICATE_CLOSE_SOURCE) ob_close(a[0]);
  return STATUS_SUCCESS;
}
