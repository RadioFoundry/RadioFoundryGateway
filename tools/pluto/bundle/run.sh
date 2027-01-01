#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# rdofradio on a PlutoSDR: started at boot by /mnt/jffs2/autorun.sh, started again 5 s after it exits.
# Settings: /mnt/jffs2/rdof/config.json (the web page edits it). The device's flags: /mnt/jffs2/rdof/flags.
# touch /mnt/jffs2/rdof/disabled to keep it from starting. Log: /tmp/rdof/log (RAM; the last 1 MB and log.1).
# Each time it ends on its own (a crash, an error), /tmp/rdof/last_exit records how (rc, 128 + the signal) and the
# log's last lines: the web page's crash card.
# The program is kept in flash as rdofradio.xz (xz, the bundle's: about 15 % smaller than gzip) or rdofradio.gz (an
# install from before the bundle used xz, or an update sent gzipped or as an ELF). A program too big for the flash
# goes on the SD card instead, in rdof/ on its RDOF partition (install.sh makes it after the boot partition, which is
# never touched): mounted read-only at /tmp/rdof/sd, read-write only while an image is written. install.sh --ram puts
# one in /tmp/rdof/ram instead, which a reboot clears. Each place has a sequence number (seq beside the image): the
# newest image runs, the others are the fallbacks when it won't unpack.
# The web page's update (POST /api/ota) leaves the new program in /tmp/rdof/rdofradio.ota (xz, gzip, or an ELF) and
# rdofradio stops: it's checked, put in the flash if it fits there, else on the SD card (in RAM when the one running
# came from RAM), and started. The flash has no room for two (about 900 KB in all), so the one it replaces
# stays in RAM until the next boot: a new one that ends in error within 30 s of its first start is put back where the
# new one went.
# RDOF_RUN_ROOT, RDOF_RUN_SD, RDOF_RUN_ROOM_KB and RDOF_RUN_PAUSE are for the host test (host-tests/pluto_bundle.sh).
#
# A radio on the Pluto's USB (an OTG adapter puts the port in host mode): the stock kernel has no cdc_acm, so a USB
# serial radio gets no /dev/ttyACM*. usb_serial has the kernel's generic usb-serial driver take the IDs below
# instead: each radio's data interface is /dev/ttyUSB0, 1, ... in the order they enumerate (the settings' port
# paths). `run.sh --usb-serial [SYS]` does only that, against SYS in place of /sys (the host tests).
USB_IDS="1fc9:0094" # RadioFoundry radios' USB serial (CDC ACM)

usb_serial() {
    Y=${1:-/sys}
    [ -d $Y/bus/usb/drivers/cdc_acm ] && return 0 # a kernel with it: ttyACM as usual
    N=$Y/bus/usb-serial/drivers/generic/new_id
    [ -e $N ] || return 0
    for id in $USB_IDS; do
        echo "${id%%:*} ${id##*:}" > $N 2> /dev/null # bound already: EEXIST, nothing to do
    done
}

if [ "${1:-}" = "--usb-serial" ]; then
    usb_serial "${2:-}"
    exit 0
fi

D=${RDOF_RUN_ROOT:-}/mnt/jffs2/rdof
T=${RDOF_RUN_ROOT:-}/tmp/rdof
S=${RDOF_RUN_SD:-$T/sd}
M=$T/ram
say() { echo "== $* $(date)" >> $T/log; }
up() { cut -d. -f1 /proc/uptime 2> /dev/null || date +%s; }
magic() { head -c 2 "$1" | od -An -tx1 | tr -d ' \n'; }
unpack() {
    case "$(magic "$1")" in
    1f8b) gunzip -c "$1" ;;
    fd37) unxz -c "$1" ;;
    *) return 1 ;;
    esac
}

