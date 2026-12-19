# Add or remove the factory-nav HUD guard (libpatch-cphud-svcjcinavi.so) in the
# LD_PRELOAD of the jcinavi service block of an sm.conf.
#
#   awk -v mode=add    -v lib=/data_persist/cp-hud-mod/libpatch-cphud-svcjcinavi.so -f cphud-navi-preload.awk sm.conf
#   awk -v mode=remove -v lib=/data_persist/cp-hud-mod/libpatch-cphud-svcjcinavi.so -f cphud-navi-preload.awk sm.conf
#
# add:    no LD_PRELOAD in the block -> insert our own environ_var line after the
#         <service> line; an existing LD_PRELOAD (e.g. another mod's svcjcinavi
#         hook) -> PREPEND our path, so our hook binds first and chains to the
#         other one through dlsym(RTLD_NEXT). Already present -> unchanged.
# remove: drop our path from the value; drop the line if nothing else is left.
# Every other line is printed unchanged. Plain POSIX/BusyBox awk (no gensub).

function flush(   i, pl, at, tail, q, val, pos, newval) {
    pl = 0
    for (i = 1; i <= n; i++) if (index(buf[i], "env_name=\"LD_PRELOAD\"")) { pl = i; break }
    if (mode == "add") {
        if (pl == 0) {
            print buf[1]
            print "            <environ_var env_name=\"LD_PRELOAD\" env_value=\"" lib "\"/>"
            for (i = 2; i <= n; i++) print buf[i]
            return
        }
        if (index(buf[pl], lib) == 0) {
            at = index(buf[pl], "env_value=\"") + 11
            buf[pl] = substr(buf[pl], 1, at - 1) lib " " substr(buf[pl], at)
        }
    } else if (mode == "remove" && pl > 0 && index(buf[pl], lib)) {
        at = index(buf[pl], "env_value=\"") + 11
        tail = substr(buf[pl], at); q = index(tail, "\"")
        val = substr(tail, 1, q - 1)
        newval = val
        pos = index(newval, lib " ")
        if (pos) newval = substr(newval, 1, pos - 1) substr(newval, pos + length(lib) + 1)
        else {
            pos = index(newval, " " lib)
            if (pos) newval = substr(newval, 1, pos - 1) substr(newval, pos + length(lib) + 1)
            else if (newval == lib) newval = ""
        }
        if (newval == "") buf[pl] = "\001DROP"
        else buf[pl] = substr(buf[pl], 1, at - 1) newval substr(tail, q)
    }
    for (i = 1; i <= n; i++) if (buf[i] != "\001DROP") print buf[i]
}

{
    if (!inblk && index($0, "<service ") && index($0, "name=\"jcinavi\"")) { inblk = 1; n = 0 }
    if (inblk) {
        buf[++n] = $0
        if (index($0, "</service>")) { flush(); inblk = 0 }
        next
    }
    print
}

END { if (inblk) flush() }
