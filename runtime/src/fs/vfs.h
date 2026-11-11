// The NT object namespace for files (Task 6): symbolic links, the disc
// device with its override layer, and the host-directory partitions.
//
//   \Device\CdRom0                 the disc, read-only; <data>/override/
//                                  shadows it file by file
//   \Device\Harddisk0\Partition1   <data>/saves/E
//   \Device\Harddisk0\Partition2   <data>/saves/part2 (system; read-only)
//   \Device\Harddisk0\Partition3-5 <data>/saves/part<N>
//   \??\D:                         -> \Device\CdRom0 (linked by init)
//
// Other drive letters come from the guest's IoCreateSymbolicLink calls.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include <uc2rt/uc2fs.h>

#include "log.h"

namespace uc2rt::fs {

// Mounts the disc and the data dir (creating the save and override
// directories) and links \??\D:. Safe to call again (tests): replaces both
// and clears guest-created links.
UC2RT_API void init(Uc2Disc *disc, const std::string &data_dir);
Uc2Disc *disc();

// One directory entry as the guest sees it.
struct Entry {
  std::string name;
  bool dir = false;
  uint64_t size = 0;
  uint32_t attrs = 0;  // Win32 attributes
  int64_t mtime = 0;   // NT time (100 ns since 1601), 0 = unknown
};

// Where an NT path lives.
struct Resolved {
  enum Kind { Disc, Host } kind = Disc;
  bool readonly = false;
  bool fatx = false;                 // a hard-disk partition (FATX), else XDVDFS
  std::vector<std::string> rel;      // components below the device root (guest case)
  std::string host_root;             // Host: the directory backing the device
  std::string device;                // canonical device name, e.g. \Device\CdRom0
};

// Resolves an NT path through the symbolic links to a device. Returns an
// NTSTATUS: STATUS_SUCCESS, STATUS_OBJECT_PATH_NOT_FOUND (no such device),
// or STATUS_OBJECT_NAME_INVALID.
uint32_t resolve(const std::string &nt_path, Resolved *out);

// Looks a path up on its device. For the disc, the override layer is tried
// first. Returns true when it exists (filling *e and, for host-backed files,
// *host_path). When it does not exist, *parent_ok says whether its directory
// does, and *host_path is where a host file would be created.
bool lookup(const Resolved &r, Entry *e, std::string *host_path, bool *parent_ok);

// The entries of a directory (merged with the override layer for the disc,
// each name once, override first), sorted case-insensitively.
std::vector<Entry> list(const Resolved &r);

// Symbolic links: names are normalized and compared case-insensitively.
uint32_t create_link(const std::string &link, const std::string &target);  // NTSTATUS
uint32_t delete_link(const std::string &link);                             // NTSTATUS
bool query_link(const std::string &link, std::string *target);

// NT time from a host time_t / timespec.
int64_t nt_time(int64_t sec, int64_t nsec);

}  // namespace uc2rt::fs
