// ng2 - Ninja Gaiden II static recompilation
//
// High FPS state machine and render-thread sub-frame isolation.

#include "high_fps/high_fps.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/types.h>

#include "gpu/guest.h"
#include "gpu/video.h"
#include "gpu/win_display.h"
#include "high_fps/camera_120hz.h"
#include "high_fps/input_120hz.h"
#include "high_fps/state_bridge.h"
#include "movie/movie.h"

REXCVAR_DECLARE(int32_t, present_mode);
REXCVAR_DECLARE(bool, vsync);
REXCVAR_DEFINE_INT32(frame_rate_mode, 0, "Video",
                     "0: 60 FPS (original), 1: 120 FPS (Fixed), 2: Variable (VFR)")
    .range(0, 2);
REXCVAR_DEFINE_INT32(vfr_fps_limit, 0, "Video",
                     "VFR frame rate cap: 0 unlimited/VSync, >0 target FPS, -1 Display - 3 (VRR)");

namespace ng2::high_fps {
namespace {

bool VfrAlphaLogEnabled() {
  static const bool enabled = [] {
#ifdef _WIN32
    char* val = nullptr;
    size_t len = 0;
    const bool on = (_dupenv_s(&val, &len, "NG2_VFR_ALPHA_LOG") == 0 && val && val[0] == '1');
    if (val) std::free(val);
    return on;
#else
    const char* v = std::getenv("NG2_VFR_ALPHA_LOG");
    return v && v[0] == '1';
#endif
  }();
  return enabled;
}

constexpr uint32_t kQuitFlag = 0x83C07844;
constexpr uint32_t kPostPasses = 0x84C55758;
constexpr uint32_t kSceneActive = 0x859EEB64 + 1324;  // 0x859EF090
constexpr uint32_t kRenderMgrSlotParity = 0x859EEB64 + 1316;
constexpr uint32_t kStagePoseParity = 0x851E2320;
constexpr uint32_t kRenderCounter = 0x84C5572C;
constexpr uint32_t kRenderEndFlagA = 0x84C55B48;
constexpr uint32_t kRenderEndFlagB = 0x84C55B4C;
constexpr uint32_t kSwapCounter = 0x84C55B54;
constexpr uint32_t kVblankInterval = 0x84C5342C;
constexpr uint32_t kCutscene30fpsFlag = 0x84C555D8;
constexpr uint32_t kGammaDirty = 0x83C07820;
constexpr uint32_t kTileResetFlag = 0x859F0518;
constexpr uint32_t kRenderMgr = 0x859EEB64;

struct SubFrameSnapshot {
  uint32_t postPasses = 0;
  uint32_t sceneActive = 0;
  uint32_t renderMgrSlotParity = 0;
  uint32_t stagePoseParity = 0;
  uint32_t renderCounter = 0;
  uint32_t renderEndFlagA = 0;
  uint32_t renderEndFlagB = 0;
  uint32_t swapCounter = 0;
  uint32_t vblankInterval = 0;
  uint32_t gammaDirty = 0;
  uint32_t tileResetFlag = 0;
  uint64_t ring0Count = 0;
  uint64_t ring1Count = 0;
  uint32_t ring0Addr = 0;
  uint32_t ring1Addr = 0;
};

void Store32(uint32_t address, uint32_t value) {
  *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(address)) = rex::byte_swap(value);
}

uint64_t Load64(uint32_t address) {
  return rex::byte_swap(*reinterpret_cast<const uint64_t*>(ng2::guest::Virtual(address)));
}

void Store64(uint32_t address, uint64_t value) {
  *reinterpret_cast<uint64_t*>(ng2::guest::Virtual(address)) = rex::byte_swap(value);
}

std::atomic<bool> g_vblank120Active{false};
std::atomic<bool> g_overloadDegraded{false};
std::atomic<int> g_handoffMode{int(RateMode::kOff60)};
std::atomic<int> g_handoffRawMode{int(RateMode::kOff60)};
std::atomic<uint64_t> g_logicFrameId{0};
std::atomic<int> g_phase{int(Phase::kDisabled)};
std::atomic<int> g_frameMode{int(RateMode::kOff60)};
std::atomic<uint32_t> g_subFrameIndex{0};
std::atomic<uint32_t> g_subFrameCount{1};
std::atomic<float> g_subFrameAlpha{1.0f};
std::atomic<double> g_subFrameDeltaSec{1.0 / 60.0};
std::atomic<bool> g_is30FpsMode{false};
std::atomic<uint32_t> g_d3dPresentInterval{0};
bool g_lastLogged30Fps = false;
RateMode g_lastLoggedRateMode = RateMode::kOff60;
bool g_rateModeLogged = false;

int64_t SteadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void VfrSleepUntilNs(int64_t targetNs) {
  int64_t waitNs = targetNs - SteadyNs();
  if (waitNs <= 0) {
    return;
  }
  constexpr int64_t kSpinNs = 300'000;
  if (waitNs > kSpinNs && ng2::video::PreciseSleepAvailable()) {
    ng2::video::PreciseSleepNs(waitNs - kSpinNs);
  } else if (waitNs > 1'500'000) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(waitNs - 1'500'000));
  }
  while (SteadyNs() < targetNs) {
    std::this_thread::yield();
  }
}

// Dynamic 120 Hz -> 60 Hz overload guardrail (render-thread only).
// Sub-frame wall duration includes VSync/FlipWait (~8.333 ms at 120 Hz), so
// thresholds must sit well above 8.333 ms to avoid false-triggering on healthy
// 120 Hz VSync-locked frames or 30 fps (R=4) frames where sub_822F0BF8 sleeps.
// When degraded, VsyncThread drops physical VBlank pacing back to 60 Hz in
// lockstep so R=1 NEVER runs against 120 Hz VBlanks (which would run at 2x
// game speed).
constexpr int64_t kOverloadAvgSubFrameNs = 10'500'000;   // 10.5 ms avg/sub-frame (< ~95 FPS)
constexpr int64_t kOverloadPeakSubFrameNs = 18'000'000;  // 18.0 ms severe stall peak
constexpr uint32_t kOverloadLogicFrames = 12;            // 12 consecutive 60 Hz logic frames
constexpr int64_t kRecovery60HzFrameNs = 17'500'000;     // healthy 60 Hz VSync wall time (<= 17.5 ms)
constexpr uint32_t kMinDegradedLogicFrames = 120;        // 2.0 s cooldown at 60 Hz
constexpr uint32_t kRecoveryLogicFrames = 30;            // 0.5 s steady recovery

int64_t g_logicRenderTotalNs = 0;
int64_t g_logicMaxSubFrameNs = 0;
uint32_t g_overloadStreak = 0;
uint32_t g_degradedLogicFrames = 0;
uint32_t g_recoveryStreak = 0;

bool OverloadGuardEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_HIGH_FPS_NO_GUARD");
    return !(v && v[0] == '1');
  }();
  return on;
}

void ResetOverloadGuard() {
  g_overloadDegraded.store(false, std::memory_order_release);
  g_logicRenderTotalNs = 0;
  g_logicMaxSubFrameNs = 0;
  g_overloadStreak = 0;
  g_degradedLogicFrames = 0;
  g_recoveryStreak = 0;
}

bool ShouldUseR4For30Fps() {
  if (ng2::movie::AnyFullscreenPlaying()) {
    return false;
  }
  return ng2::guest::Load32(kVblankInterval) == 2 ||
         ng2::guest::Load32(kCutscene30fpsFlag) != 0 ||
         g_d3dPresentInterval.load(std::memory_order_acquire) >= 2;
}

