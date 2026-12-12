// ng2 - Ninja Gaiden II static recompilation
//
// NG2_ROOM_JUMP=<from>:<to>: a test aid to reach a cutscene without playing
// up to it. The story scripts load "rooms" (a stage, plus the cutscene stages
// that come with it) and play their cutscenes with commands run by
// sub_824428A0: a command is a u16 opcode (bit 14 picks one of two handler
// tables; the story's are in the other, at 0x83AE8A70), a u16 argument count,
// then u32 arguments. B18 loads a room, B166 waits for it, B20 plays its
// cutscene, B19 unloads it. Rewriting all four from one room to another keeps
// the script consistent: the loader and the cutscene ask for the same room.
//
// Rooms (lookup sub_836559F0, extra stages sub_836557B0) with their cutscene
// stages (the stage table at 0x83B08F98: 174 RTM01_10, 175 RTM01_30, ...):
// 3 = the opening (RTM01_10), 5 = the end of Chapter 1 (RTM01_30), 11 has
// RTM03_10 (177), 22 RTM05_10 (180), 28 RTM06_10 (182), 30 RTM05_15 (181),
// 37 RTM07_50 (185). So NG2_ROOM_JUMP=3:5 and New Game play the cutscene
// before Chapter 2 about 25 s after Chapter 1's card, then go on to Chapter
// 1's first area.
//
// NG2_TEST_EVENT=<event>:<offset>@<seconds>,... (hex, but for the seconds):
// a test aid to run a part of the story script without playing up to it, a
// Test of Valor's entry for one. The script is a table of events (0x84168B00,
// 0x20C bytes each, their count at 0x85028910) that sub_82441EE8 steps once a
// tick: +0x10 is the event's script (its body, once the event has run: the
// offsets here count from where it is then), +0x14 its place in it, +0x206 its state
// (1 runs) and +0x1F8 says the player is in one of its stages (kept only for
// the stage the player is in: 0x85028920). The aid sets an event running from
// an offset into its script, so many seconds after the player first stands in
// a stage, whatever stage that is. NG2_TEST_EVENT_PATCH=<event>:<offset>:
// <value>,... (hex) sets words of the events' scripts before that, for a
// command's argument that has to differ (a stage to load).
//
// Chapter 3's Test of Valor from the chapter's start (NG2_SCENARIO=
// chap_03:0030), where its events are 0x134-0x13C: the vortex is in stage
// 0x35, the arena is stage 0xAC, and event 0x13B loads the vortex's stage for
// the way back (patched here to load it now), 0x138 at +0x170 puts Ryu by the
// vortex, 0x135 at +0x14C is the entry after the prompt (white-out, 180
// ticks, the arena's load):
//   NG2_TEST_EVENT_PATCH=13b:20:350000,13b:34:350000
//   NG2_TEST_EVENT=13b:14@5,138:170@15,135:14c@30

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <rex/hook.h>
#include <rex/logging.h>

#include "gpu/guest.h"

