# Frequently Asked Questions

## Does the encoder create a temporary SquashFS image or stream directly?

When given a directory, `vhsfs-encode` builds a temporary SquashFS 4.0 image in
`/var/tmp` via `build_squashfs_fd()` (`src/common/squashfs_build.cpp`) rather
than holding the full image in memory.

A temporary image is required for two reasons:

- `libsquashfs` writes data blocks and metadata first, then rewrites the
  superblock at offset 0 at the end.
- The leading bootstrap frames written at the start of the video embed the final
  `squashfs_size` and `total_data_frames`.

Once built (or when given an existing `.sqfs` file), `encode()`
(`src/encoder/main_encode.cpp`) reads only one frame payload at a time via
`pread()` and writes the rendered frames directly into the output video via
`VideoSink::write_rgb_frame()`. The temporary file in `/var/tmp` is unlinked
immediately after opening, so the OS reclaims its space on exit or crash.

## Does the decoder create a temporary SquashFS image or seek the video?

No temporary SquashFS file is created, and no full in-memory SquashFS image is
generated during normal operation (the only exception is a debug path in
`src/decoder/main_mount.cpp` when the `VHSFS_DUMP_IMAGE` environment variable is
set).

Instead, `vhsfs-mount` randomly seeks the video file on demand:

- `VirtualBlockReader` (`src/decoder/block_reader.cpp`) implements a virtual
  read-only `sqfs_file_t` (`read_at` / `get_size`) consumed by `libsquashfs` and
  the FUSE layer (`src/decoder/squashfs_fuse.cpp`).
- Byte-range reads are mapped to video frame indices and fetched via
  `IVideoSource::decode_frame_at()`.
- For local files, `LocalFileVideoSource` (`src/decoder/video_source.cpp`)
  performs cursor-aware GOP seeking (`av_seek_frame` with
  `AVSEEK_FLAG_BACKWARD`), backed by a pool of decoder cursors
  (`VideoCursorPool`), an LRU payload cache, and optional forward prefetching.