void EvaluateLogicFrameLoad(int64_t totalNs, int64_t maxSubNs, uint32_t subFrames) {
  if (!OverloadGuardEnabled() || !Enabled() || subFrames == 0) {
    return;
  }
  if (!g_overloadDegraded.load(std::memory_order_acquire)) {
    // Only evaluate overload in normal 60 Hz -> 120 Hz gameplay (R=2); skip
    // 30 fps UI/cutscene (R=4) where sub_822F0BF8 deliberately sleeps to 33.3 ms.
    if (!IsActive() || subFrames != 2 || ShouldUseR4For30Fps()) {
      g_overloadStreak = 0;
      return;
    }
    const int64_t avgSubNs = totalNs / int64_t(subFrames);
    if (avgSubNs > kOverloadAvgSubFrameNs || maxSubNs > kOverloadPeakSubFrameNs) {
      if (++g_overloadStreak >= kOverloadLogicFrames) {
        g_overloadDegraded.store(true, std::memory_order_release);
        g_overloadStreak = 0;
        g_degradedLogicFrames = 0;
        g_recoveryStreak = 0;
        REXLOG_WARN(
            "high_fps: render overload ({:.2f} ms avg / {:.2f} ms peak over {} frames), "
            "degrading to 60 Hz (R=1)",
            double(avgSubNs) / 1e6, double(maxSubNs) / 1e6, kOverloadLogicFrames);
      }
    } else {
      g_overloadStreak = 0;
    }
  } else {
    // While degraded, VsyncThread runs at 60 Hz (~16.67 ms per logic frame).
    if (Vblank120Active()) {
      return;  // Wait for VsyncThread to finish switching down to 60 Hz.
    }
    g_degradedLogicFrames++;
    if (maxSubNs <= kRecovery60HzFrameNs) {
      g_recoveryStreak++;
      if (g_degradedLogicFrames >= kMinDegradedLogicFrames &&
          g_recoveryStreak >= kRecoveryLogicFrames) {
        g_overloadDegraded.store(false, std::memory_order_release);
        g_overloadStreak = 0;
        g_degradedLogicFrames = 0;
        g_recoveryStreak = 0;
        REXLOG_INFO("high_fps: render load recovered ({:.2f} ms at 60 Hz), restoring 120 Hz (R=2)",
                    double(maxSubNs) / 1e6);
      }
    } else {
      g_recoveryStreak = 0;
    }
  }
}

// Render-thread local state for multi-pass sub-frame loops inside sub_822F16D0.
thread_local bool t_onRenderThread = false;
bool g_inSubFrameLoop = false;
SubFrameSnapshot g_snapshot{};
std::chrono::steady_clock::time_point g_subFrameStart{};

// VFR 60 Hz / 30 Hz logic window scheduler state (render-thread owned).
bool g_vfrWindowInit = false;
bool g_window30Fps = false;
bool g_passDecisionLatched = false;
bool g_passWillLoop = false;
bool g_stateBridgeDirty = false;
float g_maxPassAlpha = 0.0f;
int64_t g_windowStartNs = 0;
int64_t g_windowEndNs = 0;
int64_t g_windowPeriodNs = 16'666'667;

// Continuous presentation-domain VFR alignment & FIFO hysteresis state.
bool g_vfrPresentAnchorInit = false;
int64_t g_vfrWindowPresentStartNs = 0;
int64_t g_vfrPrevPresentNs = 0;
int64_t g_vfrLastPredictedPresentNs = 0;
float g_vfrPrevFrameFinalAlpha = 1.0f;
int64_t g_vfrPassBeginNs = 0;
int64_t g_vfrAvgFrontPassNs = 2'000'000;
bool g_vfrSinglePassClamp = false;
uint32_t g_vfrOverloadFrames = 0;
uint32_t g_vfrSinglePassHoldFrames = 0;
uint32_t g_vfrProbeGraceFrames = 0;
uint32_t g_vfrPassesThisFrame = 0;
int64_t g_vfrFirstPassOffsetNs = 1'000'000;

// Published VFR 60 Hz logic window anchor for VsyncThread soft PLL.
std::mutex g_vfrAnchorMutex;
int64_t g_vfrPublishedWindowStartNs = 0;
int64_t g_vfrPublishedWindowPeriodNs = 16'666'667;
int64_t g_vfrLastSampledFirstPassNs = 0;

// 60 Hz logic vblank translation state (called from DispatchInterrupt).
uint32_t g_lastDevVblank = 0;
uint32_t g_logicVblank = 0;
uint32_t g_vblankSubAccum = 0;
bool g_vblankInit = false;

void ResetVfrWindow() {
  g_vfrWindowInit = false;
  g_window30Fps = false;
  g_passDecisionLatched = false;
  g_passWillLoop = false;
  g_maxPassAlpha = 0.0f;
  g_windowStartNs = 0;
  g_windowEndNs = 0;
  g_windowPeriodNs = 16'666'667;
  g_vfrPresentAnchorInit = false;
  g_vfrWindowPresentStartNs = 0;
  g_vfrPrevPresentNs = 0;
  g_vfrLastPredictedPresentNs = 0;
  g_vfrPrevFrameFinalAlpha = 1.0f;
  g_vfrPassBeginNs = 0;
  g_vfrAvgFrontPassNs = 2'000'000;
  g_vfrSinglePassClamp = false;
  g_vfrOverloadFrames = 0;
  g_vfrSinglePassHoldFrames = 0;
  g_vfrProbeGraceFrames = 0;
  g_vfrPassesThisFrame = 0;
  {
    std::lock_guard lock(g_vfrAnchorMutex);
    g_vfrPublishedWindowStartNs = 0;
    g_vfrPublishedWindowPeriodNs = 16'666'667;
    g_vfrFirstPassOffsetNs = 1'000'000;
    g_vfrLastSampledFirstPassNs = 0;
  }
}

bool IsFifo60HzDisplay(const ng2::video::VfrPresentTelemetry& tel) {
  if (!tel.fifoPresent) {
    return false;
  }
  double hz = ng2::video::DisplayModeHz();
  if (hz <= 0.0) {
    if (int64_t modeNs = ng2::video::ModeRefreshNs(); modeNs > 0) {
      hz = 1e9 / double(modeNs);
    }
  }
  return hz > 20.0 && hz <= 63.0;
}

int64_t ResolveVfrStepNs(const ng2::video::VfrPresentTelemetry& tel) {
  const double capFps = EffectiveVfrFpsLimit();
  const int64_t capNs =
      capFps > 0.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5)) : 0;
  const int64_t modeNs = ng2::video::ModeRefreshNs();
  const int64_t workNs = std::clamp<int64_t>(
      std::max(tel.renderActiveWorkNs, tel.drawWorkerWorkNs), 0, 50'000'000LL);
  if (capNs > 0 && !tel.fifoCapBypassed) {
    // When PaceVfrPresent() is active, sub-frame cadence is set by capNs unless
    // active GPU/CPU work actually exceeds it. Do not feed back 1-pass 16.67 ms
    // renderPresentPeriodNs gaps here or a single hitch locks VFR to 60 FPS.
    return std::max(capNs, workNs);
  }
  if (tel.fifoCapBypassed || (capNs == 0 && tel.fifoPresent)) {
    // Under FIFO-paced presentation (uncapped FIFO or cap ~= displayHz), anchor
    // cadence to the display refresh floor and active work instead of EMA present
    // intervals so a 1-pass hitch cannot latch VFR at 60 FPS on 90-110 Hz panels.
    const int64_t refreshFloorNs = modeNs > 0 ? modeNs : (capNs > 0 ? capNs : 8'333'333LL);
    return std::max({capNs, refreshFloorNs, workNs});
  }
  // Uncapped non-FIFO (VRR / V-Sync Off / Mailbox): use observed presentation
  // cadence when available so GPU-bound intervals are reflected accurately,
  // falling back to active work or 240 Hz step before telemetry warms up.
  const int64_t periodNs =
      tel.renderPresentPeriodNs > 0
          ? std::clamp<int64_t>(tel.renderPresentPeriodNs, 1'000'000LL, 50'000'000LL)
          : 0;
  return periodNs > 0 ? std::max(periodNs, workNs) : std::max<int64_t>(workNs, 4'166'667LL);
}

