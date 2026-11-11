// XAPI functions linked into the game that need the Xbox hard disk's raw
// layout, replaced with their effect on the runtime's file system.
#include <filesystem>
#include <system_error>

#include "fs/vfs.h"
#include "hle/registry.h"

using namespace uc2rt;

// XMountUtilityDrive(BOOL fFormatClean): BOOL. Reference XBE 0x00262DFB,
// stdcall, 1 argument.
//
// The original reads the cache-partition table from the raw disk
// (\Device\Harddisk0\Partition0), picks one of the cache partitions 3-5 for
// this title (formatting it when it belonged to another title or when
// fFormatClean asks for a clean one), mounts it and links Z: to it. The
// runtime has one title, so the cache is always partition 3; a clean format
// empties its directory.
UC2_HLE(XMountUtilityDrive) {
  const bool clean = hle::arg(c, 0) != 0;
  const std::string device = "\\Device\\Harddisk0\\Partition3";
  fs::Resolved r;
  uint32_t st = fs::resolve(device, &r);
  if (st == 0 && clean && r.kind == fs::Resolved::Host) {
    namespace sfs = std::filesystem;
    std::error_code ec;
    for (const auto &e : sfs::directory_iterator(r.host_root, ec)) sfs::remove_all(e.path(), ec);
  }
  if (st == 0) {
    fs::delete_link("\\??\\Z:");
    st = fs::create_link("\\??\\Z:", device);
  }
  log("hle: XMountUtilityDrive(%s) -> Z: = %s (status 0x%08x)", clean ? "format clean" : "keep", device.c_str(), st);
  hle::hle_return(c, st == 0 ? 1 : 0, 4);
}
