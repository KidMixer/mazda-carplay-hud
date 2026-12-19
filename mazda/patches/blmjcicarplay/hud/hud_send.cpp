// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Adapted from headunit (https://github.com/Trevelopment/headunit),
// licensed under GNU AGPL v3.
// See NOTICE.md at the repo root for the full attribution.
//
// HUD output module — converts the AAP nav events surfaced by nav.cpp
// into Mazda "Active Driving Display" HUD frames.
//
// === Transport: OEM libjcidbus (NOT dbus-c++) ================
//
// This module talks to com.jci.vbs.navi through the OEM's own
// libjcidbus + libjcivbsnaviclient C libraries (see oem/), NOT the
// vendored dbus-c++ proxies. Reasons (all observed on real cars during
// this project's own testing):
//   * libjcidbus disables libdbus exit-on-disconnect, so a private
//     service-bus teardown (e.g. an AndroidAuto<->CarPlay source
//     switch) is NON-FATAL — it no longer raises a self-directed
//     SIGSEGV that kills {L_jciCARPLAY} (= the "đi 1 lúc bị reboot" bug).
//   * libjcidbus runs its OWN I/O worker thread, so there is no
//     dispatcher WE own polling a dead socket after a drop (= the
//     "mất HUD sau 1 lúc" bug) and no use-after-free at teardown.
//   * All D-Bus bring-up happens on the sender thread, so creating an
//     AA session never blocks on a synchronous HUD probe.
// This replaces the previous dbus-c++ path and its hand-rolled
// reconnect/leak/outer-catch workarounds (the OEM lib handles it).
//
// === Producer / consumer ====================================
//
// On every 0x500 / 0x501 / 0x502 event nav.cpp pushes via the hud_on_*
// functions (SDK protobuf-decode thread — MUST NOT block): write the
// seqlock-protected snapshot, bump g_seq twice, notify the sender cv.
// The sender thread re-reads the snapshot, diffs vs the previous, and
// makes the warranted OEM calls (SetHUDDisplayMsgReq for the
// maneuver/distance block, SetHUD_Display_Msg2 for the road strip).
// Coalescing (seqlock + "latest wins") means a burst of updates folds
// into one send.

#include "../patch.h"
#include "hud_send.h"
#include "../oem/libjcivbsnaviclient.h"   // OEM transport (libjcidbus + VBS_NAVI_*)
#include "../../shared/cp_hud_state.h"     // last-frame record for the svcjcinavi hook

#include <cstring>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>

// [2026-06-13 #3] Defined in nav.cpp — flags the nav-side selection/emit state for reset on the
// next maneuver (msgrcv thread) so the HUD repaints when a route is re-started after a nav-off.
extern "C" void nav_request_reset(void);

namespace {

// ===== [VN-PATCH] Vietnamese UTF-8 normalization =============================
//
// Mazda HUD cluster ECU font (baked into HUD firmware) renders:
//   - 1-byte ASCII                                       ✓
//   - 2-byte UTF-8 (Latin-1 Supp + Latin Extended-A/B)   ✓ ô ư ơ â ê ă đ á à
//   - 3-byte UTF-8 (Latin Extended Additional U+1E00..)  ✗ silently DROPPED
//   - Combining marks (U+0300..U+036F)                   ✗ silently DROPPED
//
// (NFD decomposition test confirmed HUD font lacks combining mark glyphs.)
//
// Vietnamese precomposed chars with 2 stacked diacritics (ề = ê + grave,
// ớ = ơ + acute, ấ = â + acute) live in Latin Extended Additional U+1E00..
// and are 3-byte UTF-8. The HUD ECU font lacks these so without patch:
//   CMU :  "về hướng Gia Mô"
//   HUD :  "v  hư ng Gia Mô"   (ề, ớ silently dropped)
//
// Fix: normalize 3-byte VN chars to nearest 2-byte equivalent (NFC-style),
// dropping the tone mark but preserving circumflex/horn/breve structure:
//   ề ế ể ễ ệ          -> ê
//   ấ ầ ẩ ẫ ậ          -> â
//   ố ồ ổ ỗ ộ          -> ô
//   ớ ờ ở ỡ ợ          -> ơ
//   ứ ừ ử ữ ự          -> ư
//   ắ ằ ẳ ẵ ặ          -> ă
//   ả ạ                -> a  (no 2-byte composed: fall back to ASCII)
//   ẻ ẽ ẹ              -> e
//   ỉ ị                -> i  (Ĩ ĩ are 2-byte, untouched)
//   ỏ ọ                -> o  (Õ õ are 2-byte, untouched)
//   ủ ụ                -> u  (Ũ ũ are 2-byte, untouched)
//   ỳ ỷ ỹ ỵ            -> y  (Ý ý are 2-byte, untouched)
//
// 1-byte ASCII and 2-byte UTF-8 pass through unchanged. Result on HUD:
//   "vê hương Gia Mô"   (structure-preserved Vietnamese, lost tones only)
//
// Toggle: 1 = normalize 3-byte -> 2-byte/ASCII  (default — matches HUD font)
//         0 = pass UTF-8 unchanged             (set if HUD has full VN font)
#ifndef CARPLAY_VN_NORMALIZE
#define CARPLAY_VN_NORMALIZE 1
#endif

// Map a 3-byte Vietnamese codepoint (U+1E00..U+1EFF) to its best 2-byte
// or 1-byte equivalent. Returns the replacement codepoint:
//   - cp >= 0x80   : write as 2-byte UTF-8 (composed Latin char)
//   - cp <  0x80   : write as 1-byte ASCII
//   - cp == 0      : no mapping (not a Vietnamese 3-byte char)
static uint32_t vn_normalize_3byte_cp(uint32_t cp)
{
    switch (cp) {
    // ===== Uppercase ===========================================================
    case 0x1EA0: case 0x1EA2:                                       return 'A';        // Ạ Ả
    case 0x1EA4: case 0x1EA6: case 0x1EA8: case 0x1EAA: case 0x1EAC: return 0x00C2;     // Ấ Ầ Ẩ Ẫ Ậ -> Â
    case 0x1EAE: case 0x1EB0: case 0x1EB2: case 0x1EB4: case 0x1EB6: return 0x0102;     // Ắ Ằ Ẳ Ẵ Ặ -> Ă
    case 0x1EB8: case 0x1EBA: case 0x1EBC:                           return 'E';        // Ẹ Ẻ Ẽ
    case 0x1EBE: case 0x1EC0: case 0x1EC2: case 0x1EC4: case 0x1EC6: return 0x00CA;     // Ế Ề Ể Ễ Ệ -> Ê
    case 0x1EC8: case 0x1ECA:                                       return 'I';        // Ỉ Ị
    case 0x1ECC: case 0x1ECE:                                       return 'O';        // Ọ Ỏ
    case 0x1ED0: case 0x1ED2: case 0x1ED4: case 0x1ED6: case 0x1ED8: return 0x00D4;     // Ố Ồ Ổ Ỗ Ộ -> Ô
    case 0x1EDA: case 0x1EDC: case 0x1EDE: case 0x1EE0: case 0x1EE2: return 0x01A0;     // Ớ Ờ Ở Ỡ Ợ -> Ơ
    case 0x1EE4: case 0x1EE6:                                       return 'U';        // Ụ Ủ
    case 0x1EE8: case 0x1EEA: case 0x1EEC: case 0x1EEE: case 0x1EF0: return 0x01AF;     // Ứ Ừ Ử Ữ Ự -> Ư
    case 0x1EF2: case 0x1EF4: case 0x1EF6: case 0x1EF8:              return 'Y';        // Ỳ Ỵ Ỷ Ỹ
    // ===== Lowercase ===========================================================
    case 0x1EA1: case 0x1EA3:                                       return 'a';        // ạ ả
    case 0x1EA5: case 0x1EA7: case 0x1EA9: case 0x1EAB: case 0x1EAD: return 0x00E2;     // ấ ầ ẩ ẫ ậ -> â
    case 0x1EAF: case 0x1EB1: case 0x1EB3: case 0x1EB5: case 0x1EB7: return 0x0103;     // ắ ằ ẳ ẵ ặ -> ă
    case 0x1EB9: case 0x1EBB: case 0x1EBD:                           return 'e';        // ẹ ẻ ẽ
    case 0x1EBF: case 0x1EC1: case 0x1EC3: case 0x1EC5: case 0x1EC7: return 0x00EA;     // ế ề ể ễ ệ -> ê
    case 0x1EC9: case 0x1ECB:                                       return 'i';        // ỉ ị
    case 0x1ECD: case 0x1ECF:                                       return 'o';        // ọ ỏ
    case 0x1ED1: case 0x1ED3: case 0x1ED5: case 0x1ED7: case 0x1ED9: return 0x00F4;     // ố ồ ổ ỗ ộ -> ô
    case 0x1EDB: case 0x1EDD: case 0x1EDF: case 0x1EE1: case 0x1EE3: return 0x01A1;     // ớ ờ ở ỡ ợ -> ơ
    case 0x1EE5: case 0x1EE7:                                       return 'u';        // ụ ủ
    case 0x1EE9: case 0x1EEB: case 0x1EED: case 0x1EEF: case 0x1EF1: return 0x01B0;     // ứ ừ ử ữ ự -> ư
    case 0x1EF3: case 0x1EF5: case 0x1EF7: case 0x1EF9:              return 'y';        // ỳ ỵ ỷ ỹ
    default:                                                         return 0;          // unhandled — caller drops/skips
    }
}

// Normalize UTF-8 src -> dst. 1-byte and 2-byte chars pass through unchanged.
// 3-byte Vietnamese chars are normalized to their renderable 2-byte/1-byte
// equivalent (see vn_normalize_3byte_cp). Other 3-byte and 4-byte chars are
// replaced with '?' so the slot stays visible. Always NUL-terminates dst.
// Returns bytes written (excluding NUL).
static size_t normalize_vn(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) return 0;
    if (!src) { dst[0] = '\0'; return 0; }

