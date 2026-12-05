#!/bin/bash
# CarPlay cluster (Type 111) installer for V851SE CarPlay dongles running the
# reference firmware (the MD5s of the three libraries are checked before
# anything is touched).
#
#   ./install.sh            install (or report it is already installed) and verify
#   ./install.sh status     what is on the device right now
#   ./install.sh remove     uninstall: revert to stock firmware
#   ./install.sh bootstrap  only establish the root channel (phase 1)
#
#   DEV=192.168.1.101 ./install.sh install
#
# No adb and no opening the device: everything goes through the dongle's own web
# server (getversion.cgi / downfile.cgi / shell.cgi). The first time, the dongle
# has no root channel, so the script drops a one-shot boot hook in
# /etc/init.d/rc.log and asks for a power cycle; after that it continues on its own.
set -u
export MSYS_NO_PATHCONV=1

DEV=${DEV:-192.168.1.101}
BASE="http://$DEV"
HERE=$(cd "$(dirname "$0")" && pwd)
PAY="$HERE/payload"
CGI="$BASE/cgi-bin/shell.cgi"
UP="$BASE/cgi-bin/downfile.cgi"
TRAV="../../../../etc/shttpd"      # downfile.cgi writes into /mnt/UDISK/swupdate

note() { echo "$*"; }
die() { echo "ERROR: $*" >&2; exit 1; }
win() { cygpath -w "$1" 2>/dev/null || printf '%s' "$1"; }

md5_file() {
    if command -v md5sum >/dev/null 2>&1; then
        md5sum "$1" | awk '{print $1}'
    elif command -v md5 >/dev/null 2>&1; then   # macOS
        md5 -q "$1"
    else
        certutil -hashfile "$(win "$1")" MD5 | sed -n 2p | tr -d ' \r'
    fi
}
md5_stdin() {
    if command -v md5sum >/dev/null 2>&1; then
        md5sum | awk '{print $1}'
    elif command -v md5 >/dev/null 2>&1; then   # macOS
        md5 -q
    else
        local t; t=$(mktemp); cat >"$t"; md5_file "$t"; rm -f "$t"
    fi
}
size_of() { wc -c <"$1" | tr -d ' '; }

alive() { [ "$(curl -s -m 6 -o /dev/null -w '%{http_code}' "$BASE/cgi-bin/getversion.cgi" 2>/dev/null)" = "200" ]; }
root_ok() { curl -s -m 10 "$CGI" 2>/dev/null | grep -q 'Uid:'; }
dcmd() { curl -s -m 120 -G --data-urlencode "cmd=$1" "$CGI" 2>/dev/null | tr -d '\r'; }

# --- upload channel (downfile.cgi, the same one its firmware update uses) -----
# The CGI does not truncate: it writes in chunks and answers "write data" only if
# the chunk went through. Chunks go as .1 and the last one closes with :<md5>.2. A
# single-chunk file also needs a final empty chunk.
send_chunk() {   # <file> <full-remote-path>
    local resp
    resp=$(curl -sS -m 60 -F "chunk=@$(win "$1");filename=$2" "$UP" 2>&1 | tr -d '\r')
    case "$resp" in
        *"write data"*) return 0 ;;
        *) return 1 ;;
    esac
}
upload_to() {    # <local> <remote-path-without-suffix>
    local f=$1 remote=$2 tmp n i part suf empty
    tmp=$(mktemp -d)
    # no -d (macOS split has none); the alphabetic chunks sort in the same order
    split -b 10240 -a 3 "$f" "$tmp/c" || { rm -rf "$tmp"; return 1; }
    n=$(ls "$tmp" | wc -l | tr -d ' ')
    i=0
    for part in "$tmp"/c*; do
        if [ "$i" -eq $((n - 1)) ] && [ "$n" -gt 1 ]; then
            suf=":$(md5_file "$f").2"
        else
            suf=".1"
        fi
        send_chunk "$part" "$remote$suf" || { rm -rf "$tmp"; return 1; }
        i=$((i + 1))
    done
    if [ "$n" -eq 1 ]; then
        empty="$tmp/e"; : >"$empty"
        send_chunk "$empty" "$remote:$(md5_file "$f").2" || { rm -rf "$tmp"; return 1; }
    fi
    rm -rf "$tmp"
    return 0
}

# Upload to the docroot, checking the md5 on the device itself (needs the CGI).
push() {         # <local> <name-in-/etc/shttpd>
    local f=$1 name=$2 want got try
    [ -f "$f" ] || die "missing $f"
    want=$(md5_file "$f")
    for try in 1 2 3 4 5 6; do
        dcmd "rm -f /etc/shttpd/$name" >/dev/null
        if upload_to "$f" "$TRAV/$name"; then
            got=$(dcmd "md5sum /etc/shttpd/$name" | awk '{print $1}')
            if [ "$got" = "$want" ]; then
                note "   $name  $(size_of "$f") B  md5 $want"
                return 0
            fi
            note "   $name: dongle ended up with '$got' (attempt $try)"
        else
            note "   $name: the upload did not confirm 'write data' (attempt $try)"
        fi
        sleep 1
    done
    return 1
}

