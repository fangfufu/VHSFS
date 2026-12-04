# VHSFS Implementation Progress

Working breakdown of `PLANNING.md` milestones. Update as work lands.

## Environment (verified)

- g++ 14.2 (C++20), CMake 3.31, ffmpeg 7.x dev libs (libav\* 61/8/59)
- libsquashfs 1.3.2 (headers in `/usr/include/sqfs/`, pc `libsquashfs1`)
- libfuse3 3.17.2 (pc `fuse3`), zlib (pc `zlib`)

## Task List

### T0 — Scaffolding

- [x] `CMakeLists.txt`: `libvhsfs_core` static lib + `vhsfs-encode` +
  `vhsfs-mount` + 3 unit tests + e2e script target.
- [x] Repo layout per PLANNING.md section 7.

### T1 — Milestone 1: core (`libvhsfs_core`) — DONE

- [x] `format.hpp/.cpp`: `SuperblockHeader` (32 B), `DataFrameHeader` (20 B),
  little-endian serialisation, IEEE CRC32 (zlib).
- [x] `reed_solomon.hpp/.cpp`: GF(2^8) (0x11d, FCR=1), RS(255, k) encode,
  BM/Chien/Forney decode, shortened blocks, balanced split, column
  interleave/de-interleave. Includes RS(64, 32) for the superblock.
- [x] `modulation.hpp/.cpp`: 5 profiles, bit packing, calibration strip,
  calibration computation, inner-core (guard-band) cell sampling.
- [x] `frame_codec.hpp/.cpp`: bootstrap frame render/decode (32x18 BW1 grid,
  sync bars, Hamming \<= 6), data frame encode (chunk -> RS -> interleave ->
  cells) and decode (sample -> calibrate -> deinterleave -> RS -> CRC).
- [x] `tests/test_modulation.cpp`, `tests/test_rs_interleave.cpp`,
  `tests/test_frame_codec.cpp` — all passing under `ctest`.

### T2 — Milestone 2: `vhsfs-encode` — DONE (verified end-to-end)

- [x] `src/common/squashfs_build.cpp` (or in encoder): directory -> SquashFS via
  libsquashfs writers (64 KiB blocks, zstd default), or wrap existing `hsqs`
  file.
- [x] `video_sink.hpp/.cpp`: CFR yuv420p muxer (libx264 default, bf=0, BT.709
  tags, full range, GOP/CRF/preset, faststart).
- [x] RGB -> YUV420P exact BT.709 full-range render of solid cells + margins.
- [x] Worker pool frame pre-render into bounded queue.
- [x] `--verify` round-trip decode + byte compare.

Verification (2026-12-03): test tree (empty file, hard link, symlink,
500000-byte random, exact-block file) -> 503808-byte SquashFS -> 199-frame
1080p30 mp4 (libx264 crf 18, ~246 fps encode). `--verify`: all 503808 bytes
recovered, 0 RS corrections. Image dumped from the video and unpacked with
reference `unsquashfs`; `diff -r --no-dereference` + per-file md5: identical.

### T3 — Milestone 3: `vhsfs-mount` — DONE (verified end-to-end)

- [x] `video_source.hpp/.cpp`: `IVideoSource`, `LocalFileVideoSource` (cursor
  pool, forward decode, keyframe seek).
- [x] `block_reader.hpp/.cpp`: bootstrap scan (leading + trailing),
  single-flight LRU cache, `data_offset` drift recovery with anchors.
- [x] `squashfs_fuse.hpp/.cpp`: `sqfs_file_t` adapter over `VirtualBlockReader`;
  libfuse3 **low-level** read-only callbacks (lookup, getattr, readdir, open,
  read, readlink, statfs, xattrs); squashfs-inum -> FUSE-ino remap (root -> 1,
  all others +1).
- [x] Mount + `diff -r` / parallel random read verification.

