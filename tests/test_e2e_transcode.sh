#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# test_e2e_transcode.sh — Milestone 4 hostile-transcode torture suite.
#
# Pipeline: fixture tree -> vhsfs-encode (clean master) -> hostile
# ffmpeg re-encode (quality loss, rescale, colour-matrix shift, other
# codecs, dropped/duplicated frames) -> vhsfs-mount -> verify reads
# against the original tree.
#
# Bit-exact cases (mount + `diff -r` must be clean):
#   crf26_g250   x264 crf 26, GOP 250 (long-GOP platform style)
#   scale720     1080p -> 720p scale, crf 26
#   bt601        full BT.601 / limited-range matrix+range shift
#   vp9          libvpx-vp9 re-encode (webm: no nb_frames/duration in
#                the stream — count comes from the container duration)
#   svtav1       libsvtav1 re-encode
#   dups         three data frames duplicated once (50/90/150): no
#                data is lost, the tail drifts by <= 3 frames and must
#                be re-anchored via data_offset (CFR re-stamp)
#
# Graceful-degradation case:
#   drops        three data frames dropped (their chunks are lost).
#                Expected: mount still works, metadata intact, clean
#                EIO exactly on the lost region, everything else
#                byte-exact, daemon stays alive. (A dropped frame's
#                bytes are gone from the video — no FEC can invent
#                them; the contract is a loud -EIO, never garbage.)
#
# Also benchmarks: mount startup latency, cold random read, sequential
# read throughput, daemon peak RSS.
#
# Usage: bash tests/test_e2e_transcode.sh [build-dir]
# Requires: project build (vhsfs-encode, vhsfs-mount), ffmpeg, python3,
# fusermount3. Runs as the current user (mounts in a private temp dir).

set -u

BUILD="${1:-build}"
[ -d "$BUILD" ] || BUILD="$(cd "$(dirname "$0")/.." && pwd)/$BUILD"
ENCODE="$BUILD/vhsfs-encode"
MOUNT="$BUILD/vhsfs-mount"
for t in "$ENCODE" "$MOUNT"; do
    [ -x "$t" ] || { echo "ERROR: missing binary: $t (build first)" >&2; exit 2; }
