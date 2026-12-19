// SPDX-License-Identifier: AGPL-3.0-or-later
//
// CarPlay -> HUD bridge for Mazda Connect (CMU150).
//
// Part of an AGPL-3.0 work - see NOTICE.md for full attribution.
//
// svcjcinavi HUD guard: stops the factory navigation from blinking the
// CarPlay maneuver off the HUD.
//
// === The problem ==============================================
//
// With a Nav SD card inserted, the factory navigation engine (NNG) keeps
// running in free-drive mode while CarPlay guides. Every time the current
// road name changes, svcjcinavi's HUD sender (thUpdateGuidanceChangeToHUD)
// pushes a frame pair of its own:
//
//   VBS_NAVI_SetHUDDisplayMsgReq      nextManeuverInfo = 0 (no arrow), dist 0
//   VBS_NAVI_TMC_SetHUD_Display_Msg2  current street, svcjcinavi's sync bit
//
// The HUD shows the last frame it got, so the CarPlay arrow, distance and
// street disappear until the bridge's next ~0.5 s keep-alive repaints them.
// Seen in a user log (Google Maps, wireless CarPlay, 74.00.324 EU): 8 such
// frames in a 2.5 minute route, each one matching a ~0.5 s HUD dropout.
//
// === What we do ===============================================
//
// This library is LD_PRELOADed into the jcinavi service only. It shadows the
// two setters svcjcinavi imports from libjcivbsnaviclient.so. While the
// bridge (jciCARPLAY) reports a fresh, active CarPlay frame
// (shared/cp_hud_state.h), the factory frame pair is replaced by an exact copy
// of the bridge's last pair: same maneuver, distance, speed fields, sync bit
// and street. To the HUD that is indistinguishable from the bridge's own
// keep-alive re-send, so nothing changes on screen. Otherwise (no CarPlay
// route, bridge not installed or stale record) every call passes through
// untouched — factory behaviour.
//
// The caller's structs are never modified: we forward our own copies.
//
// Safety: jcinavi runs with reset_board="yes" on a stock CMU, so a crash here
// would reboot the head unit. The code is plain C-style, does not allocate,
// cannot throw, and falls back to transparent passthrough on any doubt.
//
// Co-existence: the real setters are reached with dlsym(RTLD_NEXT), so a hook
// preloaded after this one (e.g. the Android Auto mod's svcjcinavi merge
// hook) is still called.

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../shared/cp_hud_state.h"

// The two OEM wire structs (same layout as patches/blmjcicarplay/oem/
// libjcivbsnaviclient.h). Not included from there: that header declares the
// setters with C++ linkage for the bridge's own thunks, while here they must
// be the C symbols svcjcinavi imports.
struct VbsNaviHudDisplay {        // (uqyqyy)
    uint32_t nextManeuverInfo;
    uint16_t distanceValue;
    uint8_t  distanceUnit;
    uint16_t displaySpeedLimit;
    uint8_t  displaySpeedUnit;
    uint8_t  text_ID3;
};
struct VbsNaviHudMsg2 {           // (sy)
    const char *guidancePointName;
    uint8_t     syncBit;
};
static_assert(sizeof(VbsNaviHudDisplay) == 12, "VbsNaviHudDisplay layout");
static_assert(sizeof(VbsNaviHudMsg2) == 8, "VbsNaviHudMsg2 layout");

#define GUARD_EXPORT extern "C" __attribute__((visibility("default")))

#ifdef DEBUG
#  define GLOG(...) do { FILE *f_ = fopen("/tmp/cp-hud-mod-navi.log", "a"); \
                         if (f_) { fprintf(f_, __VA_ARGS__); fputc('\n', f_); fclose(f_); } } while (0)
#else
#  define GLOG(...) do { } while (0)
#endif

GUARD_EXPORT int VBS_NAVI_SetHUDDisplayMsgReq(void *conn, VbsNaviHudDisplay *disp,
                                              void *unused, void *cb, void *user);
GUARD_EXPORT int VBS_NAVI_TMC_SetHUD_Display_Msg2(void *conn, VbsNaviHudMsg2 *msg2,
                                                  void *unused, void *cb, void *user);

