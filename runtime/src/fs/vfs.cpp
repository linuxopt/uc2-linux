#include "fs/vfs.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>

#include "fs/paths.h"
#include "kernel/objects.h"

namespace uc2rt::fs {
namespace {

using namespace uc2rt::kernel;

std::mutex &g_mu = *new std::mutex;
Uc2Disc *g_disc = nullptr;
std::string g_data;
std::map<std::string, std::string> &g_links = *new std::map<std::string, std::string>;  // folded -> target

constexpr int64_t EPOCH_DIFF = 11644473600LL;  // seconds 1601 -> 1970

std::string rel_string(const std::vector<std::string> &rel, char sep) {
  std::string s;
  for (size_t i = 0; i < rel.size(); i++) {
    if (i) s += sep;
    s += rel[i];
  }
  return s;
}

// Case-insensitive walk of `rel` below host directory `root`. Returns the host
// path of the deepest existing prefix plus the remaining components (in guest
// case), and whether every component but possibly the last exists.
std::string host_walk(const std::string &root, const std::vector<std::string> &rel, size_t *matched) {
  std::string cur = root;
  size_t i = 0;
  for (; i < rel.size(); i++) {
    std::string exact = cur + "/" + rel[i];
    struct stat st;
    if (::lstat(exact.c_str(), &st) == 0) {
      cur = exact;
      continue;
    }
    std::string found;
    if (DIR *d = ::opendir(cur.c_str())) {
      while (dirent *de = ::readdir(d)) {
        if (iequals(de->d_name, rel[i])) {
          found = de->d_name;
          break;
        }
      }
      ::closedir(d);
    }
    if (found.empty()) break;
    cur += "/" + found;
  }
  *matched = i;
  return cur;
}

bool host_entry(const std::string &path, const std::string &name, Entry *e) {
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) return false;
  e->name = name;
  e->dir = S_ISDIR(st.st_mode);
  e->size = e->dir ? 0 : uint64_t(st.st_size);
  e->attrs = e->dir ? 0x10 : 0x80;
  e->mtime = nt_time(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
  return true;
}

// The disc's own files carry no time stamps; report the disc's mastering era
// (2005-01-01 00:00 UTC) so the game sees a stable, plausible value.
constexpr int64_t DISC_TIME = (1104537600LL + EPOCH_DIFF) * 10000000LL;

bool disc_entry(const std::vector<std::string> &rel, Entry *e) {
  if (!g_disc) return false;
  Uc2FsStat st{};
  const std::string p = rel_string(rel, '/');
  if (uc2fs_stat(g_disc, p.c_str(), &st) != 0) return false;
  e->name = rel.empty() ? std::string() : rel.back();
  e->dir = st.is_dir;
  e->size = st.size;
  e->attrs = (st.attrs ? st.attrs : (st.is_dir ? 0x10u : 0x80u)) | 0x01u;  // read-only medium
  e->mtime = DISC_TIME;
  return true;
}

bool device_for(const std::vector<std::string> &parts, Resolved *out, size_t *consumed) {
  if (parts.size() >= 2 && iequals(parts[0], "Device") && iequals(parts[1], "CdRom0")) {
    out->kind = Resolved::Disc;
    out->readonly = true;
    out->fatx = false;
    out->device = "\\Device\\CdRom0";
    *consumed = 2;
    return true;
  }
  if (parts.size() >= 3 && iequals(parts[0], "Device") && iequals(parts[1], "Harddisk0")) {
    const std::string p = fold(parts[2]);
    if (p.size() == 10 && p.compare(0, 9, "partition") == 0 && p[9] >= '1' && p[9] <= '5') {
      const char n = p[9];
      out->kind = Resolved::Host;
      out->readonly = n == '2';
      out->fatx = true;
      out->host_root = g_data + (n == '1' ? std::string("/saves/E") : "/saves/part" + std::string(1, n));
      out->device = std::string("\\Device\\Harddisk0\\Partition") + n;
      *consumed = 3;
      return true;
    }
    // The whole disk, raw (Xbox Live keeps account records in its config
    // area): a sparse image file, all zeros until written.
    if (p == "partition0") {
      out->kind = Resolved::Host;
      out->readonly = false;
      out->fatx = false;
      out->host_root = g_data + "/saves/partition0.img";
      out->device = "\\Device\\Harddisk0\\Partition0";
      *consumed = 3;
      return true;
    }
  }
  return false;
}

}  // namespace

int64_t nt_time(int64_t sec, int64_t nsec) { return (sec + EPOCH_DIFF) * 10000000LL + nsec / 100; }

void init(Uc2Disc *disc, const std::string &data_dir) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_disc = disc;
  g_data = data_dir;
  namespace sfs = std::filesystem;
  std::error_code ec;
  for (const char *d : {"/override", "/saves/E", "/saves/part2", "/saves/part3", "/saves/part4", "/saves/part5"}) {
    sfs::create_directories(data_dir + d, ec);
    if (ec) fatal(74, "cannot create " + data_dir + d + ": " + ec.message());
  }
  // The raw disk image: the size of the retail 8 GB drive, sparse (it takes
  // space only for what the game writes).
  const std::string raw = data_dir + "/saves/partition0.img";
  if (!sfs::exists(raw, ec)) {
    if (FILE *f = std::fopen(raw.c_str(), "wb")) std::fclose(f);
    sfs::resize_file(raw, 0x1DD156000ull, ec);
    if (ec) log("cannot size the raw disk image %s: %s", raw.c_str(), ec.message().c_str());
  }
  g_links.clear();
  g_links[fold("\\??\\D:")] = "\\Device\\CdRom0";
}

