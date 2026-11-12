// NT file I/O over the namespace in fs/vfs.h (Task 6).
//
// - File objects are runtime-created objects (ObKind::File); their host state
//   lives in g_files, keyed by the object's body VA, and is dropped by the
//   object manager's delete hook with the last reference.
// - All I/O completes synchronously: STATUS_PENDING is never returned. The
//   optional Event is signalled and the optional ApcRoutine is queued to the
//   caller as a user APC, ApcRoutine(ApcContext, IoStatusBlock, 0), which runs
//   at its next alertable wait.
// - g_mu guards g_files and is held for whole operations (host I/O included);
//   it is never held while calling guest code, waiting, or yielding.
// - Xbox names are ANSI OBJECT_STRINGs ({USHORT Length, MaximumLength; PCHAR
//   Buffer}); structure layouts follow nxdk's xboxkrnl.h (MSVC i386).
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "cpu/thread.h"
#include "fs/ini_tweaks.h"
#include "fs/paths.h"
#include "fs/vfs.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

using namespace uc2rt;
using namespace uc2rt::kernel;

namespace uc2rt::kernel {
uint32_t pool_alloc(uint32_t bytes);
}

namespace {

// Access rights, dispositions, options, Information values.
constexpr uint32_t FILE_WRITE_DATA = 0x2, FILE_APPEND_DATA = 0x4,
                   FILE_WRITE_EA = 0x10, FILE_WRITE_ATTRIBUTES = 0x100, DELETE = 0x10000,
                   GENERIC_ALL = 0x10000000, GENERIC_WRITE = 0x40000000;
constexpr uint32_t WRITE_ACCESS =
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | GENERIC_ALL | GENERIC_WRITE;
constexpr uint32_t FILE_SUPERSEDE = 0, FILE_OPEN = 1, FILE_CREATE = 2, FILE_OVERWRITE = 4,
                   FILE_OVERWRITE_IF = 5;
constexpr uint32_t FILE_DIRECTORY_FILE = 0x1, FILE_NON_DIRECTORY_FILE = 0x40, FILE_DELETE_ON_CLOSE = 0x1000;
constexpr uint32_t FILE_SUPERSEDED = 0, FILE_OPENED = 1, FILE_CREATED = 2, FILE_OVERWRITTEN = 3;

// FILE_INFORMATION_CLASS / FS_INFORMATION_CLASS values used here.
enum : uint32_t {
  FileDirectoryInformation = 1, FileBasicInformation = 4, FileStandardInformation = 5,
  FileInternalInformation = 6, FileEaInformation = 7, FileAccessInformation = 8, FileNameInformation = 9,
  FileRenameInformation = 10, FileDispositionInformation = 13, FilePositionInformation = 14,
  FileModeInformation = 16, FileAlignmentInformation = 17, FileAllocationInformation = 19,
  FileEndOfFileInformation = 20, FileNetworkOpenInformation = 34
};
enum : uint32_t {
  FileFsVolumeInformation = 1, FileFsSizeInformation = 3, FileFsDeviceInformation = 4,
  FileFsAttributeInformation = 5, FileFsFullSizeInformation = 7
};

struct File {
  fs::Resolved where;
  std::string nt_path;    // canonical NT path as opened (for children and FileNameInformation)
  std::string host_path;  // host-backed files and directories
  bool dir = false;
  int fd = -1;
  uint64_t pos = 0;
  uint32_t access = 0;
  uint32_t mode = 0;      // CreateOptions
  bool delete_on_close = false;
  // Directory enumeration.
  bool scanned = false;
  std::vector<fs::Entry> entries;
  size_t next = 0;
  std::string pattern;
};

std::mutex &g_mu = *new std::mutex;
std::map<uint32_t, File> &g_files = *new std::map<uint32_t, File>;  // object body VA -> state
std::map<uint32_t, std::string> &g_link_objs = *new std::map<uint32_t, std::string>;  // symlink objects

void on_file_deleted(uint32_t va) {
  // Object-manager lock held: no ob_* calls here.
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_files.find(va);
  if (it == g_files.end()) return;
  File &f = it->second;
  if (f.fd >= 0) ::close(f.fd);
  if (f.delete_on_close && !f.host_path.empty()) {
    if (f.dir ? ::rmdir(f.host_path.c_str()) : ::unlink(f.host_path.c_str()))
      log("delete-on-close %s failed: %s", f.host_path.c_str(), std::strerror(errno));
  }
  g_files.erase(it);
}

void on_link_deleted(uint32_t va) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_link_objs.erase(va);
}

struct HookInstaller {
  HookInstaller() {
    set_delete_hook(ObKind::File, on_file_deleted);
    set_delete_hook(ObKind::SymLink, on_link_deleted);
  }
} g_hook_installer;

std::string ostring(uint32_t va) {
  if (!va) return {};
  const uint16_t len = M16(va);
  const uint32_t buf = M32(va + 4);
  if (!buf || !len) return {};
  return std::string(reinterpret_cast<const char *>(uc2_mem + buf), len);
}

void set_iosb(uint32_t iosb, uint32_t status, uint32_t info) {
  if (!iosb) return;
  M32(iosb) = status;
  M32(iosb + 4) = info;
}