# the SD card's RDOF partition, by the label in its FAT32 boot sector (busybox's blkid doesn't see it: it has too few
# clusters for FAT32 by count, though made as FAT32)
sd_find() {
    for P in /dev/mmcblk[0-9]p[0-9]; do
        [ -b $P ] && [ "$(dd if=$P bs=1 skip=71 count=5 2> /dev/null)" = "RDOF " ] && { echo $P; return 0; }
    done
    return 1
}
# the SD card's RDOF partition, read-only; rw/ro around a write. RDOF_RUN_SD: a plain directory (the test)
sd_mount() {
    [ -n "${RDOF_RUN_SD:-}" ] && return 0
    grep -q " $S " /proc/mounts && return 0
    P=$(sd_find) && mkdir -p $S && mount -t vfat -o ro,noatime "$P" $S 2> /dev/null ||
        { rmdir $S 2> /dev/null; return 1; }
}
sd_rw() { [ -n "${RDOF_RUN_SD:-}" ] || mount -o remount,rw $S; }
sd_ro() { sync; [ -n "${RDOF_RUN_SD:-}" ] || mount -o remount,ro $S; }
sd_ok() { [ -n "${RDOF_RUN_SD:-}" ] && [ -d $S ] || grep -q " $S " /proc/mounts 2> /dev/null; }

