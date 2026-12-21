/*
 * shader_prewarm.cpp - Clean-room local AOT DXBC -> SPIR-V + Turnip GPL
 * shader-library precompiler for ROTTR (zero copyrighted game files in repo/APK).
 *
 * Streams the user's own local bigfile.*.tiger archives read-only, parses
 * CDRM blocks (raw type 1 + zlib type 2), extracts & deduplicates valid DXBC
 * shader blobs by their 16-byte digest, and feeds them through DXVK 3.2.1's
 * ID3D11Device::Create*Shader() so:
 *   1) DXVK's DxvkShaderCache writes translated IR/SPIR-V to user/dxvk_cache/
 *   2) DXVK's background compiler workers compile Turnip GPL shader libraries
 *      into getCacheDir()/mesa_cache/
 *
 * Runs once per driver/DXVK/game-dir combination, gated by user/prewarm_stamp.json.
 * Memory-bounded (16 MiB streaming window, shaders released immediately).
 * Cancellation is atomic so "Tap to skip" returns promptly and saves progress.
 */
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include <d3d11.h>

extern "C" {
void w64_log_always(const char* fmt, ...);
void w64_log_error(const char* fmt, ...);
const char* rottrGetVulkanDriverSummary(void);
}

namespace {

constexpr const char* kDxvkTag = "dxvk-3.2.1-83247ae-gplasync-v1";
constexpr size_t kChunkBytes = 16u << 20;      // 16 MiB streaming read buffer
constexpr size_t kMaxCdrmUncomp = 16u << 20;   // 16 MiB safety cap per CDRM
constexpr size_t kMaxDxbcBytes = 4u << 20;     // 4 MiB safety cap per DXBC
constexpr uint32_t kHashBits = 17;             // 131,072 unique DXBC slots
constexpr uint32_t kHashCap = 1u << kHashBits;

std::atomic<int>      g_pw_active{0};
std::atomic<int>      g_pw_cancel{0};
std::atomic<uint32_t> g_pw_files_done{0};
std::atomic<uint32_t> g_pw_files_total{0};
std::atomic<uint32_t> g_pw_unique{0};
std::atomic<uint32_t> g_pw_compiled{0};
std::atomic<uint32_t> g_pw_elapsed_ms{0};

struct DigestKey {
  uint64_t a, b;
  bool used;
};

static inline uint32_t rd_u32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v;
}

static inline uint64_t rd_u64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
  return v;
}

static inline size_t align16(size_t v) { return (v + 15u) & ~size_t(15u); }

static std::string to_lower(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

static bool is_shader_tiger(const std::string& name) {
  std::string lo = to_lower(name);
  if (lo.size() < 7 || lo.compare(lo.size() - 6, 6, ".tiger") != 0)
    return false;
  if (lo.compare(0, 8, "bigfile.") != 0)
    return false;
  // Skip locale/audio-only archives to avoid wasted I/O.
  static const char* kSkip[] = {
    "_english", "_ksa_", "_french", "_german", "_spanish", "_italian",
    "_russian", "_polish", "_japanese", "_korean", "_chinese",
    "_portuguese", "_arabic", "_dutch", nullptr
  };
  for (int i = 0; kSkip[i]; i++) {
    if (lo.find(kSkip[i]) != std::string::npos) return false;
  }
  return true;
}

static std::string json_escape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (char c : in) {
    if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
    else if ((unsigned char)c >= 0x20) out.push_back(c);
  }
  return out;
}

static std::string read_file_text(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return {};
  char buf[4096];
  size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  buf[n] = '\0';
  return std::string(buf, n);
}

static std::string stamp_key_value(const std::string& json, const char* key) {
  std::string needle = std::string("\"") + key + "\":";
  size_t pos = json.find(needle);
  if (pos == std::string::npos) return {};
  pos += needle.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
  if (pos >= json.size()) return {};
  if (json[pos] == '"') {
    pos++;
    std::string out;
    while (pos < json.size() && json[pos] != '"') {
      if (json[pos] == '\\' && pos + 1 < json.size()) pos++;
      out.push_back(json[pos++]);
    }
    return out;
  }
  size_t end = pos;
  while (end < json.size() && (std::isdigit((unsigned char)json[end]) || json[end] == '-')) end++;
  return json.substr(pos, end - pos);
}