    size_t di = 0;
    const size_t max = dst_sz - 1;  // reserve room for NUL
    const unsigned char *s = reinterpret_cast<const unsigned char *>(src);

    while (*s && di < max) {
        unsigned char c = *s;
        uint32_t cp = 0;
        size_t nb = 1;

        if ((c & 0x80) == 0) {
            // 1-byte ASCII — pass through
            dst[di++] = static_cast<char>(c);
            s++;
            continue;
        } else if ((c & 0xE0) == 0xC0 && s[1]) {
            // 2-byte UTF-8 — pass through (HUD renders these)
            if (di + 2 > max) break;
            dst[di++] = static_cast<char>(c);
            dst[di++] = static_cast<char>(s[1]);
            s += 2;
            continue;
        } else if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
            cp = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
            nb = 3;
        } else if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
            cp = ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
                 ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
            nb = 4;
        } else {
            // Invalid UTF-8 start byte — skip
            s++;
            continue;
        }

        // 3-byte or 4-byte — try Vietnamese normalization
        uint32_t mapped = (nb == 3) ? vn_normalize_3byte_cp(cp) : 0;
        if (mapped < 0x80 && mapped != 0) {
            // ASCII fallback
            dst[di++] = static_cast<char>(mapped);
        } else if (mapped >= 0x80 && mapped < 0x800) {
            // 2-byte UTF-8 composed
            if (di + 2 > max) break;
            dst[di++] = static_cast<char>(0xC0 | (mapped >> 6));
            dst[di++] = static_cast<char>(0x80 | (mapped & 0x3F));
        } else {
            // No Vietnamese mapping (non-VN 3-byte or any 4-byte) — show '?'
            // so the slot stays visible (HUD would drop the original anyway).
            dst[di++] = '?';
        }
        s += nb;
    }

    dst[di] = '\0';
    return di;
}

// ===== End VN-PATCH ==========================================================

// Well-known name we acquire on the service bus (libjcidbus registers it
// via dbus_bus_request_name). A novel name avoids colliding with the real
// com.jci.vbs.navi service (which we only send method calls to). MUST also
// differ from the AA shim's name "com.jci.aapa.hud": on a unit where BOTH the
// AA (jciAAPA) and CarPlay (jciCARPLAY) shims run, the 2nd process to request
// the SAME well-known name fails dbus_bus_request_name -> JCIDBUS_conn_connect
// returns 0 -> sender thread exits -> no HUD. So CarPlay uses its own name.
constexpr const char *kBusName = "com.jci.carplay.hud";

// === Mazda HUD turn-icon enum =================================
//
// Mirrors `NaviTurns` in reference hud.h. These are the integer
// codes the HUD ECU interprets — the OEM glyph atlas is baked
// into the ECU firmware and is out of our scope. Same numbering
// as the reference, no remapping.
enum MazdaIcon : uint8_t {
    HUD_STRAIGHT          = 1,
    HUD_LEFT              = 2,
    HUD_RIGHT             = 3,
    HUD_SLIGHT_LEFT       = 4,
    HUD_SLIGHT_RIGHT      = 5,
    HUD_OFF_RAMP_RIGHT    = 7,
    HUD_DESTINATION       = 8,
    HUD_SHARP_RIGHT       = 9,
    HUD_U_TURN_RIGHT      = 10,
    HUD_SHARP_LEFT        = 11,
    HUD_FLAG              = 12,
    HUD_U_TURN_LEFT       = 13,
    HUD_FORK_RIGHT        = 14,
    HUD_FORK_LEFT         = 15,
    HUD_MERGE_LEFT        = 16,
    HUD_MERGE_RIGHT       = 17,
    HUD_OFF_RAMP_LEFT     = 30,
    HUD_DESTINATION_LEFT  = 33,
    HUD_DESTINATION_RIGHT = 34,
    HUD_FLAG_LEFT         = 35,
    HUD_FLAG_RIGHT        = 36,
};