int64_t PredictPassPresentNs(int64_t nowNs, const ng2::video::VfrPresentTelemetry& tel,
                             int64_t stepNs) {
  const int64_t minFrontNs = std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, 3'000'000LL);
  int64_t predNs = 0;
  if (tel.nextPaceNs > 0 && !tel.fifoCapBypassed) {
    const int64_t unpacedAhead =
        int64_t(tel.drawWorkerPendingSwaps) + int64_t(tel.presentsBeforePace);
    predNs = tel.nextPaceNs + unpacedAhead * stepNs;
    if (predNs < nowNs) {
      predNs = nowNs + 500'000LL;
    }
  } else {
    const int64_t totalAhead =
        int64_t(tel.drawWorkerPendingSwaps) + int64_t(tel.inFlightPresents);
    const int64_t anchorNs =
        tel.lastPresentAnchorNs > 0 ? tel.lastPresentAnchorNs : tel.lastPresentEndNs;
    if (anchorNs > 0) {
      predNs = anchorNs + (totalAhead + 1) * stepNs;
      if (predNs < nowNs + 500'000LL) {
        if (tel.fifoPresent && stepNs > 0) {
          const int64_t missed = (nowNs + 500'000LL - predNs + stepNs - 1) / stepNs;
          predNs += missed * stepNs;
        } else {
          predNs = nowNs + minFrontNs;
        }
      }
    } else {
      predNs = nowNs + std::max(minFrontNs, stepNs);
    }
  }
  if (g_vfrPrevPresentNs > 0 && predNs < g_vfrPrevPresentNs) {
    predNs = g_vfrPrevPresentNs;
  }
  return predNs;
}

void CaptureSnapshot() {
  using ng2::guest::Load32;
  g_snapshot.postPasses = Load32(kPostPasses);
  g_snapshot.sceneActive = Load32(kSceneActive);
  g_snapshot.renderMgrSlotParity = Load32(kRenderMgrSlotParity);
  g_snapshot.stagePoseParity = Load32(kStagePoseParity);
  g_snapshot.renderCounter = Load32(kRenderCounter);
  g_snapshot.renderEndFlagA = Load32(kRenderEndFlagA);
  g_snapshot.renderEndFlagB = Load32(kRenderEndFlagB);
  g_snapshot.swapCounter = Load32(kSwapCounter);
  g_snapshot.vblankInterval = Load32(kVblankInterval);
  g_snapshot.gammaDirty = Load32(kGammaDirty);
  g_snapshot.tileResetFlag = Load32(kTileResetFlag);
  g_snapshot.ring0Addr = Load32(kRenderMgr + 1296);
  g_snapshot.ring1Addr = Load32(kRenderMgr + 1300);
  g_snapshot.ring0Count = g_snapshot.ring0Addr ? Load64(g_snapshot.ring0Addr) : 0;
  g_snapshot.ring1Count = g_snapshot.ring1Addr ? Load64(g_snapshot.ring1Addr) : 0;
}

void RestoreSnapshot() {
  // OR back Pass 0's post-pass bits (cleared at sub_822F16D0 tail) without
  // clobbering any bit concurrently set by the main logic thread. Fade words
  // and fade reset flags have external writers outside the render pass and are
  // left untouched.
  Store32(kPostPasses, ng2::guest::Load32(kPostPasses) | g_snapshot.postPasses);
  Store32(kSceneActive, g_snapshot.sceneActive);
  Store32(kRenderMgrSlotParity, g_snapshot.renderMgrSlotParity);
  Store32(kStagePoseParity, g_snapshot.stagePoseParity);
  Store32(kRenderCounter, g_snapshot.renderCounter);
  Store32(kRenderEndFlagA, g_snapshot.renderEndFlagA);
  Store32(kRenderEndFlagB, g_snapshot.renderEndFlagB);
  Store32(kSwapCounter, g_snapshot.swapCounter);
  Store32(kVblankInterval, g_snapshot.vblankInterval);
  // (set by the game when the brightness changes, from any thread: kept
  // when set since Pass 0 began, so a change made during the passes isn't lost)
  Store32(kGammaDirty, ng2::guest::Load32(kGammaDirty) | g_snapshot.gammaDirty);
  Store32(kTileResetFlag, g_snapshot.tileResetFlag);
  if (g_snapshot.ring0Addr) {
    Store64(g_snapshot.ring0Addr, g_snapshot.ring0Count);
  }
  if (g_snapshot.ring1Addr) {
    Store64(g_snapshot.ring1Addr, g_snapshot.ring1Count);
  }
}

}  // namespace

RateMode CurrentRateMode() {
  if (!ng2::video::IsNativeRenderer()) {
    return RateMode::kOff60;
  }
  static const int envMode = []() -> int {
    if (const char* v = std::getenv("NG2_VFR"); v && v[0]) {
      if (v[0] == '1') {
        return int(RateMode::kVariable);
      }
      if (v[0] == '0') {
        return int(RateMode::kOff60);
      }
    }
    if (const char* v = std::getenv("NG2_HIGH_FPS"); v && v[0]) {
      return v[0] == '1' ? int(RateMode::kFixed120) : int(RateMode::kOff60);
    }
    return -1;
  }();
  if (envMode >= 0) {
    return RateMode(envMode);
  }
  // (Variable isn't offered yet: its pacing on a fixed-refresh display locks
  // to half the refresh after a minute or so, and the game's ticks drop to
  // 55-57 a second at times. A setting of 2 from a test build is 60 FPS;
  // NG2_VFR=1 still runs it.)
  const int32_t mode = REXCVAR_GET(frame_rate_mode);
  return mode == 1 ? RateMode::kFixed120 : RateMode::kOff60;
}

bool CanUseFixed120() {
  static const bool testRefresh120 = [] {
    const char* v = std::getenv("NG2_TEST_REFRESH");
    return v && std::atoi(v) >= 115;
  }();
  if (testRefresh120) {
    return true;
  }
  // (a display that shows 120 pictures a second: below 119 Hz the two
  // passes of a tick took longer than the tick and the game ran at 50-57
  // ticks a second, slow motion, under the overload guard's limit. With
  // V-Sync off the passes aren't held to the display.)
  int32_t presentMode = REXCVAR_GET(present_mode);
  if (!REXCVAR_GET(vsync) || presentMode == 0) {
    return true;
  }
  if (const double hz = ng2::video::DisplayModeHz(); hz > 0.0) {
    return hz >= 119.0;
  }
  int64_t refreshNs = 0, periodNs = 0;
  if (ng2::video::DisplayRefresh(&refreshNs, &periodNs) && periodNs > 0) {
    return periodNs <= 8'403'361;
  }
  if (int64_t modePeriodNs = ng2::video::ModeRefreshNs(); modePeriodNs > 0) {
    return modePeriodNs <= 8'403'361;
  }
  return false;
}