# the image in place $1 (a directory), its sequence number, and the places by age (the newest first)
img_in() { for E in xz gz; do [ -f $1/rdofradio.$E ] && { echo $1/rdofradio.$E; return 0; }; done; return 1; }
seq_of() { N=$(tr -cd 0-9 2> /dev/null < $1/seq); echo ${N:-0}; }
places() {
    L=$D
    sd_ok && L="$L $S/rdof"
    img_in $M > /dev/null && L="$L $M"
    while [ -n "$L" ]; do # the highest number first; a tie keeps the order above
        B= BN=-1
        for P in $L; do N=$(seq_of $P); [ $N -gt $BN ] && B=$P BN=$N; done
        echo $B
        L=$(for P in $L; do [ $P != $B ] && echo $P; done)
    done
}
newest_seq() {
    N=0
    for P in $D $(sd_ok && echo $S/rdof) $M; do [ $(seq_of $P) -gt $N ] && N=$(seq_of $P); done
    echo $N
}
# room for image $1 in the flash, the image there freed, with 80 KB left: jffs2 writes nothing more once less than
# an erase block (64 KB) is free past what it writes (2026-11-29: at 68 KB free, run.sh's 9 KB failed half-written,
# and busybox cp left it cut short), and run.sh, VERSION and the settings are written after the program
fits() {
    O=0
    F=$(img_in $D) && O=$(($(wc -c < $F) / 1024))
    R=${RDOF_RUN_ROOM_KB:-$(df -k $D | awk 'NR == 2 {print $4}')}
    [ $(($(wc -c < $1) / 1024 + 80)) -le $((R + O)) ]
}
# put image $1 in place $2 with sequence number $3. The flash has no room for two: the one there goes first
put() {
    E=${1##*.}
    [ $2 = $D ] && rm -f $D/rdofradio.gz $D/rdofradio.xz
    if [ $2 = $S/rdof ]; then sd_rw || return 1; fi
    mkdir -p $2
    if cp "$1" $2/rdofradio.tmp && sync && mv $2/rdofradio.tmp $2/rdofradio.$E; then
        rm -f $2/rdofradio.$([ $E = xz ] && echo gz || echo xz)
        echo $3 > $2/seq.tmp && mv $2/seq.tmp $2/seq
        R=0
    else
        rm -f $2/rdofradio.tmp $2/rdofradio.$E
        R=1
    fi
    if [ $2 = $D ]; then sync; elif [ $2 = $S/rdof ]; then sd_ro; fi
    return $R
}

# no image in place $1
drop() {
    if [ $1 = $D ]; then rm -f $D/rdofradio.gz $D/rdofradio.xz; sync
    elif [ $1 = $M ]; then rm -f $M/rdofradio.gz $M/rdofradio.xz
    elif sd_rw; then rm -f $1/rdofradio.gz $1/rdofradio.xz; sd_ro
    fi
}

take_update() {
    U=$T/rdofradio.ota
    [ -f $U ] || return 0
    rm -f $T/new.gz $T/new.xz $T/new
    case "$(magic $U)" in
    1f8b) N=$T/new.gz; mv $U $N ;;
    fd37) N=$T/new.xz; mv $U $N ;;
    *) N=$T/new.gz; gzip -c $U > $N; rm -f $U ;;
    esac
    if ! unpack $N > $T/new 2> /dev/null || ! chmod 755 $T/new; then
        say "update refused: not a whole xz or gzip"
    elif ! $T/new --help 2>&1 | grep -q "^usage: rdofradio"; then
        say "update refused: it doesn't run here"
    else
        Q=$(($(newest_seq) + 1))
        # the one running now, for a rollback, and the flash's own (it may be the SD card's that runs)
        P=$(cat $T/from)
        rm -f $T/prev.gz $T/prev.xz $T/flash.gz $T/flash.xz
        cp $P $T/prev.${P##*.}
        F=$(img_in $D) && cp $F $T/flash.${F##*.}
        W=
        # the one running came from RAM (install.sh --ram): the update stays in RAM, and the flash's and the card's
        # programs are what a reboot starts, untouched (a rollback from the flash would put RAM's there, or nothing)
        if [ "${P%/*}" = $M ]; then put $N $M $Q && W=$M
        elif fits $N && put $N $D $Q; then W=$D
        else
            F=$(ls $T/flash.xz $T/flash.gz 2> /dev/null | head -n 1)
            [ -n "$F" ] && ! img_in $D > /dev/null && put $F $D $(seq_of $D)
            sd_ok && put $N $S/rdof $Q && W=$S/rdof
        fi
        rm -f $T/flash.gz $T/flash.xz
        if [ -n "$W" ]; then
            echo $W > $T/fresh
            say "updated: in $W$([ $W = $M ] && echo " (RAM: until the next reboot)")"
        else
            say "update failed: no room in $D and no SD card partition (RDOF); the program as it was." \
                "install.sh --ram runs it from RAM"
        fi
    fi
    rm -f $T/new.gz $T/new.xz $T/new
}

# install.sh takes the functions above (RDOF_RUN_LIB=1 . run.sh)
[ -n "${RDOF_RUN_LIB:-}" ] && return 0
mkdir -p $T
usb_serial
echo $$ > $T/run.pid
sd_mount
while [ ! -f $D/disabled ]; do
    take_update
    F=
    for L in $(places); do
        I=$(img_in $L) || continue
        if unpack $I > $T/rdofradio 2> /dev/null; then F=$I; break; fi
        say "$I doesn't unpack: the other one"
    done
    [ -n "$F" ] && chmod 755 $T/rdofradio && echo $F > $T/from || exit 1
    [ -f $T/log ] && [ "$(wc -c < $T/log)" -gt 1000000 ] && mv $T/log $T/log.1
    say start
    [ "${F%/*}" = $M ] && say "from RAM ($M): a reboot starts the one in the flash or on the SD card"
    t0=$(up)
    $T/rdofradio --iio local: --allow-tx --config $D/config.json --last-exit $T/last_exit --ota $T/rdofradio.ota \
        $(cat $D/flags) >> $T/log 2>&1
    rc=$?
    say "exit $rc"
    if [ -f $T/fresh ]; then
        W=$(cat $T/fresh)
        rm -f $T/fresh
        P=$(ls $T/prev.xz $T/prev.gz 2> /dev/null | head -n 1)
        if [ $rc -ne 0 ] && [ $(($(up) - t0)) -lt 30 ] && [ -n "$P" ]; then
            # where the new one went, with its number: no room there (the flash) leaves that place empty, and the
            # other place's image runs: the one before it, which is still there
            put $P $W $(seq_of $W) || drop $W
            say "the update ended in error at once: the program before it put back"
        fi
    fi
    if [ $rc -eq 0 ] && [ -f $T/rdofradio.ota ]; then
        sleep 1 # stopped for an update: not a crash
        continue
    fi
    { echo "rc=$rc"; echo "at=$(date +%s)"; echo "---"; tail -n 60 $T/log; } > $T/last_exit.tmp && mv $T/last_exit.tmp $T/last_exit
    sleep ${RDOF_RUN_PAUSE:-5}
done