// === Android turn_event → Mazda icon ==========================
//
// Lookup: kTurnIcons[android_turn_event][side_index]
//   side_index: 0=LEFT, 1=RIGHT, 2=UNSPECIFIED/STRAIGHT
//
// Indexed by hu.proto NAVTurnMessage.TURN_EVENT (0..19, sparse at
// 15 and 18). A `0` entry means "no glyph" — the HUD draws blank.
// ROUNDABOUT_ENTER_AND_EXIT (13) is handled separately by
// roundabout_icon() because the icon depends on exit angle.
//
// This table is copied verbatim from reference hud.cpp's turns[][]
// (just renamed). The reference table has been validated on real
// cars; do not "improve" it without a road test.
constexpr uint8_t kTurnIcons[20][3] = {
    /*  0 TURN_UNKNOWN                  */ {0, 0, 0},
    /*  1 TURN_DEPART                   */ {HUD_FLAG_LEFT, HUD_FLAG_RIGHT, HUD_FLAG},
    /*  2 TURN_NAME_CHANGE              */ {HUD_STRAIGHT, HUD_STRAIGHT, HUD_STRAIGHT},
    /*  3 TURN_SLIGHT_TURN              */ {HUD_SLIGHT_LEFT, HUD_SLIGHT_RIGHT, HUD_STRAIGHT},
    /*  4 TURN_TURN                     */ {HUD_LEFT, HUD_RIGHT, HUD_STRAIGHT},
    /*  5 TURN_SHARP_TURN               */ {HUD_SHARP_LEFT, HUD_SHARP_RIGHT, HUD_STRAIGHT},
    /*  6 TURN_U_TURN                   */ {HUD_U_TURN_LEFT, HUD_U_TURN_RIGHT, HUD_STRAIGHT},
    /*  7 TURN_ON_RAMP                  */ {HUD_LEFT, HUD_RIGHT, HUD_STRAIGHT},
    /*  8 TURN_OFF_RAMP                 */ {HUD_OFF_RAMP_LEFT, HUD_OFF_RAMP_RIGHT, HUD_STRAIGHT},
    /*  9 TURN_FORK                     */ {HUD_FORK_LEFT, HUD_FORK_RIGHT, HUD_STRAIGHT},
    /* 10 TURN_MERGE                    */ {HUD_MERGE_LEFT, HUD_MERGE_RIGHT, HUD_STRAIGHT},
    /* 11 TURN_ROUNDABOUT_ENTER         */ {0, 0, 0},
    /* 12 TURN_ROUNDABOUT_EXIT          */ {0, 0, 0},
    /* 13 TURN_ROUNDABOUT_ENTER_AND_EXIT*/ {0, 0, 0},  // handled by roundabout_icon()
    /* 14 TURN_STRAIGHT                 */ {HUD_STRAIGHT, HUD_STRAIGHT, HUD_STRAIGHT},
    /* 15 unassigned in proto           */ {0, 0, 0},
    /* 16 TURN_FERRY_BOAT               */ {0, 0, 0},
    /* 17 TURN_FERRY_TRAIN              */ {0, 0, 0},
    /* 18 unassigned in proto           */ {0, 0, 0},
    /* 19 TURN_DESTINATION              */ {HUD_DESTINATION_LEFT, HUD_DESTINATION_RIGHT, HUD_DESTINATION},
};

// Roundabout exit icon — 12 directional roundabout glyphs per
// side, indexed by exit angle (rounded to nearest 30°). Offsets
// 37 (right-hand traffic) and 49 (left-hand traffic) come from
// the reference implementation; the HUD ECU has roundabout
// glyphs at IDs 37..48 and 49..60.
uint8_t roundabout_icon(int32_t degrees, int32_t side_index_lr)
{
    // [BUILD-20] Reflect + 180° offset BEFORE bucketing into 12 × 30° sectors.
    // The Mazda HUD roundabout bank's sector 0 (icon 37/49) points DOWN (6 o'clock =
    // the entry leg) and its sector index runs COUNTER-clockwise, whereas iAP2
    // junctionElementExitAngle is 0=straight-ahead, +=right/CW. So feed d = 180 - bearing.
    // Verified LIVE on the HUD via /tmp/hudtest (RHT bank 37..48): straight(0)->icon43=UP,
    // right(+90)->icon40=RIGHT, left(270)->icon46=LEFT, behind(180)->icon37=DOWN.
    // (d+15)/30 rounds to nearest 30°; %12 wraps [345,360) back to sector 0.
    int32_t d = (180 - degrees) % 360;
    if (d < 0) d += 360;
    uint8_t nearest = static_cast<uint8_t>(((d + 15) / 30) % 12);
    uint8_t offset  = (side_index_lr == 0) ? 49 : 37;
    return static_cast<uint8_t>(nearest + offset);
}

// === Distance-unit enum translation ===========================
//
// hu.proto DISPLAY_DISTANCE_UNIT:
//   1=METERS, 2=KILOMETERS10, 3=KILOMETERS, 4=MILES10,
//   5=MILES,  6=FEET
//
// Mazda HUD (HudDistanceUnit in reference hud.h):
//   1=METERS, 2=MILES, 3=KILOMETERS, 4=YARDS, 5=FEET
uint8_t map_distance_unit(uint32_t android_unit)
{
    switch (android_unit) {
    case 1: return 1;  // METERS       -> METERS
    case 2: return 3;  // KILOMETERS10 -> KILOMETERS
    case 3: return 3;  // KILOMETERS   -> KILOMETERS
    case 4: return 2;  // MILES10      -> MILES
    case 5: return 2;  // MILES        -> MILES
    case 6: return 5;  // FEET         -> FEET
    default: return 0; // Unknown — HUD will render nothing.
    }
}

// === Shared snapshot (seqlock-protected) ======================
struct NaviSnapshot {
    // [VN-PATCH] Buffer 256 to fit long Vietnamese street names (each VN
    // char with diacritic = 2-3 bytes in UTF-8).
    char     road_name[256];     // NUL-terminated UTF-8
    uint32_t turn_side;          // proto TURN_SIDE: 1=L, 2=R, 3=U
    uint32_t turn_event;         // proto TURN_EVENT: 0..19 sparse
    int32_t  turn_angle;         // degrees, signed
    int32_t  turn_number;        // maneuver / exit number
    int32_t  distance_dec;       // value * 10 (one decimal place)
    uint8_t  distance_unit;      // ALREADY mapped to Mazda enum
    int32_t  time_until;         // seconds — ETA to next maneuver
};

NaviSnapshot            g_snapshot   = {};
std::atomic<uint32_t>   g_seq{0};
std::condition_variable g_cv;
std::mutex              g_cv_mu;
std::atomic<bool>       g_active{false};        // sender pipeline live (setup done)
std::atomic<bool>       g_stop{false};          // stop requested
std::atomic<uint32_t>   g_splim_tick{0};        // [VN-PATCH] ticker -> wakes sender to re-poll splim + re-assert
std::atomic<bool>       g_have_guidance{false}; // [KEEPALIVE] route active -> re-assert HUD frame each tick
std::atomic<long>       g_last_nav{0};          // [NAV-END] unix sec of last nav msg; sender clears HUD if stale
std::atomic<bool>       g_clear_req{false};     // [NAV-END] in-app nav-off (TBT off, CarPlay still connected) -> blank maneuver, KEEP sign
std::atomic<bool>       g_fullclear_req{false}; // [NAV-END] session gone / phone unplugged (cp_deactive_cb) -> FULL wipe incl sign