void LatchLogicFrameMode() {
  const RateMode raw = CurrentRateMode();
  const bool fixedCapable = (raw == RateMode::kFixed120) && CanUseFixed120();
  const bool enabled = (raw == RateMode::kVariable) || fixedCapable;
  const bool vfr = (raw == RateMode::kVariable);
  RateMode resolved = RateMode::kOff60;
  if (vfr) {
    resolved = RateMode::kVariable;
  } else if (fixedCapable && Vblank120Active() && !OverloadDegraded()) {
    resolved = RateMode::kFixed120;
  }
  if (!enabled) {
    g_d3dPresentInterval.store(0, std::memory_order_relaxed);
  }
  g_handoffRawMode.store(int(enabled ? raw : RateMode::kOff60), std::memory_order_release);
  g_handoffMode.store(int(resolved), std::memory_order_release);
  detail::g_enabledFast.store(enabled, std::memory_order_release);
  detail::g_vfrFast.store(vfr, std::memory_order_release);
  const bool active = resolved != RateMode::kOff60;
  if (detail::g_logicActiveFast.exchange(active, std::memory_order_acq_rel) && !active) {
    input::DropLatches();
  }
}

bool RefreshVsyncPacingMode(bool* outIsVfr) {
  const RateMode raw = CurrentRateMode();
  const bool vfr = (raw == RateMode::kVariable);
  const bool fixedCapable = (raw == RateMode::kFixed120) && CanUseFixed120();
  const bool enabled = vfr || fixedCapable;
  // (the flags Enabled() and IsVfrActive() read are latched once a logic
  // frame, LatchLogicFrameMode: set here too, from this thread, they changed
  // in the middle of a frame on a settings change, and with them the draw
  // worker, the frame slots and the exclusive mode)
  if (outIsVfr) {
    *outIsVfr = vfr;
  }
  return fixedCapable && !OverloadDegraded();
}

RateMode ActiveFrameMode() {
  return RateMode(g_frameMode.load(std::memory_order_acquire));
}

bool IsActiveFrameVfr() {
  return ActiveFrameMode() == RateMode::kVariable;
}

bool IsRenderThreadFirstPass() {
  return t_onRenderThread && (IsFirstSubFrame() || CurrentPhase() == Phase::kDisabled);
}

void SetVblank120Active(bool active) {
  bool prev = g_vblank120Active.exchange(active, std::memory_order_release);
  if (prev != active) {
    REXLOG_INFO("high_fps: 120 Hz VBlank pacing {}", active ? "active (60 Hz logic)" : "inactive (60 Hz)");
  }
}

bool Vblank120Active() {
  return g_vblank120Active.load(std::memory_order_acquire);
}

void NoteD3dPresentInterval(uint32_t interval) {
  g_d3dPresentInterval.store(interval, std::memory_order_release);
}

bool OverloadDegraded() {
  return g_overloadDegraded.load(std::memory_order_acquire);
}

bool IsOverloadDegraded() {
  return RateMode(g_handoffRawMode.load(std::memory_order_relaxed)) == RateMode::kFixed120 &&
         OverloadDegraded();
}

Phase CurrentPhase() {
  return Phase(g_phase.load(std::memory_order_acquire));
}

bool IsSubFrame0() {
  return IsFirstSubFrame();
}

bool IsSubFrame1() {
  Phase p = CurrentPhase();
  return p == Phase::kSubFrame1;
}

uint32_t SubFrameIndex() {
  return g_subFrameIndex.load(std::memory_order_acquire);
}

uint32_t SubFrameCount() {
  return g_subFrameCount.load(std::memory_order_acquire);
}

bool IsFirstSubFrame() {
  return CurrentPhase() != Phase::kDisabled && SubFrameIndex() == 0;
}

bool IsLastSubFrame() {
  Phase p = CurrentPhase();
  if (p == Phase::kDisabled) {
    return false;
  }
  if (IsActiveFrameVfr()) {
    return g_passDecisionLatched && !g_passWillLoop;
  }
  uint32_t idx = SubFrameIndex();
  uint32_t count = SubFrameCount();
  return count > 0 && idx + 1 >= count;
}

bool IsIntermediateSubFrame() {
  Phase p = CurrentPhase();
  if (p == Phase::kDisabled) {
    return false;
  }
  if (IsActiveFrameVfr()) {
    if (g_passDecisionLatched) {
      return g_passWillLoop;
    }
    // Before OnSwap latches the final window check, treat sub-frames with
    // alpha < 0.999 as intermediate so Phase 1 interpolation stays active.
    return SubFrameAlpha() < 0.999f;
  }
  uint32_t idx = SubFrameIndex();
  uint32_t count = SubFrameCount();
  return idx + 1 < count;
}

bool Is30FpsSubFrameMode() {
  return CurrentPhase() != Phase::kDisabled && g_is30FpsMode.load(std::memory_order_acquire);
}

uint64_t LogicFrameId() {
  return g_logicFrameId.load(std::memory_order_acquire);
}

float SubFrameAlpha() {
  if (CurrentPhase() == Phase::kDisabled) {
    return 1.0f;
  }
  return g_subFrameAlpha.load(std::memory_order_acquire);
}

double SubFrameDeltaSec() {
  return g_subFrameDeltaSec.load(std::memory_order_acquire);
}

double EffectiveVfrFpsLimit() {
  static const struct EnvCap {
    bool set;
    int32_t value;
  } envCap = []() -> EnvCap {
    if (const char* v = std::getenv("NG2_VFR_CAP"); v && v[0]) {
      return {true, std::atoi(v)};
    }
    return {false, 0};
  }();
  int32_t limit = envCap.set ? envCap.value : REXCVAR_GET(vfr_fps_limit);
  if (limit < 0) {
    double hz = ng2::video::DisplayModeHz();
    if (hz <= 0.0) {
      if (int64_t periodNs = ng2::video::ModeRefreshNs(); periodNs > 0) {
        hz = 1e9 / double(periodNs);
      }
    }
    if (hz > 63.0) {
      return std::max(60.0, std::round(hz) - 3.0);
    }
    return 0.0;
  }
  return limit > 0 ? double(limit) : 0.0;
}

bool GetVfrLogicWindowAnchor(int64_t* outWindowStartNs, int64_t* outPeriodNs) {
  if (!IsVfrActive()) {
    return false;
  }
  const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
  std::lock_guard lock(g_vfrAnchorMutex);
  const int64_t periodNs = g_vfrPublishedWindowPeriodNs;
  if (g_vfrPublishedWindowStartNs <= 0 || periodNs <= 0 || periodNs > 25'000'000LL) {
    return false;
  }
  if (tel.lastFirstPassPresentNs > 0 &&
      tel.lastFirstPassPresentNs != g_vfrLastSampledFirstPassNs &&
      std::llabs(tel.lastFirstPassPresentNs - g_vfrPublishedWindowStartNs) < 100'000'000LL) {
    g_vfrLastSampledFirstPassNs = tel.lastFirstPassPresentNs;
    int64_t rawOff = (tel.lastFirstPassPresentNs - g_vfrPublishedWindowStartNs) % periodNs;
    if (rawOff < 0) {
      rawOff += periodNs;
    }
    int64_t diff = rawOff - (g_vfrFirstPassOffsetNs % periodNs);
    if (diff > periodNs / 2) {
      diff -= periodNs;
    } else if (diff < -periodNs / 2) {
      diff += periodNs;
    }
    g_vfrFirstPassOffsetNs = (g_vfrFirstPassOffsetNs + diff / 16 + periodNs) % periodNs;
  }
  if (outWindowStartNs) {
    *outWindowStartNs = g_vfrPublishedWindowStartNs + g_vfrFirstPassOffsetNs;
  }
  if (outPeriodNs) {
    *outPeriodNs = periodNs;
  }
  return true;
}