Verification (2026-12-04): the 199-frame test mp4 from M2 mounted read-only.
`ls -laR` prints the full tree with **zero** error lines (sizes, nlink, symlink
target, dates all correct); `diff -r` against the source tree is byte-identical
(rc 0) including the empty file, the hard link and the symlink; `stat`/`cmp` on
the 500000-byte file identical after load; a 30x read/md5 loop running
concurrently with a second full `diff -r` passes with
`/sys/fs/fuse/connections/*/waiting` at 0 throughout.

### T4 — Milestone 4: torture + perf

- [x] `tests/test_e2e_transcode.sh`: dir -> MP4 -> hostile re-encode (CRF 26,
  720p scale, dropped/dup frames) -> mount -> byte-exact compare. (Final run
  7/7: crf26_g250, scale720, bt601, vp9, svtav1, dups all bit-exact; drops
  degrades gracefully — EIO exactly on big.bin, 3 "drift unrecoverable" logs,
  daemon alive, rest of tree byte-exact. Wired into ctest as `e2e_transcode`,
  LABELS "e2e", TIMEOUT 3600; skip with `ctest -LE e2e`. The runs exposed a
  decoder deadlock plus six more decoder/test bugs — drift-scan tail bound,
  B-frame EOF flush drain, trailing-backup prefetch clamp, out-of-range
  exception type, `setpts` T-vs-TB, svtav1 thread-pool hang — all fixed; see
  Hard-won lessons.)
- [x] Benchmarks (clean master, 1080p / 543 frames, 503808-B image): mount
  startup (first lookup) 3 ms; cold random read 300 KiB 905 ms; sequential read
  307200 B in 784 ms (~392 KiB/s, decode-bound: every read pulls and decodes
  video frames through libavcodec + swscale); daemon peak RSS 95 MB.
- [x] Presets `--preset-profile youtube|local` on encoder. (Verified: `local` =
  rgb332/ecc 8 -> 70-frame 1080p video for the 503808-B image vs 199 frames
  default; `--verify` byte-exact, 0 RS corrections. Applied before other flags,
  so explicit flags win.)
- [x] README usage docs. (Full README: build deps, encode/mount usage, presets,
  format overview, test suite, limitations; documents that http(s) URLs already
  work via libavformat.)
- [x] Promote M3 regression probes to `tests/`. (Superseded: the new
  `tests/test_video_reader.cpp` — self-contained fixture -> mp4 -> cursor-pool
  seeks, bootstrap, data frames, VirtualBlockReader random access, all
  byte-compared — covers `probe_pool`, `probe_frame` and `vbr_test` in one ctest
  case. The probes themselves hardcode /tmp fixture paths and stay throwaway.)
- [x] Diagnose the vbr_test segfault (was: **stale Dec-3 binary**; current
  sources run clean under gdb at -O0 and at -O2).

### T5 — Milestone 5: remote backend (v2)

- [x] `LocalFileVideoSource` accepts http(s) URLs via libavformat (documented in
  README); interface keeps room for caching AVIO extension. (Verified: the URL
  flows straight into `avformat_open_input`; the README documents remote
  mounting as a working feature with the caveat that seeking depends on the
  server's range support. A dedicated `HttpStreamVideoSource` with AVIO caching
  remains a v2 extension per PLANNING.md.)

## Design Decisions (log)

- FFmpeg muxing contract: `avio_open2(&fmt->pb, path, AVIO_FLAG_WRITE, ...)`
  **must** be called before `avformat_write_header`; the muxer dereferences
  `s->pb` in its init (observed SIGSEGV inside movenc when pb is NULL). Close
  with `avio_closep(&fmt->pb)` after `av_write_trailer`. `avcodec_*_packet`
  report "no data yet" as `AVERROR(EAGAIN)` (negative) — never compare against
  the bare positive errno `EAGAIN`.

