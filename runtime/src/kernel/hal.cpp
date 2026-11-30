// HAL, AV, network PHY, XBE sections, console settings, object lookup,
// DbgPrint, and the console-description data exports (Task 7).
//
// The console the game sees: a retail NTSC (North America) Xbox with a 64 MiB
// motherboard, English dashboard settings, an HDTV AV pack, no network link.
// Its key exports (XboxHDKey, XboxSignatureKey, ...) are fixed placeholder
// bytes derived from a constant seed, never real console keys; saves signed
// with them are therefore not valid on a real Xbox.
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "config.h"
#include "gpu/gfx_settings.h"
#include "net/relay.h"
#include "kernel/dispatch.h"
#include "kernel/objects.h"

using namespace uc2rt;
using namespace uc2rt::kernel;

namespace {

std::mutex &g_mu = *new std::mutex;
uint32_t g_saved_av_data = 0;
std::map<uint32_t, bool> &g_shutdown_regs = *new std::map<uint32_t, bool>;

[[noreturn]] void end_run(int code, const std::string &why) {
  log("%s", why.c_str());
  std::fprintf(stderr, "uc2-run: %s\n", why.c_str());
  log_close();
  std::fflush(nullptr);
  ::_exit(code);
}

// Inline counted strings for the STRING data exports: the STRING at offset 0,
// its characters from offset 16 (the export's size is overridden to fit).
void put_string(uint8_t *host, uint32_t va, const char *s) {
  const uint16_t n = uint16_t(std::strlen(s));
  std::memcpy(host, &n, 2);
  const uint16_t max = uint16_t(n + 1);
  std::memcpy(host + 2, &max, 2);
  const uint32_t buf = va + 16;
  std::memcpy(host + 4, &buf, 4);
  std::memcpy(host + 16, s, n + 1);
}

void init_cache_partitions(uint8_t *h, uint32_t, uint32_t) {
  const uint32_t n = 3;  // Partition3-5, the utility (Z:) cache partitions
  std::memcpy(h, &n, 4);
}
void init_disk_model(uint8_t *h, uint32_t va, uint32_t) { put_string(h, va, "UC2-NATIVE VIRTUAL DISK"); }
void init_disk_serial(uint8_t *h, uint32_t va, uint32_t) { put_string(h, va, "UC2N00000001"); }
void init_image_name(uint8_t *h, uint32_t va, uint32_t) { put_string(h, va, "\\Device\\CdRom0\\default.xbe"); }
void init_launch_data(uint8_t *h, uint32_t, uint32_t) { std::memset(h, 0, 4); }  // cold boot: no launch data
void init_hw_info(uint8_t *h, uint32_t, uint32_t) {
  std::memset(h, 0, 8);
  h[4] = 0xA3;  // GpuRevision
  h[5] = 0xB2;  // McpRevision
}
void init_krnl_version(uint8_t *h, uint32_t, uint32_t) {
  const uint16_t v[4] = {1, 0, 5838, 1};
  std::memcpy(h, v, 8);
}
void init_smc_video(uint8_t *h, uint32_t, uint32_t) {
  const uint32_t v = 1;  // SMC_VIDEO_MODE_HDTV
  std::memcpy(h, &v, 4);
}
// Placeholder key bytes: xorshift from a constant seed per export.
void fill_placeholder(uint8_t *h, uint32_t n, uint32_t seed) {
  uint32_t x = seed;
  for (uint32_t i = 0; i < n; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    h[i] = uint8_t(x);
  }
}
void init_hd_key(uint8_t *h, uint32_t, uint32_t n) { fill_placeholder(h, n, 0x48444B31); }
void init_sig_key(uint8_t *h, uint32_t, uint32_t n) { fill_placeholder(h, n, 0x5349474B); }
void init_lan_key(uint8_t *h, uint32_t, uint32_t n) { fill_placeholder(h, n, 0x4C414E4B); }
void init_alt_keys(uint8_t *h, uint32_t, uint32_t n) { fill_placeholder(h, n, 0x414C544B); }
void init_public_key(uint8_t *h, uint32_t, uint32_t n) {
  // An RSA1 public-key blob ('RSA1', modulus bytes 264, 2048 bits, max 255,
  // exponent 65537) with a placeholder modulus.
  std::memset(h, 0, n);
  const uint32_t hdr[5] = {0x31415352, 264, 2048, 255, 65537};
  std::memcpy(h, hdr, sizeof hdr);
  fill_placeholder(h + 20, 256, 0x5055424B);
  h[20 + 255] |= 0x80;
  h[20] |= 1;
}
// The IDE channel: idle, its device queue (KDEVICE_QUEUE at +0x24: type,
// size, busy, then the request list) empty. XAPI walks that list when it
// cancels a thread's I/O, so the empty list must point at itself.
void init_idex_channel(uint8_t *h, uint32_t va, uint32_t n) {
  std::memset(h, 0, n);
  h[0x24] = 0x14;  // DeviceQueueObject
  h[0x25] = 0x0C;  // sizeof(KDEVICE_QUEUE)
  h[0x27] = 0;     // not busy
  const uint32_t head = va + 0x28;
  std::memcpy(h + 0x28, &head, 4);  // Flink
  std::memcpy(h + 0x2C, &head, 4);  // Blink
}

}  // namespace