bool PrepareVfrSwapContinue() {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled || !IsActiveFrameVfr()) {
    return false;
  }
  if (g_vfrPassBeginNs > 0) {
    const int64_t frontNs = SteadyNs() - g_vfrPassBeginNs;
    if (frontNs > 0 && frontNs < 50'000'000LL) {
      g_vfrAvgFrontPassNs = (g_vfrAvgFrontPassNs * 3 + frontNs) / 4;
    }
  }
  if (SubFrameIndex() <= 1u && !g_window30Fps && ShouldUseR4For30Fps()) {
    g_window30Fps = true;
    g_is30FpsMode.store(true, std::memory_order_release);
    g_windowPeriodNs = 33'333'333LL;
    g_windowEndNs = g_windowStartNs + g_windowPeriodNs;
    g_subFrameCount.store(4u, std::memory_order_release);
    g_snapshot.vblankInterval = ng2::guest::Load32(kVblankInterval);
    g_vfrSinglePassClamp = false;
    g_vfrOverloadFrames = 0;
    g_vfrSinglePassHoldFrames = 0;
    g_vfrProbeGraceFrames = 0;
    if (!g_lastLogged30Fps) {
      g_lastLogged30Fps = true;
      REXLOG_INFO("high_fps: promoted VFR window -> 30fps mid-frame (0x84C5342C={}, 0x84C555D8={}, d3d={})",
                  g_snapshot.vblankInterval,
                  ng2::guest::Load32(kCutscene30fpsFlag),
                  g_d3dPresentInterval.load(std::memory_order_acquire));
    }
  }
  if (!g_window30Fps) {
    const double capFps = EffectiveVfrFpsLimit();
    const int64_t capNs =
        capFps > 0.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5)) : 0;
    const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
    const bool capForcesSingle = (capNs >= 15'500'000LL);
    if (g_vfrSinglePassClamp || capForcesSingle || IsFifo60HzDisplay(tel)) {
      return false;
    }
  }
  return (SteadyNs() < g_windowEndNs) && (ng2::guest::Load32(kQuitFlag) == 0);
}

bool LatchVfrContinueAfterSwap(bool mightLoop, int64_t queuedSwapWaitNs, bool fifoPresent) {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled || !IsActiveFrameVfr()) {
    g_passWillLoop = false;
    g_passDecisionLatched = true;
    return false;
  }
  if (!mightLoop) {
    g_passWillLoop = false;
    g_passDecisionLatched = true;
    return false;
  }
  const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
  const bool actualFifo = tel.lastPresentEndNs > 0 ? tel.fifoPresent : fifoPresent;
  // Use actual backend wait+present+GPU work duration (excluding PaceVfrPresent /
  // idle VfrSleepUntilNs intervals) so a transient 1-pass frame or loading hitch
  // never traps renderPresentPeriodNs at 16.67 ms and locks VFR down to 60 FPS.
  const int64_t backendNs =
      std::max({tel.renderActiveWorkNs, tel.drawWorkerWorkNs, queuedSwapWaitNs});
  const int64_t frontNeedNs = std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, 8'000'000LL);
  int64_t marginNs = frontNeedNs + 500'000LL;
  if (!tel.drawWorkerActive) {
    // Synchronous Swap path: RunSwap/Present executes directly on the render thread.
    marginNs = actualFifo
                   ? (frontNeedNs + std::clamp<int64_t>(backendNs / 2, 1'000'000LL, 5'000'000LL))
                   : (frontNeedNs + 500'000LL);
  } else if (!g_window30Fps) {
    if (backendNs >= 13'000'000LL) {
      // Approaching the 60 Hz (16.67 ms) cliff: reserve a full backend period so
      // Pass 1 never stalls into the next logic window and causes 30 TPS slow-mo.
      marginNs = std::max<int64_t>(marginNs, backendNs + 300'000LL);
    } else if (actualFifo && backendNs >= 12'000'000LL) {
      marginNs = std::max(marginNs, (backendNs * 2) / 3);
    } else if (!actualFifo && queuedSwapWaitNs > 0) {
      marginNs = std::max<int64_t>(marginNs, queuedSwapWaitNs / 2 + 300'000LL);
    }
    // Under healthy 120+ Hz FIFO (backendNs < 12.0 ms), marginNs stays at frontNeedNs + 0.5 ms
    // (~2.5 ms) so Pass 0 returning slightly past 8.04 ms does not false-kill Pass 1.
  }
  const double capFps = EffectiveVfrFpsLimit();
  const int64_t capNs =
      capFps > 0.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5)) : 0;
  const int64_t modeNs = ng2::video::ModeRefreshNs();
  const int64_t horizonStepNs =
      capNs > 0 ? std::max(capNs, backendNs)
                : (actualFifo
                       ? std::max<int64_t>(modeNs > 0 ? modeNs : 8'333'333LL, backendNs)
                       : std::max(backendNs, frontNeedNs));
  const uint32_t queuedTotal = tel.drawWorkerPendingSwaps + tel.inFlightPresents;
  const uint32_t maxQueued = 4u;
  const bool queueFull = (queuedTotal >= maxQueued);
  constexpr int64_t kHorizonEpsNs = 250'000LL;
  const bool presentFits =
      !g_vfrPresentAnchorInit ||
      (g_vfrLastPredictedPresentNs + horizonStepNs <=
       g_vfrWindowPresentStartNs + g_windowPeriodNs + kHorizonEpsNs);
  const bool loop = !queueFull && presentFits && (SteadyNs() + marginNs < g_windowEndNs) &&
                    (ng2::guest::Load32(kQuitFlag) == 0);
  g_passWillLoop = loop;
  g_passDecisionLatched = true;
  return loop;
}

bool IsPassDecisionLatched() {
  return g_passDecisionLatched;
}

bool DecideSubFrameContinue() {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled) {
    return false;
  }
  if (!IsActiveFrameVfr()) {
    return IsIntermediateSubFrame();
  }
  return LatchVfrContinueAfterSwap(PrepareVfrSwapContinue());
}

bool PassWillLoop() {
  return g_passDecisionLatched && g_passWillLoop;
}