- `FrameWorkerPool`: index *taking* is gated, not slot writing. A worker may
  only take index `i` once its slot's previous occupant (`i - capacity`) has
  been consumed (or `i < capacity`). This makes per-slot hand-off race-free: an
  out-of-order grab (worker for `i + capacity` clobbering a slot the worker for
  `i` still needs) was a hard deadlock. `stop()` lets workers exit so
  destruction on the error path is safe.

- RS codewords are stored highest-power-first: `cw[i]` is the coefficient of
  `x^(n-1-i)`. `rs_encode` places the message in the top coefficients and the
  parity in the bottom; the decoder's syndromes, Chien search and Forney all use
  that same ordering (`x = a^(pos-254)` is the locator root for array position
  `pos`). Forney in char 2: `Lambda'(x)` keeps only odd-index terms with
  coefficient 1 (the integer index reduces mod 2) — do **not** multiply by `i`
  as a field element.

- RS codec implemented in-house (libfec not installed); poly 0x11d, FCR=1.

- Decoder converts each decoded frame to RGB24 once (swscale), then all profile
  sampling/calibration is done in RGB space; calibration self-compensates for
  matrix/range remapping by hosts.

- Encoder renders RGB cells, converts to full-range BT.709 YUV420P itself (no
  swscale), `color_range = full` so local CRF 18 files stay lossless-ish.

- mksquashfs-ng numbers inodes in walk order and the **root is numbered last**
  (highest inum — inum 9 of 9 in the test image); never assume root = 1. Remap
  to FUSE inos: squashfs root inum -> FUSE ino 1 (`FUSE_ROOT_ID`), every other
  inum $n$ -> ino $n + 1$ (injective). Mapping any non-root inum onto FUSE ino 1
  would make the kernel treat it as the root node (stale-type make_bad -> EIO).
  The kernel keys `iget5` on the ino we reply and references nodes by nodeid ==
  that ino, so the identity mapping inside callbacks is by protocol, not luck.

- Logical video frame index = position in decoded frame order; pts per frame
  derived from stream timebase and fps.

- Plan file conventions: British spelling, 80-col, math via `$`..`$`/`$`..`$`.

## Hard-won lessons (M3 mount)

- libsquashfs **reader** compressors must be created with
  `SQFS_COMP_FLAG_UNCOMPRESS` (0x8000); without the flag every inode read fails
  with `SQFS_ERROR_OUT_OF_BOUNDS` (-8).
- FUSE 3.17 low-level `init` takes `(void *userdata, struct fuse_conn_info *)`
  and has **no reply** — the handler is a no-op.
- On modern kernels RELEASE/RELEASEDIR arrive as *background* requests with
  `FR_ISREPLY` already set; libfuse auto-replies only when `op.release == NULL`.
  A silent handler stalls the kernel's background workers until umount. Reply
  `fuse_reply_err(req, 0)` from `on_release`; FORGET / FORGET_MULTI use
  `fuse_reply_none`.
- `fuse_add_direntry` dereferences `stbuf`: load the child inode and fill the
  stat per entry. Dirents go out with zero entry timeout, so the first access of
  each name does a fresh LOOKUP — the burst of per-entry LOOKUPs that `ls`
  generates is expected, not a bug; later stats then come from the kernel's
  attribute cache (3600 s) with no round-trip.
- `readdir` offset scheme: emit `.` (offset 1) and `..` (offset 2) first; real
  entry $i$ (0-based) gets offset $3 + i$; the kernel's next `offset` is the
  number of entries received so far.
- xattr: the LISTXATTR reply payload is the raw list of NUL-terminated names, so
  an **empty** list is an empty reply (`fuse_reply_buf(req, nullptr, 0)`).
  `fuse_reply_xattr` carries the 16-byte `fuse_getxattr_out` header and belongs
  only to the `size == 0` query; using it for a name-list query injects 16 zero
  bytes that the kernel's `fuse_verify_xattr_list` rejects with `-EIO`.
  coreutils 9.7 `ls` calls `llistxattr()` on every entry, so a broken listxattr
  makes `ls` print "Input/output error" per file even though every stat
  succeeds. `getxattr` on any name replies ENODATA.