UC2_KDATA(HalDiskCachePartitionCount, 0, init_cache_partitions);
UC2_KDATA(HalDiskModelNumber, 64, init_disk_model);
UC2_KDATA(HalDiskSerialNumber, 64, init_disk_serial);
UC2_KDATA(XeImageFileName, 64, init_image_name);
UC2_KDATA(LaunchDataPage, 0, init_launch_data);
UC2_KDATA(XboxHardwareInfo, 0, init_hw_info);
UC2_KDATA(XboxKrnlVersion, 0, init_krnl_version);
UC2_KDATA(HalBootSMCVideoMode, 0, init_smc_video);
UC2_KDATA(XboxHDKey, 0, init_hd_key);
UC2_KDATA(XboxSignatureKey, 0, init_sig_key);
UC2_KDATA(XboxLANKey, 0, init_lan_key);
UC2_KDATA(XboxAlternateSignatureKeys, 0, init_alt_keys);
UC2_KDATA(XePublicKeyData, 0, init_public_key);
UC2_KDATA(IdexChannelObject, 0, init_idex_channel);

// ---- HAL -----------------------------------------------------------------------

// HalReturnToFirmware(FIRMWARE_REENTRY Routine): the title leaves.
UC2_KERNEL(HalReturnToFirmware) {
  static const char *kNames[] = {"Halt", "Reboot", "QuickReboot", "KdReboot", "FatalErrorReboot"};
  const uint32_t r = a[0];
  const std::string why = std::string("HalReturnToFirmware(") + (r < 5 ? kNames[r] : "?") + ")";
  if (r <= 2) end_run(0, why + ": the game quit");
  fatal(72, why + ": the game ended abnormally");
}

// HalInitiateShutdown()
UC2_KERNEL(HalInitiateShutdown) { end_run(0, "HalInitiateShutdown: the game shut the console down"); }

// HalIsResetOrShutdownPending()
UC2_KERNEL(HalIsResetOrShutdownPending) { return 0; }

// HalRegisterShutdownNotification(PHAL_SHUTDOWN_REGISTRATION, BOOLEAN Register): no shutdown ever
// runs the notifications (the run ends instead), so registrations are only kept.
UC2_KERNEL(HalRegisterShutdownNotification) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (a[1] & 0xFF) g_shutdown_regs[a[0]] = true;
  else g_shutdown_regs.erase(a[0]);
  return 0;
}

// HalGetInterruptVector(ULONG BusInterruptLevel, OUT PKIRQL Irql): vector 0x30 + level, IRQL
// PROFILE_LEVEL - level, as the Xbox HAL computes them.
UC2_KERNEL(HalGetInterruptVector) {
  const uint32_t level = a[0];
  if (level > 15) return 0;
  if (a[1]) uc2_mem[a[1]] = uint8_t(27 - level);
  return 0x30 + level;
}

// HalReadWritePCISpace(ULONG Bus, ULONG Slot, ULONG Register, PVOID Buffer, ULONG Length, BOOLEAN Write)
// The runtime has no PCI devices: reads see an empty slot (all ones), writes
// are dropped. Each access is logged.
UC2_KERNEL(HalReadWritePCISpace) {
  log("HalReadWritePCISpace(bus %u, slot 0x%x, reg 0x%x, len %u, %s)", a[0], a[1], a[2], a[4],
      (a[5] & 0xFF) ? "write" : "read");
  if (!(a[5] & 0xFF)) std::memset(uc2_mem + a[3], 0xFF, a[4]);
  return 0;
}

// ---- AV --------------------------------------------------------------------------

UC2_KERNEL(AvGetSavedDataAddress) {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_saved_av_data;
}