void OnRenderSubFrameBegin() {
  t_onRenderThread = true;

  if (!g_inSubFrameLoop) {
    const RateMode rawMode = RateMode(g_handoffRawMode.load(std::memory_order_acquire));
    const RateMode latchedMode = RateMode(g_handoffMode.load(std::memory_order_acquire));
    const bool quit = ng2::guest::Load32(kQuitFlag) != 0;
    const RateMode mode = quit ? RateMode::kOff60 : latchedMode;
    detail::g_renderActiveFast.store(mode != RateMode::kOff60, std::memory_order_release);

    if (!g_rateModeLogged || rawMode != g_lastLoggedRateMode) {
      g_rateModeLogged = true;
      g_lastLoggedRateMode = rawMode;
      REXLOG_INFO("high_fps: frame rate mode -> {}",
                  rawMode == RateMode::kVariable ? "Variable (VFR)"
                  : rawMode == RateMode::kFixed120 ? "120 FPS (Fixed)"
                                                   : "60 FPS");
    }

    g_logicFrameId.fetch_add(1, std::memory_order_release);
    if (mode == RateMode::kVariable) {
      ng2::video::OnLogicFrameBegin();
      g_frameMode.store(int(RateMode::kVariable), std::memory_order_release);
      ResetOverloadGuard();
      int64_t nowNs = SteadyNs();
      const bool use30Fps = ShouldUseR4For30Fps();
      const int64_t periodNs = use30Fps ? 33'333'333LL : 16'666'667LL;

      // Predict this pass's continuous presentation timestamp and map the logic
      // window into the presentation time domain so alpha/dt remain smooth
      // across fractional frame-rate caps without stalling CPU at 60 Hz edges.
      ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
      int64_t stepNs = ResolveVfrStepNs(tel);
      int64_t predNs = PredictPassPresentNs(nowNs, tel, stepNs);

      if (!g_vfrPresentAnchorInit ||
          predNs - g_vfrWindowPresentStartNs > 2 * periodNs ||
          g_vfrWindowPresentStartNs - predNs > 2 * periodNs) {
        const int64_t initLeadNs =
            (stepNs >= (periodNs * 85) / 100) ? periodNs : std::min(stepNs, periodNs / 2);
        g_vfrWindowPresentStartNs = predNs - initLeadNs;
        g_vfrPresentAnchorInit = true;
      } else if (predNs < g_vfrWindowPresentStartNs - 250'000LL) {
        // Guardrail: never let presentation-domain logic exceed 60.000 TPS (or
        // 30.000 TPS), while allowing Pass 0 CPU prep to start ahead of the
        // window whenever queued work pushes predNs into [W_n, W_n + P).
        const int64_t sleepNs = std::min(g_vfrWindowPresentStartNs - predNs, periodNs);
        VfrSleepUntilNs(nowNs + sleepNs);
        nowNs = SteadyNs();
        tel = ng2::video::GetVfrPresentTelemetry();
        stepNs = ResolveVfrStepNs(tel);
        predNs = PredictPassPresentNs(nowNs, tel, stepNs);
      }

      if (!g_vfrWindowInit || nowNs - g_windowEndNs > 2 * periodNs || nowNs > g_windowStartNs) {
        g_windowStartNs = nowNs;
        g_windowEndNs = nowNs + periodNs;
        g_vfrWindowInit = true;
      } else {
        g_windowEndNs = g_windowStartNs + periodNs;
      }
      g_windowPeriodNs = periodNs;
      g_window30Fps = use30Fps;
      g_is30FpsMode.store(use30Fps, std::memory_order_release);
      if (use30Fps != g_lastLogged30Fps) {
        g_lastLogged30Fps = use30Fps;
        REXLOG_INFO("high_fps: VFR logic window -> {} (0x84C5342C={}, 0x84C555D8={}, d3d={}, movie={})",
                    use30Fps ? "30 TPS UI/cutscene" : "60 TPS gameplay",
                    ng2::guest::Load32(kVblankInterval),
                    ng2::guest::Load32(kCutscene30fpsFlag),
                    g_d3dPresentInterval.load(std::memory_order_acquire),
                    ng2::movie::AnyFullscreenPlaying());
      }

      // Publish the presentation-domain 60 Hz logic window boundary so
      // VsyncThread can softly align 0x84C55B50 away from Pass 0 boundaries.
      {
        std::lock_guard lock(g_vfrAnchorMutex);
        g_vfrPublishedWindowStartNs = g_vfrWindowPresentStartNs;
        g_vfrPublishedWindowPeriodNs = periodNs;
      }
      g_vfrPassBeginNs = nowNs;

      // Evaluate sustained backend work overload hysteresis (60 TPS only) using
      // actual active pass/worker work durations rather than renderPresentPeriodNs
      // EMA so a single streaming/load spike does not punish the next 60 frames
      // down to 60 FPS under VRR or V-Sync Off.
      if (!use30Fps) {
        const int64_t workNs = std::max(tel.renderActiveWorkNs, tel.drawWorkerWorkNs);
        if (IsFifo60HzDisplay(tel)) {
          g_vfrSinglePassClamp = true;
          g_vfrOverloadFrames = 0;
          g_vfrSinglePassHoldFrames = 0;
          g_vfrProbeGraceFrames = 0;
        } else if (g_vfrSinglePassClamp) {
          g_vfrSinglePassHoldFrames++;
          const bool activeLight = (workNs <= 12'000'000LL);
          if (g_vfrSinglePassHoldFrames >= 20 && activeLight) {
            g_vfrSinglePassClamp = false;
            g_vfrOverloadFrames = 0;
            g_vfrSinglePassHoldFrames = 0;
            g_vfrProbeGraceFrames = 10;
          }
        } else if (g_vfrProbeGraceFrames > 0) {
          g_vfrProbeGraceFrames--;
        } else if (workNs > 0) {
          if (workNs >= 15'200'000LL) {
            if (++g_vfrOverloadFrames >= 2) {
              g_vfrSinglePassClamp = true;
              g_vfrOverloadFrames = 0;
              g_vfrSinglePassHoldFrames = 0;
            }
          } else if (workNs >= 14'000'000LL) {
            if (++g_vfrOverloadFrames >= 3) {
              g_vfrSinglePassClamp = true;
              g_vfrOverloadFrames = 0;
              g_vfrSinglePassHoldFrames = 0;
            }
          } else {
            g_vfrOverloadFrames = 0;
          }
        }
      } else {
        g_vfrSinglePassClamp = false;
        g_vfrOverloadFrames = 0;
        g_vfrSinglePassHoldFrames = 0;
        g_vfrProbeGraceFrames = 0;
      }

      const double dtSec =
          (g_vfrPrevPresentNs > 0)
              ? std::clamp(double(predNs - g_vfrPrevPresentNs) * 1e-9, 1.0 / 1000.0, 0.05)
              : std::clamp(double(stepNs) * 1e-9, 1.0 / 1000.0, 0.05);
      g_vfrPrevPresentNs = predNs;
      g_vfrLastPredictedPresentNs = predNs;
      const float alpha = float(std::clamp(
          double(predNs - g_vfrWindowPresentStartNs) / double(g_windowPeriodNs), 0.0, 1.0));
      g_vfrPassesThisFrame = 1;
      g_maxPassAlpha = alpha;
      g_stateBridgeDirty = true;
      g_subFrameAlpha.store(alpha, std::memory_order_release);
      g_subFrameDeltaSec.store(dtSec, std::memory_order_release);
      g_subFrameCount.store(use30Fps ? 4u : 2u, std::memory_order_release);
      g_subFrameIndex.store(0, std::memory_order_release);
      g_passDecisionLatched = false;
      g_passWillLoop = false;
      CaptureSnapshot();
      g_inSubFrameLoop = true;
      g_phase.store(int(Phase::kSubFrame0), std::memory_order_release);
      input::PollSubFrame(true);
      camera::ApplySubFrameCamera(true, alpha, float(dtSec));
      if (VfrAlphaLogEnabled()) {
        static uint64_t s_count = 0;
        static double s_minAlpha = 1.0, s_maxAlpha = 0.0, s_minDtMs = 1e9, s_maxDtMs = 0.0;
        static uint64_t s_zeroAlpha = 0, s_dupAlpha = 0, s_satAlpha = 0;
        s_minAlpha = std::min(s_minAlpha, double(alpha));
        s_maxAlpha = std::max(s_maxAlpha, double(alpha));
        s_minDtMs = std::min(s_minDtMs, dtSec * 1000.0);
        s_maxDtMs = std::max(s_maxDtMs, dtSec * 1000.0);
        if (alpha <= 0.001f) {
          s_zeroAlpha++;
          if (g_vfrPrevFrameFinalAlpha >= 0.999f) s_dupAlpha++;
        }
        if (alpha >= 0.999f) s_satAlpha++;
        if (++s_count % 120 == 0) {
          REXLOG_INFO("vfr_alpha: p0 alpha={:.3f} dt={:.2f}ms (120p: alpha [{:.3f}..{:.3f}] dt [{:.2f}..{:.2f}]ms zero={} dup={} sat={} 30fps={})",
                      alpha, dtSec * 1000.0, s_minAlpha, s_maxAlpha, s_minDtMs, s_maxDtMs,
                      s_zeroAlpha, s_dupAlpha, s_satAlpha, use30Fps ? 1 : 0);
          s_minAlpha = 1.0; s_maxAlpha = 0.0; s_minDtMs = 1e9; s_maxDtMs = 0.0;
          s_zeroAlpha = 0; s_dupAlpha = 0; s_satAlpha = 0;
        }
      }
    } else if (mode == RateMode::kFixed120) {
      ng2::video::OnLogicFrameBegin();
      g_frameMode.store(int(RateMode::kFixed120), std::memory_order_release);
      ResetVfrWindow();
      g_stateBridgeDirty = true;
      g_subFrameStart = std::chrono::steady_clock::now();
      g_logicRenderTotalNs = 0;
      g_logicMaxSubFrameNs = 0;
      const bool useR4 = ShouldUseR4For30Fps();
      g_is30FpsMode.store(useR4, std::memory_order_release);
      if (useR4 != g_lastLogged30Fps) {
        g_lastLogged30Fps = useR4;
        REXLOG_INFO("high_fps: sub-frame mode -> {} (R={}, 0x84C5342C={}, 0x84C555D8={}, movie={})",
                    useR4 ? "30fps UI/cutscene -> 120fps" : "60fps gameplay -> 120fps",
                    useR4 ? 4 : 2, ng2::guest::Load32(kVblankInterval),
                    ng2::guest::Load32(kCutscene30fpsFlag), ng2::movie::AnyFullscreenPlaying());
      }
      const uint32_t count = useR4 ? 4u : 2u;
      const float alpha = 1.0f / float(count);
      g_subFrameAlpha.store(alpha, std::memory_order_release);
      g_subFrameDeltaSec.store(1.0 / 120.0, std::memory_order_release);
      g_subFrameCount.store(count, std::memory_order_release);
      g_subFrameIndex.store(0, std::memory_order_release);
      g_passDecisionLatched = false;
      g_passWillLoop = false;
      CaptureSnapshot();
      g_inSubFrameLoop = true;
      g_phase.store(int(Phase::kSubFrame0), std::memory_order_release);
      input::PollSubFrame(true);
      camera::ApplySubFrameCamera(true, alpha, 1.0f / 120.0f);
    } else {
      const bool trackDegraded =
          (rawMode == RateMode::kFixed120 &&
           g_overloadDegraded.load(std::memory_order_acquire) && !quit);
      if (g_vfrWindowInit || g_vfrPresentAnchorInit) {
        ResetVfrWindow();
      }
      if (g_stateBridgeDirty) {
        // Advance g_logicFrameCount once on the transition frame exiting
        // high_fps -> 60 FPS so this frame does not share the last high_fps
        // frame's logic count; subsequent 60 FPS frames advance in Present().
        ng2::video::OnLogicFrameBegin();
        g_stateBridgeDirty = false;
        state_bridge::Reset();
      }
      if (rawMode == RateMode::kOff60 &&
          (g_overloadDegraded.load(std::memory_order_relaxed) || g_overloadStreak != 0 ||
           g_degradedLogicFrames != 0 || g_recoveryStreak != 0)) {
        ResetOverloadGuard();
      }
      const RateMode targetFrameMode = trackDegraded ? RateMode::kFixed120 : RateMode::kOff60;
      if (RateMode(g_frameMode.load(std::memory_order_relaxed)) != targetFrameMode) {
        g_frameMode.store(int(targetFrameMode), std::memory_order_release);
      }
      g_subFrameStart = trackDegraded ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};
      g_inSubFrameLoop = false;
      if (Phase(g_phase.load(std::memory_order_relaxed)) != Phase::kDisabled) {
        g_is30FpsMode.store(false, std::memory_order_release);
        g_subFrameAlpha.store(1.0f, std::memory_order_release);
        g_subFrameDeltaSec.store(1.0 / 60.0, std::memory_order_release);
        g_subFrameIndex.store(0, std::memory_order_release);
        g_subFrameCount.store(1, std::memory_order_release);
        g_phase.store(int(Phase::kDisabled), std::memory_order_release);
      }
    }
  } else if (ActiveFrameMode() == RateMode::kVariable) {
    const int64_t nowNs = SteadyNs();
    g_vfrPassBeginNs = nowNs;
    const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
    const int64_t stepNs = ResolveVfrStepNs(tel);
    const int64_t predNs = PredictPassPresentNs(nowNs, tel, stepNs);
    const double dtSec =
        (g_vfrPrevPresentNs > 0)
            ? std::clamp(double(predNs - g_vfrPrevPresentNs) * 1e-9, 1.0 / 1000.0, 0.05)
            : std::clamp(double(stepNs) * 1e-9, 1.0 / 1000.0, 0.05);
    g_vfrPrevPresentNs = predNs;
    g_vfrLastPredictedPresentNs = predNs;
    g_vfrPassesThisFrame++;
    float alpha = float(std::clamp(
        double(predNs - g_vfrWindowPresentStartNs) / double(g_windowPeriodNs), 0.0, 1.0));
    const float prevAlpha = g_maxPassAlpha;
    alpha = std::max(alpha, g_maxPassAlpha);
    g_maxPassAlpha = alpha;
    g_subFrameAlpha.store(alpha, std::memory_order_release);
    g_subFrameDeltaSec.store(dtSec, std::memory_order_release);
    g_subFrameIndex.fetch_add(1, std::memory_order_release);
    g_passDecisionLatched = false;
    g_passWillLoop = false;
    g_phase.store(int(Phase::kSubFrame1), std::memory_order_release);
    input::PollSubFrame(false);
    camera::ApplySubFrameCamera(false, alpha, float(dtSec));
    if (VfrAlphaLogEnabled()) {
      static uint64_t s_p1Count = 0;
      static double s_minDa = 1.0, s_maxDa = 0.0, s_minDtMs = 1e9, s_maxDtMs = 0.0;
      const double dAlpha = double(alpha) - double(prevAlpha);
      s_minDa = std::min(s_minDa, dAlpha);
      s_maxDa = std::max(s_maxDa, dAlpha);
      s_minDtMs = std::min(s_minDtMs, dtSec * 1000.0);
      s_maxDtMs = std::max(s_maxDtMs, dtSec * 1000.0);
      if (++s_p1Count % 120 == 0) {
        REXLOG_INFO("vfr_alpha: p1+ alpha={:.3f} dAlpha={:.3f} dt={:.2f}ms (120p1 dAlpha [{:.3f}..{:.3f}] dt [{:.2f}..{:.2f}]ms)",
                    alpha, dAlpha, dtSec * 1000.0, s_minDa, s_maxDa, s_minDtMs, s_maxDtMs);
        s_minDa = 1.0; s_maxDa = 0.0;
        s_minDtMs = 1e9; s_maxDtMs = 0.0;
      }
    }
  } else {
    g_subFrameStart = std::chrono::steady_clock::now();
    const uint32_t count = g_subFrameCount.load(std::memory_order_acquire);
    const uint32_t idx = g_subFrameIndex.load(std::memory_order_acquire) + 1;
    const float alpha = float(idx + 1) / float(count);
    g_subFrameAlpha.store(alpha, std::memory_order_release);
    g_subFrameDeltaSec.store(1.0 / 120.0, std::memory_order_release);
    g_subFrameIndex.store(idx, std::memory_order_release);
    g_inSubFrameLoop = (idx + 1 < count);
    g_phase.store(int(Phase::kSubFrame1), std::memory_order_release);
    input::PollSubFrame(false);
    camera::ApplySubFrameCamera(false, alpha, 1.0f / 120.0f);
  }
}

