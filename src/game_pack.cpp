// ng2 - Ninja Gaiden II static recompilation
//
// Pictures from the game's own sprite packs (game_pack.h): the archives'
// index (pack_img.bin, load_img.bin), a pack's XPR2 texpack of Xbox 360 tiled
// textures, 8-bit indices each with a 256-colour palette texture, untiled and
// coloured.

#include "game_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string_view>

namespace fs = std::filesystem;

namespace ng2::game_pack {
namespace {

// ---- The archives --------------------------------------------------------

uint32_t Be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

struct Entry {
  std::string archive;
  uint32_t offset = 0, padded = 0, size = 0;
};

bool ReadFile(const fs::path& path, std::vector<uint8_t>* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return true;
}

bool ReadPart(const fs::path& path, uint32_t offset, uint32_t size, std::vector<uint8_t>* out) {
  // At most what the archive holds there, and never more than 64 MB (the
  // title's pack is 12 MB): a damaged load_img.bin can name any size.
  std::error_code ec;
  uint64_t total = fs::file_size(path, ec);
  if (ec || offset >= total) return false;
  size = uint32_t(std::min<uint64_t>({size, total - offset, 64u << 20}));
  std::ifstream f(path, std::ios::binary);
  if (!f || !f.seekg(offset)) return false;
  out->resize(size);
  f.read(reinterpret_cast<char*>(out->data()), size);
  out->resize(size_t(f.gcount()));
  return true;
}

// Every disc file's place: pack_img.bin's four tables (ids, counts, offsets,
// sizes), each a word per slot pointing at a word per archive, as mods.cpp's
// Locate reads them, and the size from load_img.bin (after 16 bytes, 8 a
// file; the archives' sizes are padded). A file in two places counts where it
// is found first, as with the game's loader.
bool Index(const fs::path& game, std::map<uint32_t, Entry>* out) {
  std::vector<uint8_t> pack, load;
  if (!ReadFile(game / "pack_img.bin", &pack) || !ReadFile(game / "load_img.bin", &load)) {
    return false;
  }
  bool ok = true;
  auto w = [&](uint32_t at) -> uint32_t {
    if (size_t(at) + 4 > pack.size()) {
      ok = false;
      return 0;
    }
    return Be32(pack.data() + at);
  };
  std::vector<std::vector<std::string>> slots = {{"cmn.ng2"}, {"char.ng2"}, {}, {"rtm.ng2"},
                                                 {"other.ng2"}, {"other_rtm.ng2"}};
  for (int c = 1; c <= 14; ++c) {
    char name[24];
    std::snprintf(name, sizeof(name), "s_chap_%02d.ng2", c);
    slots[2].push_back(name);
  }
  uint32_t table[4];
  for (uint32_t i = 0; i < 4; ++i) table[i] = w(i * 4);
  for (uint32_t slot = 0; slot < slots.size() && ok; ++slot) {
    uint32_t p[4];
    for (int i = 0; i < 4; ++i) p[i] = w(table[i] + 4 * slot);
    for (uint32_t a = 0; a < slots[slot].size() && ok; ++a) {
      uint32_t ids = w(p[0] + 4 * a), count = w(p[1] + 4 * a), offs = w(p[2] + 4 * a),
               sizes = w(p[3] + 4 * a);
      if (count > 0x10000) return false;
      for (uint32_t k = 0; k < count && ok; ++k) {
        uint32_t fid = w(ids + 4 * k);
        if (!ok || out->count(fid)) continue;
        size_t e = 16 + size_t(8) * fid;
        Entry entry{slots[slot][a], w(offs + 4 * k), w(sizes + 4 * k),
                    e + 4 <= load.size() ? Be32(load.data() + e) : 0};
        (*out)[fid] = std::move(entry);
      }
    }
  }
  return ok;
}

// A texture's colours.
struct Rgba {
  int w = 0, h = 0;
  std::vector<uint8_t> p;  // R G B A rows
  Rgba() = default;
  Rgba(int w_, int h_) : w(w_), h(h_), p(size_t(w_) * h_ * 4, 0) {}
};

// ---- The sprite pack -----------------------------------------------------

// Xbox 360 tiled 2D texel's byte offset; bytes per texel 1 (lg 0) or 4 (lg 2),
// the stored pitch the width rounded up to 32.
uint32_t TiledOffset(uint32_t x, uint32_t y, uint32_t pitch, uint32_t lg) {
  uint32_t macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << (lg + 7);
  uint32_t micro = ((x & 7) + ((y & 0xE) << 2)) << lg;
  uint32_t off = macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 1) << 4);
  return ((off & ~0x1FFu) << 3) + ((y & 16) << 7) + ((off & 0x1C0) << 2) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (off & 0x3F);
}

struct Texture {
  std::string name;
  uint32_t tiled, fmt, endian, at, w, h;
};

// A sprite pack (sprpack): its first section is a texpack holding an XPR2
// package of TX2D textures, k_8 (format 2) or k_8_8_8_8 (format 6).
struct Spr {
  const std::vector<uint8_t>* d = nullptr;
  size_t data0 = 0;
  std::vector<Texture> tex;
  std::map<std::string, size_t> byname;