// === OEM connection state =====================================
//
// The connection handle is created and owned by the sender thread for
// its whole lifetime. libjcidbus runs its OWN I/O worker thread, so —
// unlike the old dbus-c++ path — we run no event loop ourselves and
// have nothing polling a dead socket after a source switch.
void *g_conn = nullptr;

// HUD-present gate, fail-OPEN. Default false (= "not known absent" -> send).
// A one-shot VBS_NAVI_GetHUDStatus reply flips this true only on a no-HUD
// car. Fail-open means a lost/late reply never silences us for the drive
// (replaces the old synchronous probe + background re-probe). The cost is a
// few harmless frames on a no-HUD car until the reply lands.
std::atomic<bool> g_hud_absent{false};

pthread_t g_sender_thread       = 0;
bool      g_sender_thread_up    = false;
pthread_t g_splim_ticker_thread = 0;
bool      g_splim_ticker_up     = false;

// libjcidbus connection error callback (stored at conn+0x10 and invoked
// as cb(conn, closure) on connection-level errors). Must be non-NULL —
// the library dereferences and calls it. Trivial + non-throwing; with
// exit-on-disconnect disabled, a bus drop is no longer fatal.
extern "C" void hud_dbus_error_cb(void *conn, void *closure)
{
    (void)conn; (void)closure;
    LOGW("hud sender: libjcidbus signalled a service-bus connection error "
         "(non-fatal; exit-on-disconnect is off)");
}

// VBS_NAVI_GetHUDStatus async reply. ABI from the decompiled trampoline:
// cb(conn, status_byte, user). A zero status byte means no HUD installed.
extern "C" void hud_status_cb(void *conn, unsigned char status, void *user)
{
    (void)conn; (void)user;
    const bool absent = (status == 0);
    g_hud_absent.store(absent, std::memory_order_release);
    LOGD("hud sender: GetHUDStatus reply = %u (%s)",
         static_cast<unsigned>(status), absent ? "no HUD" : "HUD present");
}

// [VN-PATCH] Speed limit OCR'd from the VietMap badge by the on-CMU Lua
// daemon (splim.lua), which writes "<limit> <unixtime>" to /data_persist/splim
// on each confident read. Returns km/h, or 0 if missing / stale / implausible.
static uint16_t read_splim()
{
#ifdef CARPLAY_NO_SPLIM
    // [VARIANT] "Touch + HUD (no speed-limit)" build: never read or show a posted
    // limit (HUD shows maneuver+distance+road-name only). The keep-alive ticker still
    // runs (it drives the ~2Hz maneuver re-assert), it just has no limit to poll.
    return 0;
#else
    FILE *f = std::fopen("/data_persist/splim", "r");
    if (!f) return 0;
    int limit = 0; long ts = 0;
    int n = std::fscanf(f, "%d %ld", &limit, &ts);
    std::fclose(f);
    if (n < 2) return 0;
    long now = static_cast<long>(std::time(nullptr));
    if (now - ts > 8 || limit < 5 || limit > 200) return 0;   // stale or implausible
    return static_cast<uint16_t>(limit);
#endif
}

// [OVERSPEED] Read the over-speed flag written by carspeed_d — a SEPARATE process
// that reads the real CAN car speed (VBS_BCM CarSpeed) and compares it against the
// posted limit. 1 = over -> blink the HUD limit glyph. ALL the CAN-speed reading +
// comparison + beep live in carspeed_d, so none of that RE'd-ABI risk touches
// jciCARPLAY; here we only read a 1-byte flag file. Missing/garbage -> false.
static bool read_over()
{
#ifdef CARPLAY_NO_SPLIM
    return false;
#else
    FILE *f = std::fopen("/data_persist/splim_over", "r");
    if (!f) return false;
    int v = 0;
    int n = std::fscanf(f, "%d", &v);
    std::fclose(f);
    return n == 1 && v == 1;
#endif
}