namespace {

typedef int (*SetFn)(void *, VbsNaviHudDisplay *, void *, void *, void *);
typedef int (*Msg2Fn)(void *, VbsNaviHudMsg2 *, void *, void *, void *);

constexpr const char *kSvcjcinaviSo     = "/jci/navi/svcjcinavi.so";
constexpr const char *kVbsClientAbspath = "/jci/lib/libjcivbsnaviclient.so";

bool   g_init       = false;
bool   g_in_jcinavi = false;
SetFn  g_real_set   = nullptr;
Msg2Fn g_real_msg2  = nullptr;

// svcjcinavi sends Msg2 back-to-back right after Msg1 on the same sender
// thread, so the street strip belongs to the maneuver frame just before it.
// Set by the Msg1 hook when it replaced the frame, consumed by the Msg2 hook.
bool                 g_replace_next_strip = false;
cp_hud_state::Record g_rec;

void *resolve(const char *name, void *self)
{
    void *p = dlsym(RTLD_NEXT, name);
    if (p != nullptr && p != self) return p;
    void *h = dlopen(kVbsClientAbspath, RTLD_NOW | RTLD_NOLOAD);
    if (h == nullptr) h = dlopen(kVbsClientAbspath, RTLD_NOW);
    if (h == nullptr) return nullptr;
    p = dlsym(h, name);
    return (p != self) ? p : nullptr;
}

void ensure_init()
{
    if (g_init) return;
    g_init = true;
    void *h = dlopen(kSvcjcinaviSo, RTLD_NOW | RTLD_NOLOAD);
    g_in_jcinavi = (h != nullptr);
    if (h != nullptr) dlclose(h);   // drop the extra NOLOAD reference only
    g_real_set  = reinterpret_cast<SetFn>(resolve(
        "VBS_NAVI_SetHUDDisplayMsgReq", reinterpret_cast<void *>(&VBS_NAVI_SetHUDDisplayMsgReq)));
    g_real_msg2 = reinterpret_cast<Msg2Fn>(resolve(
        "VBS_NAVI_TMC_SetHUD_Display_Msg2", reinterpret_cast<void *>(&VBS_NAVI_TMC_SetHUD_Display_Msg2)));
    GLOG("nng_guard: init in_jcinavi=%d set=%p msg2=%p", g_in_jcinavi ? 1 : 0,
         reinterpret_cast<void *>(g_real_set), reinterpret_cast<void *>(g_real_msg2));
}

}  // namespace

GUARD_EXPORT int VBS_NAVI_SetHUDDisplayMsgReq(void *conn, VbsNaviHudDisplay *disp,
                                              void *unused, void *cb, void *user)
{
    ensure_init();
    g_replace_next_strip = false;
    if (g_real_set == nullptr) return 0;
    if (!g_in_jcinavi || disp == nullptr || !cp_hud_state::read_active(g_rec))
        return g_real_set(conn, disp, unused, cb, user);

    VbsNaviHudDisplay copy;
    memset(&copy, 0, sizeof(copy));
    copy.nextManeuverInfo  = g_rec.nextManeuverInfo;
    copy.distanceValue     = g_rec.distanceValue;
    copy.distanceUnit      = g_rec.distanceUnit;
    copy.displaySpeedLimit = g_rec.displaySpeedLimit;
    copy.displaySpeedUnit  = g_rec.displaySpeedUnit;
    copy.text_ID3          = g_rec.text_ID3;
    g_replace_next_strip = true;
    GLOG("nng_guard: factory frame man=%u dist=%u sync=%u -> CarPlay copy man=%u dist=%u sync=%u",
         static_cast<unsigned>(disp->nextManeuverInfo), static_cast<unsigned>(disp->distanceValue),
         static_cast<unsigned>(disp->text_ID3), static_cast<unsigned>(copy.nextManeuverInfo),
         static_cast<unsigned>(copy.distanceValue), static_cast<unsigned>(copy.text_ID3));
    return g_real_set(conn, &copy, unused, cb, user);
}

GUARD_EXPORT int VBS_NAVI_TMC_SetHUD_Display_Msg2(void *conn, VbsNaviHudMsg2 *msg2,
                                                  void *unused, void *cb, void *user)
{
    ensure_init();
    bool replace = g_replace_next_strip;
    g_replace_next_strip = false;
    if (g_real_msg2 == nullptr) return 0;
    if (!replace || msg2 == nullptr)
        return g_real_msg2(conn, msg2, unused, cb, user);

    // g_rec was read (and NUL-terminated) by the Msg1 hook for this same pair.
    // The real setter copies the string before returning, so pointing at our
    // buffer for the duration of the call is safe.
    VbsNaviHudMsg2 copy;
    memset(&copy, 0, sizeof(copy));
    copy.guidancePointName = g_rec.street[0] ? g_rec.street : " ";
    copy.syncBit           = g_rec.text_ID3;
    GLOG("nng_guard: factory strip sync=%u -> CarPlay street sync=%u",
         static_cast<unsigned>(msg2->syncBit), static_cast<unsigned>(copy.syncBit));
    return g_real_msg2(conn, &copy, unused, cb, user);
}
