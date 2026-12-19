// SPDX-License-Identifier: AGPL-3.0-or-later
//
// CarPlay -> HUD bridge for Mazda Connect (CMU150).
//
// Part of an AGPL-3.0 work - see NOTICE.md for full attribution.
//
// Shared "last CarPlay HUD frame" record, written by libpatch-blmjcicarplay
// (jciCARPLAY) and read by libpatch-cphud-svcjcinavi (jcinavi).
//
// Why: with a Nav SD card inserted, the factory navigation (NNG via
// svcjcinavi) keeps pushing its own free-drive HUD frames while CarPlay is
// guiding: a BLANK maneuver (nextManeuverInfo = 0) plus the current street,
// once per road-name change. Each one wipes the CarPlay arrow until the
// bridge's next ~0.5 s re-assert, so the HUD navigation blinks off for about
// half a second. svcjcinavi and jciCARPLAY are separate processes, so the
// bridge publishes what it last painted here and the svcjcinavi hook turns
// any factory frame sent while that record is fresh into an exact copy of it
// (same maneuver, distance, sync bit and street) — a duplicate the HUD cannot
// see, just like the bridge's own keep-alive re-sends.
//
// Transport: a small fixed-size file on tmpfs, replaced atomically
// (write temp + rename), so a reader sees either the old or the new record,
// never a torn one. Plain POSIX calls only: no allocation, no exceptions,
// nothing that can throw inside the OEM processes.

#ifndef LIBPATCH_SHARED_CP_HUD_STATE_H
#define LIBPATCH_SHARED_CP_HUD_STATE_H

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace cp_hud_state {

constexpr const char *kPath    = "/tmp/cp-hud-mod.frame";
constexpr const char *kTmpPath = "/tmp/cp-hud-mod.frame.tmp";
constexpr uint32_t    kMagic   = 0x31485043u;   // "CPH1"
constexpr uint32_t    kVersion = 1;

// A record older than this is ignored: the bridge re-publishes on every
// ~0.5 s keep-alive while a route is active, so a stale record means the
// bridge stopped painting (route ended, CarPlay gone, process died) and the
// factory frames must pass through untouched again.
constexpr long kFreshSec = 3;

struct Record {
    uint32_t magic;
    uint32_t version;
    int32_t  stamp;              // time(nullptr) when published
    uint32_t active;             // 1 = a real maneuver is on the HUD
    // Msg1 (VbsNaviHudDisplay, signature uqyqyy), stored field by field so the
    // record layout does not depend on either library's struct padding.
    uint32_t nextManeuverInfo;
    uint16_t distanceValue;
    uint16_t displaySpeedLimit;
    uint8_t  distanceUnit;
    uint8_t  displaySpeedUnit;
    uint8_t  text_ID3;
    uint8_t  reserved;
    // Msg2 (street strip): the exact string the bridge sent, NUL-terminated.
    char     street[128];
};

// Writer side (jciCARPLAY sender thread). Best effort: any failure just
// leaves the previous record, which then ages out.
inline void publish(const Record &rec)
{
    int fd = ::open(kTmpPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    ssize_t n = ::write(fd, &rec, sizeof(rec));
    ::close(fd);
    if (n != static_cast<ssize_t>(sizeof(rec))) { ::unlink(kTmpPath); return; }
    ::rename(kTmpPath, kPath);
}

inline void publish_inactive()
{
    Record rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic   = kMagic;
    rec.version = kVersion;
    rec.stamp   = static_cast<int32_t>(time(nullptr));
    rec.active  = 0;
    publish(rec);
}

// Reader side (svcjcinavi). True only for a valid, active, fresh record.
inline bool read_active(Record &out)
{
    int fd = ::open(kPath, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = ::read(fd, &out, sizeof(out));
    ::close(fd);
    if (n != static_cast<ssize_t>(sizeof(out))) return false;
    if (out.magic != kMagic || out.version != kVersion || !out.active) return false;
    out.street[sizeof(out.street) - 1] = '\0';
    long age = static_cast<long>(time(nullptr)) - static_cast<long>(out.stamp);
    return age >= -1 && age <= kFreshSec;   // -1: tolerate a clock step backwards
}

}  // namespace cp_hud_state

#endif  // LIBPATCH_SHARED_CP_HUD_STATE_H