static void driver_fingerprint(const std::string& drv_summary, uint64_t* out_size, uint64_t* out_mtime) {
  *out_size = 0;
  *out_mtime = 0;
  // Extract path inside "(<path>.so," if present in summary string.
  size_t l = drv_summary.find('(');
  if (l == std::string::npos) return;
  size_t r = drv_summary.find(',', l + 1);
  if (r == std::string::npos) r = drv_summary.find(')', l + 1);
  if (r == std::string::npos || r <= l + 1) return;
  std::string p = drv_summary.substr(l + 1, r - l - 1);
  struct stat st;
  if (::stat(p.c_str(), &st) == 0) {
    *out_size = (uint64_t)st.st_size;
    *out_mtime = (uint64_t)st.st_mtime;
  }
}

static bool write_stamp(const std::string& path, const std::string& drv_summary,
                        uint64_t drv_sz, uint64_t drv_mt, const std::string& gamedir,
                        int complete, uint32_t fdone, uint32_t ftotal,
                        uint32_t uniq, uint32_t comp, uint32_t fail, uint64_t elapsed_ms) {
  std::string tmp = path + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  std::fprintf(f,
    "{\n"
    "  \"dxvk_tag\": \"%s\",\n"
    "  \"driver_summary\": \"%s\",\n"
    "  \"driver_size\": %llu,\n"
    "  \"driver_mtime\": %llu,\n"
    "  \"game_dir\": \"%s\",\n"
    "  \"complete\": %d,\n"
    "  \"files_done\": %u,\n"
    "  \"files_total\": %u,\n"
    "  \"dxbc_unique\": %u,\n"
    "  \"compiled\": %u,\n"
    "  \"failed\": %u,\n"
    "  \"elapsed_ms\": %llu\n"
    "}\n",
    kDxvkTag,
    json_escape(drv_summary).c_str(),
    (unsigned long long)drv_sz,
    (unsigned long long)drv_mt,
    json_escape(gamedir).c_str(),
    complete, fdone, ftotal, uniq, comp, fail,
    (unsigned long long)elapsed_ms);
  std::fclose(f);
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
  }
  return true;
}

// Returns shader stage: 0=ps, 1=vs, 2=gs, 3=hs, 4=ds, 5=cs, or -1 if invalid.
static int validate_dxbc(const uint8_t* p, size_t avail, uint32_t* out_len) {
  if (avail < 32) return -1;
  if (p[0] != 'D' || p[1] != 'X' || p[2] != 'B' || p[3] != 'C') return -1;
  uint32_t ver = rd_u32(p + 20);
  uint32_t total = rd_u32(p + 24);
  uint32_t chunks = rd_u32(p + 28);
  if (ver != 1 || total < 36 || total > kMaxDxbcBytes || total > avail) return -1;
  if (chunks == 0 || chunks > 16 || 32u + chunks * 4u > total) return -1;
  int stage = -1;
  for (uint32_t c = 0; c < chunks; c++) {
    uint32_t coff = rd_u32(p + 32u + c * 4u);
    if (coff + 8u > total) return -1;
    const uint8_t* cp = p + coff;
    uint32_t csz = rd_u32(cp + 4);
    if (coff + 8u + csz > total) return -1;
    if ((cp[0] == 'S' && cp[1] == 'H' && cp[2] == 'D' && cp[3] == 'R') ||
        (cp[0] == 'S' && cp[1] == 'H' && cp[2] == 'E' && cp[3] == 'X')) {
      if (csz < 4) return -1;
      uint32_t tok = rd_u32(cp + 8);
      uint32_t st = (tok >> 16) & 0xFFFFu;
      if (st <= 5u) stage = (int)st;
    }
  }
  if (stage < 0) return -1;
  *out_len = total;
  return stage;
}

static bool dedup_insert(std::vector<DigestKey>& tbl, uint64_t a, uint64_t b) {
  uint32_t h = (uint32_t)((a ^ (b * 0x9E3779B97F4A7C15ull)) >> (64 - kHashBits));
  for (uint32_t i = 0; i < kHashCap; i++, h = (h + 1u) & (kHashCap - 1u)) {
    if (!tbl[h].used) {
      tbl[h].a = a; tbl[h].b = b; tbl[h].used = true;
      return true;
    }
    if (tbl[h].a == a && tbl[h].b == b) return false;
  }
  return false; // table full; stop inserting safely
}