// Handle -> file state (and a pointer reference, dropped by the caller).
struct FileRef {
  uint32_t va = 0;
  File *f = nullptr;
  uint32_t status = STATUS_SUCCESS;
  explicit FileRef(uint32_t handle) {
    ObKind k;
    status = ob_reference_by_handle(handle, 0, &va, &k);
    if (status != STATUS_SUCCESS) return;
    if (k != ObKind::File) {
      status = STATUS_OBJECT_TYPE_MISMATCH;
      return;
    }
    auto it = g_files.find(va);  // caller holds g_mu
    if (it == g_files.end()) status = STATUS_INVALID_HANDLE;
    else f = &it->second;
  }
  ~FileRef() {
    if (va) ob_dereference(va);
  }
};

// Completes an asynchronous-style request: IoStatusBlock, Event, ApcRoutine.
// Called without g_mu.
uint32_t complete(uint32_t status, uint32_t info, uint32_t iosb, uint32_t event, uint32_t apc, uint32_t apc_ctx) {
  set_iosb(iosb, status, info);
  if (event) {
    uint32_t ev = 0;
    if (ob_reference_by_handle(event, type_object(ObKind::Event), &ev, nullptr) == STATUS_SUCCESS) {
      set_event(ev);
      ob_dereference(ev);
    }
  }
  if (apc) {
    GuestThread *t = thread::current();
    if (!t || !queue_user_apc(t, apc, apc_ctx, iosb, 0))
      fatal(74, "I/O completion APC requested by a thread that cannot receive it");
  }
  return status;
}

// Full NT path of OBJECT_ATTRIBUTES (RootDirectory + ObjectName).
uint32_t attr_path(uint32_t oa, std::string *out) {
  if (!oa) return STATUS_INVALID_PARAMETER;
  std::string name = ostring(M32(oa + objattr::ObjectName));
  const uint32_t root = M32(oa + objattr::RootDirectory);
  // XAPI's pseudo-handles for object directories: ObDosDevicesDirectory()
  // (-3, \??\, the drive letters) and ObWin32NamedObjectsDirectory() (-4).
  if (root == 0xFFFFFFFDu) {
    name = "\\??\\" + name;
  } else if (root == 0xFFFFFFFCu) {
    name = "\\BaseNamedObjects\\" + name;
  } else if (root) {
    std::lock_guard<std::mutex> lk(g_mu);
    FileRef r(root);
    if (r.status != STATUS_SUCCESS) return r.status;
    if (!r.f->dir) return STATUS_NOT_A_DIRECTORY;
    name = r.f->nt_path + "\\" + name;
  }
  if (name.empty()) return STATUS_OBJECT_NAME_INVALID;
  *out = fs::normalize(name);
  return STATUS_SUCCESS;
}

void fill_times(uint8_t *p, int64_t t) {
  for (int i = 0; i < 4; i++) std::memcpy(p + 8 * i, &t, 8);
}

uint64_t alloc_size(const fs::Entry &e, bool fatx) {
  const uint64_t unit = fatx ? 16384 : 2048;
  return (e.size + unit - 1) / unit * unit;
}

// FILE_NETWORK_OPEN_INFORMATION (56 bytes).
void put_network_open(uint32_t va, const fs::Entry &e, bool fatx) {
  uint8_t *p = uc2_mem + va;
  std::memset(p, 0, 56);
  fill_times(p, e.mtime);
  const uint64_t a = alloc_size(e, fatx), s = e.size;
  std::memcpy(p + 32, &a, 8);
  std::memcpy(p + 40, &s, 8);
  std::memcpy(p + 48, &e.attrs, 4);
}

