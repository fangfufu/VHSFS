# VHSFS — Video-Hosted Storage

VHSFS packs a directory into a SquashFS image, encodes that image into
solid-colour video frames protected by Reed–Solomon FEC, and mounts the
resulting video file as a read-only FUSE filesystem.

The point: a video file is an excellent storage medium on hostile third parties
(video hosts, streaming CDNs, "watch this video" archives). It survives platform
transcoding — re-encoding, rescaling, colour-matrix shifts, even duplicated or
dropped frames — and the original files come out byte-exact on the other end.

```
directory ──vhsfs-encode──▶ VHSFS video (.mp4) ──vhsfs-mount──▶ read-only FS
              │                                                        │
              └── optional: upload to any video host ──────────────────┘
                                  (host re-encodes freely)
```

## Building

Requirements (Debian/Ubuntu package names in parentheses):

- CMake ≥ 3.16, g++ with C++20 (`build-essential`, `cmake`)
- FFmpeg development libraries ≥ 7.x
  (`libavformat-dev libavcodec-dev libswscale-dev libavutil-dev`), plus the
  `ffmpeg` CLI for the tests
- libsquashfs-tools-ng reader (`libsquashfs-dev`, pkg-config `libsquashfs1`)
- libfuse3 (`libfuse3-dev`, pkg-config `fuse3`)
- zlib (`zlib1g-dev`)
- for the e2e suite only: `python3`, `fusermount3`

```sh
cmake -B build
cmake --build build -j
ctest --test-dir build            # fast unit + in-process round trip
```

The e2e torture suite is labelled and slow (multiple 1080p re-encodes through
ffmpeg, several minutes); run it explicitly:

```sh
ctest --test-dir build -R e2e --output-on-failure
# or directly:
bash tests/test_e2e_transcode.sh build
```

## Usage

### Encoding

```sh
build/vhsfs-encode <input-dir-or-sqfs> <output-video.mp4> [options]
```

- `<input-dir>` is walked and packed into an in-memory SquashFS 4.0 image (hard
  links deduplicated, symlinks/fifos preserved); `<input>.sqfs` (or any `hsqs`
  file) is used as-is.
- `--verify` decodes the written video back out and byte-compares it against the
  source image before the command exits.

Convenience presets (applied first; explicit flags still win):

| preset    | profile  | RS parity | notes                                |
| --------- | -------- | --------- | ------------------------------------ |
| `youtube` | `rgb111` | 32        | survives hostile platform re-encodes |
| `local`   | `rgb332` | 8         | max density for direct file transfer |

```sh
# default (== --preset-profile youtube): 4K60, rgb111, ecc 32, crf 18
build/vhsfs-encode ./mydir archive.mp4 --verify

# high-density local file
build/vhsfs-encode ./mydir archive.mp4 --preset-profile local --verify
```

Other options: `-W/-H` (video size), `-r` (fps), `-b` (cell size, px), `-p`
(profile `bw1|grey2|rgb111|rgb222|rgb332`), `-e` (RS parity bytes, even 0..128),
`-c/--preset/--crf/--gop` (codec knobs), `--sqfs-comp` (`zstd|xz|lz4|gzip`),
`-j` (threads).

### Mounting

```sh
build/vhsfs-mount <video-file-or-URL> <mountpoint> [options]
fusermount3 -u <mountpoint>
```

- The stream is auto-detected from the bootstrap superblock: resolution, cell
  size, profile and ECC all come from the video, no flags needed.
- `-f` foreground, `-d` diagnostics, `--cache-size <MiB>` (decoded-frame LRU),
  `--decoders <n>` (concurrent decode cursors), `--prefetch <n>`.
- http(s) URLs are accepted and streamed by libavformat without a full download
  (seekable HTTP only; see Limitations).

The mount is read-only. Reads that hit data the video no longer contains (e.g. a
frame a platform dropped) fail with a clean `EIO` rather than returning garbage.

## Example