static bool compile_dxbc(ID3D11Device* dev, int stage, const uint8_t* dxbc, uint32_t len) {
  HRESULT hr = E_FAIL;
  switch (stage) {
    case 0: { ID3D11PixelShader* s = nullptr;    hr = dev->CreatePixelShader(dxbc, len, nullptr, &s);    if (s) s->Release(); break; }
    case 1: { ID3D11VertexShader* s = nullptr;   hr = dev->CreateVertexShader(dxbc, len, nullptr, &s);   if (s) s->Release(); break; }
    case 2: { ID3D11GeometryShader* s = nullptr; hr = dev->CreateGeometryShader(dxbc, len, nullptr, &s); if (s) s->Release(); break; }
    case 3: { ID3D11HullShader* s = nullptr;     hr = dev->CreateHullShader(dxbc, len, nullptr, &s);     if (s) s->Release(); break; }
    case 4: { ID3D11DomainShader* s = nullptr;   hr = dev->CreateDomainShader(dxbc, len, nullptr, &s);   if (s) s->Release(); break; }
    case 5: { ID3D11ComputeShader* s = nullptr;  hr = dev->CreateComputeShader(dxbc, len, nullptr, &s);  if (s) s->Release(); break; }
    default: return false;
  }
  return SUCCEEDED(hr);
}

static void scan_dxbc_in_buf(const uint8_t* buf, size_t len,
                             std::vector<DigestKey>& seen,
                             ID3D11Device* dev, ID3D11DeviceContext* ctx,
                             uint32_t& uniq, uint32_t& comp, uint32_t& fail,
                             uint32_t& batch) {
  size_t pos = 0;
  while (pos + 36 <= len && !g_pw_cancel.load(std::memory_order_relaxed)) {
    const void* hit = std::memchr(buf + pos, 'D', len - pos - 35);
    if (!hit) break;
    size_t off = (const uint8_t*)hit - buf;
    uint32_t dlen = 0;
    int stage = validate_dxbc(buf + off, len - off, &dlen);
    if (stage >= 0) {
      uint64_t a = rd_u64(buf + off + 4);
      uint64_t b = rd_u64(buf + off + 12);
      if (dedup_insert(seen, a, b)) {
        uniq++;
        g_pw_unique.store(uniq, std::memory_order_relaxed);
        if (compile_dxbc(dev, stage, buf + off, dlen)) {
          comp++;
          g_pw_compiled.store(comp, std::memory_order_relaxed);
        } else {
          fail++;
        }
        if ((++batch & 511u) == 0 && ctx) ctx->Flush();
      }
      pos = off + dlen;
    } else {
      pos = off + 4;
    }
  }
}

static bool pread_exact(int fd, uint8_t* dst, size_t n, uint64_t off) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = ::pread(fd, dst + got, n - got, (off_t)(off + got));
    if (r <= 0) return false;
    got += (size_t)r;
  }
  return true;
}

}  // namespace

extern "C" void rottr_shader_prewarm_stats(uint64_t* out6) {
  out6[0] = (uint64_t)g_pw_active.load(std::memory_order_relaxed);
  out6[1] = g_pw_files_done.load(std::memory_order_relaxed);
  out6[2] = g_pw_files_total.load(std::memory_order_relaxed);
  out6[3] = g_pw_unique.load(std::memory_order_relaxed);
  out6[4] = g_pw_compiled.load(std::memory_order_relaxed);
  out6[5] = g_pw_elapsed_ms.load(std::memory_order_relaxed);
}

extern "C" void rottr_shader_prewarm_cancel(void) {
  g_pw_cancel.store(1, std::memory_order_relaxed);
}

