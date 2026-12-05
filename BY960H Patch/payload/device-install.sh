#!/bin/sh
# On-device installer: installs the Type 111 shim (CarPlay cluster on the VC) or
# removes it. Runs as root on the dongle itself.
#
#   sh device-install.sh install    install and patch /etc/init.d/S11carplay_init
#   sh device-install.sh remove     revert to stock firmware
#
# Normally this is called by the PC installer through the dongle's root CGI. The
# result is left in /etc/shttpd/install.txt, which can be read over HTTP:
#   http://<dongle-ip>/install.txt
#
# Files it expects in /etc/shttpd (uploaded by the PC installer):
#   hk_native111.so             the shim library
#   hk_native_start.sh          the boot wrapper (manages the logs)
#   hk_S11carplay_init.stock    this firmware's stock boot script, verbatim
DEST=/etc/hook
STAGE=/etc/shttpd
INIT=/etc/init.d/S11carplay_init
OUT=$STAGE/install.txt
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

MD5_SD=2609f4cac9c754f396b1f25c354a0b26
MD5_AP=e126b6067ae670b6f256b537501093cd
MD5_CU=4b1c2fde23909094cbff9feb533cf5c3

exec >"$OUT.tmp" 2>&1
echo "== Type 111 shim: $(date) mode=${1:-install}"

fail() {
    echo "FAILED: $*"
    mv -f "$OUT.tmp" "$OUT" 2>/dev/null
    exit 1
}

# The shim depends on three libraries from this specific firmware: if they are
# not these, nothing is touched and the dongle boots as usual.
check_firmware() {
    for pair in "/usr/lib/libSdCarplay.so $MD5_SD" \
                "/usr/lib/libAirPlay.so $MD5_AP" \
                "/usr/lib/libCoreUtils.so $MD5_CU"; do
        f=${pair% *}
        want=${pair#* }
        got=$(md5sum "$f" 2>/dev/null | sed 's/ .*//')
        [ "$got" = "$want" ] || fail "different firmware: $f is '$got', expected '$want'"
        echo "ok $f"
    done
}

# The patch is ALWAYS applied on top of the stock boot script shipped in the
# package, not on whatever is currently in place: that way reinstalling does not
# stack patches and removing can always return to the original.
patch_init() {
    src=$STAGE/hk_S11carplay_init.stock
    if grep -q "$DEST/native_start.sh" "$INIT" 2>/dev/null; then
        echo "init already patched ($DEST/native_start.sh)"
        [ -f "$DEST/S11carplay_init.stock" ] || cp "$src" "$DEST/S11carplay_init.stock" 2>/dev/null
        return 0
    fi
    if [ ! -f "$src" ]; then
        echo "WARNING: the stock boot script did not arrive ($src); patching the one in place"
        src=$INIT
    fi
    [ -f "$DEST/S11carplay_init.stock" ] || cp "$src" "$DEST/S11carplay_init.stock" \
        || fail "could not save $DEST/S11carplay_init.stock"
    [ -f "$DEST/S11carplay_init.orig" ] || cp "$INIT" "$DEST/S11carplay_init.orig" 2>/dev/null
    sed -e "s|^\([[:space:]]*\)sdDongle&|\1$DEST/native_start.sh\&|" \
        -e "s|^\([[:space:]]*\)sdDongle |\1$DEST/native_start.sh |" \
        "$src" >"$INIT.tmp" || fail "sed failed"
    n=$(grep -c "native_start.sh" "$INIT.tmp")
    if [ "$n" != "2" ]; then
        rm -f "$INIT.tmp"
        fail "unrecognized sdDongle boot script ($n lines); leaving it untouched"
    fi
    cp "$INIT.tmp" "$INIT" && rm -f "$INIT.tmp" || fail "could not write $INIT"
    # The execute bit is lost when it is rewritten (and boot calls it as a
    # program): without it, the service does not start and there is no CarPlay.
    chmod 755 "$INIT"
    echo "init patched ($n lines -> $DEST/native_start.sh)"
}

case "${1:-install}" in
install)
    check_firmware
    mkdir -p "$DEST" || fail "could not create $DEST"
    cp "$STAGE/hk_native111.so" "$DEST/native111.so" || fail "missing $STAGE/hk_native111.so"
    cp "$STAGE/hk_native_start.sh" "$DEST/native_start.sh" || fail "missing $STAGE/hk_native_start.sh"
    chmod 755 "$DEST/native111.so" "$DEST/native_start.sh"
    # Add-on (battery bridge + cover-art diagnostics), optional.
    if [ -f "$STAGE/hk_npbridge.so" ]; then
        cp "$STAGE/hk_npbridge.so" "$DEST/npbridge.so" || fail "could not copy npbridge.so"
        chmod 755 "$DEST/npbridge.so"
        rm -f "$DEST/npbridge.off" /mnt/UDISK/hook/npbridge.off 2>/dev/null
        echo "add-on: $(md5sum "$DEST/npbridge.so" 2>/dev/null)"
    fi
    [ "$(md5sum "$STAGE/hk_native111.so" | sed 's/ .*//')" = \
      "$(md5sum "$DEST/native111.so" | sed 's/ .*//')" ] || fail "copied .so differs"
    echo "files in $DEST: $(md5sum "$DEST/native111.so" "$DEST/native_start.sh" 2>/dev/null | tr '\n' ' ')"
    patch_init
    # Logs: the wrapper itself handles them (2 MB cap with pruning). With
    # nosave=1 stock stops creating a log per boot and stops reading /proc/kmsg.
    setprop persist.console.log.nosave 1
    echo "persist.console.log.nosave=$(getprop persist.console.log.nosave)"
    # Boot: left as the firmware ships it. Earlier versions of this package set
    # 30 s here; if that is what is present, it is returned to its factory value
    # so it is not carried over. (The shim and wrapper do not read this property.)
    d=$(getprop persist.sys.boot.delay)
    if [ "$d" = "30" ]; then
        setprop persist.sys.boot.delay 0
        d=0
    fi
    echo "persist.sys.boot.delay=$d (untouched)"
    # No automatic restart: killing sdDongle leaves CarPlay dead until the
    # replug, so the marker is a DIRECTORY that nobody can write to.
    rm -f "$DEST/selfheal.flag" 2>/dev/null
    [ -d "$DEST/selfheal.flag" ] || mkdir "$DEST/selfheal.flag"
    echo "OK: installed. Reboot the dongle (unplug and plug back in)."
    ;;
remove)
    restored=0
    for src in "$DEST/S11carplay_init.stock" "$DEST/S11carplay_init.orig"; do
        [ -f "$src" ] || continue
        if cp "$src" "$INIT"; then
            chmod 755 "$INIT"
            echo "init restored from $src"
            restored=1
            break
        fi
    done
    if [ "$restored" = "1" ]; then
        rm -f "$DEST/native_start.sh"
    else
        # Without a copy of the stock init, boot is left alone: the wrapper
        # stays, and with no .so it boots sdDongle stock.
        echo "WARNING: no copy of the stock init; leaving the wrapper (boots stock)"
    fi
    setprop persist.console.log.nosave 2
    setprop persist.sys.boot.delay 0
    rm -f "$DEST/native111.so" "$DEST/npbridge.so" "$DEST/logs_cleaned"
    rmdir "$DEST/selfheal.flag" 2>/dev/null
    echo "OK: shim removed. Reboot the dongle."
    ;;
*)
    fail "usage: $0 {install|remove}"
    ;;
esac

mv -f "$OUT.tmp" "$OUT" 2>/dev/null
exit 0