// AvSetSavedDataAddress(PVOID Address)
UC2_KERNEL(AvSetSavedDataAddress) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_saved_av_data = a[0];
  return 0;
}

// AvSendTVEncoderOption(PVOID RegisterBase, ULONG Option, ULONG Param, OUT PULONG Result)
UC2_KERNEL(AvSendTVEncoderOption) {
  constexpr uint32_t AV_QUERY_AV_CAPABILITIES = 6, AV_QUERY_ENCODER_TYPE = 16, AV_QUERY_MODE_TABLE_VERSION = 17;
  constexpr uint32_t AV_PACK_HDTV = 4, AV_STANDARD_NTSC_M = 0x00000100, AV_FLAGS_60Hz = 0x00400000;
  uint32_t r = 0;
  switch (a[1]) {
    case AV_QUERY_AV_CAPABILITIES: r = AV_PACK_HDTV | AV_STANDARD_NTSC_M | AV_FLAGS_60Hz; break;
    case AV_QUERY_ENCODER_TYPE: r = 1; break;  // Conexant, the launch consoles' encoder
    case AV_QUERY_MODE_TABLE_VERSION: r = 1; break;
    default: log("AvSendTVEncoderOption(option %u, param 0x%x)", a[1], a[2]); break;
  }
  if (a[3]) M32(a[3]) = r;
  return 0;
}

// AvSetDisplayMode(PVOID RegisterBase, ULONG Step, ULONG DisplayMode, ULONG SourceColorFormat,
//   ULONG Pitch, ULONG FrameBuffer): the M2 milestone.
UC2_KERNEL(AvSetDisplayMode) {
  char buf[160];
  std::snprintf(buf, sizeof buf, "milestone: AvSetDisplayMode(mode=0x%08x, format=0x%x, pitch=%u, fb=0x%08x)", a[2],
                a[3], a[4], a[5]);
  log("%s", buf);
  if (config().stop_at_display_mode) end_run(0, buf);
  return 0;
}

// ---- Network PHY: no cable plugged in ------------------------------------------------

// PhyInitialize(BOOLEAN forceReset, PVOID param)
UC2_KERNEL(PhyInitialize) { return STATUS_SUCCESS; }
// PhyGetLinkState(BOOLEAN update): offline, no XNET_ETHERNET_LINK_ACTIVE bit
// (no cable); online (net/relay.h), a 100 Mbit full-duplex link:
// XNET_ETHERNET_LINK_ACTIVE 0x01 | LINK_100MBPS 0x02 | LINK_FULL_DUPLEX 0x08.
UC2_KERNEL(PhyGetLinkState) { return net::enabled() ? 0x0B : 0; }

// ---- XBE sections -------------------------------------------------------------------
// Every section is in memory from boot (the loader maps the whole image and
// the reference XBE has no overlapping sections), so loading and unloading
// only keep the reference counts the game reads.
// XBE_SECTION_HEADER: SectionReferenceCount at 0x18, Head/TailSharedPageReferenceCount (PUSHORT)
// at 0x1C / 0x20.
UC2_KERNEL(XeLoadSection) {
  const uint32_t s = a[0];
  if (M32(s + 0x18)++ == 0) {
    if (M32(s + 0x1C)) M16(M32(s + 0x1C))++;
    if (M32(s + 0x20)) M16(M32(s + 0x20))++;
  }
  return STATUS_SUCCESS;
}
UC2_KERNEL(XeUnloadSection) {
  const uint32_t s = a[0];
  if (M32(s + 0x18) == 0) return STATUS_INVALID_PARAMETER;
  if (--M32(s + 0x18) == 0) {
    if (M32(s + 0x1C)) M16(M32(s + 0x1C))--;
    if (M32(s + 0x20)) M16(M32(s + 0x20))--;
  }
  return STATUS_SUCCESS;
}

// ---- Console settings (the EEPROM) ---------------------------------------------------

namespace {
// XC_LANGUAGE for [game] language: 1 English, 3 German, 4 French, 5 Spanish,
// 6 Italian (the languages on the disc).
uint32_t xc_language() {
  const std::string &l = gpu::gfx_settings().language;
  return l == "de" ? 3 : l == "fr" ? 4 : l == "es" ? 5 : l == "it" ? 6 : 1;
}
}  // namespace