namespace {

constexpr uint32_t kLoadRoom = 18, kPlayRoomCutscene = 20, kUnloadRoom = 19, kWaitRoom = 166;
constexpr uint32_t kTableBit = 1u << 14;

bool ParseJump(uint32_t& from, uint32_t& to) {
  static const char* spec = std::getenv("NG2_ROOM_JUMP");
  return spec && std::sscanf(spec, "%u:%u", &from, &to) == 2;
}

constexpr uint32_t kEvents = 0x84168B00, kEventSize = 0x20C, kEventCount = 0x85028910, kPlayerStage = 0x85028920;
constexpr uint32_t kEventStatus = 0x0, kEventWait = 0x4, kEventScript = 0x10, kEventPlace = 0x14, kEventDepth = 0x7C,
                   kEventTicks = 0x1E4, kEventWaitUntil = 0x1EC, kEventInStage = 0x1F8, kEventState = 0x206;

void Store32(uint32_t address, uint32_t value) {
  uint8_t* bytes = ng2::guest::Virtual(address);
  bytes[0] = uint8_t(value >> 24), bytes[1] = uint8_t(value >> 16);
  bytes[2] = uint8_t(value >> 8), bytes[3] = uint8_t(value);
}

// The entry after this one in a comma-separated list.
const char* Next(const char* p) {
  p = std::strchr(p, ',');
  return p ? p + 1 : nullptr;
}

// Test switches (#216): NG2_TEST_POS=x,y,z@seconds puts the player there (seconds as NG2_TEST_EVENT's: wall
// clock from the first tick with a stage, so a pause or a slow load counts too); NG2_TEST_POS_LOG=1 logs the
// player's place 4 times a second; NG2_TEST_INVINCIBLE=1 keeps the player's health from going down;
// NG2_TEST_TRACE_HEIGHT=<low>:<high>@<seconds> creates NG2_TRACE_FILE once the player is that high.
void RunTestPlayer(double seconds) {
  constexpr uint32_t kPlayer = 0x8565B4F0, kHealth = kPlayer + 0x591E, kX = kPlayer + 0x270;
  static const char* pos = std::getenv("NG2_TEST_POS");
  static const bool log = std::getenv("NG2_TEST_POS_LOG") != nullptr;
  static const bool invincible = [] {
    const bool on = std::getenv("NG2_TEST_INVINCIBLE") != nullptr;
    if (on) REXLOG_WARN("story test: NG2_TEST_INVINCIBLE: the player's health is kept full");
    return on;
  }();
  if (invincible) {  // (+0x591C the most, +0x591E and +0x5930 the health)
    const uint16_t most = ng2::guest::Load16(kPlayer + 0x591C);
    for (uint32_t at : {kPlayer + 0x591E, kPlayer + 0x5930}) {
      const uint16_t now = ng2::guest::Load16(at);
      if (most && most != 0xFFFF && now != 0 && now < most) {
        ng2::guest::Virtual(at)[0] = uint8_t(most >> 8), ng2::guest::Virtual(at)[1] = uint8_t(most);
      }
    }
  }
  static bool placed = false;
  float x, y, z, at;
  if (pos && !placed && std::sscanf(pos, "%f,%f,%f@%f", &x, &y, &z, &at) == 4 && seconds >= at) {
    placed = true;
    const float v[3] = {x, y, z};
    for (int i = 0; i < 3; i++) {
      uint32_t bits;
      std::memcpy(&bits, &v[i], 4);
      Store32(kX + 4 * i, bits);
    }
    REXLOG_INFO("story test: player put at {:.2f} {:.2f} {:.2f}", x, y, z);
  }
  // NG2_TEST_TRACE_HEIGHT=<low>:<high>@<seconds>: NG2_TRACE_FILE made (a trace started) once the player has been
  // between those heights for 0.3 s, from those seconds of play on.
  if (static const char* when = std::getenv("NG2_TEST_TRACE_HEIGHT"); when) {
    static bool done = false;
    static double since = -1;
    float low, high, from;
    if (!done && std::sscanf(when, "%f:%f@%f", &low, &high, &from) == 3 && seconds >= from) {
      const float y = ng2::guest::LoadFloat(kX + 4);
      if (y < low || y > high || y == 0.0f) {
        since = -1;
      } else if (since < 0) {
        since = seconds;
      } else if (seconds - since >= 0.3) {
        done = true;
        if (const char* file = std::getenv("NG2_TRACE_FILE")) {
          if (FILE* f = std::fopen(file, "a")) std::fclose(f);
        }
        REXLOG_INFO("story test: trace at height {:.3f} (t {:.2f})", y, seconds);
      }
    }
  }
  static double lastLog = -1;
  if (log && seconds - lastLog >= 0.25) {
    lastLog = seconds;
    std::string words;
    for (uint32_t i = 0; i < 24; i++) {
      words += fmt::format(" {:x}", ng2::guest::Load16(kPlayer + 0x5910 + 2 * i));
    }
    REXLOG_INFO("player at t {:.2f}: {:.3f} {:.3f} {:.3f} health{}", seconds, ng2::guest::LoadFloat(kX),
                ng2::guest::LoadFloat(kX + 4), ng2::guest::LoadFloat(kX + 8), words);
  }
}

void RunTestEvents() {
  static const char* patch = std::getenv("NG2_TEST_EVENT_PATCH");
  static const char* run = std::getenv("NG2_TEST_EVENT");
  static const bool player = std::getenv("NG2_TEST_POS") || std::getenv("NG2_TEST_POS_LOG") || std::getenv("NG2_TEST_INVINCIBLE") ||
                             std::getenv("NG2_TEST_TRACE_HEIGHT");
  if (!patch && !run && !player) {
    return;
  }
  using clock = std::chrono::steady_clock;
  static clock::time_point first{};
  if (first == clock::time_point{}) {
    const uint32_t stage = ng2::guest::Load16(kPlayerStage);
    if (stage == 0 || stage == 0xFFFF) {
      return;
    }
    first = clock::now();
    for (const char* p = patch; p && *p; p = Next(p)) {
      unsigned event, offset, value;
      if (std::sscanf(p, "%x:%x:%x", &event, &offset, &value) != 3 || event >= ng2::guest::Load32(kEventCount) ||
          ng2::guest::Load32(kEvents + event * kEventSize + kEventScript) == 0) {
        REXLOG_WARN("story test: NG2_TEST_EVENT_PATCH entry not used: {}", p);
        continue;
      }
      const uint32_t word = ng2::guest::Load32(kEvents + event * kEventSize + kEventScript) + offset;
      REXLOG_INFO("story test: event {:#x} +{:#x} {:#x} -> {:#x}", event, offset, ng2::guest::Load32(word), value);
      Store32(word, value);
    }
  }
  const double seconds = std::chrono::duration<double>(clock::now() - first).count();
  if (player) {
    RunTestPlayer(seconds);
  }
  static uint32_t started = 0;
  uint32_t bit = 1;
  for (const char* p = run; p && *p && bit; p = Next(p), bit <<= 1) {
    unsigned event, offset;
    float at;
    if (std::sscanf(p, "%x:%x@%f", &event, &offset, &at) != 3 || event >= ng2::guest::Load32(kEventCount)) {
      break;
    }
    const uint32_t e = kEvents + event * kEventSize;
    if (started & bit) {
      if (ng2::guest::Virtual(e)[kEventState] == 1) {
        Store32(e + kEventInStage, 1);  // (the game clears it when the player's stage changes)
      }
    } else if (seconds >= at) {
      started |= bit;
      ng2::guest::Virtual(e)[kEventState] = 1;
      Store32(e + kEventInStage, 1);
      Store32(e + kEventStatus, 1);  // waiting, for no ticks: steps at once
      ng2::guest::Virtual(e + kEventWait)[0] = 0, ng2::guest::Virtual(e + kEventWait)[1] = 0;
      Store32(e + kEventPlace, ng2::guest::Load32(e + kEventScript) + offset);
      Store32(e + kEventDepth, 0);  // no loop or call open
      Store32(e + kEventWaitUntil, 0), Store32(e + kEventTicks, 0);  // no timed wait under way; its ticks from 0
      REXLOG_INFO("story test: event {:#x} running from +{:#x} ({:08X})", event, offset,
                  ng2::guest::Load32(e + kEventPlace));
    }
  }
}

}  // namespace

