// NT file system over the disc, the override layer and the save drives (Task 6).
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

#include <uc2rt/uc2fs.h>
#include <uc2rt/uc2fs_test.h>

#include "cpu/thread.h"
#include "cpu/token.h"
#include "fs/paths.h"
#include "fs/vfs.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"
#include "mem/guest_memory.h"

using namespace uc2rt;
namespace sfs = std::filesystem;

namespace {

enum : uint32_t {
  O_ExEventObjectType = 16, O_IoCreateSymbolicLink = 67, O_IoDeleteSymbolicLink = 69, O_IoFileObjectType = 71,
  O_KeSetEvent = 145, O_NtClose = 187, O_NtCreateEvent = 189, O_NtCreateFile = 190, O_NtDeleteFile = 195,
  O_NtOpenFile = 202, O_NtOpenSymbolicLinkObject = 203, O_NtQueryDirectoryFile = 207,
  O_NtQueryFullAttributesFile = 210, O_NtQueryInformationFile = 211, O_NtQuerySymbolicLinkObject = 215,
  O_NtQueryVolumeInformationFile = 218, O_NtReadFile = 219, O_NtSetInformationFile = 226, O_NtWriteFile = 236
};
constexpr uint32_t ST_OK = 0, NAME_NOT_FOUND = 0xC0000034, PATH_NOT_FOUND = 0xC000003A, COLLISION = 0xC0000035,
                   ACCESS_DENIED = 0xC0000022, END_OF_FILE = 0xC0000011, NO_MORE_FILES = 0x80000006,
                   NO_SUCH_FILE = 0xC000000F, NOT_A_DIRECTORY = 0xC0000103;
constexpr uint32_t GENERIC_READ = 0x80000000, GENERIC_WRITE = 0x40000000, SYNCHRONIZE = 0x100000;
constexpr uint32_t FILE_SUPERSEDE = 0, FILE_OPEN = 1, FILE_CREATE = 2, FILE_OPEN_IF = 3, FILE_OVERWRITE = 4,
                   FILE_OVERWRITE_IF = 5;
constexpr uint32_t FILE_DIRECTORY_FILE = 1, FILE_SYNCHRONOUS_IO_NONALERT = 0x20, FILE_NON_DIRECTORY_FILE = 0x40;

uint32_t g_scratch = 0, g_data = 0;
std::string g_root;  // temp dir with punctuation
Uc2Disc *g_disc = nullptr;

const char kIni[] = "[Engine]\nFovAngleDegrees=90\n";
const char kOverride[] = "[Engine]\nFovAngleDegrees=110\n";
const char kMap[] = "MAPDATA";

void env() {
  static bool done = false;
  if (done) return;
  REQUIRE(mem::init());
  static mem::PhysAlloc phys;
  static mem::VirtAlloc virt(phys);
  kernel::init(phys);
  thread::init(phys, virt);
  const uint32_t pa = phys.alloc(0x10000, 0, mem::phys_bytes(), mem::PAGE_SIZE);
  const uint32_t dpa = phys.alloc(0x20000, 0, mem::phys_bytes(), mem::PAGE_SIZE);
  REQUIRE(pa != mem::UNMAPPED);
  REQUIRE(dpa != mem::UNMAPPED);
  g_scratch = mem::KERNEL_WINDOW + pa;
  g_data = mem::KERNEL_WINDOW + dpa;
  const uint32_t ords[] = {O_ExEventObjectType, O_IoFileObjectType};
  kernel::init_thunks(g_scratch + 0x9000, ords, 2);

  g_root = (sfs::temp_directory_path() / ("uc2 fs a b,(c) " + std::to_string(::getpid()))).string();
  sfs::remove_all(g_root);
  sfs::create_directories(g_root + "/data dir (x), y");
  std::vector<uint8_t> big(5000);
  for (size_t i = 0; i < big.size(); i++) big[i] = uint8_t(i * 7);
  Uc2TestFile files[] = {
      {"default.xbe", reinterpret_cast<const uint8_t *>("XBEH"), 4},
      {"System/Default.ini", reinterpret_cast<const uint8_t *>(kIni), sizeof kIni - 1},
      {"System/User.ini", reinterpret_cast<const uint8_t *>(kIni), sizeof kIni - 1},
      {"Maps/DM-Test.ut2", reinterpret_cast<const uint8_t *>(kMap), sizeof kMap - 1},
      {"Maps/Big.bin", big.data(), big.size()},
  };
  const std::string img = g_root + "/game (En,Fr).iso";
  REQUIRE(uc2fs_test_write_image(img.c_str(), files, sizeof files / sizeof files[0]) == 0);
  char err[256];
  g_disc = uc2fs_open(img.c_str(), err, sizeof err);
  REQUIRE(g_disc);
  done = true;
}

std::string data_dir() { return g_root + "/data dir (x), y"; }

void reset() {
  env();
  std::memset(uc2_mem + g_data, 0, 0x20000);
  sfs::remove_all(data_dir());
  sfs::create_directories(data_dir());
  fs::init(g_disc, data_dir());
}

uint64_t hk(uint32_t ord, std::initializer_list<uint32_t> args) {
  token::acquire();
  GuestContext c;
  std::memset(&c, 0, sizeof c);
  c.r[ESP] = g_scratch + 0x8000;
  c.eflags_rest = 0x202;
  c.fcw = 0x037F;
  c.mxcsr = 0x1F80;
  std::vector<uint32_t> v(args);
  for (size_t i = v.size(); i-- > 0;) {
    c.r[ESP] -= 4;
    M32(c.r[ESP]) = v[i];
  }
  c.r[ESP] -= 4;
  M32(c.r[ESP]) = 0x00011FF0u;
  uc2_kernel_call(&c, ord);
  token::release();
  return c.r[EAX] | (uint64_t(c.r[EDX]) << 32);
}
uint32_t hk32(uint32_t ord, std::initializer_list<uint32_t> args) { return uint32_t(hk(ord, args)); }

// Guest data layout inside g_data.
constexpr uint32_t STR = 0x0000, OSTR = 0x0800, OA = 0x0810, IOSB = 0x0820, HOUT = 0x0828, BUF = 0x1000,
                   OSTR2 = 0x0830, STR2 = 0x0400, OFF = 0x0840;

// An OBJECT_STRING + OBJECT_ATTRIBUTES for `path` (relative to `root` when set).
uint32_t attrs(const std::string &path, uint32_t root = 0) {
  std::memcpy(uc2_mem + g_data + STR, path.data(), path.size());
  M16(g_data + OSTR) = uint16_t(path.size());
  M16(g_data + OSTR + 2) = uint16_t(path.size());
  M32(g_data + OSTR + 4) = g_data + STR;
  M32(g_data + OA) = root;
  M32(g_data + OA + 4) = g_data + OSTR;
  M32(g_data + OA + 8) = 0x40;  // OBJ_CASE_INSENSITIVE
  return g_data + OA;
}
uint32_t ostr2(const std::string &s) {
  std::memcpy(uc2_mem + g_data + STR2, s.data(), s.size());
  M16(g_data + OSTR2) = uint16_t(s.size());
  M16(g_data + OSTR2 + 2) = uint16_t(s.size());
  M32(g_data + OSTR2 + 4) = g_data + STR2;
  return g_data + OSTR2;
}

uint32_t create(const std::string &path, uint32_t access, uint32_t disp, uint32_t opts, uint32_t *h) {
  const uint32_t st = hk32(O_NtCreateFile, {g_data + HOUT, access, attrs(path), g_data + IOSB, 0, 0x80, 0, disp,
                                            opts | FILE_SYNCHRONOUS_IO_NONALERT});
  *h = st == ST_OK ? M32(g_data + HOUT) : 0;
  return st;
}
uint32_t open_read(const std::string &path, uint32_t *h, uint32_t opts = FILE_NON_DIRECTORY_FILE) {
  const uint32_t st = hk32(O_NtOpenFile, {g_data + HOUT, GENERIC_READ | SYNCHRONIZE, attrs(path), g_data + IOSB, 1,
                                          opts | FILE_SYNCHRONOUS_IO_NONALERT});
  *h = st == ST_OK ? M32(g_data + HOUT) : 0;
  return st;
}
uint32_t read(uint32_t h, uint32_t len, int64_t off = -1, uint32_t event = 0) {
  uint32_t offp = 0;
  if (off >= 0) {
    M32(g_data + OFF) = uint32_t(off);
    M32(g_data + OFF + 4) = uint32_t(uint64_t(off) >> 32);
    offp = g_data + OFF;
  }
  return hk32(O_NtReadFile, {h, event, 0, 0, g_data + IOSB, g_data + BUF, len, offp});
}
std::string buf(uint32_t n) { return std::string(reinterpret_cast<char *>(uc2_mem + g_data + BUF), n); }
uint32_t info() { return M32(g_data + IOSB + 4); }

}  // namespace