// The current state of an open file, for the query classes.
bool file_entry(File &f, fs::Entry *e) {
  if (f.fd >= 0) {
    struct stat st;
    if (::fstat(f.fd, &st) != 0) return false;
    e->name = f.where.rel.empty() ? std::string() : f.where.rel.back();
    e->dir = false;
    e->size = uint64_t(st.st_size);
    e->attrs = f.where.readonly ? 0x81u : 0x80u;
    e->mtime = fs::nt_time(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    return true;
  }
  return fs::lookup(f.where, e, nullptr, nullptr);
}

uint32_t open_or_create(uint32_t out_handle, uint32_t access, uint32_t oa, uint32_t iosb, uint32_t disposition,
                        uint32_t options, uint32_t alloc_size_ptr) {
  std::string path;
  uint32_t st = attr_path(oa, &path);
  if (st != STATUS_SUCCESS) {
    set_iosb(iosb, st, 0);
    return st;
  }
  fs::Resolved r;
  st = fs::resolve(path, &r);
  auto fail = [&](uint32_t s) {
    log("open %s -> %s", path.c_str(), s == STATUS_OBJECT_NAME_NOT_FOUND ? "not found" : "error");
    log("open %s status 0x%08x", path.c_str(), s);
    set_iosb(iosb, s, 0);
    return s;
  };
  if (st != STATUS_SUCCESS) return fail(st);
  if (disposition > FILE_OVERWRITE_IF) return fail(STATUS_INVALID_PARAMETER);

  fs::Entry e;
  std::string host;
  bool parent_ok = false;
  const bool exists = fs::lookup(r, &e, &host, &parent_ok);
  const bool wants_write = (access & WRITE_ACCESS) != 0 || (options & FILE_DELETE_ON_CLOSE) ||
                           disposition == FILE_SUPERSEDE || disposition == FILE_OVERWRITE ||
                           disposition == FILE_OVERWRITE_IF || (!exists && disposition != FILE_OPEN);
  if (r.readonly && wants_write) {
    if (!exists && (disposition == FILE_OPEN || disposition == FILE_OVERWRITE))
      return fail(parent_ok ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND);
    return fail(STATUS_ACCESS_DENIED);
  }

  uint32_t info = FILE_OPENED;
  bool truncate = false, create = false;
  if (exists) {
    switch (disposition) {
      case FILE_CREATE: return fail(STATUS_OBJECT_NAME_COLLISION);
      case FILE_SUPERSEDE: truncate = true; info = FILE_SUPERSEDED; break;
      case FILE_OVERWRITE:
      case FILE_OVERWRITE_IF: truncate = true; info = FILE_OVERWRITTEN; break;
      default: break;
    }
    if ((options & FILE_DIRECTORY_FILE) && !e.dir) return fail(STATUS_NOT_A_DIRECTORY);
    if ((options & FILE_NON_DIRECTORY_FILE) && e.dir) return fail(STATUS_FILE_IS_A_DIRECTORY);
    if (e.dir && truncate) return fail(STATUS_FILE_IS_A_DIRECTORY);
  } else {
    if (disposition == FILE_OPEN || disposition == FILE_OVERWRITE)
      return fail(parent_ok ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND);
    if (!parent_ok || r.kind != fs::Resolved::Host) return fail(STATUS_OBJECT_PATH_NOT_FOUND);
    create = true;
    info = FILE_CREATED;
  }

  File f;
  f.where = r;
  f.nt_path = path;
  f.access = access;
  f.mode = options;
  f.delete_on_close = (options & FILE_DELETE_ON_CLOSE) != 0;
  f.host_path = host;
  if (create) {
    if (options & FILE_DIRECTORY_FILE) {
      if (::mkdir(host.c_str(), 0755) != 0) return fail(STATUS_ACCESS_DENIED);
      f.dir = true;
    } else {
      f.fd = ::open(host.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
      if (f.fd < 0) return fail(errno == ENOSPC ? STATUS_DISK_FULL : STATUS_ACCESS_DENIED);
      if (alloc_size_ptr) {
        const uint64_t want = uint64_t(M32(alloc_size_ptr)) | (uint64_t(M32(alloc_size_ptr + 4)) << 32);
        (void)want;  // FATX preallocates; the host file grows on write.
      }
    }
  } else if (e.dir) {
    f.dir = true;
  } else if (!host.empty()) {
    const bool rw = !r.readonly && ((access & WRITE_ACCESS) || truncate);
    if (!r.readonly && !truncate) fs::apply_ini_tweaks(host);
    f.fd = ::open(host.c_str(), (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC | (truncate ? O_TRUNC : 0));
    if (f.fd < 0) return fail(STATUS_ACCESS_DENIED);
  }

  const uint32_t va = ob_create(ObKind::File, 0x10, "", nullptr);
  if (!va) {
    if (f.fd >= 0) ::close(f.fd);
    return fail(STATUS_INSUFFICIENT_RESOURCES);
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_files[va] = std::move(f);
  }
  const uint32_t h = ob_open(va);
  if (!h) return fail(STATUS_INSUFFICIENT_RESOURCES);
  M32(out_handle) = h;
  log("open %s -> %s%s (handle 0x%x, info %u)", path.c_str(), r.device.c_str(),
      host.empty() ? "" : (" " + host).c_str(), h, info);
  set_iosb(iosb, STATUS_SUCCESS, info);
  return STATUS_SUCCESS;
}

uint64_t le64(uint32_t va) { return uint64_t(M32(va)) | (uint64_t(M32(va + 4)) << 32); }

// FILE_USE_FILE_POINTER_POSITION / FILE_WRITE_TO_END_OF_FILE.
constexpr uint64_t USE_POSITION = 0xFFFFFFFFFFFFFFFEull, TO_END = 0xFFFFFFFFFFFFFFFFull;

uint32_t do_read(uint32_t handle, uint32_t buf, uint32_t len, uint32_t offp, uint32_t *n_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  FileRef r(handle);
  if (r.status != STATUS_SUCCESS) return r.status;
  File &f = *r.f;
  if (f.dir) return STATUS_INVALID_DEVICE_REQUEST;
  uint64_t off = offp ? le64(offp) : USE_POSITION;
  if (off == USE_POSITION) off = f.pos;
  int64_t n;
  if (f.fd >= 0) {
    n = ::pread(f.fd, uc2_mem + buf, len, off_t(off));
    if (n < 0) return STATUS_ACCESS_DENIED;
  } else {
    const std::string p = [&] {
      std::string s;
      for (size_t i = 0; i < f.where.rel.size(); i++) s += (i ? "/" : "") + f.where.rel[i];
      return s;
    }();
    n = uc2fs_read(fs::disc(), p.c_str(), off, uc2_mem + buf, len);
    if (n < 0) return STATUS_END_OF_FILE;
  }
  if (n == 0 && len > 0) {
    *n_out = 0;
    return STATUS_END_OF_FILE;
  }
  f.pos = off + uint64_t(n);
  *n_out = uint32_t(n);
  return STATUS_SUCCESS;
}

uint32_t do_write(uint32_t handle, uint32_t buf, uint32_t len, uint32_t offp, uint32_t *n_out) {
  std::lock_guard<std::mutex> lk(g_mu);
  FileRef r(handle);
  if (r.status != STATUS_SUCCESS) return r.status;
  File &f = *r.f;
  if (f.dir) return STATUS_INVALID_DEVICE_REQUEST;
  if (f.fd < 0 || f.where.readonly) return STATUS_ACCESS_DENIED;
  uint64_t off = offp ? le64(offp) : USE_POSITION;
  if (off == USE_POSITION) off = f.pos;
  if (off == TO_END) {
    struct stat st;
    off = ::fstat(f.fd, &st) == 0 ? uint64_t(st.st_size) : 0;
  }
  const int64_t n = ::pwrite(f.fd, uc2_mem + buf, len, off_t(off));
  if (n < 0) return errno == ENOSPC ? STATUS_DISK_FULL : STATUS_ACCESS_DENIED;
  f.pos = off + uint64_t(n);
  *n_out = uint32_t(n);
  return STATUS_SUCCESS;
}

[[noreturn]] void unsupported(const char *what, uint32_t code) {
  char buf[160];
  std::snprintf(buf, sizeof buf, "%s (code 0x%08x) is not supported by the runtime", what, code);
  fatal(70, buf);
}

void init_file_type(uint8_t *host, uint32_t, uint32_t) {
  const uint32_t tag = 0x656C6946;  // 'File'
  std::memcpy(host + objtype::PoolTag, &tag, 4);
}

}  // namespace

UC2_KDATA(IoFileObjectType, 0, init_file_type);

// NtCreateFile(OUT PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
//   OUT PIO_STATUS_BLOCK IoStatusBlock, PLARGE_INTEGER AllocationSize OPTIONAL, ULONG FileAttributes,
//   ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions)
UC2_KERNEL(NtCreateFile) { return open_or_create(a[0], a[1], a[2], a[3], a[7], a[8], a[4]); }

// NtOpenFile(OUT PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
//   OUT PIO_STATUS_BLOCK IoStatusBlock, ULONG ShareAccess, ULONG OpenOptions)
UC2_KERNEL(NtOpenFile) { return open_or_create(a[0], a[1], a[2], a[3], FILE_OPEN, a[5], 0); }

// NtReadFile(HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
//   OUT PIO_STATUS_BLOCK IoStatusBlock, OUT PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset)
UC2_KERNEL(NtReadFile) {
  uint32_t n = 0;
  const uint32_t st = do_read(a[0], a[5], a[6], a[7], &n);
  // UC2_IO_LOG=1: every read (handle, offset, length, result, event, APC).
  static const bool io_log = [] {
    const char *v = std::getenv("UC2_IO_LOG");
    return v && *v && *v != '0';
  }();
  if (io_log)
    log("io: read handle 0x%x at %lld, %u bytes -> status 0x%08x, %u read (event 0x%x, apc 0x%08x)", a[0],
        a[7] ? (long long)le64(a[7]) : -1LL, a[6], st, n, a[1], a[2]);
  return complete(st, n, a[4], a[1], st == STATUS_SUCCESS || st == STATUS_END_OF_FILE ? a[2] : 0, a[3]);
}

// NtWriteFile: same arguments as NtReadFile.
UC2_KERNEL(NtWriteFile) {
  uint32_t n = 0;
  const uint32_t st = do_write(a[0], a[5], a[6], a[7], &n);
  return complete(st, n, a[4], a[1], st == STATUS_SUCCESS ? a[2] : 0, a[3]);
}

// NtQueryInformationFile(HANDLE, OUT PIO_STATUS_BLOCK, OUT PVOID FileInformation, ULONG Length,
//   FILE_INFORMATION_CLASS)
UC2_KERNEL(NtQueryInformationFile) {
  const uint32_t out = a[2], len = a[3], cls = a[4];
  std::lock_guard<std::mutex> lk(g_mu);
  FileRef r(a[0]);
  if (r.status != STATUS_SUCCESS) return complete(r.status, 0, a[1], 0, 0, 0);
  File &f = *r.f;
  fs::Entry e;
  if (!file_entry(f, &e)) e.dir = f.dir;
  auto need = [&](uint32_t n) { return len >= n; };
  uint8_t *p = uc2_mem + out;
  uint32_t info = 0;
  switch (cls) {
    case FileBasicInformation:
      if (!need(40)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::memset(p, 0, 40);
      fill_times(p, e.mtime);
      std::memcpy(p + 32, &e.attrs, 4);
      info = 40;
      break;
    case FileStandardInformation: {
      if (!need(24)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::memset(p, 0, 24);
      const uint64_t al = alloc_size(e, f.where.fatx), sz = e.size;
      std::memcpy(p, &al, 8);
      std::memcpy(p + 8, &sz, 8);
      M32(out + 16) = 1;
      p[20] = f.delete_on_close;
      p[21] = f.dir;
      info = 24;
      break;
    }
    case FileInternalInformation:
      if (!need(8)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = r.va;
      M32(out + 4) = 0;
      info = 8;
      break;
    case FileEaInformation:
      if (!need(4)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = 0;
      info = 4;
      break;
    case FileAccessInformation:
      if (!need(4)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = f.access;
      info = 4;
      break;
    case FileNameInformation: {
      if (!need(4)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::string name;
      for (const auto &c : f.where.rel) name += "\\" + c;
      if (name.empty()) name = "\\";
      M32(out) = uint32_t(name.size());
      const uint32_t room = len - 4;
      std::memcpy(p + 4, name.data(), std::min<size_t>(room, name.size()));
      if (room < name.size()) return complete(STATUS_BUFFER_OVERFLOW, len, a[1], 0, 0, 0);
      info = 4 + uint32_t(name.size());
      break;
    }
    case FilePositionInformation:
      if (!need(8)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::memcpy(p, &f.pos, 8);
      info = 8;
      break;
    case FileModeInformation:
      if (!need(4)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = f.mode & 0x103E;  // the FILE_* mode bits NT reports
      info = 4;
      break;
    case FileAlignmentInformation:
      if (!need(4)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = 0;  // FILE_BYTE_ALIGNMENT
      info = 4;
      break;
    case FileNetworkOpenInformation:
      if (!need(56)) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      put_network_open(out, e, f.where.fatx);
      info = 56;
      break;
    default:
      log("NtQueryInformationFile: class %u not supported (%s)", cls, f.nt_path.c_str());
      return complete(STATUS_INVALID_INFO_CLASS, 0, a[1], 0, 0, 0);
  }
  return complete(STATUS_SUCCESS, info, a[1], 0, 0, 0);
}

// NtSetInformationFile(HANDLE, OUT PIO_STATUS_BLOCK, PVOID FileInformation, ULONG Length,
//   FILE_INFORMATION_CLASS)
UC2_KERNEL(NtSetInformationFile) {
  const uint32_t in = a[2], len = a[3], cls = a[4];
  std::unique_lock<std::mutex> lk(g_mu);
  FileRef r(a[0]);
  if (r.status != STATUS_SUCCESS) return complete(r.status, 0, a[1], 0, 0, 0);
  File &f = *r.f;
  auto st = [&](uint32_t s) {
    set_iosb(a[1], s, 0);
    return s;
  };
  switch (cls) {
    case FilePositionInformation:
      if (len < 8) return st(STATUS_INFO_LENGTH_MISMATCH);
      f.pos = le64(in);
      return st(STATUS_SUCCESS);
    case FileEndOfFileInformation:
    case FileAllocationInformation: {
      if (len < 8) return st(STATUS_INFO_LENGTH_MISMATCH);
      if (f.fd < 0 || f.where.readonly) return st(STATUS_ACCESS_DENIED);
      const uint64_t v = le64(in);
      struct stat s;
      if (::fstat(f.fd, &s) != 0) return st(STATUS_ACCESS_DENIED);
      // Allocation only shrinks the file (growing it reserves space on FATX).
      if (cls == FileEndOfFileInformation || v < uint64_t(s.st_size))
        if (::ftruncate(f.fd, off_t(v)) != 0) return st(errno == ENOSPC ? STATUS_DISK_FULL : STATUS_ACCESS_DENIED);
      return st(STATUS_SUCCESS);
    }
    case FileDispositionInformation:
      if (len < 1) return st(STATUS_INFO_LENGTH_MISMATCH);
      if (f.where.readonly || f.host_path.empty()) return st(STATUS_CANNOT_DELETE);
      if (uc2_mem[in] && f.dir) {
        if (!fs::list(f.where).empty()) return st(STATUS_DIRECTORY_NOT_EMPTY);
      }
      f.delete_on_close = uc2_mem[in] != 0;
      return st(STATUS_SUCCESS);
    case FileBasicInformation: {
      if (len < 40) return st(STATUS_INFO_LENGTH_MISMATCH);
      if (f.where.readonly) return st(STATUS_ACCESS_DENIED);
      const uint64_t wt = le64(in + 16);  // LastWriteTime; 0 = unchanged
      if (wt && !f.host_path.empty()) {
        const int64_t t = int64_t(wt) - 116444736000000000LL;
        timespec ts[2] = {{0, UTIME_OMIT}, {t / 10000000, (t % 10000000) * 100}};
        ::utimensat(AT_FDCWD, f.host_path.c_str(), ts, 0);
      }
      return st(STATUS_SUCCESS);
    }
    case FileRenameInformation: {
      if (len < 12) return st(STATUS_INFO_LENGTH_MISMATCH);
      if (f.where.readonly || f.host_path.empty()) return st(STATUS_ACCESS_DENIED);
      const bool replace = uc2_mem[in] != 0;
      const uint32_t root = M32(in + 4);
      std::string name = ostring(in + 8);
      lk.unlock();  // attr-style resolution takes g_mu
      if (root) {
        std::lock_guard<std::mutex> lk2(g_mu);
        FileRef rr(root);
        if (rr.status != STATUS_SUCCESS) return st(rr.status);
        name = rr.f->nt_path + "\\" + name;
      }
      fs::Resolved to;
      uint32_t s = fs::resolve(fs::normalize(name), &to);
      if (s != STATUS_SUCCESS) return st(s);
      if (to.kind != fs::Resolved::Host || to.readonly || to.host_root != f.where.host_root)
        return st(STATUS_ACCESS_DENIED);  // no cross-device renames, as on FATX
      fs::Entry te;
      std::string th;
      bool pok = false;
      const bool texists = fs::lookup(to, &te, &th, &pok);
      if (!texists && !pok) return st(STATUS_OBJECT_PATH_NOT_FOUND);
      if (texists && !replace) return st(STATUS_OBJECT_NAME_COLLISION);
      if (::rename(f.host_path.c_str(), th.c_str()) != 0) return st(STATUS_ACCESS_DENIED);
      std::lock_guard<std::mutex> lk3(g_mu);
      f.host_path = th;
      f.where = to;
      f.nt_path = fs::normalize(name);
      return st(STATUS_SUCCESS);
    }
    default:
      log("NtSetInformationFile: class %u not supported (%s)", cls, f.nt_path.c_str());
      return st(STATUS_INVALID_INFO_CLASS);
  }
}

// NtQueryVolumeInformationFile(HANDLE, OUT PIO_STATUS_BLOCK, OUT PVOID FsInformation, ULONG Length,
//   FS_INFORMATION_CLASS)
UC2_KERNEL(NtQueryVolumeInformationFile) {
  const uint32_t out = a[2], len = a[3], cls = a[4];
  std::lock_guard<std::mutex> lk(g_mu);
  FileRef r(a[0]);
  if (r.status != STATUS_SUCCESS) return complete(r.status, 0, a[1], 0, 0, 0);
  const File &f = *r.f;
  const bool fatx = f.where.fatx;
  // Free space: the host file system's, capped to what a FATX partition could hold.
  uint64_t total_units, avail_units;
  const uint32_t spau = fatx ? 32 : 1, bps = fatx ? 512 : 2048;
  if (fatx) {
    struct statvfs sv{};
    const uint64_t unit = uint64_t(spau) * bps;
    if (::statvfs(f.where.host_root.c_str(), &sv) == 0) {
      total_units = std::min<uint64_t>(uint64_t(sv.f_blocks) * sv.f_frsize / unit, 0x10000000ull);
      avail_units = std::min<uint64_t>(uint64_t(sv.f_bavail) * sv.f_frsize / unit, total_units);
    } else {
      total_units = avail_units = 0;
    }
  } else {
    total_units = 7825184ull * 2048 / bps;  // a dual-layer Xbox game partition
    avail_units = 0;
  }
  uint8_t *p = uc2_mem + out;
  uint32_t info = 0;
  switch (cls) {
    case FileFsSizeInformation:
      if (len < 24) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::memcpy(p, &total_units, 8);
      std::memcpy(p + 8, &avail_units, 8);
      M32(out + 16) = spau;
      M32(out + 20) = bps;
      info = 24;
      break;
    case FileFsFullSizeInformation:
      if (len < 32) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::memcpy(p, &total_units, 8);
      std::memcpy(p + 8, &avail_units, 8);
      std::memcpy(p + 16, &avail_units, 8);
      M32(out + 24) = spau;
      M32(out + 28) = bps;
      info = 32;
      break;
    case FileFsDeviceInformation:
      if (len < 8) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = fatx ? 0x07 : 0x02;          // FILE_DEVICE_DISK / FILE_DEVICE_CD_ROM
      M32(out + 4) = fatx ? 0 : 0x3;          // FILE_REMOVABLE_MEDIA | FILE_READ_ONLY_DEVICE
      info = 8;
      break;
    case FileFsVolumeInformation: {
      if (len < 18) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      std::memset(p, 0, 18);
      M32(out + 8) = fatx ? 0x55433245u : 0x55433244u;  // stable serial numbers
      info = 18;
      break;
    }
    case FileFsAttributeInformation: {
      const std::string name = fatx ? "FATX" : "XDVDFS";
      if (len < 12) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[1], 0, 0, 0);
      M32(out) = fatx ? 0x2 : 0x80002;  // FILE_CASE_PRESERVED_NAMES (+ FILE_READ_ONLY_VOLUME)
      M32(out + 4) = fatx ? 42 : 255;  // MaximumComponentNameLength
      M32(out + 8) = uint32_t(name.size());
      const uint32_t room = len - 12;
      std::memcpy(p + 12, name.data(), std::min<size_t>(room, name.size()));
      if (room < name.size()) return complete(STATUS_BUFFER_OVERFLOW, len, a[1], 0, 0, 0);
      info = 12 + uint32_t(name.size());
      break;
    }
    default:
      log("NtQueryVolumeInformationFile: class %u not supported (%s)", cls, f.nt_path.c_str());
      return complete(STATUS_INVALID_INFO_CLASS, 0, a[1], 0, 0, 0);
  }
  return complete(STATUS_SUCCESS, info, a[1], 0, 0, 0);
}

// NtQueryDirectoryFile(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID ApcContext, OUT PIO_STATUS_BLOCK,
//   OUT PVOID FileInformation, ULONG Length, FILE_INFORMATION_CLASS, POBJECT_STRING FileName,
//   BOOLEAN RestartScan)
// Returns one FILE_DIRECTORY_INFORMATION entry per call, as the Xbox's file
// systems do (XAPI's FindFirstFile/FindNextFile read one entry per call).
UC2_KERNEL(NtQueryDirectoryFile) {
  const uint32_t out = a[5], len = a[6], cls = a[7];
  uint32_t st, info = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    FileRef r(a[0]);
    if (r.status != STATUS_SUCCESS) return complete(r.status, 0, a[4], a[1], 0, 0);
    File &f = *r.f;
    if (!f.dir) return complete(STATUS_INVALID_PARAMETER, 0, a[4], a[1], 0, 0);
    if (cls != FileDirectoryInformation) {
      log("NtQueryDirectoryFile: class %u not supported", cls);
      return complete(STATUS_INVALID_INFO_CLASS, 0, a[4], a[1], 0, 0);
    }
    if (len < 64) return complete(STATUS_INFO_LENGTH_MISMATCH, 0, a[4], a[1], 0, 0);
    const bool first = !f.scanned || (a[9] & 0xFF);
    if (first) {
      f.pattern = a[8] ? ostring(a[8]) : f.pattern;
      if (!f.scanned && !a[8]) f.pattern = "*";
      f.entries.clear();
      for (auto &e : fs::list(f.where))
        if (fs::wildcard_match(f.pattern, e.name)) f.entries.push_back(std::move(e));
      f.next = 0;
      f.scanned = true;
    }
    if (f.next >= f.entries.size()) {
      st = first ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
    } else {
      const fs::Entry &e = f.entries[f.next];
      uint8_t *p = uc2_mem + out;
      std::memset(p, 0, 64);
      M32(out + 4) = uint32_t(f.next);
      fill_times(p + 8, e.mtime);
      const uint64_t sz = e.size, al = alloc_size(e, f.where.fatx);
      std::memcpy(p + 40, &sz, 8);
      std::memcpy(p + 48, &al, 8);
      M32(out + 56) = e.attrs;
      M32(out + 60) = uint32_t(e.name.size());
      if (len - 64 < e.name.size()) {
        st = STATUS_BUFFER_OVERFLOW;
        info = 64;
      } else {
        std::memcpy(p + 64, e.name.data(), e.name.size());
        f.next++;
        st = STATUS_SUCCESS;
        info = 64 + uint32_t(e.name.size());
      }
    }
  }
  return complete(st, info, a[4], a[1], st == STATUS_SUCCESS ? a[2] : 0, a[3]);
}

// NtQueryFullAttributesFile(POBJECT_ATTRIBUTES, OUT PFILE_NETWORK_OPEN_INFORMATION)
UC2_KERNEL(NtQueryFullAttributesFile) {
  std::string path;
  uint32_t st = attr_path(a[0], &path);
  if (st != STATUS_SUCCESS) return st;
  fs::Resolved r;
  st = fs::resolve(path, &r);
  if (st != STATUS_SUCCESS) return st;
  fs::Entry e;
  bool pok = false;
  if (!fs::lookup(r, &e, nullptr, &pok)) return pok ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
  put_network_open(a[1], e, r.fatx);
  return STATUS_SUCCESS;
}

// NtDeleteFile(POBJECT_ATTRIBUTES)
UC2_KERNEL(NtDeleteFile) {
  std::string path;
  uint32_t st = attr_path(a[0], &path);
  if (st != STATUS_SUCCESS) return st;
  fs::Resolved r;
  st = fs::resolve(path, &r);
  if (st != STATUS_SUCCESS) return st;
  fs::Entry e;
  std::string host;
  bool pok = false;
  if (!fs::lookup(r, &e, &host, &pok)) return pok ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
  if (r.readonly || host.empty()) return STATUS_CANNOT_DELETE;
  if (e.dir) {
    if (!fs::list(r).empty()) return STATUS_DIRECTORY_NOT_EMPTY;
    return ::rmdir(host.c_str()) == 0 ? STATUS_SUCCESS : STATUS_CANNOT_DELETE;
  }
  return ::unlink(host.c_str()) == 0 ? STATUS_SUCCESS : STATUS_CANNOT_DELETE;
}

// NtFlushBuffersFile(HANDLE, OUT PIO_STATUS_BLOCK)
UC2_KERNEL(NtFlushBuffersFile) {
  std::lock_guard<std::mutex> lk(g_mu);
  FileRef r(a[0]);
  if (r.status != STATUS_SUCCESS) return complete(r.status, 0, a[1], 0, 0, 0);
  if (r.f->fd >= 0) ::fsync(r.f->fd);
  set_iosb(a[1], STATUS_SUCCESS, 0);
  return STATUS_SUCCESS;
}

// NtFsControlFile / NtDeviceIoControlFile(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID ApcContext,
//   OUT PIO_STATUS_BLOCK, ULONG Code, PVOID In, ULONG InLen, PVOID Out, ULONG OutLen)
// Raw volume and device control. No control code is known to be needed yet;
// each one reached is implemented when the boot reaches it (Task 10).
UC2_KERNEL(NtFsControlFile) { unsupported("NtFsControlFile", a[5]); }
UC2_KERNEL(NtDeviceIoControlFile) { unsupported("NtDeviceIoControlFile", a[5]); }
UC2_KERNEL(IoSynchronousDeviceIoControlRequest) { unsupported("IoSynchronousDeviceIoControlRequest", a[0]); }

// The I/O manager's driver-side exports. The runtime has no driver stack;
// reaching one of these means the game builds IRPs for a device itself.
UC2_KERNEL(IoBuildSynchronousFsdRequest) { unsupported("IoBuildSynchronousFsdRequest", a[0]); }
UC2_KERNEL(IoSynchronousFsdRequest) { unsupported("IoSynchronousFsdRequest", a[0]); }
UC2_KERNEL(IofCallDriver) { unsupported("IofCallDriver", 0); }
UC2_KERNEL(IofCompleteRequest) { unsupported("IofCompleteRequest", 0); }
UC2_KERNEL(IoInvalidDeviceRequest) { unsupported("IoInvalidDeviceRequest", 0); }
UC2_KERNEL(IoStartNextPacket) { unsupported("IoStartNextPacket", 0); }
UC2_KERNEL(IoStartPacket) { unsupported("IoStartPacket", 0); }
UC2_KERNEL(IoMarkIrpMustComplete) { unsupported("IoMarkIrpMustComplete", 0); }

// IoCreateDevice(PDRIVER_OBJECT DriverObject, ULONG DeviceExtensionSize, POBJECT_STRING DeviceName,
//   DEVICE_TYPE DeviceType, BOOLEAN Exclusive, OUT PDEVICE_OBJECT *DeviceObject)
// Drivers linked into the title (XAPI's memory-unit driver creates \Device\MU_0-7)
// create their device objects at start-up. The object is built in guest
// memory with the Xbox DEVICE_OBJECT layout (nxdk, MSVC i386). No I/O is ever
// routed to it: the runtime has no such hardware, so the devices stay idle.
UC2_KERNEL(IoCreateDevice) {
  constexpr uint32_t SIZE = 0x4C;  // sizeof(DEVICE_OBJECT)
  static std::map<std::string, uint32_t> &names = *new std::map<std::string, uint32_t>;
  const std::string name = ostring(a[2]);
  const std::string key = fs::fold(fs::normalize(name));
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!name.empty() && names.count(key)) return STATUS_OBJECT_NAME_COLLISION;
  }
  const uint32_t ext = (a[1] + 7u) & ~7u;
  const uint32_t dev = pool_alloc(SIZE + ext);
  if (!dev) return STATUS_INSUFFICIENT_RESOURCES;
  M16(dev + 0x00) = 3;                       // Type: IO_TYPE_DEVICE
  M16(dev + 0x02) = SIZE;                    // Size
  M32(dev + 0x08) = a[0];                    // DriverObject
  M32(dev + 0x0C) = dev;                     // MountedOrSelfDevice
  M32(dev + 0x14) = 0x80u | ((a[4] & 0xFF) ? 0x8u : 0u);  // DO_DEVICE_INITIALIZING | DO_EXCLUSIVE
  M32(dev + 0x18) = ext ? dev + SIZE : 0;    // DeviceExtension
  uc2_mem[dev + 0x1C] = uint8_t(a[3]);       // DeviceType
  uc2_mem[dev + 0x1E] = 1;                   // StackSize
  M16(dev + 0x28) = 0x14;                    // DeviceQueue.Type: IO_TYPE_DEVICE_QUEUE
  M16(dev + 0x2A) = 0x10;                    // DeviceQueue.Size
  M32(dev + 0x2C) = dev + 0x2C;              // DeviceQueue.DeviceListHead (empty)
  M32(dev + 0x30) = dev + 0x2C;
  uc2_mem[dev + 0x38] = EventSynchronizationObject;  // DeviceLock: signalled sync event
  uc2_mem[dev + 0x3A] = 4;
  M32(dev + 0x3C) = 1;
  M32(dev + 0x40) = dev + 0x40;
  M32(dev + 0x44) = dev + 0x40;
  if (!name.empty()) {
    std::lock_guard<std::mutex> lk(g_mu);
    names[key] = dev;
  }
  M32(a[5]) = dev;
  log("IoCreateDevice(%s, type 0x%x, extension %u) -> 0x%08x", name.empty() ? "(unnamed)" : name.c_str(), a[3],
      a[1], dev);
  return STATUS_SUCCESS;
}

// FscSetCacheSize(PFN_COUNT NumberOfCachePages): the runtime has no file
// cache of its own (the host caches), so any size is accepted.
UC2_KERNEL(FscSetCacheSize) {
  log("FscSetCacheSize(%u pages)", a[0]);
  return STATUS_SUCCESS;
}

// IoCreateSymbolicLink(POBJECT_STRING SymbolicLinkName, POBJECT_STRING DeviceName)
UC2_KERNEL(IoCreateSymbolicLink) { return fs::create_link(ostring(a[0]), ostring(a[1])); }

// IoDeleteSymbolicLink(POBJECT_STRING SymbolicLinkName)
UC2_KERNEL(IoDeleteSymbolicLink) { return fs::delete_link(ostring(a[0])); }

// NtOpenSymbolicLinkObject(OUT PHANDLE LinkHandle, POBJECT_ATTRIBUTES ObjectAttributes)
UC2_KERNEL(NtOpenSymbolicLinkObject) {
  std::string path;
  uint32_t st = attr_path(a[1], &path);
  if (st != STATUS_SUCCESS) return st;
  std::string target;
  if (!fs::query_link(path, &target)) return STATUS_OBJECT_NAME_NOT_FOUND;
  const uint32_t va = ob_create(ObKind::SymLink, 0x10, "", nullptr);
  if (!va) return STATUS_INSUFFICIENT_RESOURCES;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_link_objs[va] = target;
  }
  const uint32_t h = ob_open(va);
  if (!h) return STATUS_INSUFFICIENT_RESOURCES;
  M32(a[0]) = h;
  return STATUS_SUCCESS;
}

// NtQuerySymbolicLinkObject(HANDLE LinkHandle, IN OUT POBJECT_STRING LinkTarget,
//   OUT PULONG ReturnedLength OPTIONAL)
UC2_KERNEL(NtQuerySymbolicLinkObject) {
  uint32_t va = 0;
  ObKind k;
  const uint32_t st = ob_reference_by_handle(a[0], 0, &va, &k);
  if (st != STATUS_SUCCESS) return st;
  std::string target;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_link_objs.find(va);
    if (k == ObKind::SymLink && it != g_link_objs.end()) target = it->second;
  }
  ob_dereference(va);
  if (k != ObKind::SymLink) return STATUS_OBJECT_TYPE_MISMATCH;
  const uint32_t os = a[1];
  if (a[2]) M32(a[2]) = uint32_t(target.size());
  if (M16(os + 2) < target.size()) return STATUS_BUFFER_TOO_SMALL;
  std::memcpy(uc2_mem + M32(os + 4), target.data(), target.size());
  M16(os) = uint16_t(target.size());
  return STATUS_SUCCESS;
}