// Helper: snap vs prev → which OEM HUD calls to make. sender_main owns the
// prev/sync_bit state and threads them through. Returns false on a send
// error so the caller can log; the periodic re-assert retries next tick.
bool send_one(const NaviSnapshot &cur,
              const NaviSnapshot &prev,
              uint8_t            &sync_bit,
              uint16_t            splim,
              bool                splim_changed,
              bool                force)
{
    // HUD reported absent by GetHUDStatus — drain the snapshot but emit
    // nothing (producers keep updating it regardless).
    if (g_hud_absent.load(std::memory_order_acquire)) return true;

    // Any maneuver-field change (road, turn type/side/number) must still trigger a SEND so the
    // Msg1 maneuver block (icon/distance) repaints. This is the SEND gate, NOT the re-page gate.
    bool maneuver_changed = (std::strncmp(cur.road_name, prev.road_name,
                                          sizeof(cur.road_name)) != 0) ||
                            cur.turn_event  != prev.turn_event ||
                            cur.turn_side   != prev.turn_side  ||
                            cur.turn_number != prev.turn_number;
    // [2026-06-13 REAL-DRIVE REVERT of the BUILD-9 road-only sync gate] On a real drive the HUD
    // LAGGED: when the maneuver changed but the road name stayed the same/blank (consecutive turns,
    // road-less turns), the road-only sync_bit gate did NOT bump, so the cluster did NOT refresh and
    // held the OLD maneuver ("map đổi mà HUD không đổi" + arrow shows blank/stale). The sync_bit now
    // bumps on ANY maneuver change (maneuver_changed) so the cluster re-renders every time the turn
    // changes. Cost: the minor street re-page "nháy" on a maneuver change returns — but a
    // correct+prompt maneuver beats a smooth-but-stale one. (Pure distance ticks still don't bump.)
    bool distance_changed = maneuver_changed ||
                            cur.distance_dec  != prev.distance_dec  ||
                            cur.distance_unit != prev.distance_unit ||
                            cur.turn_angle    != prev.turn_angle;

    // [KEEPALIVE] `force` = periodic re-assert (re-send the same frame so the
    // cluster ECU doesn't age out the maneuver). Skip only if nothing changed
    // AND this is not a forced re-assert.
    if (!maneuver_changed && !distance_changed && !splim_changed && !force)
        return true;  // nothing to send = OK (not a failure)

    // Plain-C OEM wire structs (no dbus-c++ marshalling types).
    //   VbsNaviHudDisplay (uqyqyy): maneuver icon + distance + speed-limit.
    //   VbsNaviHudMsg2    (sy):     street-name strip.
    VbsNaviHudDisplay disp = {};
    VbsNaviHudMsg2    msg2 = {};
    std::string       road;   // owns the bytes msg2.guidancePointName points at

    // [MIRROR NATIVE — verified by decompile RE of thUpdateGuidanceChangeToHUD]
    // Native re-sends Msg1 (SetHUDDisplayMsgReq) AND Msg2 (SetHUD_Display_Msg2) as an
    // INSEPARABLE PAIR, UNCONDITIONALLY, on every guidance push — Msg2 is NEVER gated on
    // road-name change and is NEVER sent without Msg1. So we COUPLE Msg2 to Msg1: build+send
    // the street strip on the SAME condition as the maneuver frame (distance_changed ||
    // splim_changed || force), NOT only on a road-name change. This stops the street strip aging
    // out on the cluster between turns ("tên đường lúc hiện lúc không") and keeps the whole
    // TBT alive while driving straight (a distance-only push used to send Msg1 ALONE).
    if (distance_changed || splim_changed || force) {
        // sync_bit (cluster refresh hint) bumps on ANY maneuver change (road OR turn type/side/
        // number) — NOT on distance-only refreshes / keep-alives (those keep the same sync_bit).
        // This forces the cluster to re-render whenever the turn changes (fixes the real-drive
        // "HUD didn't update / blank arrow" lag).
        if (maneuver_changed) {
            // Per reference: bump 1..7 cyclically. The HUD treats a sync_bit
            // change as a hint to refresh the street-name page.
            sync_bit = static_cast<uint8_t>((sync_bit % 7) + 1);
        }

#if CARPLAY_VN_NORMALIZE
        // [VN-PATCH] Normalize Vietnamese 3-byte UTF-8 to 2-byte equivalents
        // the HUD font can render. E.g. "về hướng" -> "vê hương".
        char hud_name[sizeof(cur.road_name)];
        normalize_vn(cur.road_name, hud_name, sizeof(hud_name));
        road = hud_name;
#else
        road = cur.road_name;
#endif
        // [VN-PATCH] An EMPTY road-name makes the Mazda HUD cluster ECU render
        // GARBAGE (uninitialised font memory) in the street slot. VietMap never
        // populates the AA Step.road field (Step.Builder hard-codes road=null),
        // so emit a single space -> HUD draws a clean blank slot, not garbage.
        if (road.empty()) road = " ";
        msg2.guidancePointName = road.c_str();
        msg2.syncBit           = sync_bit;
    }

    if (distance_changed || splim_changed || force) {
        uint32_t icon = 0;
        if (cur.turn_event == 13 /*TURN_ROUNDABOUT_ENTER_AND_EXIT*/) {
            int32_t side_lr = (cur.turn_side == 1) ? 0 : 1;
            icon = roundabout_icon(cur.turn_angle, side_lr);
        } else if (cur.turn_event < 20) {
            int32_t side_idx = static_cast<int32_t>(cur.turn_side) - 1;
            if (side_idx < 0 || side_idx > 2) side_idx = 2;
            icon = kTurnIcons[cur.turn_event][side_idx];
        }

#ifdef DEBUG
        // Debug aid: when our mapping produced no glyph, hijack the street
        // strip to show the raw codes so an observer can record + extend the
        // table later. Stripped in release builds.
        char dbg_label[33];
        if (icon == 0) {
            snprintf(dbg_label, sizeof(dbg_label), "EV=%u S=%u A=%d",
                     static_cast<unsigned>(cur.turn_event),
                     static_cast<unsigned>(cur.turn_side),
                     static_cast<int>(cur.turn_angle));
            // The dbg_label tracks the raw turn fields, so re-page when it changes even
            // though the maneuver fields did not already trigger a bump above.
            if (!maneuver_changed) {
                sync_bit = static_cast<uint8_t>((sync_bit % 7) + 1);
            }
            road = dbg_label;
            msg2.guidancePointName = road.c_str();
            msg2.syncBit           = sync_bit;
            icon = MazdaIcon::HUD_STRAIGHT;
            // Msg2 is sent below on (distance_changed || splim_changed || force), already true here.
        }
#endif

        // [4.3] never emit unit=0 with a live maneuver. [4.5] clamp distance to
        // uint16 so a far maneuver (>65535) can't wrap to a tiny value.
        int32_t draw = cur.distance_dec;
        if (draw < 0)      draw = 0;
        if (draw > 0xFFFF) draw = 0xFFFF;
        disp.nextManeuverInfo  = icon;
        disp.distanceValue     = static_cast<uint16_t>(draw);
        disp.distanceUnit      = cur.distance_unit ? cur.distance_unit
                                                   : static_cast<uint8_t>(1);
        disp.displaySpeedLimit = splim;                                // [VN-PATCH] km/h
        disp.displaySpeedUnit  = static_cast<uint8_t>(splim ? 1 : 0);  // [VN-PATCH] 1=km/h, 0=none
        disp.text_ID3          = sync_bit;
    }

    if (distance_changed || splim_changed || force) {
        LOGV("hud_send: SetHUDDisplayMsgReq icon=%u dist=%u unit=%u splim=%u sync=%u",
             static_cast<unsigned>(disp.nextManeuverInfo),
             static_cast<unsigned>(disp.distanceValue),
             static_cast<unsigned>(disp.distanceUnit),
             static_cast<unsigned>(disp.displaySpeedLimit),
             static_cast<unsigned>(disp.text_ID3));
        int rc = VBS_NAVI_SetHUDDisplayMsgReq(g_conn, &disp, nullptr, nullptr, nullptr);
        if (rc != 0) { LOGE("hud_send: SetHUDDisplayMsgReq failed rc=%d", rc); return false; }
    }
    if (distance_changed || splim_changed || force) {   // [MIRROR NATIVE] Msg2 ALWAYS paired with Msg1, every push
        LOGV("hud_send: SetHUD_Display_Msg2 road=\"%s\" sync=%u",
             road.c_str(), static_cast<unsigned>(msg2.syncBit));
        int rc = VBS_NAVI_TMC_SetHUD_Display_Msg2(g_conn, &msg2, nullptr, nullptr, nullptr);
        if (rc != 0) { LOGE("hud_send: SetHUD_Display_Msg2 failed rc=%d", rc); return false; }

        // [NNG-FLICKER] Publish exactly what the HUD now shows, so the svcjcinavi hook can turn
        // the factory navigation's blank free-drive frames into identical copies of it
        // (see shared/cp_hud_state.h). A blank maneuver publishes inactive -> factory passes.
        cp_hud_state::Record rec;
        std::memset(&rec, 0, sizeof(rec));
        rec.magic             = cp_hud_state::kMagic;
        rec.version           = cp_hud_state::kVersion;
        rec.stamp             = static_cast<int32_t>(std::time(nullptr));
        rec.active            = disp.nextManeuverInfo != 0 ? 1u : 0u;
        rec.nextManeuverInfo  = disp.nextManeuverInfo;
        rec.distanceValue     = disp.distanceValue;
        rec.distanceUnit      = disp.distanceUnit;
        rec.displaySpeedLimit = disp.displaySpeedLimit;
        rec.displaySpeedUnit  = disp.displaySpeedUnit;
        rec.text_ID3          = disp.text_ID3;
        std::strncpy(rec.street, road.c_str(), sizeof(rec.street) - 1);
        cp_hud_state::publish(rec);
    }
    return true;
}

// [2026-06-13] kNavStaleSec + stale-route auto-clear REMOVED — they wiped the HUD when the nav
// stream merely PAUSED (stopped at a light) during ACTIVE nav. send_clear() below remains, used
// only by the one-shot startup-clear (wipe a stale cluster frame at bring-up before any route).