TEST_CASE("paths: normalize, fold and wildcards") {
  CHECK(fs::normalize("\\??\\D:\\SYSTEM\\..\\System\\Default.ini") == "\\??\\D:\\System\\Default.ini");
  CHECK(fs::normalize("d:/system//./default.ini. ") == "\\d:\\system\\default.ini");
  CHECK(fs::normalize("") == "\\");
  CHECK(fs::wildcard_match("*.ini", "Default.INI"));
  CHECK(fs::wildcard_match("*.*", "noext"));
  CHECK(fs::wildcard_match("D?-*", "DM-Test.ut2"));
  CHECK_FALSE(fs::wildcard_match("*.ini", "Default.int"));
}

TEST_CASE("normalize: every spelling reaches the same disc file") {
  reset();
  for (const char *p : {"\\??\\D:\\SYSTEM\\..\\System\\Default.ini", "\\Device\\CdRom0\\system\\default.ini",
                        "\\??\\d:/System/Default.ini. "}) {
    INFO(p);
    uint32_t h;
    REQUIRE(open_read(p, &h) == ST_OK);
    REQUIRE(read(h, 256) == ST_OK);
    CHECK(buf(info()) == kIni);
    CHECK(hk32(O_NtClose, {h}) == ST_OK);
  }
  uint32_t h;
  CHECK(open_read("\\??\\D:\\System\\Missing.ini", &h) == NAME_NOT_FOUND);
  CHECK(open_read("\\??\\D:\\NoDir\\Missing.ini", &h) == PATH_NOT_FOUND);
  CHECK(open_read("\\??\\Q:\\x", &h) == PATH_NOT_FOUND);
}