bool ShouldLoopRenderSubFrame() {
  Phase phase = Phase(g_phase.load(std::memory_order_acquire));
  if (phase == Phase::kDisabled && ActiveFrameMode() == RateMode::kOff60) {
    return false;
  }
  if (IsActiveFrameVfr() && (phase == Phase::kSubFrame0 || phase == Phase::kSubFrame1)) {
    if (!g_passDecisionLatched) {
      DecideSubFrameContinue();
    }
    const bool quit = ng2::guest::Load32(kQuitFlag) != 0;
    if (g_passWillLoop && !quit) {
      g_inSubFrameLoop = true;
      RestoreSnapshot();
      return true;
    }
    const int64_t nowExitNs = SteadyNs();
    if (quit) {
      ResetVfrWindow();
    } else {
      g_vfrPrevFrameFinalAlpha = g_maxPassAlpha;
      if (g_vfrPresentAnchorInit) {
        g_vfrWindowPresentStartNs += g_windowPeriodNs;
        const int64_t expectedEndNs = g_vfrWindowPresentStartNs + g_windowPeriodNs;
        if (g_vfrLastPredictedPresentNs >= expectedEndNs) {
          const int64_t stepNs = ResolveVfrStepNs(ng2::video::GetVfrPresentTelemetry());
          const int64_t leadNs =
              (stepNs >= (g_windowPeriodNs * 85) / 100)
                  ? g_windowPeriodNs
                  : std::min(stepNs, g_windowPeriodNs / 2);
          g_vfrWindowPresentStartNs = g_vfrLastPredictedPresentNs - leadNs;
        }
      }
      if (nowExitNs - g_windowEndNs > g_windowPeriodNs) {
        g_windowStartNs = nowExitNs;
      } else {
        g_windowStartNs = g_windowEndNs;
      }
    }
    camera::RestoreLogicCamera();
    g_inSubFrameLoop = false;
    g_passDecisionLatched = false;
    g_passWillLoop = false;
    g_maxPassAlpha = 0.0f;
    g_is30FpsMode.store(false, std::memory_order_release);
    g_subFrameAlpha.store(1.0f, std::memory_order_release);
    g_subFrameIndex.store(0, std::memory_order_release);
    g_subFrameCount.store(1, std::memory_order_release);
    g_phase.store(int(Phase::kDisabled), std::memory_order_release);
    g_frameMode.store(int(RateMode::kOff60), std::memory_order_release);
    return false;
  }

  if (phase == Phase::kSubFrame0 || phase == Phase::kSubFrame1) {
    int64_t ns = 0;
    if (g_subFrameStart != std::chrono::steady_clock::time_point()) {
      ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now() - g_subFrameStart)
               .count();
      NoteSubFrameDurationNs(ns);
      g_logicRenderTotalNs += ns;
      if (ns > g_logicMaxSubFrameNs) {
        g_logicMaxSubFrameNs = ns;
      }
    }
    uint32_t idx = g_subFrameIndex.load(std::memory_order_acquire);
    uint32_t count = g_subFrameCount.load(std::memory_order_acquire);
    // If sub_8363A6A8 turned on 0x84C5342C=2 mid-SF0 (entering a 30fps cutscene
    // without a movie), promote this pass to R=4 and retain vblankInterval=2.
    if (idx == 0 && count == 2 && ShouldUseR4For30Fps()) {
      count = 4;
      g_is30FpsMode.store(true, std::memory_order_release);
      g_subFrameCount.store(count, std::memory_order_release);
      g_snapshot.vblankInterval = ng2::guest::Load32(kVblankInterval);
      if (!g_lastLogged30Fps) {
        g_lastLogged30Fps = true;
        REXLOG_INFO("high_fps: promoted sub-frame mode -> R=4 mid-frame (0x84C5342C={})",
                    g_snapshot.vblankInterval);
      }
    }
    if (idx + 1 < count) {
      if (ng2::guest::Load32(kQuitFlag) != 0) {
        camera::RestoreLogicCamera();
        g_inSubFrameLoop = false;
        g_is30FpsMode.store(false, std::memory_order_release);
        g_subFrameAlpha.store(1.0f, std::memory_order_release);
        g_subFrameIndex.store(0, std::memory_order_release);
        g_subFrameCount.store(1, std::memory_order_release);
        g_phase.store(int(Phase::kDisabled), std::memory_order_release);
        g_frameMode.store(int(RateMode::kOff60), std::memory_order_release);
        return false;
      }
      g_inSubFrameLoop = true;
      RestoreSnapshot();
      return true;
    }
    EvaluateLogicFrameLoad(g_logicRenderTotalNs, g_logicMaxSubFrameNs, count);
  } else if (ActiveFrameMode() == RateMode::kFixed120 &&
             g_overloadDegraded.load(std::memory_order_acquire) &&
             g_subFrameStart != std::chrono::steady_clock::time_point()) {
    int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now() - g_subFrameStart)
                     .count();
    EvaluateLogicFrameLoad(ns, ns, 1);
  }
  camera::RestoreLogicCamera();
  g_inSubFrameLoop = false;
  g_is30FpsMode.store(false, std::memory_order_release);
  g_subFrameAlpha.store(1.0f, std::memory_order_release);
  g_subFrameIndex.store(0, std::memory_order_release);
  g_subFrameCount.store(1, std::memory_order_release);
  g_phase.store(int(Phase::kDisabled), std::memory_order_release);
  g_frameMode.store(int(RateMode::kOff60), std::memory_order_release);
  return false;
}

