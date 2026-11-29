// ng2 - Ninja Gaiden II static recompilation
//
// The window's icon (app_icon.h), from the .ico built into the program
// (kAppIcon: packaging/windows/ng2.ico, embedded by CMakeLists.txt): its
// entries are PNGs, 256 down to 16 px, each drawn for its size. SDL gives the
// picture to the desktop: _NET_WM_ICON on X11, xdg-toplevel-icon on Wayland
// (where the compositor has it: KDE Plasma 6.1 on; GNOME doesn't), WM_SETICON
// on Windows, where the executable's own icon is the same one.

#include "app_icon.h"

#include <cstdint>
#include <cstring>
#include <map>

#include <SDL3/SDL.h>

#include <rex/logging.h>
#include <rex/ui/windowed_app_context.h>

extern const uint8_t kAppIcon[];
extern const uint32_t kAppIconSize;

namespace ng2::app_icon {
namespace {

uint32_t Le16(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8; }
uint32_t Le32(const uint8_t* p) { return Le16(p) | Le16(p + 2) << 16; }

// The .ico's PNG entries by size (0 in a size byte: 256).
std::map<int, std::pair<const uint8_t*, uint32_t>> Entries() {
  std::map<int, std::pair<const uint8_t*, uint32_t>> out;
  if (kAppIconSize < 6 || Le16(kAppIcon + 2) != 1) return out;
  uint32_t count = Le16(kAppIcon + 4);
  for (uint32_t i = 0; i < count && 6 + 16 * (i + 1) <= kAppIconSize; i++) {
    const uint8_t* e = kAppIcon + 6 + 16 * i;
    int size = e[0] ? e[0] : 256;
    uint32_t bytes = Le32(e + 8), offset = Le32(e + 12);
    if (offset < kAppIconSize && bytes <= kAppIconSize - offset &&
        std::memcmp(kAppIcon + offset, "\x89PNG", 4) == 0) {
      out[size] = {kAppIcon + offset, bytes};
    }
  }
  return out;
}

SDL_Surface* Decode(const std::pair<const uint8_t*, uint32_t>& png) {
  SDL_IOStream* io = SDL_IOFromConstMem(png.first, png.second);
  return io ? SDL_LoadPNG_IO(io, true) : nullptr;
}

// On the UI thread. Windows takes one picture (for the title bar and the
// taskbar): the one for the taskbar's 32 at the display's scale. On Linux 64,
// with 128 and 256 for Wayland's scaled displays (X11 takes the first alone).
void SetIcon() {
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  SDL_Window* window = (windows && count > 0) ? windows[0] : nullptr;
  SDL_free(windows);
  if (!window) {
    REXLOG_WARN("window icon: no window");
    return;
  }
  auto entries = Entries();
#ifdef _WIN32
  const float want = 32 * SDL_GetWindowDisplayScale(window);
  int main_size = 256;
  for (int size : {32, 48, 64, 128}) {
    if (size >= want && entries.count(size)) {
      main_size = size;
      break;
    }
  }
  const int extra[] = {0};
#else
  const int main_size = 64;
  const int extra[] = {128, 256};
#endif
  auto it = entries.find(main_size);
  SDL_Surface* icon = it != entries.end() ? Decode(it->second) : nullptr;
  if (!icon) {
    REXLOG_WARN("window icon: the built-in icon has no {} px picture ({})", main_size, SDL_GetError());
    return;
  }
  for (int size : extra) {
    auto e = size ? entries.find(size) : entries.end();
    if (SDL_Surface* s = e != entries.end() ? Decode(e->second) : nullptr) {
      SDL_AddSurfaceAlternateImage(icon, s);
      SDL_DestroySurface(s);  // (the icon holds it)
    }
  }
  if (SDL_SetWindowIcon(window, icon)) {
    REXLOG_INFO("window icon: set ({} px)", main_size);
  } else {
    REXLOG_INFO("window icon: not taken ({})", SDL_GetError());
  }
  SDL_DestroySurface(icon);
}

}  // namespace

void Start(rex::ui::WindowedAppContext* app_context) {
  if (app_context) app_context->CallInUIThread([] { SetIcon(); });
}

}  // namespace ng2::app_icon