extern "C" void rottr_shader_prewarm(const char* gamedir_c, const char* userdir_c, const char* drv_summary_c) {
  if (!gamedir_c || !*gamedir_c || !userdir_c || !*userdir_c) return;
  if (const char* off = std::getenv("ROTTR_SKIP_PREWARM"); off && off[0] == '1') {
    w64_log_always("[aot-precompile] skipped via ROTTR_SKIP_PREWARM=1");
    return;
  }

  std::string gamedir(gamedir_c);
  std::string userdir(userdir_c);
  std::string drv_summary(drv_summary_c ? drv_summary_c : "");
  uint64_t drv_sz = 0, drv_mt = 0;
  driver_fingerprint(drv_summary, &drv_sz, &drv_mt);
  std::string stamp_path = userdir + "/prewarm_stamp.json";

  // 1. Check driver-keyed stamp (<5 ms on warm boot).
  std::string existing = read_file_text(stamp_path);
  if (!existing.empty()) {
    bool match = stamp_key_value(existing, "dxvk_tag") == kDxvkTag
              && stamp_key_value(existing, "driver_summary") == drv_summary
              && stamp_key_value(existing, "driver_size") == std::to_string(drv_sz)
              && stamp_key_value(existing, "driver_mtime") == std::to_string(drv_mt)
              && stamp_key_value(existing, "game_dir") == gamedir
              && stamp_key_value(existing, "complete") == "1";
    if (match) {
      w64_log_always("[aot-precompile] stamp match (dxbc=%s compiled=%s) — skipped",
                     stamp_key_value(existing, "dxbc_unique").c_str(),
                     stamp_key_value(existing, "compiled").c_str());
      return;
    }
  }

  // 2. Collect local bigfile.*.tiger archives (never audio/locale-only).
  DIR* dir = ::opendir(gamedir.c_str());
  if (!dir) return;
  std::vector<std::string> tigers;
  while (dirent* ent = ::readdir(dir)) {
    std::string nm(ent->d_name);
    if (is_shader_tiger(nm)) tigers.push_back(gamedir + "/" + nm);
  }
  ::closedir(dir);
  if (tigers.empty()) return;
  std::sort(tigers.begin(), tigers.end());

  auto t0 = std::chrono::steady_clock::now();
  g_pw_cancel.store(0, std::memory_order_relaxed);
  g_pw_files_done.store(0, std::memory_order_relaxed);
  g_pw_files_total.store((uint32_t)tigers.size(), std::memory_order_relaxed);
  g_pw_unique.store(0, std::memory_order_relaxed);
  g_pw_compiled.store(0, std::memory_order_relaxed);
  g_pw_elapsed_ms.store(0, std::memory_order_relaxed);
  g_pw_active.store(1, std::memory_order_relaxed);

  // 3. Create D3D11 device (reused via dxvk-modern-v3 m_rottrSharedDevice).
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                 &fl, 1, D3D11_SDK_VERSION, &dev, &got, &ctx);
  if (FAILED(hr) || !dev) {
    w64_log_always("[aot-precompile] D3D11CreateDevice failed hr=%#x — skipped", (unsigned)hr);
    g_pw_active.store(0, std::memory_order_relaxed);
    return;
  }

  std::vector<DigestKey> seen(kHashCap);
  std::vector<uint8_t> rbuf(kChunkBytes);
  std::vector<uint8_t> cdrm_raw;
  std::vector<uint8_t> cdrm_out;
  uint32_t uniq = 0, comp = 0, fail = 0, batch = 0, fdone = 0;

  w64_log_always("[aot-precompile] scanning %u archives (TAFS/CDRM -> DXBC -> DXVK SPIR-V + Turnip GPL)",
                 (unsigned)tigers.size());

  for (size_t fi = 0; fi < tigers.size() && !g_pw_cancel.load(std::memory_order_relaxed); fi++) {
    struct stat st;
    if (::stat(tigers[fi].c_str(), &st) != 0 || st.st_size < 64) {
      fdone++;
      g_pw_files_done.store(fdone, std::memory_order_relaxed);
      continue;
    }
    int fd = ::open(tigers[fi].c_str(), O_RDONLY);
    if (fd < 0) {
      fdone++;
      g_pw_files_done.store(fdone, std::memory_order_relaxed);
      continue;
    }

    uint64_t fsize = (uint64_t)st.st_size;
    for (uint64_t base = 0; base < fsize && !g_pw_cancel.load(std::memory_order_relaxed); base += kChunkBytes) {
      size_t want = (size_t)std::min<uint64_t>(kChunkBytes, fsize - base);
      ssize_t n = ::pread(fd, rbuf.data(), want, (off_t)base);
      if (n <= 0) break;
      size_t rlen = (size_t)n;

      // Scan chunk for CDRM blocks (raw/zlib) and validate uncompressed DXBC directly.
      size_t pos = 0;
      while (pos + 24 <= rlen && !g_pw_cancel.load(std::memory_order_relaxed)) {
        const void* hit = std::memchr(rbuf.data() + pos, 'C', rlen - pos - 23);
        if (!hit) break;
        size_t off = (const uint8_t*)hit - rbuf.data();
        const uint8_t* p = rbuf.data() + off;
        if (p[1] == 'D' && p[2] == 'R' && p[3] == 'M' && ((base + off) & 15u) == 0) {
          uint32_t ver = rd_u32(p + 4);
          uint32_t nb = rd_u32(p + 8);
          uint32_t pad = rd_u32(p + 12);
          if (ver == 0 && pad == 0 && nb >= 1 && nb <= 512) {
            uint64_t abs_off = base + off;
            size_t tbl_bytes = 16u + (size_t)nb * 8u;
            size_t hdr_aligned = align16(tbl_bytes);
            if (abs_off + hdr_aligned <= fsize) {
              uint8_t tbl_local[16 + 512 * 8];
              const uint8_t* tp = p;
              bool tbl_ok = (off + tbl_bytes <= rlen);
              if (!tbl_ok) { tbl_ok = pread_exact(fd, tbl_local, tbl_bytes, abs_off); tp = tbl_local; }
              if (tbl_ok) {
                uint64_t total_usz = 0;
                uint64_t rel_data = hdr_aligned;
                bool meta_ok = true;
                for (uint32_t b = 0; b < nb; b++) {
                  uint32_t w0 = rd_u32(tp + 16u + b * 8u);
                  uint32_t csz = rd_u32(tp + 20u + b * 8u);
                  uint32_t bt = w0 & 0xFFu;
                  uint32_t usz = w0 >> 8;
                  if ((bt != 1 && bt != 2) || csz == 0 || usz == 0 || usz > (4u << 20)) {
                    meta_ok = false; break;
                  }
                  total_usz += usz;
                  if (total_usz > kMaxCdrmUncomp || abs_off + rel_data + csz > fsize) {
                    meta_ok = false; break;
                  }
                  rel_data += align16(csz);
                }
                if (meta_ok && total_usz >= 36) {
                  cdrm_out.resize((size_t)total_usz);
                  size_t out_pos = 0;
                  uint64_t cur_off = abs_off + hdr_aligned;
                  bool dec_ok = true;
                  for (uint32_t b = 0; b < nb && dec_ok; b++) {
                    uint32_t w0 = rd_u32(tp + 16u + b * 8u);
                    uint32_t csz = rd_u32(tp + 20u + b * 8u);
                    uint32_t bt = w0 & 0xFFu;
                    uint32_t usz = w0 >> 8;
                    if (bt == 1) {
                      if (csz != usz) { dec_ok = false; break; }
                      dec_ok = pread_exact(fd, cdrm_out.data() + out_pos, usz, cur_off);
                    } else {
                      cdrm_raw.resize(csz);
                      if (!pread_exact(fd, cdrm_raw.data(), csz, cur_off)) { dec_ok = false; break; }
                      uLongf dlen = usz;
                      int zrc = ::uncompress(cdrm_out.data() + out_pos, &dlen, cdrm_raw.data(), csz);
                      if (zrc != Z_OK || dlen != usz) dec_ok = false;
                    }
                    out_pos += usz;
                    cur_off += align16(csz);
                  }
                  if (dec_ok) {
                    scan_dxbc_in_buf(cdrm_out.data(), cdrm_out.size(), seen, dev, ctx, uniq, comp, fail, batch);
                  }
                  uint64_t ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                  g_pw_elapsed_ms.store((uint32_t)ms, std::memory_order_relaxed);
                  pos = (cur_off > base && cur_off - base < rlen) ? (size_t)(cur_off - base) : rlen;
                  continue;
                }
              }
            }
          }
        }
        pos = off + 4;
      }
      // Also scan raw chunk for uncompressed DXBC entries.
      scan_dxbc_in_buf(rbuf.data(), rlen, seen, dev, ctx, uniq, comp, fail, batch);
      uint64_t ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
      g_pw_elapsed_ms.store((uint32_t)ms, std::memory_order_relaxed);
    }

    ::close(fd);
    fdone++;
    g_pw_files_done.store(fdone, std::memory_order_relaxed);
  }

  if (ctx) { ctx->Flush(); ctx->Release(); }
  dev->Release();

  int cancelled = g_pw_cancel.load(std::memory_order_relaxed);
  int complete = (!cancelled && fdone == tigers.size()) ? 1 : 0;
  uint64_t elapsed_ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - t0).count();
  g_pw_elapsed_ms.store((uint32_t)elapsed_ms, std::memory_order_relaxed);

  write_stamp(stamp_path, drv_summary, drv_sz, drv_mt, gamedir,
              complete, fdone, (uint32_t)tigers.size(), uniq, comp, fail, elapsed_ms);
  w64_log_always("[aot-precompile] done complete=%d skipped=%d files=%u/%u dxbc_unique=%u compiled=%u failed=%u elapsed_ms=%llu",
                 complete, cancelled, fdone, (unsigned)tigers.size(), uniq, comp, fail,
                 (unsigned long long)elapsed_ms);

  g_pw_active.store(0, std::memory_order_relaxed);
}