  bool Parse(const std::vector<uint8_t>& data) {
    d = &data;
    auto be = [&](size_t at, uint32_t* v) {
      if (at + 4 > data.size()) return false;
      *v = Be32(data.data() + at);
      return true;
    };
    auto is = [&](size_t at, std::string_view s) {
      return at + s.size() <= data.size() && std::memcmp(data.data() + at, s.data(), s.size()) == 0;
    };
    uint32_t first, t, xo;
    if (!is(0, "sprpack") || !be(0x20, &first) || !be(first, &t) || !is(t, "texpack") ||
        !be(size_t(t) + 0x18, &xo)) {
      return false;
    }
    size_t x = size_t(t) + xo;
    uint32_t hsize, n;
    if (!is(x, "XPR2") || !be(x + 4, &hsize) || !be(x + 12, &n) || n > 4096) return false;
    size_t base = x + 12;
    data0 = (x + 12 + hsize + 0x7FF) & ~size_t(0x7FF);  // the texels follow the header, on 2048
    for (uint32_t i = 0; i < n; ++i) {
      size_t e = x + 16 + size_t(i) * 16;
      uint32_t off, name;
      if (!be(e + 4, &off) || !be(e + 12, &name)) return false;
      if (!is(e, "TX2D")) continue;
      size_t s = base + name, end = s;
      while (end < data.size() && data[end]) ++end;
      if (end >= data.size()) return false;
      uint32_t f[6];  // the GPU's texture fetch constant
      for (int k = 0; k < 6; ++k) {
        if (!be(base + off + 28 + 4 * k, &f[k])) return false;
      }
      Texture tx{std::string(reinterpret_cast<const char*>(data.data() + s), end - s),
                 f[0] >> 31, f[1] & 63, (f[1] >> 6) & 3, (f[1] >> 12) << 12,
                 (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1};
      byname[tx.name] = tex.size();
      tex.push_back(std::move(tx));
    }
    return true;
  }

  const Texture* Find(const std::string& name) const {
    auto it = byname.find(name);
    return it == byname.end() ? nullptr : &tex[it->second];
  }

  // A texture's texels: 1 byte (k_8) or R G B A (k_8_8_8_8) each.
  bool Texels(const Texture& e, std::vector<uint8_t>* out) const {
    uint32_t bpp = e.fmt == 2 ? 1 : e.fmt == 6 ? 4 : 0;
    if (!bpp || !e.tiled) return false;
    uint32_t pitch = (e.w + 31) & ~31u, lg = bpp == 4 ? 2 : 0;
    size_t start = data0 + e.at;
    if (start > d->size()) return false;
    size_t avail = std::min(d->size() - start,
                            (size_t(pitch) * ((e.h + 31) & ~31u) + 4096) * bpp);
    const uint8_t* raw = d->data() + start;
    out->resize(size_t(e.w) * e.h * bpp);
    for (uint32_t y = 0; y < e.h; ++y) {
      for (uint32_t x = 0; x < e.w; ++x) {
        size_t at = TiledOffset(x, y, pitch, lg);
        if (at + bpp > avail) return false;
        uint8_t* o = &(*out)[(size_t(y) * e.w + x) * bpp];
        if (bpp == 1) {
          o[0] = raw[at];
        } else if (e.endian == 2) {  // 8in32: B G R A once swapped
          o[0] = raw[at + 1], o[1] = raw[at + 2], o[2] = raw[at + 3], o[3] = raw[at];
        } else {
          o[0] = raw[at + 2], o[1] = raw[at + 1], o[2] = raw[at], o[3] = raw[at + 3];
        }
      }
    }
    return true;
  }

  // A k_8 texture through its PALETTE_<name> texture, or a k_8_8_8_8 one.
  bool Picture(const std::string& name, Rgba* out) const {
    const Texture* e = Find(name);
    std::vector<uint8_t> texels;
    if (!e || !Texels(*e, &texels)) return false;
    *out = Rgba(int(e->w), int(e->h));
    if (e->fmt == 6) {
      out->p = std::move(texels);
      return true;
    }
    const Texture* pe = Find("PALETTE_" + name);
    std::vector<uint8_t> pal;
    if (!pe || pe->fmt != 6 || !Texels(*pe, &pal) || pal.size() < 256 * 4) return false;
    for (size_t i = 0; i < texels.size(); ++i) {
      std::memcpy(&out->p[i * 4], &pal[size_t(texels[i]) * 4], 4);
    }
    return true;
  }
};

}  // namespace

bool PackPicture(const fs::path& game_root, uint32_t file, const std::string& name, int width, int height,
                 std::vector<uint8_t>* rgba) {
  std::map<uint32_t, Entry> ix;
  if (!Index(game_root, &ix)) {
    return false;
  }
  auto it = ix.find(file);
  if (it == ix.end()) {
    return false;
  }
  const Entry& e = it->second;
  std::vector<uint8_t> data;
  if (!ReadPart(game_root / e.archive, e.offset, e.size ? e.size : e.padded, &data) || data.size() < 7 ||
      std::memcmp(data.data(), "sprpack", 7) != 0) {
    return false;
  }
  Spr spr;
  Rgba picture;
  if (!spr.Parse(data) || !spr.Picture(name, &picture) || picture.w != width || picture.h != height) {
    return false;
  }
  *rgba = std::move(picture.p);
  return true;
}

}  // namespace ng2::game_pack