// Push a blank maneuver frame + blank street strip to WIPE the HUD. Used by the stale-route
// auto-clear and by the fresh-bring-up clear (the cluster ECU keeps the last frame across a
// cold boot / source switch and we never get a teardown to undo it). Returns false on a send
// error so the caller can retry next tick. Bumps sync_bit so the cluster re-pages the strip.
bool send_clear(uint8_t &sync_bit)
{
    if (g_conn == nullptr) return false;
    if (g_hud_absent.load(std::memory_order_acquire)) return true;   // no HUD -> nothing to wipe

    VbsNaviHudDisplay disp = {};                 // all-zero -> blank maneuver/distance/splim
    int rc = VBS_NAVI_SetHUDDisplayMsgReq(g_conn, &disp, nullptr, nullptr, nullptr);
    if (rc != 0) { LOGE("hud_send: clear Msg1 failed rc=%d", rc); return false; }

    sync_bit = static_cast<uint8_t>((sync_bit % 7) + 1);   // bump -> cluster re-pages the strip
    VbsNaviHudMsg2 msg2 = {};
    const char *blank = " ";                     // empty -> ECU draws garbage; a space = clean blank
    msg2.guidancePointName = blank;
    msg2.syncBit           = sync_bit;
    rc = VBS_NAVI_TMC_SetHUD_Display_Msg2(g_conn, &msg2, nullptr, nullptr, nullptr);
    if (rc != 0) { LOGE("hud_send: clear Msg2 failed rc=%d", rc); return false; }
    cp_hud_state::publish_inactive();   // [NNG-FLICKER] HUD is blank -> factory frames pass again

    LOGD("hud_send: HUD cleared (blank maneuver + street)");
    return true;
}

// Bring up the OEM service-bus connection. Runs ON the sender thread so
// session start stays cheap. Creates+connects the libjcidbus connection
// (which disables exit-on-disconnect), starts its worker, fires a one-shot
// fail-open HUD-presence probe. Returns true once the connection is up.
bool sender_setup()
{
    if (g_stop.load(std::memory_order_relaxed)) return false;

    g_conn = JCIDBUS_conn_create(reinterpret_cast<void *>(&hud_dbus_error_cb), 0);
    if (g_conn == nullptr) {
        LOGC("hud sender: JCIDBUS_conn_create failed (OEM symbols unavailable?) "
             "— no HUD this session");
        return false;
    }

    LOGD("hud sender: connecting to service bus as %s", kBusName);
    if (JCIDBUS_conn_connect(g_conn, kBusName, kJciServiceBus, nullptr) == 0) {
        LOGE("hud sender: JCIDBUS_conn_connect failed — no HUD this session");
        JCIDBUS_conn_free(g_conn);
        g_conn = nullptr;
        return false;
    }

    JCIDBUS_worker_start(g_conn);
    LOGD("hud sender: service bus connected, worker started");

    if (g_stop.load(std::memory_order_relaxed)) return false;

    VBS_NAVI_GetHUDStatus(g_conn, reinterpret_cast<void *>(&hud_status_cb), nullptr);
    LOGD("hud sender: HUD-status probe sent (sending enabled, fail-open)");
    return true;
}

// Clear the HUD and release the OEM connection. Runs on the sender thread as
// it winds down (it owns the connection). Safe when setup never completed
// (NULL g_conn skips everything). CLEAN teardown — the thing the old dbus-c++
// dispatcher never did (it was left polling a dead socket). No leak needed.
void sender_teardown()
{
    cp_hud_state::publish_inactive();   // [NNG-FLICKER] hand the HUD back to the factory navigation
    if (g_conn == nullptr) return;

    if (!g_hud_absent.load(std::memory_order_acquire)) {
        VbsNaviHudDisplay clear = {};   // all fields zero -> blank the HUD
        int rc = VBS_NAVI_SetHUDDisplayMsgReq(g_conn, &clear, nullptr, nullptr, nullptr);
        if (rc != 0) LOGE("hud sender: clear-frame send failed rc=%d", rc);
        else         LOGD("hud sender: sent HUD clear frame");
        usleep(50 * 1000);   // let the worker flush the clear before we stop it
    }

    JCIDBUS_worker_stop(g_conn);
    JCIDBUS_conn_disconnect(g_conn);
    JCIDBUS_conn_free(g_conn);
    g_conn = nullptr;
    LOGD("hud sender: worker stopped, connection freed");
}

// [VN-PATCH] ~2Hz ticker: nudges the sender to re-read /data_persist/splim and
// re-assert the HUD frame even when the AA snapshot is static. Uses usleep()
// (libc, relative) + a plain cv notify — deliberately NOT
// condition_variable::wait_for, whose std::chrono dependency needs
// GLIBCXX_3.4.19, a libstdc++ symbol the CMU's older libstdc++ lacks.
void *splim_ticker_main(void *)
{
    while (!g_stop.load(std::memory_order_relaxed)) {
        usleep(500 * 1000);   // ~2Hz native cadence
        g_splim_tick.fetch_add(1, std::memory_order_relaxed);
        g_cv.notify_one();
    }
    return nullptr;
}