Uc2Disc *disc() { return g_disc; }

uint32_t resolve(const std::string &nt_path, Resolved *out) {
  std::vector<std::string> parts = split(nt_path);
  std::lock_guard<std::mutex> lk(g_mu);
  for (int depth = 0; depth < 16; depth++) {
    // The longest symbolic-link prefix, on component boundaries.
    size_t best = 0;
    std::string target;
    std::string key;
    for (size_t n = 1; n <= parts.size(); n++) {
      key += "\\" + fold(parts[n - 1]);
      auto it = g_links.find(key);
      if (it != g_links.end()) {
        best = n;
        target = it->second;
      }
    }
    if (best) {
      std::vector<std::string> next = split(target);
      next.insert(next.end(), parts.begin() + std::ptrdiff_t(best), parts.end());
      parts = std::move(next);
      continue;
    }
    size_t consumed = 0;
    if (!device_for(parts, out, &consumed)) return STATUS_OBJECT_PATH_NOT_FOUND;
    out->rel.assign(parts.begin() + std::ptrdiff_t(consumed), parts.end());
    return STATUS_SUCCESS;
  }
  return STATUS_OBJECT_NAME_INVALID;  // link loop
}

bool lookup(const Resolved &r, Entry *e, std::string *host_path, bool *parent_ok) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (parent_ok) *parent_ok = false;
  if (host_path) host_path->clear();
  if (r.kind == Resolved::Disc) {
    if (!r.rel.empty()) {
      size_t m = 0;
      const std::string hp = host_walk(g_data + "/override", r.rel, &m);
      if (m == r.rel.size() && host_entry(hp, r.rel.back(), e)) {
        e->attrs |= 0x01u;
        if (host_path) *host_path = hp;
        return true;
      }
    }
    if (disc_entry(r.rel, e)) return true;
    if (parent_ok) {
      Entry pe;
      std::vector<std::string> parent(r.rel.begin(), r.rel.end() - (r.rel.empty() ? 0 : 1));
      *parent_ok = !r.rel.empty() && disc_entry(parent, &pe) && pe.dir;
    }
    return false;
  }
  size_t m = 0;
  const std::string hp = host_walk(r.host_root, r.rel, &m);
  if (m == r.rel.size()) {
    if (host_path) *host_path = hp;
    return host_entry(hp, r.rel.empty() ? std::string() : r.rel.back(), e);
  }
  if (m + 1 == r.rel.size()) {
    struct stat st;
    if (parent_ok) *parent_ok = ::stat(hp.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    if (host_path) *host_path = hp + "/" + r.rel.back();
  }
  return false;
}

std::vector<Entry> list(const Resolved &r) {
  std::lock_guard<std::mutex> lk(g_mu);
  std::vector<Entry> out;
  std::set<std::string> seen;
  auto add_host = [&](const std::string &dir, bool ro) {
    if (DIR *d = ::opendir(dir.c_str())) {
      while (dirent *de = ::readdir(d)) {
        const std::string n = de->d_name;
        if (n == "." || n == ".." || seen.count(fold(n))) continue;
        Entry e;
        if (!host_entry(dir + "/" + n, n, &e)) continue;
        if (ro) e.attrs |= 0x01u;
        seen.insert(fold(n));
        out.push_back(std::move(e));
      }
      ::closedir(d);
    }
  };
  if (r.kind == Resolved::Disc) {
    size_t m = 0;
    const std::string hp = host_walk(g_data + "/override", r.rel, &m);
    if (m == r.rel.size()) add_host(hp, true);
    if (g_disc) {
      struct Ctx {
        std::vector<Entry> *out;
        std::set<std::string> *seen;
      } ctx{&out, &seen};
      const std::string p = rel_string(r.rel, '/');
      uc2fs_list(g_disc, p.c_str(),
                 [](void *u, const char *name, const Uc2FsStat *st) -> int {
                   auto *c = static_cast<Ctx *>(u);
                   if (c->seen->count(fold(name))) return 0;
                   Entry e;
                   e.name = name;
                   e.dir = st->is_dir;
                   e.size = st->size;
                   e.attrs = (st->attrs ? st->attrs : (st->is_dir ? 0x10u : 0x80u)) | 0x01u;
                   e.mtime = DISC_TIME;
                   c->seen->insert(fold(name));
                   c->out->push_back(std::move(e));
                   return 0;
                 },
                 &ctx);
    }
  } else {
    size_t m = 0;
    const std::string hp = host_walk(r.host_root, r.rel, &m);
    if (m == r.rel.size()) add_host(hp, false);
  }
  std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) { return fold(a.name) < fold(b.name); });
  return out;
}

uint32_t create_link(const std::string &link, const std::string &target) {
  const std::string key = fold(normalize(link));
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_links.count(key)) return STATUS_OBJECT_NAME_COLLISION;
  g_links[key] = normalize(target);
  log("symlink %s -> %s", normalize(link).c_str(), normalize(target).c_str());
  return STATUS_SUCCESS;
}

uint32_t delete_link(const std::string &link) {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_links.erase(fold(normalize(link))) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

bool query_link(const std::string &link, std::string *target) {
  std::lock_guard<std::mutex> lk(g_mu);
  auto it = g_links.find(fold(normalize(link)));
  if (it == g_links.end()) return false;
  *target = it->second;
  return true;
}

}  // namespace uc2rt::fs