TEST_CASE("dos_devices_root: XAPI's RootDirectory -3 means \\??\\") {
  reset();
  uint32_t h;
  const uint32_t st = hk32(O_NtOpenFile, {g_data + HOUT, GENERIC_READ | SYNCHRONIZE, attrs("D:\\System\\Default.ini", 0xFFFFFFFD),
                                          g_data + IOSB, 1, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT});
  REQUIRE(st == ST_OK);
  h = M32(g_data + HOUT);
  REQUIRE(read(h, 256) == ST_OK);
  CHECK(buf(info()) == kIni);
  hk32(O_NtClose, {h});
}

TEST_CASE("override_wins: the override layer shadows disc files") {
  reset();
  sfs::create_directories(data_dir() + "/override/SYSTEM");
  std::ofstream(data_dir() + "/override/SYSTEM/default.INI") << kOverride;
  uint32_t h;
  REQUIRE(open_read("\\??\\D:\\System\\Default.ini", &h) == ST_OK);
  REQUIRE(read(h, 256) == ST_OK);
  CHECK(buf(info()) == kOverride);
  hk32(O_NtClose, {h});
  REQUIRE(open_read("\\??\\D:\\System\\User.ini", &h) == ST_OK);
  REQUIRE(read(h, 256) == ST_OK);
  CHECK(buf(info()) == kIni);
  hk32(O_NtClose, {h});
}