REX_EXTERN(__imp__sub_824428A0);
REX_HOOK_RAW(sub_824428A0) {
  uint32_t from = 0, to = 0;
  if (ParseJump(from, to)) {
    uint32_t command = ctx.r4.u32;
    uint8_t* bytes = ng2::guest::Virtual(command);
    uint32_t op = uint32_t(bytes[0] << 8 | bytes[1]);
    uint32_t index = op & 0x3FFF;
    bool roomCommand = !(op & kTableBit) && (index == kLoadRoom || index == kWaitRoom ||
                                             index == kPlayRoomCutscene || index == kUnloadRoom);
    if (roomCommand && ng2::guest::Load32(command + 4) == from) {
      uint8_t* argument = ng2::guest::Virtual(command + 4);
      argument[0] = uint8_t(to >> 24), argument[1] = uint8_t(to >> 16);
      argument[2] = uint8_t(to >> 8), argument[3] = uint8_t(to);
      REXLOG_INFO("room jump: story command B{} for room {} now room {}", index, from, to);
    }
  }
  __imp__sub_824428A0(ctx, base);
}

REX_EXTERN(__imp__sub_82441EE8);
REX_HOOK_RAW(sub_82441EE8) {
  RunTestEvents();
  __imp__sub_82441EE8(ctx, base);
}