// ExQueryNonVolatileSetting(ULONG ValueIndex, OUT PULONG Type, OUT PVOID Value, ULONG ValueLength,
//   OUT PULONG ResultLength)
UC2_KERNEL(ExQueryNonVolatileSetting) {
  constexpr uint32_t REG_BINARY = 3, REG_DWORD = 4;
  uint32_t type = REG_DWORD, len = 4, dword = 0;
  uint8_t bytes[256] = {};
  switch (a[0]) {
    case 0x0000: dword = 0; break;              // XC_TIMEZONE_BIAS: UTC
    case 0x0003: case 0x0006: dword = 0; break; // XC_TZ_STD_BIAS / XC_TZ_DLT_BIAS
    case 0x0001: case 0x0004:                   // XC_TZ_STD_NAME / XC_TZ_DLT_NAME
      type = REG_BINARY; len = 4; std::memcpy(bytes, "UTC", 4); break;
    case 0x0002: case 0x0005: type = REG_BINARY; len = 4; break;  // XC_TZ_*_DATE: none
    case 0x0007: dword = xc_language(); break;  // XC_LANGUAGE: [game] language
    case 0x0008: dword = 0; break;              // XC_VIDEO: no widescreen, 480p, 720p or 1080i
    case 0x0009: dword = 0; break;              // XC_AUDIO: stereo
    case 0x000A: dword = 0; break;              // XC_P_CONTROL_GAMES: no restriction
    case 0x000B: dword = 0; break;              // XC_P_CONTROL_PASSWORD: none
    case 0x000C: dword = 0; break;              // XC_P_CONTROL_MOVIES: no restriction
    case 0x000D: case 0x000E: case 0x000F: case 0x0010: dword = 0; break;  // XC_ONLINE_*: unset
    case 0x0011: dword = 0; break;              // XC_MISC
    case 0x0012: dword = 1; break;              // XC_DVD_REGION: 1
    case 0x0100: type = REG_BINARY; len = 12; std::memcpy(bytes, "000000000001", 12); break;  // serial
    case 0x0101: type = REG_BINARY; len = 6; {                                                 // MAC
      const auto mac = net::mac();  // one per player online (net/relay.h)
      std::memcpy(bytes, mac.data(), 6);
    } break;
    case 0x0102: type = REG_BINARY; len = 16; fill_placeholder(bytes, 16, 0x4F4E4B59); break;  // online key
    case 0x0103: dword = 0x00400100; break;     // XC_FACTORY_AV_REGION: NTSC-M, 60 Hz
    case 0x0104: dword = 1; break;              // XC_FACTORY_GAME_REGION: North America
    case 0x00FF: {                              // XC_MAX_ALL: the whole 256-byte EEPROM image
      type = REG_BINARY;
      len = 256;
      auto put32 = [&](uint32_t off, uint32_t v) { std::memcpy(bytes + off, &v, 4); };
      put32(0x2C, 1);                           // game region (encrypted section on hardware)
      std::memcpy(bytes + 0x34, "000000000001", 12);                      // serial number
      const auto mac = net::mac();
      std::memcpy(bytes + 0x40, mac.data(), 6);
      fill_placeholder(bytes + 0x48, 16, 0x4F4E4B59);                     // online key
      put32(0x58, 0x00400100);                  // video standard: NTSC-M
      std::memcpy(bytes + 0x68, "UTC", 4);      // standard / daylight time zone names
      std::memcpy(bytes + 0x6C, "UTC", 4);
      put32(0x90, xc_language());               // language: [game] language
      put32(0xBC, 1);                           // DVD region
    } break;
    default:
      log("ExQueryNonVolatileSetting(0x%x): unknown setting", a[0]);
      return 0xC0000034u;  // STATUS_OBJECT_NAME_NOT_FOUND
  }
  if (type == REG_DWORD) std::memcpy(bytes, &dword, 4);
  if (a[1]) M32(a[1]) = type;
  if (a[4]) M32(a[4]) = len;
  if (a[3] < len) return STATUS_BUFFER_TOO_SMALL;
  std::memcpy(uc2_mem + a[2], bytes, len);
  return STATUS_SUCCESS;
}

// ---- Objects ----------------------------------------------------------------------

// ObfDereferenceObject(PVOID Object) [fastcall]
UC2_KERNEL(ObfDereferenceObject) {
  ob_dereference(a[0]);
  return 0;
}

// ObReferenceObjectByName(POBJECT_STRING ObjectName, ULONG Attributes, POBJECT_TYPE ObjectType,
//   PVOID ParseContext, OUT PVOID *Object)
UC2_KERNEL(ObReferenceObjectByName) {
  const uint32_t os = a[0];
  const std::string name(reinterpret_cast<const char *>(uc2_mem + M32(os + 4)), M16(os));
  uint32_t va = 0;
  const uint32_t st = ob_reference_by_name(name, a[2], &va);
  if (st != STATUS_SUCCESS) log("ObReferenceObjectByName(%s): 0x%08x", name.c_str(), st);
  M32(a[4]) = st == STATUS_SUCCESS ? va : 0;
  return st;
}