- [Example VHSFS video on YouTube](https://www.youtube.com/watch?v=WO1qGfI-k1A)

### 1 MiB Incompressible Benchmark

Encoding a 1 MiB (`1,048,576` bytes) incompressible file from `/dev/urandom`
with the default settings (`3840x2160` @ 60 fps, `libx264` `medium`, CRF 18, GOP
60, 8×8 cells, `rgb111`, RS parity `32`) produces:

- **SquashFS image**: `1,052,672` bytes (+0.39% container overhead)
- **Video stream**: 30 frames (5 bootstrap, 25 data at 42,465 B/frame; 0.50 s)
- **Output MP4**: `6,844,250` bytes (~6.53 MiB) — **6.53×** expansion over the
  raw input (**6.50×** over the SquashFS image)
- **Verification**: `verify: OK`, 0 RS-corrected bytes

### Maximum Capacity (256 GB / 12 Hours)

For a video host capped at **256 GB** or **12 hours** (whichever comes first)
using default settings:

- **Incompressible data (hits 256 GB first)**: at ~6.53× expansion (109.5 Mbps /
  ~13.69 MB/s), the 256 GB limit is reached in ~5.2 hours, capping raw input at
  **~39.2 GB** (~36.5 GiB), or **~39.2 GiB** (~42.1 GB) if the host uses binary
  256 GiB.
- **12-hour duration ceiling**: 12 hours at 60 fps is `2,592,000` frames
  (`2,591,995` data frames after 5 bootstrap frames). At 42,465 B/frame, the
  stream holds at most **110.07 GB** (**102.51 GiB**) of SquashFS image,
  reachable only if the MP4 bitrate is lowered (e.g. higher CRF) or a denser
  profile is used.

## How it works (brief)

- **Bootstrap** (frames 0..3 + one trailing backup): a 32×18 black/white grid
  carrying a 32-byte superblock (magic, geometry, profile, squashfs size, frame
  counts) with an RS(64,32) check.
- **Data frames**: each frame renders one contiguous chunk of the image as
  `gw×gh` solid colour cells. A 20-byte header (magic, chunk length, byte
  offset, CRC) is embedded in-frame, so every frame is *self-describing* — the
  decoder can re-anchor after drift.
- **FEC**: chunks are RS-coded (GF(2^8), poly `0x11d`) column-interleaved across
  cells; the default 32 parity bytes correct up to 16 bad bytes per codeword,
  absorbing real-world decode noise.
- **Calibration**: each frame carries the 8 fixed calibration colours; the
  decoder measures them and self-compensates for any matrix/range/level shift a
  host applied (BT.709 full-range is the encode target).
- **Drift**: if a host duplicates frames, the stream is still byte-exact; if it
  drops data frames, those chunks are unrecoverable and reads in that region
  return `EIO` — loudly, not silently.
- **FUSE**: a `VirtualBlockReader` implements the libsquashfs `sqfs_file_t` byte
  interface over demodulated frames (LRU cache, single-flight decode coalescing,
  opportunistic prefetch), and libsquashfs runs unmodified on top of it.

## Tests

- `test_modulation`, `test_rs_interleave`, `test_frame_codec` — unit tests for
  the frame codec and RS FEC.
- `test_video_reader` — in-process round trip: fixture tree → SquashFS → real
  mp4 → decoder stack (seeks, bootstrap, data frames, random access),
  byte-compared against the image.
- `tests/test_e2e_transcode.sh` (ctest label `e2e`) — the M4 torture suite:
  clean master, then hostile re-encodes (x264 crf 26 + long GOP, 720p scale,
  BT.601 matrix/range shift, VP9, SVT-AV1, duplicated frames) must mount and
  `diff -r` clean; a dropped-frame variant must degrade gracefully (metadata
  intact, `EIO` only in the lost region, daemon alive). It also prints
  benchmarks (startup, cold/sequential read, peak RSS).

## Layout

```
include/vhsfs/   public headers (format, reed_solomon, modulation,
                 frame_codec, squashfs_build)
src/common/      libvhsfs_core: format, RS, modulation, frame codec,
                 in-memory SquashFS builder
src/encoder/     vhsfs-encode (worker pool + VideoSink mp4 muxer)
src/decoder/     vhsfs-mount (cursor pool, VirtualBlockReader, FUSE)
tests/           unit tests, in-process round trip, e2e torture suite
Planning/        PLANNING.md (spec), IMPL.md (progress log)
```

## Limitations

- Read-only.
- The video must stay seekable (mp4/webm/mkv with a proper index). Progressive
  HTTP with byte-range support works; non-seekable streams (raw HLS segments
  without a combined playlist) do not.
- Dropped data frames are unrecoverable by design: their bytes are gone from the
  video, and VHSFS will not invent bytes.
- One global lock in the FUSE layer: single-writer by design, adequate for the
  workload; concurrent reads are coalesced and cached.

## License

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program. If not, see <https://www.gnu.org/licenses/>.