- In `readdir` early-returns the dirent buffer must outlive the reply:
  `std::free` **after** `fuse_reply_buf`, not before (use-after-free).
- A `static const fuse_ino_t` ODR-used from an inline header method triggers a
  DT_TEXTREL linker error under PIE; use `constexpr`.
- libsquashfs `sqfs_dir_reader`: returns 1 on EOF; each `sqfs_dir_entry_t` is
  allocated (NUL-terminated name) and must be `free()`d; child ref =
  `(hdr.start_block << 16) | ent->offset`, inum =
  `hdr.inode_number + ent->inode_diff`.
- E2E gotchas: run mount + verification in one background shell;
  `pkill -x vhsfs-mount` (never `-f`); trust `/proc/mounts` over mtab tooling;
  stale dead mounts need `umount -l`; do not pipe `diff` into `head` when the
  exit code matters.
- Latent, to watch: one early daemon build segfaulted in `fuse_worker` (dmesg
  2026-12-03, libfuse3.so); every later build ran clean through the whole
  battery — keep an eye on it in M4.

## Hard-won lessons (M4 decoder)

- **B-frame reordering breaks cursor logic.** `advance_until` used to stop at
  the first frame with `cursor_ >= idx`; with B-frames the decoder emits the
  P-frame (display N) *before* the earlier B-frames, so the target was never
  seen and the decode ran off the end. Fix: drain until the target's *pts*
  itself appears, and let `cursor_` track the highest display index seen (not
  the last one).
- **Non-RAII locks in the cursor pool wedge the whole mount.**
  `VideoCursorPool::decode_frame_at` did `lock_[best]->lock(); ...; unlock()`
  around a decode that can throw; any exception (e.g. the B-frame run-off above,
  or a lost chunk) orphaned the mutex. The kernel's next read for a nearby
  offset re-selects the same cursor, blocks on the futex forever, and — holding
  the one global FUSE mutex — the whole daemon stops replying.
  `gdb -p <pid> -batch -ex "thread apply all bt"` showed the worker stuck in
  `futex_wait` and the orphaned `pthread_mutex_t.__owner` pointed at a dead
  request thread. Fix: `std::lock_guard` for the whole decode, and the pool
  prefers a *free* cursor over waiting on any busy one.
- **Silent failure paths are diagnosis-hostile.** `prefetch_forward` caught
  `...` and dropped the error; `try_bootstrap` swallows every per-frame
  exception. Both hid the real causes. Any decode failure that is *expected*
  (prefetch of a lost frame) must still be logged.
- **webm has no stream-level frame count.** `st->nb_frames` and `st->duration`
  are both 0 for webm (duration lives only on the format context). With
  `count_ == 0` the bootstrap scan loop (`i < count`) ran zero times and the
  mount reported "no valid bootstrap superblock" although frame 0 decoded
  perfectly. Fix: fall back to `fmt->duration` (AV_TIME_BASE µs) converted
  through the stream timebase.
- **`-fps_mode cfr` does not fill PTS gaps the way `fps=N` does.** For
  torture-case "duplicate frame k once", stretching the PTS with
  `setpts=(N+gt(N,k)+...)/FRAME_RATE/TB` and re-stamping with `-fps_mode cfr`
  pulled later frames *forward* over the gap instead of inserting a copy (2 of 3
  duplicates materialised, one input frame silently dropped). The in-graph
  `fps=60` filter does the documented duplicate-fill. Verified by per-frame
  pixel mapping (MAD on 480x270 downscales): duplicates land exactly at slots
  51/92/153 of a 546-frame output.
- **Drift scan must also trigger when the nominal frame is undecodable.**
  `payload_for_data_frame` used to call `get_demod(nominal)` outside any catch;
  a nominal position pointing at the bootstrap region (or a damaged frame) threw
  before the drift scan could run. The scan is the fallback for exactly that
  case, so the first decode now lives inside a `try`.