TEST_CASE("disc_readonly: write access on D: is denied") {
  reset();
  uint32_t h;
  CHECK(create("\\??\\D:\\System\\Default.ini", GENERIC_WRITE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, &h) ==
        ACCESS_DENIED);
  CHECK(create("\\??\\D:\\System\\New.ini", GENERIC_WRITE, FILE_CREATE, FILE_NON_DIRECTORY_FILE, &h) == ACCESS_DENIED);
  CHECK(hk32(O_NtDeleteFile, {attrs("\\??\\D:\\System\\User.ini")}) != ST_OK);
}

TEST_CASE("create_dispositions follow NT") {
  reset();
  const std::string f = "\\Device\\Harddisk0\\Partition1\\save.dat";
  uint32_t h;
  CHECK(create(f, GENERIC_WRITE, FILE_OPEN, 0, &h) == NAME_NOT_FOUND);
  CHECK(create(f, GENERIC_WRITE, FILE_OVERWRITE, 0, &h) == NAME_NOT_FOUND);
  REQUIRE(create(f, GENERIC_WRITE | GENERIC_READ, FILE_CREATE, 0, &h) == ST_OK);
  CHECK(info() == 2);  // FILE_CREATED
  std::memcpy(uc2_mem + g_data + BUF, "hello", 5);
  REQUIRE(hk32(O_NtWriteFile, {h, 0, 0, 0, g_data + IOSB, g_data + BUF, 5, 0}) == ST_OK);
  CHECK(info() == 5);
  hk32(O_NtClose, {h});
  CHECK(create(f, GENERIC_WRITE, FILE_CREATE, 0, &h) == COLLISION);
  REQUIRE(create(f, GENERIC_READ, FILE_OPEN_IF, 0, &h) == ST_OK);
  CHECK(info() == 1);  // FILE_OPENED
  REQUIRE(read(h, 16) == ST_OK);
  CHECK(buf(info()) == "hello");
  hk32(O_NtClose, {h});
  REQUIRE(create(f, GENERIC_WRITE, FILE_OVERWRITE_IF, 0, &h) == ST_OK);
  CHECK(info() == 3);  // FILE_OVERWRITTEN
  hk32(O_NtClose, {h});
  CHECK(sfs::file_size(data_dir() + "/saves/E/save.dat") == 0);
  REQUIRE(create(f, GENERIC_WRITE, FILE_SUPERSEDE, 0, &h) == ST_OK);
  CHECK(info() == 0);  // FILE_SUPERSEDED
  hk32(O_NtClose, {h});
  // Directories.
  REQUIRE(create("\\Device\\Harddisk0\\Partition1\\TDATA", GENERIC_READ, FILE_OPEN_IF, FILE_DIRECTORY_FILE, &h) ==
          ST_OK);
  hk32(O_NtClose, {h});
  CHECK(sfs::is_directory(data_dir() + "/saves/E/TDATA"));
  CHECK(create(f, GENERIC_READ, FILE_OPEN, FILE_DIRECTORY_FILE, &h) == NOT_A_DIRECTORY);
  CHECK(create("\\Device\\Harddisk0\\Partition1\\no\\such\\x", GENERIC_WRITE, FILE_CREATE, 0, &h) == PATH_NOT_FOUND);
}