done
command -v ffmpeg >/dev/null || { echo "ERROR: ffmpeg not found" >&2; exit 2; }
command -v fusermount3 >/dev/null || { echo "ERROR: fusermount3 not found" >&2; exit 2; }
command -v python3 >/dev/null || { echo "ERROR: python3 not found" >&2; exit 2; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/vhsfs_torture.XXXXXX")"
FIX="$WORK/fixture"
DAEMONS=()
CURPID=""

cleanup() {
    local d pid
    for d in "$WORK"/mnt-*; do
        [ -d "$d" ] || continue
        fusermount3 -u "$d" 2>/dev/null
        umount -l "$d" 2>/dev/null
    done
    for pid in ${DAEMONS[@]:-}; do
        [ -n "$pid" ] && kill "$pid" 2>/dev/null
    done
    rm -rf "$WORK"
}
trap cleanup EXIT

now_ms() { date +%s%3N; }

# ----------------------------------------------------------------------
# Fixture: deterministic content, hard link + symlink, one exact-block
# file, one 700 KiB file (diff target), two 300 KiB files (benchmarks).
# ----------------------------------------------------------------------
make_fixture() {
    mkdir -p "$FIX/sub/deep"
    printf 'hello vhsfs\n' > "$FIX/hello.txt"
    : > "$FIX/empty.txt"
    head -c 1024 /dev/zero | tr '\0' 'A' > "$FIX/small.bin"
    python3 - "$FIX" <<'EOF'
import sys, struct
fix = sys.argv[1]
def lcg_bytes(n, seed):
    out = bytearray()
    s = seed & 0xFFFFFFFF
    while len(out) < n:
        s = (s * 1103515245 + 12345) & 0x7FFFFFFF
        out += struct.pack("<I", s)
    return bytes(out[:n])
open(fix + "/big.bin", "wb").write(lcg_bytes(700 * 1024, 0x5EED))
open(fix + "/seq1.bin", "wb").write(lcg_bytes(300 * 1024, 0x51))
open(fix + "/seq2.bin", "wb").write(lcg_bytes(300 * 1024, 0x52))
open(fix + "/sub/deep/exact_block.bin", "wb").write(lcg_bytes(65536, 0x53))
import os
os.makedirs(fix + "/many", exist_ok=True)
for i in range(160):
    open(f"{fix}/many/entry_{i:03d}_longname.txt", "w").write(f"{i}\n")
EOF
    ln -s ../hello.txt "$FIX/sub/link.txt"
    ln "$FIX/hello.txt" "$FIX/sub/deep/hardlink.txt"
}

# ----------------------------------------------------------------------
# Mount / unmount helpers.
# ----------------------------------------------------------------------
mount_case() {  # $1 = video, $2 = label -> sets $MT
    local vid="$1" label="$2" i
    MT="$WORK/mnt-$label"
    mkdir -p "$MT"
    "$MOUNT" "$vid" "$MT" -f > "$WORK/log-$label.txt" 2>&1 &
    CURPID="$!"
    DAEMONS+=("$CURPID")
    for i in $(seq 1 100); do
        grep -q " $MT " /proc/mounts && return 0
        sleep 0.1
    done
    echo "  ERROR: mount did not appear: $MT"
    sed 's/^/  log: /' "$WORK/log-$label.txt" | tail -5
    return 1
}

umount_case() {  # $1 = label
    local mnt="$WORK/mnt-$1" i
    for i in 1 2 3 4 5; do
        fusermount3 -u "$mnt" 2>/dev/null && break
        sleep 0.3
    done
    umount -l "$mnt" 2>/dev/null
    if [ -n "${CURPID:-}" ] && kill -0 "$CURPID" 2>/dev/null; then
        sleep 0.5
        kill "$CURPID" 2>/dev/null
    fi
}

PASS=0
FAIL=0
report() {  # $1 = case, $2 = ok|fail, $3 = note
    if [ "$2" = ok ]; then
        PASS=$((PASS + 1)); printf 'PASS  %-10s %s\n' "$1" "$3"
    else
        FAIL=$((FAIL + 1)); printf 'FAIL  %-10s %s\n' "$1" "$3"
    fi
}

case_video() {  # $1 = label -> echoes the re-encoded video path
    if [ "$1" = vp9 ]; then echo "$WORK/vp9.webm"; else echo "$WORK/$1.mp4"; fi
}

reencode() {  # $1 = label, $2 = filter ("" if none), rest = ffmpeg options
    local label="$1" vf="$2"; shift 2
    local out="$WORK/$label.mp4" mf="-movflags +faststart"
    [ "$label" = vp9 ] && { out="$WORK/vp9.webm"; mf=""; }
    if [ -n "$vf" ]; then set -- -vf "$vf" "$@"; fi
    # timeout guard: a hung encoder (observed once: svtav1 thread pool
    # deadlocked, all threads in futex_wait, zero CPU) must fail this
    # case, not the whole suite. -nostdin prevents SIGTTIN when run in
    # a backgrounded PTY.
    timeout 120 ffmpeg -nostdin -hide_banner -loglevel error -y \
        -i "$WORK/clean.mp4" "$@" $mf -an "$out" \
        < /dev/null 2> "$WORK/ff-$label.log"
    local rc=$?
    if [ $rc -eq 124 ]; then
        echo "  ERROR: re-encode $label timed out (encoder hang?)"
    elif [ $rc -ne 0 ]; then
        echo "  ERROR: re-encode $label failed:"; cat "$WORK/ff-$label.log"
    fi
    return $rc
}

# ----------------------------------------------------------------------
# 1. Clean master.
# ----------------------------------------------------------------------
echo "== fixture + clean master =="
make_fixture
if ! "$ENCODE" "$FIX" "$WORK/clean.mp4" -W 1920 -H 1080 --verify > "$WORK/encode.log" 2>&1; then
    echo "ERROR: clean encode failed:"; tail -20 "$WORK/encode.log"; exit 1
fi
grep 'encode:' "$WORK/encode.log" | tail -1 | sed 's/^/  /'

# ----------------------------------------------------------------------
# 2. Hostile re-encodes (bit-exact expectations).
# ----------------------------------------------------------------------
run_exact_case() {  # $1 = label
    local label="$1" dlog err rc
    local vid; vid="$(case_video "$label")"
    if ! mount_case "$vid" "$label"; then
        report "$label" fail "mount"
        return
    fi
    err="$(ls -laR "$MT" 2>&1 | grep -ci 'error' || true)"
    dlog="$WORK/diff-$label.txt"
    diff -r "$FIX" "$MT" > "$dlog" 2>&1
    rc=$?
    umount_case "$label"
    if [ $rc -eq 0 ] && [ "$err" -eq 0 ]; then
        report "$label" ok "bit-exact"
    else
        report "$label" fail "diff rc=$rc, ls error lines=$err"
        head -10 "$dlog" | sed 's/^/    /'
    fi
}

echo
echo "== hostile re-encode cases (expect bit-exact) =="
declare -A CASE_VF CASE_ARGS
CASE_VF[crf26_g250]="";        CASE_ARGS[crf26_g250]="-c:v libx264 -preset medium -crf 26 -pix_fmt yuv420p -g 250"
CASE_VF[scale720]="scale=1280:720"; CASE_ARGS[scale720]="-c:v libx264 -crf 26 -pix_fmt yuv420p"
CASE_VF[bt601]="colorspace=all=bt601-6-625";        CASE_ARGS[bt601]="-c:v libx264 -crf 22 -pix_fmt yuv420p"
CASE_VF[vp9]="";               CASE_ARGS[vp9]="-c:v libvpx-vp9 -crf 18 -b:v 0 -row-mt 1 -pix_fmt yuv420p"
# svtav1: lp=4 pins the SVT-AV1 level of parallelism; at the default
# LP (scaled from nproc, 101 threads on a 32-core box) the encoder
# intermittently deadlocked (all threads futex_wait, zero CPU).
CASE_VF[svtav1]="";            CASE_ARGS[svtav1]="-c:v libsvtav1 -crf 30 -preset 4 -pix_fmt yuv420p -svtav1-params lp=4"
# Stretch the PTS of every frame after a duplicated one by 1/60 s so
# that the fps filter inserts exactly one extra copy of frames 50, 90
# and 150 (gt() returns 0/1 in the expr language; commas inside the
# function calls are escaped for the filter graph). Note: the
# fps=60 *filter* must do the duplication — `-fps_mode cfr` at the
# output level instead pulls frames forward over the gaps and only
# inserts 2 of the 3 copies.
CASE_VF[dups]="setpts=(N+gt(N\,50)+gt(N\,90)+gt(N\,150))/FRAME_RATE/TB,fps=60"
CASE_ARGS[dups]="-c:v libx264 -crf 20 -pix_fmt yuv420p"

for label in crf26_g250 scale720 bt601 vp9 svtav1 dups; do
    if ! reencode "$label" "${CASE_VF[$label]}" ${CASE_ARGS[$label]}; then
        report "$label" fail "re-encode"
        continue
    fi
    run_exact_case "$label"
done

# ----------------------------------------------------------------------
# 3. Dropped-frame case (graceful degradation).
#    Drops video frames 50, 90, 150 (all data frames): their three
#    chunks are lost; every later chunk shifts by 1..3 frames and must
#    be re-anchored via data_offset.
# ----------------------------------------------------------------------
echo
echo "== dropped-frame case (expect graceful EIO on lost region) =="
DROP_OK=1
# NB: setpts needs the timebase variable *TB* (the rational 1/15360);
# the *T* variable evaluates to the bare denominator (15360) in
# ffmpeg 7.1 and collapses every PTS to 0.
if reencode drops "select=not(eq(n\,50)+eq(n\,90)+eq(n\,150)),setpts=N/FRAME_RATE/TB" \
        -c:v libx264 -crf 20 -pix_fmt yuv420p; then
    if mount_case "$WORK/drops.mp4" "drops"; then
        lserr="$(ls -laR "$MT" 2>&1 | grep -ci 'error' || true)"
        dlog="$WORK/diff-drops.txt"
        diff -r "$FIX" "$MT" > "$dlog" 2>&1
        drc=$?
        ioe="$(grep -c 'Input/output error' "$dlog" || true)"
        eiofiles="$(grep 'Input/output error' "$dlog" \
                    | grep -oE 'diff: [^ ]+' | awk '{print $2}' \
                    | sed -e "s|^$MT/||" -e 's/:$//' | sort -u)"
        badfiles="$(grep -oE '(Files|Binary files) [^ ]+' "$dlog" \
                    | awk '{print $NF}' | sed "s|^$MT/||" | sort -u)"
        alive=1
        stat "$MT" > /dev/null 2>&1 || alive=0
        drift="$(grep -c 'drift unrecoverable' "$WORK/log-drops.txt" || true)"
        umount_case "drops"
        echo "  diff rc=$drc, I/O-error lines=$ioe, drift logs=$drift, daemon alive=$alive"
        echo "  differing files: ${badfiles:-<none>}; EIO files: ${eiofiles:-<none>}"
        [ "$lserr" -eq 0 ]    || { DROP_OK=0; echo "    !! ls reported errors"; }
        [ "$alive" -eq 1 ]    || { DROP_OK=0; echo "    !! daemon died"; }
        [ "$ioe" -ge 1 ]      || { DROP_OK=0; echo "    !! no clean EIO observed"; }
        [ "$drift" -ge 1 ]    || { DROP_OK=0; echo "    !! no drift diagnostic logged"; }
        extra="$(printf '%s\n' ${badfiles:-} | grep -v '^big.bin$' | grep -v '^$' || true)"
        [ -z "$extra" ]       || { DROP_OK=0; echo "    !! unexpected damage: $extra"; }
        extra="$(printf '%s\n' ${eiofiles:-} | grep -v '^big.bin$' | grep -v '^$' || true)"
        [ -z "$extra" ]       || { DROP_OK=0; echo "    !! unexpected EIO: $extra"; }
    else
        DROP_OK=0
    fi
else
    DROP_OK=0
fi
if [ "$DROP_OK" -eq 1 ]; then
    report drops ok "lost chunks -> clean EIO; rest of tree bit-exact"
else
    report drops fail "see diagnostics above"
fi

# ----------------------------------------------------------------------
# 4. Benchmarks on the clean master.
# ----------------------------------------------------------------------
echo
echo "== benchmarks (clean master) =="
if mount_case "$WORK/clean.mp4" bench; then
    # Mount startup latency: poll until the first lookup succeeds.
    t0=$(now_ms)
    until stat "$MT/hello.txt" > /dev/null 2>&1; do sleep 0.01; done
    t1=$(now_ms)
    echo "  mount startup (first lookup): $((t1 - t0)) ms"
    # Cold random read: first touch of seq1.bin (300 KiB).
    t0=$(now_ms)
    cmp -s "$FIX/seq1.bin" "$MT/seq1.bin"; cold_rc=$?
    t1=$(now_ms)
    cold_ms=$((t1 - t0))
    echo "  cold read 300 KiB: ${cold_ms} ms"
    [ $cold_rc -eq 0 ] || echo "    !! cold read mismatch"
    # Sequential read of seq2.bin (untouched so far).
    t0=$(now_ms)
    bytes="$(cat "$MT/seq2.bin" | wc -c)"
    t1=$(now_ms)
    seq_ms=$((t1 - t0))
    echo "  sequential ${bytes} B: ${seq_ms} ms"
    [ "$bytes" -eq $((300 * 1024)) ] || echo "    !! short sequential read"
    # Peak RSS of the daemon.
    hwm="$(awk '/VmHWM/ {print $2}' "/proc/$CURPID/status" 2>/dev/null)"
    echo "  daemon peak RSS: ${hwm:-?} kB"
    umount_case bench
else
    echo "  (benchmark skipped: mount failed)"
fi

# ----------------------------------------------------------------------
echo
echo "== summary: $PASS passed, $FAIL failed =="
[ "$FAIL" -eq 0 ]