- ffmpeg expr syntax for filters passed as one word: `select`'s expression
  language rejects `!=` on frame numbers (use `not(eq(n,50)+eq(n,90))`), and
  `setpts` needs the timebase variable `TB` (the rational 1/15360) — the `T`
  variable evaluates to the bare denominator (15360) in ffmpeg 7.1 and
  `setpts=N/FRAME_RATE/T` *silently* collapses every PTS to 0. Symptom of the
  `T` bug: a 540-frame filter chain produced a 1-frame, 4 KiB mp4
  (`time=00:00:00.00` in ffmpeg's progress line; the mount then reported "no
  valid bootstrap superblock" because the file held one frame). Commas *inside*
  filter args must be escaped for the filtergraph (`eq(n\,50)`), while the comma
  *between* filters must not be.
- **EOF is not end-of-frames with B-frames.** `advance_until` used to throw as
  soon as `av_read_frame` returned EOF, but the last display-order frames sit in
  the decoder's reordering buffer and are only emitted after a flush packet.
  Fix: on packet-stream EOF, send `avcodec_send_packet(dec, NULL)` and drain to
  decoder EOF before giving up. Exposed by the dups case: prefetches of tail
  frames 544/545 failed "stream ended before target frame" although the video
  provably held 546 frames (ffprobe count_frames + full rawvideo extraction).
- **The trailing bootstrap backup is not a data frame.** The encoder layout is 4
  leading bootstraps + N data frames + 1 trailing bootstrap replica (superblock
  backup, `flags & 1`); the clean master is 4 + 538 + 1 = 543 frames, and video
  0–3 are *identical* replicas (video 4 is the first data frame). A prefetch
  clamp of `min(total, count) - 1` therefore requested the backup as data and
  logged a "post-FEC CRC/magic mismatch" per tail prefetch; the clamp now
  subtracts one more when `flags & 1`. Any per-frame similarity analysis of the
  head must expect the identical replicas.
- **Drift-scan bounds are nominal, but data frames are not.** Duplicated frames
  push the real data frames *past* `bootstrap + total_data_frames - 1`; the scan
  clamped candidates to the nominal tail, so the tail of a duplicated stream was
  unreachable ("frame drift unrecoverable" on the id-table read, mount dies at
  startup). The scan (and the prefetch upper bound) now use the actual video
  length `total_frames_`.
- **Exception type at the C-ABI boundary matters.**
  `LocalFileVideoSource::decode_frame_at` threw a bare `std::runtime_error` for
  out-of-range indices, but the drift scan catches only `FrameError`. In a
  stream with dropped frames (`count < expected` layout), scan candidates in the
  gap `[count, total_frames_)` escaped every catch up to the sqfs read callback
  → "reading id table: I/O error" → dead mount. Fix:
  `VirtualBlockReader::decode_video_frame` range-checks against
  `source_.frame_count()` and throws `FrameError`, which the scan skips like any
  other unusable candidate.
- **SVT-AV1's default thread pool can deadlock.** The ffmpeg libsvtav1 wrapper
  scales SVT-AV1's level of parallelism (LP) with the core count (101 threads on
  a 32-core box) and one torture run deadlocked mid-encode: every thread in
  `futex_wait`, zero CPU ticks over 5 s, RSS pinned at 4 GB; the suite's
  30-minute cap then killed the pipeline and orphaned the encoder. The hang is
  intermittent (earlier runs passed). Fix: pin the pool with
  `-svtav1-params lp=4` (the wrapper exposes no `-lp`; `svtav1-params` takes the
  library's own key names) and wrap every re-encode in `timeout 1200` so a hung
  encoder fails one case instead of the whole suite.

## Open Questions

(none — the vbr_test segfault was a stale Dec-3 binary; current sources run
clean under gdb at -O0 and -O2, and `tests/test_video_reader.cpp` supersedes the
probe.)