void *sender_main(void *)
{
    // All D-Bus bring-up on this thread -> session start is never blocked.
    if (!sender_setup()) {
        sender_teardown();
        LOGD("hud sender: setup did not complete; thread exiting");
        return nullptr;
    }
    g_active.store(true, std::memory_order_release);
    LOGD("hud sender: HUD plumbing ready (OEM transport)");

    // Start the ~2Hz splim/keep-alive ticker now the pipeline is live.
    if (pthread_create(&g_splim_ticker_thread, nullptr, splim_ticker_main, nullptr) == 0) {
        g_splim_ticker_up = true;
    } else {
        LOGC("hud sender: failed to spawn splim ticker (HUD still works on CarPlay changes)");
    }

// [SHARE-AA-SPLIM] The CarPlay "HUD + speed-limit sign" variant (built with -DCARPLAY_NO_UDPD_LAUNCH,
// no -DCARPLAY_NO_SPLIM) is a PURE READER of the shared /data_persist/splim that the AA mod's
// splim_udpd already writes. It MUST NOT spin up its own splim_udpd — a second/competing UDP daemon
// is exactly the data-path "nhầm lẫn" to avoid (one daemon + one file, shared by AA + CarPlay). So
// this launcher is additionally gated off by CARPLAY_NO_UDPD_LAUNCH. (The no-splim build still has
// it off via NO_SPLIM; the full AA build defines neither macro → launcher unchanged.)
#if !defined(CARPLAY_NO_SPLIM) && !defined(CARPLAY_NO_UDPD_LAUNCH)
    // Ensure the speed-limit UDP listener (splim_udpd) is running. The CMU's
    // stage_vr boot hook is unreliable — it runs several times concurrently in an
    // early-boot phase that reaps freshly-spawned daemons, so a daemon launched
    // there routinely gets killed. This .so is LD_PRELOAD'd into jciCARPLAY, which sm
    // starts reliably at boot (and restarts on crash), giving a dependable,
    // self-healing trigger. The launcher pgrep-guards and the daemon's bind() to
    // UDP:50505 is the exclusivity backstop, so this is safe to call every start.
    system("pgrep splim_udpd >/dev/null 2>&1 || "
           "setsid sh /data_persist/splim_udpd_start.sh >/dev/null 2>&1 &");
#endif

    NaviSnapshot prev = {};
    uint8_t      sync_bit = 0;
    uint32_t     last_processed = 0;
    uint16_t     prev_splim = 0;
    uint32_t     last_tick = 0;

    // [NAV-END] Fresh bring-up: if no route is active, wipe any maneuver the cluster ECU
    // retained from a previous session / cold boot (we get no teardown across a power cycle
    // or a source switch). A live route (intra-process resume) leaves g_have_guidance set,
    // so this skips and the snapshot paints normally.
    if (!g_have_guidance.load(std::memory_order_relaxed)) {
        if (send_clear(sync_bit))
            LOGD("hud sender: startup HUD clear (no active route)");
    }

    while (!g_stop.load(std::memory_order_relaxed)) {
      try {  // [STABILITY] no exception may escape this thread (std::terminate -> SIGABRT -> reboot)
        // Seqlock read of g_snapshot. Consistent iff seq is even before AND
        // after the memcpy AND they match. Retry on tear.
        NaviSnapshot snap;
        uint32_t s1, s2;
        for (;;) {
            s1 = g_seq.load(std::memory_order_acquire);
            if (s1 & 1u) { sched_yield(); continue; }
            std::memcpy(&snap, &g_snapshot, sizeof(snap));
            std::atomic_thread_fence(std::memory_order_acquire);
            s2 = g_seq.load(std::memory_order_relaxed);
            if (s1 == s2) break;
        }

        uint16_t splim = read_splim();
        bool splim_changed = (splim != prev_splim);
        // [OVERSPEED] When carspeed_d flags over-speed, BLINK the limit glyph by
        // painting 0 on alternate 2Hz-ticker phases (~1Hz blink, steady regardless
        // of AA wake rate). Modulate ONLY the painted value: the TRUE splim still
        // drives splim_changed + prev_splim below, so the blink never triggers a
        // spurious Msg2/re-page, and turn/distance/street are untouched.
        uint16_t painted = splim;
        if (splim != 0 && read_over() &&
            (g_splim_tick.load(std::memory_order_relaxed) & 1u))
            painted = 0;
        // [SPLIM NAV-END FIX 2026-06-18] At in-app nav-end (cp_tbt_entity_cb -> g_clear_req ->
        // send_clear fires and clears g_have_guidance) the maneuver must turn OFF while the
        // speed-limit sign STAYS. The phone keeps sending the limit, so splim_changed keeps
        // re-firing this send; painting cur=snap would repaint the STALE g_snapshot maneuver and
        // it would linger until the limit stops (wifi off) — the reported bug. Fix: when THIS mod
        // has no live route, feed send_one a BLANK maneuver snapshot (kTurnIcons[0]={0,0,0} ->
        // icon 0) instead of snap; the live limit still paints -> maneuver OFF, sign STAYS, and
        // the keepalive below re-asserts that blank+limit frame via prev. SENDER-LOCAL: we do NOT
        // write g_snapshot, so it stays single-writer (no writer-vs-writer race with the producer).
        // GATED OUT of no_splim (read_splim()==0 -> splim_changed never re-fires here, so it was
        // already correct) -> that build path is unchanged.
#ifndef CARPLAY_NO_SPLIM
        const NaviSnapshot blankSnap = {};
        const NaviSnapshot &curSnap =
            g_have_guidance.load(std::memory_order_relaxed) ? snap : blankSnap;
#else
        const NaviSnapshot &curSnap = snap;
#endif
        if (s2 != last_processed || splim_changed) {
            send_one(curSnap, prev, sync_bit, painted, splim_changed, /*force=*/false);
            prev = curSnap;
            prev_splim = splim;
            last_processed = s2;
        } else if (g_have_guidance.load(std::memory_order_relaxed) || prev_splim != 0) {
            // [KEEPALIVE] Ticker woke us with no AA/splim change -> re-assert the
            // last frame so the cluster ECU doesn't age out the maneuver OR the
            // speed-limit (native re-asserts ~2Hz). Active when a route is live
            // (g_have_guidance) OR a posted limit is present (prev_splim != 0).
            send_one(prev, prev, sync_bit, painted, false, /*force=*/true);
        }

        // [2026-06-13] The 6s STALE-ROUTE auto-clear stays REMOVED — it wiped the HUD whenever the
        // nav stream merely PAUSED (stopped at a light) during ACTIVE nav ("đỗ cũng mất").
        //
        // The OEM com.jci.carplay TBT-status clear is RESTORED — this is the CORRECT nav-OFF clear
        // (the regression the user hit: "tắt chỉ đường không mất, rút điện thoại không mất"). The
        // devmgr_shim cp callbacks set g_clear_req when TurnByTurnEntity != CARPLAY (nav turned off
        // / native took over) or the CarPlay session deactivates (phone unplugged). It does NOT
        // fire on a mere stop (entity stays CARPLAY), so it is safe — unlike the staleness. The cb
        // (HMI worker thread) only sets the flag + wakes us; the wipe happens HERE on the sender
        // thread (no second writer to the seqlock snapshot).
        // [NAV-END] Two distinct clear intents from the OEM CarPlay HMI cbs (devmgr_shim):
        //   g_fullclear_req (cp_deactive_cb = session gone / phone UNPLUGGED) -> wipe EVERYTHING incl
        //     the speed-limit sign, like the AA mod's session-teardown clear.
        //   g_clear_req     (cp_tbt_entity_cb = TBT off but CarPlay STILL connected = in-app nav-end)
        //     -> blank ONLY the maneuver and KEEP the live sign (mirror AA hud_on_status(0): it memsets
        //     only g_snapshot, never sends limit=0). No all-zero send_clear, no prev_splim reset -> the
        //     keepalive sustains blank-maneuver+sign with NO flash. Falls back to full clear if no limit.
        bool full_req = g_fullclear_req.exchange(false, std::memory_order_relaxed);
        bool nav_req  = g_clear_req.exchange(false, std::memory_order_relaxed);
        if (full_req) {
            LOGD("hud: CarPlay session gone -> full HUD wipe (incl sign)");
            if (send_clear(sync_bit)) {
                g_have_guidance.store(false, std::memory_order_relaxed);
                prev       = {};
                prev_splim = 0;
                last_processed = g_seq.load(std::memory_order_acquire);
                nav_request_reset();
            }
        } else if (nav_req) {
            LOGD("hud: CarPlay TBT off (still connected) -> maneuver off, keep sign");
#ifndef CARPLAY_NO_SPLIM
            if (splim > 0) {
                // mirror AA: blank ONLY the maneuver, KEEP the live sign (reuse blankSnap above).
                // Do NOT reset prev_splim -> the keepalive keeps painting the sign, no flash.
                if (send_one(blankSnap, prev, sync_bit, splim, /*splim_changed=*/true, /*force=*/true)) {
                    g_have_guidance.store(false, std::memory_order_relaxed);
                    prev       = blankSnap;
                    prev_splim = splim;
                    last_processed = g_seq.load(std::memory_order_acquire);
                    nav_request_reset();
                }
            } else
#endif
            if (send_clear(sync_bit)) {
                g_have_guidance.store(false, std::memory_order_relaxed);
                prev       = {};
                prev_splim = 0;
                last_processed = g_seq.load(std::memory_order_acquire);
                nav_request_reset();   // [#3] so a re-started route re-emits even stationary/same-route
            }
        }

        // A send error (rc!=0) is logged inside send_one; we do NOT reconnect.
        // libjcidbus keeps exit-on-disconnect off (no crash) and the periodic
        // re-assert above re-sends once the service bus recovers.

        // Predicated wait — wake on stop, an AA snapshot change, or a splim
        // ticker tick. Plain wait() (no timeout/clock): wait_for would pull
        // std::chrono::steady_clock::now@GLIBCXX_3.4.19 the CMU lacks.
        last_tick = g_splim_tick.load(std::memory_order_relaxed);
        std::unique_lock<std::mutex> lk(g_cv_mu);
        g_cv.wait(lk, [&]() {
            return g_stop.load(std::memory_order_relaxed) ||
                   g_seq.load(std::memory_order_acquire) != last_processed ||
                   g_splim_tick.load(std::memory_order_relaxed) != last_tick;
        });
      } catch (...) {
        // [STABILITY] Swallow everything: a thrown exception escaping this thread
        // aborts jciCARPLAY (-> reboot). Log, brief back-off, keep looping.
        LOGE("hud: sender loop exception swallowed — continuing (no thread escape)");
        usleep(200 * 1000);
      }
    }

    // Wind down: stop producers from mattering, join the ticker, clear + free.
    g_active.store(false, std::memory_order_release);
    if (g_splim_ticker_up) {
        pthread_join(g_splim_ticker_thread, nullptr);
        g_splim_ticker_up     = false;
        g_splim_ticker_thread = 0;
    }
    sender_teardown();
    LOGD("hud sender: thread exiting cleanly");
    return nullptr;
}