// ---- DbgPrint -----------------------------------------------------------------------

namespace uc2rt::kernel {
// printf-style formatting with guest varargs (32-bit slots from `args`).
std::string guest_format(uint32_t fmt, uint32_t args) {
  std::string out;
  uint32_t ap = args;
  for (uint32_t p = fmt; uc2_mem[p] && out.size() < 4096; p++) {
    const char ch = char(uc2_mem[p]);
    if (ch != '%') {
      out += ch;
      continue;
    }
    std::string spec = "%";
    p++;
    while (std::strchr("-+ #0", char(uc2_mem[p]))) spec += char(uc2_mem[p++]);
    if (uc2_mem[p] == '*') {
      spec += std::to_string(int32_t(M32(ap)));
      ap += 4;
      p++;
    }
    while (uc2_mem[p] >= '0' && uc2_mem[p] <= '9') spec += char(uc2_mem[p++]);
    if (uc2_mem[p] == '.') {
      spec += char(uc2_mem[p++]);
      if (uc2_mem[p] == '*') {
        spec += std::to_string(int32_t(M32(ap)));
        ap += 4;
        p++;
      }
      while (uc2_mem[p] >= '0' && uc2_mem[p] <= '9') spec += char(uc2_mem[p++]);
    }
    bool wide = false, ll = false;
    while (std::strchr("hlLwI", char(uc2_mem[p])) && uc2_mem[p]) {
      if (uc2_mem[p] == 'l' && uc2_mem[p + 1] == 'l') {
        ll = true;
        p++;
      } else if (uc2_mem[p] == 'w' || uc2_mem[p] == 'l') {
        wide = true;
      } else if (uc2_mem[p] == 'I' && uc2_mem[p + 1] == '6' && uc2_mem[p + 2] == '4') {
        ll = true;
        p += 2;
      }
      p++;
    }
    const char conv = char(uc2_mem[p]);
    char buf[512];
    switch (conv) {
      case '%': out += '%'; break;
      case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
        if (ll) {
          const uint64_t v = uint64_t(M32(ap)) | (uint64_t(M32(ap + 4)) << 32);
          ap += 8;
          std::snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (unsigned long long)v);
        } else {
          const uint32_t v = M32(ap);
          ap += 4;
          if (conv == 'd' || conv == 'i') std::snprintf(buf, sizeof buf, (spec + conv).c_str(), int32_t(v));
          else std::snprintf(buf, sizeof buf, (spec + conv).c_str(), v);
        }
        out += buf;
        break;
      }
      case 'c': case 'C': out += char(M32(ap)); ap += 4; break;
      case 'p': std::snprintf(buf, sizeof buf, "%08X", M32(ap)); ap += 4; out += buf; break;
      case 's': case 'S': {
        const uint32_t sp = M32(ap);
        ap += 4;
        std::string s;
        if (!sp) s = "(null)";
        else if (wide || conv == 'S')
          for (uint32_t i = 0; M16(sp + 2 * i) && i < 1024; i++) s += char(M16(sp + 2 * i));
        else
          for (uint32_t i = 0; uc2_mem[sp + i] && i < 1024; i++) s += char(uc2_mem[sp + i]);
        std::snprintf(buf, sizeof buf, (spec + "s").c_str(), s.c_str());
        out += buf;
        break;
      }
      case 'Z': {  // %Z: a counted STRING*
        const uint32_t sp = M32(ap);
        ap += 4;
        if (sp) out += std::string(reinterpret_cast<const char *>(uc2_mem + M32(sp + 4)), M16(sp));
        break;
      }
      case 'f': case 'g': case 'e': {
        double d;
        std::memcpy(&d, uc2_mem + ap, 8);
        ap += 8;
        std::snprintf(buf, sizeof buf, (spec + conv).c_str(), d);
        out += buf;
        break;
      }
      case 0: return out;
      default: out += spec + conv; break;
    }
  }
  return out;
}
}  // namespace uc2rt::kernel

// DbgPrint(PCSTR Format, ...) [cdecl]
UC2_KERNEL(DbgPrint) {
  std::string s = guest_format(a[0], a.sp + 4);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  log("DbgPrint: %s", s.c_str());
  return STATUS_SUCCESS;
}