uint32_t TranslateLogicVblank(uint32_t devVblankCount) {
  if (!g_vblankInit) {
    g_vblankInit = true;
    g_lastDevVblank = devVblankCount;
    g_logicVblank = devVblankCount;
    g_vblankSubAccum = 0;
    return g_logicVblank;
  }
  uint32_t delta = devVblankCount - g_lastDevVblank;
  g_lastDevVblank = devVblankCount;
  if (!IsVfrActive() && Vblank120Active()) {
    g_vblankSubAccum += delta;
    g_logicVblank += g_vblankSubAccum / 2;
    g_vblankSubAccum %= 2;
  } else {
    g_logicVblank += delta;
    g_vblankSubAccum = 0;
  }
  return g_logicVblank;
}

void NoteSubFrameDurationNs(int64_t ns) {
  if (!IsActive() || IsVfrActive()) {
    return;
  }
  static uint32_t slowStreak = 0;
  static uint32_t slowWarnings = 0;
  // Normal 120 Hz VSync-locked sub-frames sit at ~8.33 ms wall time; only warn
  // when sustained sub-frame duration actually falls behind 120 Hz (> 10.0 ms).
  if (ns > 10'000'000) {
    if (++slowStreak == 32 && slowWarnings < 10) {
      slowWarnings++;
      REXLOG_WARN("high_fps: 32 consecutive sub-frames exceeded 10.0 ms (last {:.2f} ms)",
                  double(ns) / 1e6);
    }
  } else {
    slowStreak = 0;
  }
}

}  // namespace ng2::high_fps