TEST_CASE("read_eof: partial reads, end of file, position") {
  reset();
  uint32_t h;
  REQUIRE(open_read("\\??\\D:\\Maps\\Big.bin", &h) == ST_OK);
  REQUIRE(read(h, 4096) == ST_OK);
  CHECK(info() == 4096);
  CHECK(uint8_t(buf(4096)[100]) == uint8_t(100 * 7));
  REQUIRE(read(h, 4096) == ST_OK);  // from the file position
  CHECK(info() == 5000 - 4096);
  CHECK(read(h, 4096) == END_OF_FILE);
  CHECK(info() == 0);
  REQUIRE(read(h, 10, 4995) == ST_OK);
  CHECK(info() == 5);
  // FilePositionInformation reflects the last read.
  REQUIRE(hk32(O_NtQueryInformationFile, {h, g_data + IOSB, g_data + BUF, 8, 14}) == ST_OK);
  CHECK(M32(g_data + BUF) == 5000);
  // FileStandardInformation: size 5000, not a directory.
  REQUIRE(hk32(O_NtQueryInformationFile, {h, g_data + IOSB, g_data + BUF, 24, 5}) == ST_OK);
  CHECK(M32(g_data + BUF + 8) == 5000);
  CHECK(uc2_mem[g_data + BUF + 21] == 0);
  hk32(O_NtClose, {h});
  // NtQueryFullAttributesFile.
  REQUIRE(hk32(O_NtQueryFullAttributesFile, {attrs("\\??\\D:\\Maps\\Big.bin"), g_data + BUF}) == ST_OK);
  CHECK(M32(g_data + BUF + 40) == 5000);
}

TEST_CASE("query_directory: merged listing, wildcard, one entry per call") {
  reset();
  sfs::create_directories(data_dir() + "/override/System");
  std::ofstream(data_dir() + "/override/System/Mod.ini") << "x";
  std::ofstream(data_dir() + "/override/System/default.ini") << "y";  // shadows the disc's
  uint32_t h;
  REQUIRE(open_read("\\??\\D:\\System", &h, FILE_DIRECTORY_FILE) == ST_OK);
  std::vector<std::string> names;
  M16(g_data + OSTR2) = 5;
  M16(g_data + OSTR2 + 2) = 5;
  std::memcpy(uc2_mem + g_data + STR2, "*.ini", 5);
  M32(g_data + OSTR2 + 4) = g_data + STR2;
  for (int i = 0; i < 10; i++) {
    const uint32_t st = hk32(O_NtQueryDirectoryFile, {h, 0, 0, 0, g_data + IOSB, g_data + BUF, 0x400, 1,
                                                      i == 0 ? g_data + OSTR2 : 0u, 0});
    if (st == NO_MORE_FILES) break;
    REQUIRE(st == ST_OK);
    const uint32_t nlen = M32(g_data + BUF + 60);
    names.emplace_back(reinterpret_cast<char *>(uc2_mem + g_data + BUF + 64), nlen);
  }
  hk32(O_NtClose, {h});
  REQUIRE(names.size() == 3);
  CHECK(fs::fold(names[0]) == "default.ini");
  CHECK(names[1] == "Mod.ini");
  CHECK(names[2] == "User.ini");
  // No match at all on the first call.
  REQUIRE(open_read("\\??\\D:\\Maps", &h, FILE_DIRECTORY_FILE) == ST_OK);
  CHECK(hk32(O_NtQueryDirectoryFile, {h, 0, 0, 0, g_data + IOSB, g_data + BUF, 0x400, 1, ostr2("*.ini"), 0}) ==
        NO_SUCH_FILE);
  hk32(O_NtClose, {h});
}

TEST_CASE("event_completion: the Event passed to NtReadFile is signalled") {
  reset();
  // NtCreateEvent(OUT PHANDLE, POBJECT_ATTRIBUTES, EVENT_TYPE NotificationEvent, BOOLEAN InitialState)
  REQUIRE(hk32(O_NtCreateEvent, {g_data + 0x900, 0, 0, 0}) == ST_OK);
  const uint32_t ev = M32(g_data + 0x900);
  uint32_t h;
  REQUIRE(open_read("\\??\\D:\\Maps\\DM-Test.ut2", &h) == ST_OK);
  REQUIRE(read(h, 64, 0, ev) == ST_OK);
  uint32_t va = 0;
  REQUIRE(kernel::ob_reference_by_handle(ev, 0, &va, nullptr) == ST_OK);
  CHECK(int32_t(M32(va + kernel::disp::SignalState)) == 1);
  kernel::ob_dereference(va);
  hk32(O_NtClose, {h});
  hk32(O_NtClose, {ev});
}

