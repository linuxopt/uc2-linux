#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <uc2rt/uc2fs.h>
#include <uc2rt/uc2fs_test.h>

namespace fs = std::filesystem;

namespace {

// A scratch dir whose name has spaces, commas and parentheses.
struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() / ("uc2fs test a b,(c) " + std::to_string(::getpid()));
    fs::remove_all(path);
    fs::create_directories(path);
  }
  ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

const uint8_t kIni[] = {'[', 'x', ']', '\n'};
const uint8_t kXbe[] = {'X', 'B', 'E', 'H', '1', '2', '3', '4'};

struct Image {
  TempDir dir;
  std::string path;
  Image() {
    path = (dir.path / "game (En,Fr).iso").string();
    std::vector<uint8_t> big(5000, 7);
    Uc2TestFile files[] = {
        {"default.xbe", kXbe, sizeof kXbe},
        {"System/Default.ini", kIni, sizeof kIni},
        {"Media/a.bin", big.data(), big.size()},
    };
    REQUIRE(uc2fs_test_write_image(path.c_str(), files, 3) == 0);
  }
};

int collect(void *user, const char *name, const Uc2FsStat *st) {
  static_cast<std::vector<std::pair<std::string, uint64_t>> *>(user)->emplace_back(name, st->size);
  return 0;
}

}  // namespace

TEST_CASE("uc2fs opens an image in a directory with spaces, commas and parentheses") {
  Image img;
  char err[256] = {};
  Uc2Disc *d = uc2fs_open(img.path.c_str(), err, sizeof err);
  REQUIRE(d != nullptr);

  SECTION("stat is case-insensitive and accepts both separators") {
    Uc2FsStat st{};
    REQUIRE(uc2fs_stat(d, "DEFAULT.XBE", &st) == 0);
    CHECK(st.size == 8);
    CHECK(st.is_dir == 0);
    REQUIRE(uc2fs_stat(d, "\\system\\DEFAULT.ini", &st) == 0);
    CHECK(st.size == 4);
    REQUIRE(uc2fs_stat(d, "/SYSTEM", &st) == 0);
    CHECK(st.is_dir == 1);
  }

  SECTION("read returns the bytes, short at EOF, across sectors") {
    char buf[16];
    CHECK(uc2fs_read(d, "default.xbe", 4, buf, sizeof buf) == 4);
    CHECK(std::memcmp(buf, "1234", 4) == 0);
    CHECK(uc2fs_read(d, "default.xbe", 8, buf, sizeof buf) == 0);
    std::vector<uint8_t> big(3000);
    CHECK(uc2fs_read(d, "MEDIA\\A.BIN", 2000, big.data(), big.size()) == 3000);
    CHECK(big.front() == 7);
    CHECK(big.back() == 7);
  }

  SECTION("errors are negative errno values") {
    Uc2FsStat st{};
    char buf[4];
    CHECK(uc2fs_stat(d, "nope", &st) == -ENOENT);
    CHECK(uc2fs_stat(d, "default.xbe/x", &st) == -ENOTDIR);
    CHECK(uc2fs_read(d, "nope", 0, buf, sizeof buf) == -ENOENT);
    CHECK(uc2fs_read(d, "system", 0, buf, sizeof buf) == -EISDIR);
    CHECK(uc2fs_stat(nullptr, "a", &st) == -EINVAL);
  }

  SECTION("list enumerates a directory") {
    std::vector<std::pair<std::string, uint64_t>> v;
    REQUIRE(uc2fs_list(d, "system", collect, &v) == 0);
    REQUIRE(v.size() == 1);
    CHECK(v[0].first == "Default.ini");
    CHECK(v[0].second == 4);
    v.clear();
    REQUIRE(uc2fs_list(d, "", collect, &v) == 0);
    CHECK(v.size() == 3);
  }

  SECTION("a disc without a valid default.xbe fails uc2xbe_load with a message") {
    char e[256] = {};
    CHECK(uc2xbe_load(d, e, sizeof e) == nullptr);
    CHECK(e[0] != 0);
  }

  uc2fs_close(d);
}

TEST_CASE("uc2fs_open on a non-image file returns NULL with a message") {
  TempDir t;
  std::string junk = (t.path / "junk (1),.bin").string();
  {
    std::FILE *f = std::fopen(junk.c_str(), "wb");
    REQUIRE(f != nullptr);
    std::vector<char> data(100000, 0x55);
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
  }
  char err[256] = {};
  CHECK(uc2fs_open(junk.c_str(), err, sizeof err) == nullptr);
  CHECK(err[0] != 0);
}