# --- phase 1: establish a root channel on a stock dongle --------------------
bootstrap() {
    note "== the dongle has no root channel yet; establishing it (a power cycle is needed)"
    local want got cand i line
    want=$(md5_file "$PAY/shell.txt")
    cand=""
    for i in 1 2 3 4 5 6 7 8; do
        if upload_to "$PAY/shell.txt" "$TRAV/hooksh_$i.sh"; then
            got=$(curl -s -m 20 "$BASE/hooksh_$i.sh" | md5_stdin)
            if [ "$got" = "$want" ]; then
                cand="hooksh_$i.sh"
                break
            fi
            note "   hooksh_$i.sh does not match ('$got'), trying another name"
        else
            note "   hooksh_$i.sh: the upload did not confirm 'write data'"
        fi
    done
    [ -n "$cand" ] || die "could not place the CGI in the dongle's docroot"
    note "   CGI verified at /$cand"

    # rcS does "source /etc/init.d/rc.log" on every boot: a single line that
    # copies the CGI with permissions. If the line is uploaded twice, it is idempotent.
    line="/bin/sh -c \"cp /etc/shttpd/$cand /etc/shttpd/cgi-bin/shell.cgi; chmod 755 /etc/shttpd/cgi-bin/shell.cgi\""
    printf '%s\n' "$line" >"$HERE/.rc.log"
    i=0
    while [ "$i" -lt 6 ]; do
        i=$((i + 1))
        if upload_to "$HERE/.rc.log" "../../../../etc/init.d/rc.log"; then
            note "   /etc/init.d/rc.log uploaded (attempt $i)"
            break
        fi
        note "   /etc/init.d/rc.log not confirmed (attempt $i), retrying"
        sleep 1
    done
    [ "$i" -lt 6 ] || die "could not upload /etc/init.d/rc.log"

    note "== unplug the dongle from USB and plug it back in (or cut and restore power)."
    note "   waiting for it to come back..."
    i=0
    while [ "$i" -lt 60 ]; do
        sleep 4
        if root_ok; then
            note "   root channel up"
            return 0
        fi
        i=$((i + 1))
    done
    die "the CGI did not appear. Run the script again to retry; if it still fails, the boot is not reading /etc/init.d/rc.log"
}

# --- actions ---------------------------------------------------------------
do_install() {
    alive || die "the dongle is not responding at $BASE (power it on and connect to its wifi)"
    note "== dongle at $BASE: $(curl -s -m 8 "$BASE/cgi-bin/getversion.cgi" 2>/dev/null | tr -d '\r\n' | cut -c1-100)"
    root_ok || bootstrap
    note "== uploading the shim"
    push "$PAY/native111.so" hk_native111.so || die "could not upload native111.so"
    push "$PAY/npbridge.so" hk_npbridge.so || die "could not upload npbridge.so"
    push "$PAY/native_start.sh" hk_native_start.sh || die "could not upload native_start.sh"
    push "$PAY/S11carplay_init.stock" hk_S11carplay_init.stock || die "could not upload the stock boot script"
    push "$PAY/device-install.sh" hk_install.sh || die "could not upload device-install.sh"
    note "== installing on the device"
    dcmd "sh /etc/shttpd/hk_install.sh install"
    echo
    note "== device report (http://$DEV/install.txt)"
    curl -s -m 15 "$BASE/install.txt" | tr -d '\r'
    echo
    note "Reboot the dongle (unplug and plug back in) so it boots with the shim."
    note "Afterwards:  ./install.sh status"
}

do_status() {
    alive || die "the dongle is not responding at $BASE"
    if root_ok; then
        dcmd 'echo "== shim installed"; md5sum /etc/hook/native111.so /etc/hook/npbridge.so /etc/hook/native_start.sh 2>&1; ls /etc/hook/npbridge.off /mnt/UDISK/hook/battery.off /mnt/UDISK/hook/artdiag.off 2>/dev/null; echo "== add-on log"; tail -n 40 /mnt/UDISK/hook/npbridge.log 2>&1; echo "== boot"; grep -n native_start.sh /etc/init.d/S11carplay_init 2>&1; echo "== properties"; echo "nosave=$(getprop persist.console.log.nosave)"; echo "== process"; pidof sdDongle; echo "== logs"; ls -l /mnt/UDISK/log; echo "== last lines of the shim log"; tail -c 500 /mnt/UDISK/hook/native111.log 2>&1'
    else
        note "no root channel: stock dongle (or factory-reset)."
        note "Run  ./install.sh  to install it."
    fi
    echo
    note "== last report"
    if [ "$(curl -s -m 10 -o /dev/null -w '%{http_code}' "$BASE/install.txt" 2>/dev/null)" = "200" ]; then
        curl -s -m 15 "$BASE/install.txt" | tr -d '\r'
    else
        note "(no report: this dongle has not been through this installer)"
    fi
}

do_remove() {
    alive || die "the dongle is not responding at $BASE"
    root_ok || die "the root channel is required (run ./install.sh first)"
    push "$PAY/device-install.sh" hk_install.sh || die "could not upload device-install.sh"
    dcmd "sh /etc/shttpd/hk_install.sh remove"
    echo
    note "Reboot the dongle so it boots stock."
}

case "${1:-install}" in
    install)   do_install ;;
    status)    do_status ;;
    remove)    do_remove ;;
    bootstrap) alive || die "the dongle is not responding at $BASE"; root_ok || bootstrap; note "root channel ready" ;;
    *) sed -n '2,20p' "$0"; exit 2 ;;
esac