TEST_CASE("symlink: T: lands in saves/E/TDATA/<title>") {
  reset();
  CHECK(hk32(O_IoCreateSymbolicLink,
             {ostr2("\\??\\T:"), [] {
                const std::string t = "\\Device\\Harddisk0\\Partition1\\TDATA\\4d570021";
                std::memcpy(uc2_mem + g_data + 0x700, t.data(), t.size());
                M16(g_data + 0x7F0) = uint16_t(t.size());
                M16(g_data + 0x7F2) = uint16_t(t.size());
                M32(g_data + 0x7F4) = g_data + 0x700;
                return g_data + 0x7F0;
              }()}) == ST_OK);
  CHECK(hk32(O_IoCreateSymbolicLink, {ostr2("\\??\\T:"), g_data + 0x7F0}) == COLLISION);
  uint32_t h;
  REQUIRE(create("\\Device\\Harddisk0\\Partition1\\TDATA", GENERIC_READ, FILE_OPEN_IF, FILE_DIRECTORY_FILE, &h) ==
          ST_OK);
  hk32(O_NtClose, {h});
  REQUIRE(create("\\Device\\Harddisk0\\Partition1\\TDATA\\4d570021", GENERIC_READ, FILE_OPEN_IF, FILE_DIRECTORY_FILE,
                 &h) == ST_OK);
  hk32(O_NtClose, {h});
  REQUIRE(create("\\??\\T:\\save.dat", GENERIC_WRITE, FILE_CREATE, 0, &h) == ST_OK);
  std::memcpy(uc2_mem + g_data + BUF, "ok", 2);
  REQUIRE(hk32(O_NtWriteFile, {h, 0, 0, 0, g_data + IOSB, g_data + BUF, 2, 0}) == ST_OK);
  hk32(O_NtClose, {h});
  CHECK(sfs::exists(data_dir() + "/saves/E/TDATA/4d570021/save.dat"));
  // NtOpenSymbolicLinkObject + NtQuerySymbolicLinkObject.
  REQUIRE(hk32(O_NtOpenSymbolicLinkObject, {g_data + HOUT, attrs("\\??\\t:")}) == ST_OK);
  const uint32_t lh = M32(g_data + HOUT);
  M16(g_data + OSTR2) = 0;
  M16(g_data + OSTR2 + 2) = 0x100;
  M32(g_data + OSTR2 + 4) = g_data + 0xA00;
  REQUIRE(hk32(O_NtQuerySymbolicLinkObject, {lh, g_data + OSTR2, 0}) == ST_OK);
  CHECK(std::string(reinterpret_cast<char *>(uc2_mem + g_data + 0xA00), M16(g_data + OSTR2)) ==
        "\\Device\\Harddisk0\\Partition1\\TDATA\\4d570021");
  hk32(O_NtClose, {lh});
  CHECK(hk32(O_IoDeleteSymbolicLink, {ostr2("\\??\\T:")}) == ST_OK);
  CHECK(open_read("\\??\\T:\\save.dat", &h) == PATH_NOT_FOUND);
}

TEST_CASE("volume information for disc and partition") {
  reset();
  uint32_t h;
  REQUIRE(open_read("\\??\\D:\\Maps\\DM-Test.ut2", &h) == ST_OK);
  REQUIRE(hk32(O_NtQueryVolumeInformationFile, {h, g_data + IOSB, g_data + BUF, 0x100, 5}) == ST_OK);
  CHECK(std::string(reinterpret_cast<char *>(uc2_mem + g_data + BUF + 12), M32(g_data + BUF + 8)) == "XDVDFS");
  hk32(O_NtClose, {h});
  REQUIRE(create("\\Device\\Harddisk0\\Partition1\\v.bin", GENERIC_WRITE, FILE_CREATE, 0, &h) == ST_OK);
  REQUIRE(hk32(O_NtQueryVolumeInformationFile, {h, g_data + IOSB, g_data + BUF, 24, 3}) == ST_OK);
  CHECK(M32(g_data + BUF + 16) == 32);
  CHECK(M32(g_data + BUF + 20) == 512);
  hk32(O_NtClose, {h});
}
