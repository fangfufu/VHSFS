# Frequently Asked Questions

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