// Seqlock write helpers used by hud_on_* below.
inline void seqlock_begin() { g_seq.fetch_add(1, std::memory_order_acq_rel); }
inline void seqlock_end()   { g_seq.fetch_add(1, std::memory_order_acq_rel);
                              g_cv.notify_one(); }

} // namespace

// === Lifecycle (called from lifecycle.cpp PLT shims) ==========

void hud_send_start(void)
{
    if (g_sender_thread_up) {
        LOGD("hud_send_start: already running");
        return;
    }
    // Keep session start cheap: spawn the sender thread and return
    // immediately. ALL D-Bus work (connect, HUD-presence probe, bus attach)
    // happens on that thread (sender_setup). If the HUD is absent the thread
    // just keeps draining snapshots with sends gated off.
    g_stop.store(false, std::memory_order_release);
    g_active.store(false, std::memory_order_release);

    if (pthread_create(&g_sender_thread, nullptr, sender_main, nullptr) != 0) {
        LOGC("hud_send_start: failed to spawn sender thread");
        return;
    }
    g_sender_thread_up = true;
    LOGD("hud_send_start: sender thread spawned (OEM D-Bus setup deferred to thread)");
}

void hud_send_stop(void)
{
    if (!g_sender_thread_up) return;

    // Signal stop + wake the sender from its cv wait. The sender thread sends
    // the HUD clear frame and releases the D-Bus client itself on its way out
    // (sender_teardown), and joins the ticker — so here we only signal + join.
    g_stop.store(true, std::memory_order_release);
    g_have_guidance.store(false, std::memory_order_relaxed);
    g_cv.notify_all();

    pthread_join(g_sender_thread, nullptr);
    g_sender_thread_up = false;
    g_sender_thread    = 0;
    g_active.store(false, std::memory_order_release);
    LOGD("hud_send_stop: sender thread stopped, OEM D-Bus released");
}

// [NAV-END] Request an immediate HUD wipe. Called from the OEM CarPlay TBT-status callback
// (devmgr_shim cp_*_cb, running on the HMI D-Bus worker thread) when CarPlay nav goes inactive
// (TurnByTurnEntity != CARPLAY, or session deactivated). Cross-thread safe: it ONLY sets an
// atomic flag and wakes the sender; the sender does the actual send_clear on its own thread, so
// there is never a second writer to the seqlock-protected snapshot.
void hud_request_clear(void)
{
    g_clear_req.store(true, std::memory_order_relaxed);
    g_cv.notify_one();
}

void hud_request_fullclear(void)
{
    g_fullclear_req.store(true, std::memory_order_relaxed);
    g_cv.notify_one();
}

// === Producer side (runs on the SDK callback thread) ==========

void hud_on_status(uint32_t status)
{
    // [RESUME-FIX] Always keep g_snapshot current (no g_active gate) so a
    // late-starting sender replays the live maneuver on HUD bring-up after a
    // mid-nav power-cycle.
    if (status != 1u) {
        g_have_guidance.store(false, std::memory_order_relaxed);  // [KEEPALIVE] route ended
        seqlock_begin();
        std::memset(&g_snapshot, 0, sizeof(g_snapshot));
        seqlock_end();
    } else {
        g_have_guidance.store(true, std::memory_order_relaxed);   // [KEEPALIVE] route active
        g_cv.notify_one();   // wake sender to re-evaluate promptly on route start
    }
}

void hud_on_next_turn(const char *road_name,
                      uint32_t    turn_side,
                      uint32_t    turn_event,
                      int32_t     turn_angle,
                      int32_t     turn_number)
{
    seqlock_begin();
    if (road_name) {
        // [VN-PATCH] Smart UTF-8 truncation: don't cut mid multi-byte sequence
        // (VN diacritic chars are 2-3 bytes; a mid-sequence cut -> invalid UTF-8).
        const size_t max = sizeof(g_snapshot.road_name) - 1;
        size_t n = strnlen(road_name, max + 1);
        if (n > max) {
            n = max;
            while (n > 0 &&
                   (static_cast<unsigned char>(road_name[n]) & 0xC0) == 0x80) {
                n--;
            }
        }
        std::memcpy(g_snapshot.road_name, road_name, n);
        g_snapshot.road_name[n] = '\0';
    } else {
        g_snapshot.road_name[0] = '\0';
    }
    g_snapshot.turn_side   = turn_side;
    g_snapshot.turn_event  = turn_event;
    g_snapshot.turn_angle  = turn_angle;
    g_snapshot.turn_number = turn_number;
    seqlock_end();
    g_have_guidance.store(true, std::memory_order_relaxed);  // [KEEPALIVE] maneuver live
    g_last_nav.store((long)std::time(nullptr), std::memory_order_relaxed);  // [NAV-END]
}

void hud_on_distance(int32_t  /*distance_meters*/,
                     int32_t  time_until_seconds,
                     int32_t  display_distance,
                     uint32_t display_distance_unit)
{
    seqlock_begin();
    g_snapshot.distance_dec  = display_distance / 100;   // raw*1000 (proto) -> raw*10 (HUD)
    g_snapshot.distance_unit = map_distance_unit(display_distance_unit);
    g_snapshot.time_until    = time_until_seconds;
    g_last_nav.store((long)std::time(nullptr), std::memory_order_relaxed);  // [NAV-END]
    seqlock_end();
}
