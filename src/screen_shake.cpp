// ng2 - Ninja Gaiden II static recompilation
//
// Screen Shake Off (screen_shake): no shaking of the camera on hits,
// finishers, Ultimate Techniques and explosions (#181).
//
// The game's camera update (sub_822FA8C8) moves the camera it has worked out
// by its shakes in sub_822FDE08: each camera has six shake slots, 240 bytes
// apart, each with four channels and their timers. For each slot it asks
// whether it is still running (sub_822FE8B8: any of the timers left), steps
// it (sub_822FEA10) and adds its offsets; when none was running, the camera
// is left as it is. With the setting off, a running slot is still stepped,
// so its timers run out as they would, but the check says it is done: no
// offset reaches the camera, and turning the setting back on starts no shake
// that has already ended.

#include <cstdint>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc/context.h>

REXCVAR_DEFINE_BOOL(screen_shake, true, "Gameplay",
                    "The camera shakes on hits, finishers and explosions (false: it never does)");

namespace {
// The check's call in sub_822FDE08's loop over the slots (its return address).
constexpr uint32_t kShakeLoopCheck = 0x822FDF50;
}  // namespace

REX_EXTERN(__imp__sub_822FEA10);
REX_EXTERN(__imp__sub_822FE8B8);
REX_HOOK_RAW(sub_822FE8B8) {
  const uint32_t slot = ctx.r3.u32;
  const bool fromShakes = uint32_t(ctx.lr) == kShakeLoopCheck;
  __imp__sub_822FE8B8(ctx, base);
  if (!fromShakes || REXCVAR_GET(screen_shake) || ctx.r3.u32 == 0) {
    return;
  }
  PPCContext saved = ctx;
  ctx.r3.u64 = slot;
  __imp__sub_822FEA10(ctx, base);
  const auto fpscr = ctx.fpscr;  // (the host's float mode as the step left it)
  ctx = saved;
  ctx.fpscr = fpscr;
  ctx.fpscr.disableFlushModeUnconditional();  // (as the loop's own call is followed)
  ctx.r3.u64 = 0;
}
