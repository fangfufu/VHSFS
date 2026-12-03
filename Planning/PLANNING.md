# VHSFS — Video-Hosted Storage FileSystem

## 1. Introduction & Project Goals

**VHSFS** is a userspace FUSE filesystem and toolchain that stores arbitrary
directories and files inside standard video files, allowing a video to be
mounted directly as a read-only POSIX filesystem with on-the-fly frame decoding.

### Deliverables

1. **`vhsfs-encode` (Encoder)**: Takes a source directory (or pre-built SquashFS
   image), packs it into a SquashFS archive, encodes the archive bytes into
   macroblock-aligned solid-colour regions with forward error correction (FEC)
   and checksums, and outputs a constant-framerate video file (e.g. MP4).
1. **`vhsfs-mount` (Decoder / FUSE Daemon)**: Takes a video source and a
   mountpoint, bootstraps stream parameters from the video header frame, and
   mounts the embedded SquashFS filesystem directly in userspace via
   FUSE—decoding, error-correcting, and caching only the video frames required
   by live file reads.

### Target Threat & Compression Model

VHSFS is designed to survive **both**:

- **Hostile third-party video hosting transcoding** (e.g. YouTube, Vimeo,
  Bilibili), where uploaded videos undergo lossy re-compression (H.264 / VP9 /
  AV1 at CRF 20–28), `YUV 4:2:0` chroma subsampling, colour range/matrix
  remapping (`BT.601` vs `BT.709`, limited `16..235` vs full `0..255`),
  non-linear gamma transfer curves, in-loop deblocking filters, potential
  resolution downscaling, and arbitrary GOP/keyframe intervals.
- **Controlled local / self-hosted video storage**, where higher-density colour
  profiles (such as 8-bit `RGB332`) can be selected for greater storage
  throughput.

### Technology Stack

- **Language & Build**: C++20 with CMake
- **Video Container & Codec I/O**: FFmpeg C libraries (`libavformat`,
  `libavcodec`, `libswscale`, `libavutil`)
- **Filesystem & SquashFS**: `libfuse3` + `libsquashfs` (`squashfs-tools-ng`,
  providing both SquashFS image generation and an in-memory `sqfs_file_t`
  random-access reader vtable without requiring root or loopback mounts)
- **Error Correction & Integrity**: Reed-Solomon over $`\text{GF}(2^8)`$
  (`libfec` or self-contained `RS(255, k)` codec) + IEEE CRC32 (`zlib` /
  hardware-accelerated CRC)
- **Licence**: GNU GPLv3

______________________________________________________________________

## 2. System Architecture Overview

```mermaid
flowchart LR
    subgraph Encoder ["vhsfs-encode"]
        DIR["Input Directory"] --> SQFS_W["libsquashfs Writer"]
        SQFS_W --> PKT["Chunker + Zero-Pad + CRC32 + RS(n,k) + Interleaver"]
        PKT --> MOD["Solid-Cell Modulator & Calibration Strip"]
        MOD --> LAVC_E["libavcodec / libavformat CFR Muxer"]
        LAVC_E --> MP4["Output Video (.mp4)"]
    end

    subgraph Decoder ["vhsfs-mount"]
        MP4_IN["Video Source (Local File / Future HTTP)"] --> VSRC["IVideoSource (libavformat + Cursor Pool)"]
        VSRC --> DEMOD["Inner-Core Sampler + Dynamic Calibration"]
        DEMOD --> ECC["De-interleaver + RS Repair + CRC32 Check"]
        ECC --> CACHE["Thread-Safe LRU Payload Cache"]
        CACHE --> VBLK["VirtualBlockReader :: pread(offset, len)"]
        VBLK --> SQFS_R["libsquashfs (Custom sqfs_file_t)"]
        SQFS_R --> FUSE["libfuse3 Mountpoint"]
    end
```

Both executables link against a shared internal static library (`libvhsfs_core`)
implementing frame geometry, symbol modulation/demodulation, per-frame colour
calibration, Reed-Solomon interleaving, and header serialisation.

______________________________________________________________________

## 3. Converting Arbitrary Data into Video Frames

### 3.1 Macroblock-Aligned Solid Cells & Exact Margin Padding

Lossy video codecs operate on $`8 \times 8`$ and $`16 \times 16`$ pixel
transform/macroblock boundaries. Storing data in pixel-aligned square regions of
size $`B \times B`$ (default $B = 16$) minimises inter-symbol interference and
compression artefacts.

- **Exact Integer Grid Calculation**: Given frame dimensions $`W \times H`$ and
  cell size $B$:

  ```math
  G_w = \lfloor W / B \rfloor, \quad G_h = \lfloor H / B \rfloor
  ```

- **Crisp Solid-Cell Rendering (No Interpolation Blur)**: Each logical cell
  $`(c, r)`$ for $`c \in [0, G_w - 1], r \in [0, G_h - 1]`$ occupies exact pixel
  coordinates $`[cB, (c+1)B) \times [rB, (r+1)B)`$ and is filled with a single
  uniform $`(R, G, B)`$ colour (equivalent to nearest-neighbour point upscaling
  with zero bilinear or bicubic filtering across cell boundaries).

- **Margin Padding Without Stretching**: When $W$ or $H$ is not an exact
  multiple of $B$—for instance, at $`1920 \times 1080`$ with $B = 16$, where
  $1920 / 16 = 120$ but $1080 / 16 = 67.5$ ($`67 \times 16 = 1072`$)—stretching
  a $`120 \times 67`$ grid to $1080$ pixels would misalign every row from codec
  macroblock boundaries. Instead, VHSFS renders the $`G_w \times G_h`$ grid at
  exact $1:1$ pixel scale starting at `(0, 0)` and fills any remaining right
  margin ($`W - G_w B`$) and bottom margin ($`H - G_h B`$, e.g. an 8-pixel
  bottom strip at 1080p) with solid black `(0, 0, 0)`.

  - Note: $`1280 \times 720`$ ($`80 \times 45`$) and $`3840 \times 2160`$
    ($`240 \times 135`$) divide evenly by $B = 16$ with zero margin.

- **Resolution-Agnostic Decode Coordinates**: Because the Bootstrap Frame
  records the original `encode_width`, `encode_height`, and `cell_size`, if a
  video host downscales an uploaded video (e.g.
  $`1920 \times 1080 \rightarrow 1280 \times 720`$), the decoder computes the
  active grid region fraction
  $`(G_w B / W_{\text{enc}}, G_h B / H_{\text{enc}})`$ and maps each logical
  cell $`(c, r)`$ proportionally onto the decoded frame dimensions:

  ```math
  x_0 = \frac{c \cdot B \cdot W_{\text{dec}}}{W_{\text{enc}}}, \quad
  x_1 = \frac{(c + 1) \cdot B \cdot W_{\text{dec}}}{W_{\text{enc}}}, \quad
  y_0 = \frac{r \cdot B \cdot H_{\text{dec}}}{H_{\text{enc}}}, \quad
  y_1 = \frac{(r + 1) \cdot B \cdot H_{\text{dec}}}{H_{\text{enc}}}
  ```

### 3.2 Guard-Band (Inner-Core) Subsampling on Decode

Codec in-loop deblocking filters, `YUV 4:2:0` chroma bleeding, and DCT ringing
corrupt the outer 2–4 pixels along cell edges, making single-pixel
nearest-neighbour point sampling fragile under heavy compression.

On decode, for each cell spanning $`[x_0, x_1) \times [y_0, y_1)`$, the
demodulator discards a 25% outer guard band on all four sides and computes the
arithmetic mean $(R, G, B)$ across only the **central 50% $`\times`$ 50% core**
(e.g. the inner $`8 \times 8`$ pixels
`[x0 + 4 .. x0 + 11] x [y0 + 4 .. y0 + 11]` of a $`16 \times 16`$ cell, falling
back to at least the centre $`2 \times 2`$ pixels on heavily downscaled
streams).

### 3.3 Per-Frame Dynamic Colour Calibration & Slicing

Video platforms frequently remap full-range `[0, 255]` to limited TV range
`[16, 235]`, alter colour matrices (`BT.601` vs `BT.709`), or apply slight
contrast curves.

Every data frame reserves its **first 8 cells** (`row 0, cols 0..7`) as a fixed
**Calibration Reference Strip**:

- $`C_0 = (0, 0, 0)`$ — Pure Black
- $`C_1 = (255, 255, 255)`$ — Pure White
- $`C_2 = (255, 0, 0)`$ — Pure Red
- $`C_3 = (0, 255, 0)`$ — Pure Green
- $`C_4 = (0, 0, 255)`$ — Pure Blue
- $`C_5 = (85, 85, 85)`$ — $1/3$ Grey
- $`C_6 = (170, 170, 170)`$ — $2/3$ Grey
- $`C_7 = (128, 128, 128)`$ — Mid Grey

Before demodulating data cells, the decoder samples $`C_0 \dots C_7`$:

- **Luma Profiles (`BW1`, `GREY2`)**: Convert RGB to `BT.709` Luma
  $`Y = 0.2126 R + 0.7152 G + 0.0722 B`$.
  - `BW1` decision threshold: $`T = \frac{1}{2}(Y(C_0) + Y(C_1))`$.
  - `GREY2` 4-level centroids: $`\mu_0 = Y(C_0)`$, $`\mu_1 = Y(C_5)`$,
    $`\mu_2 = Y(C_6)`$, $`\mu_3 = Y(C_1)`$, with decision thresholds halfway
    between adjacent centroids $`T_k = \frac{1}{2}(\mu_k + \mu_{k+1})`$ for
    $`k \in \{0, 1, 2\}`$, automatically compensating for non-linear gamma
    transfer curves.
- **RGB Profiles (`RGB111`, `RGB222`, `RGB332`)**:
  - For each channel $`ch \in \{R, G, B\}`$, measure the black floor
    $`L_{ch} = C_0[ch]`$ and saturated ceiling
    $`H_{ch} = \frac{1}{2}(C_1[ch] + C_{\text{primary}(ch)}[ch])`$.
  - For `RGB111` (binary per channel), slice each channel at
    $`\frac{1}{2}(L_{ch} + H_{ch})`$.
  - For multi-level channels (`RGB222` 4-level and `RGB332` 8-level R/G, 4-level
    B), normalise $`v_{ch}`$ via piecewise-linear interpolation across the
    measured grey/endpoint references $`(C_0, C_5, C_6, C_1)`$ onto
    $`\hat{v}_{ch} \in [0, 1]`$, then quantise to $`K \in \{4, 8\}`$ levels via
    $`\lfloor \hat{v}_{ch} \cdot (K - 1) + 0.5 \rfloor`$.

### 3.4 Configurable Colour / Symbol Profiles & Bit Packing

All profiles pack bits **MSB-first** (most significant bit first) in row-major
cell order starting immediately after the 8 calibration cells (`row 0, col 8`).

Let $`N_{\text{cells}} = G_w \cdot G_h - 8`$ be the available data cells per
frame:

1. **`BW1` (ID `0` — 1 bit/cell, 8 cells = 1 byte)**:
   - Cell $`i \in [0..7]`$ encodes bit $(7 - i)$ of the byte: `0 -> (0, 0, 0)`,
     `1 -> (255, 255, 255)`.
1. **`GREY2` (ID `1` — 2 bits/cell, 4 cells = 1 byte)**:
   - Cell $`i \in [0..3]`$ encodes 2-bit dibit `(byte >> (6 - 2*i)) & 0x03`,
     mapped via `{0, 85, 170, 255}` equally onto $(R, G, B)$.
1. **`RGB111` (ID `2` — 3 bits/cell, 8 cells = 3 bytes)**:
   - Every 3 consecutive bytes form a 24-bit big-endian integer
     `(b0 << 16) | (b1 << 8) | b2`, split into eight 3-bit symbols
     $`s_i = (\text{word24} \gg (21 - 3i)) \ \& \ \text{0x07}`$ for
     $`i \in [0..7]`$.
   - Symbol bits `[2, 1, 0]` map to `(R, G, B)` with `0 -> 0`, `1 -> 255`.
1. **`RGB222` (ID `3` — 6 bits/cell, 4 cells = 3 bytes)**:
   - Every 3 consecutive bytes form a 24-bit big-endian integer split into four
     6-bit symbols $`s_i = (\text{word24} \gg (18 - 6i)) \ \& \ \text{0x3F}`$
     for $`i \in [0..3]`$.
   - Bits `[5:4]` = `R`, `[3:2]` = `G`, `[1:0]` = `B`, each mapped via
     `{0, 85, 170, 255}`.
1. **`RGB332` (ID `4` — 8 bits/cell, 1 cell = 1 byte)**:
   - Classic 8-bit `rgb8` truecolour byte per cell:
     - Bits `[7:5]` (3 bits, $`r \in [0..7]`$) $`\rightarrow`$
       `R = round(r * 255 / 7)` (`{0, 36, 73, 109, 146, 182, 219, 255}`)
     - Bits `[4:2]` (3 bits, $`g \in [0..7]`$) $`\rightarrow`$
       `G = round(g * 255 / 7)` (`{0, 36, 73, 109, 146, 182, 219, 255}`)
     - Bits `[1:0]` (2 bits, $`b \in [0..3]`$) $`\rightarrow`$ `B = b * 85`
       (`{0, 85, 170, 255}`)

For any resolution and cell size, raw byte capacity per frame is
$`C_{\text{raw}} = \lfloor N_{\text{cells}} / G_{\text{cells}} \rfloor \times G_{\text{bytes}}`$,
where $`(G_{\text{cells}}, G_{\text{bytes}})`$ is `(8, 1)` for `BW1`, `(4, 1)`
for `GREY2`, `(8, 3)` for `RGB111`, `(4, 3)` for `RGB222`, and `(1, 1)` for
`RGB332`. Any leftover trailing cells ($`< G_{\text{cells}}`$) at the end of the
final row are rendered black `(0, 0, 0)` and ignored.

*(At $`1920 \times 1080`$, $B = 16$,
$`N_{\text{cells}} = 120 \times 67 - 8 = 8,032`$, which is divisible by
8—leaving zero unused cells across all five profiles.)*

|  ID | Profile  | Bits / Cell | Channel Mapping                                | Raw Bytes / Frame (1080p, $B=16$) | Net Payload / Frame (`RS` $2t=32$) |     Net Throughput @ 1080p60 | Recommended Use Case                             |
| --: | -------- | :---------: | ---------------------------------------------- | --------------------------------: | ---------------------------------: | ---------------------------: | ------------------------------------------------ |
| `0` | `BW1`    |      1      | 2-level Luma `{0, 255}`                        |                           1,004 B |                              856 B |   ~50.2 KiB/s (~3.0 MiB/min) | Extreme compression / low-res transcodes         |
| `1` | `GREY2`  |      2      | 4-level Luma `{0, 85, 170, 255}`               |                           2,008 B |                            1,732 B |  ~101.5 KiB/s (~6.0 MiB/min) | Harsh hosts; immune to `4:2:0` chroma loss       |
| `2` | `RGB111` |      3      | 1-bit R, 1-bit G, 1-bit B (`{0,255}^3`)        |                           3,012 B |                            2,608 B |  ~152.8 KiB/s (~9.0 MiB/min) | **Default** — best density/resilience on YouTube |
| `3` | `RGB222` |      6      | 2-bit R, 2-bit G, 2-bit B (`{0,85,170,255}^3`) |                           6,024 B |                            5,236 B | ~306.8 KiB/s (~18.0 MiB/min) | High-bitrate hosts (Vimeo / 4K uploads)          |
| `4` | `RGB332` |      8      | 3-bit R, 3-bit G, 2-bit B (`rgb8`)             |                           8,032 B |                            6,988 B | ~409.5 KiB/s (~24.0 MiB/min) | Local / self-hosted MP4 (`CRF <= 18`)            |

*(At $`3840 \times 2160`$ 4K60 with $B=16$,
$`N_{\text{cells}} = 240 \times 135 - 8 = 32,392`$ data cells, scaling net
throughput by **~$`4.06\times`$**: ~621 KiB/s for `RGB111` and ~1.62 MiB/s for
`RGB332`.)*

______________________________________________________________________

## 4. Video Stream & Frame Format Specification

### 4.1 Bootstrap Superblock Frame (Frame 0)

Because resolution, cell size, colour profile, and ECC level are configurable,
`vhsfs-mount` auto-detects all stream parameters from the video header frame
without requiring matching CLI flags.

- **Fixed Canonical Grid**: Bootstrap frames always divide the full video frame
  $`(W \times H)`$ into a **$32 \\times 18$ proportional grid** in 1-bit
  **`BW1`** mode ($576$ cells total; at 1080p each cell is $`60 \times 60`$
  pixels, and even at 360p each cell is $`20 \times 20`$ pixels):
  - **Row 0 (32 cells — Top Sync & Calibration Bar, `0xE3 0xAA 0xAA 0xA7`
    MSB-first)**:
    - `cols 0..3`: `[1, 1, 1, 0]` (top-left registration marker)
    - `cols 4..5`: `[0, 0]` (2-cell wide pure Black reference)
    - `cols 6..7`: `[1, 1]` (2-cell wide pure White reference)
    - `cols 8..27`: `[1, 0, 1, 0, ...]` (20-cell alternating horizontal clock
      bar)
    - `cols 28..31`: `[0, 1, 1, 1]` (top-right registration marker)
  - **Rows 1–16 ($`16 \times 32 = 512`$ cells = 64 bytes)**: **32-byte
    `SuperblockHeader`** followed by **32 bytes of shortened Reed-Solomon
    `RS(64, 32)` parity** (corrects up to 16 arbitrary corrupted bytes = 25% of
    the entire block).
  - **Row 17 (32 cells — Bottom Sync & Calibration Bar, `0x1C 0x55 0x55 0x58`
    MSB-first)**:
    - Exact bitwise inverse of Row 0, confirming vertical framing and
      orientation. A candidate frame is recognised as a Bootstrap Frame when the
      combined 64-bit sync pattern of Row 0 + Row 17 matches within a Hamming
      distance $`\le 6`$.
- **Redundancy Against Frame Drops**: The Bootstrap Frame is emitted
  $`R_{\text{boot}}`$ times consecutively at the start of the video (default
  $`R_{\text{boot}} = 4`$ frames) and optionally once at the end of the stream
  (`flags & 0x01`) so first/last-frame transcoding glitches never render an
  archive unmountable.

#### `SuperblockHeader` Binary Layout (32 Bytes, Little-Endian, Packed)

| Offset | Size | Field               | Description                                                                       |
| -----: | ---: | ------------------- | --------------------------------------------------------------------------------- |
|    `0` |    5 | `magic[5]`          | ASCII `"VHSFS"` (`0x56 0x48 0x53 0x46 0x53`)                                      |
|    `5` |    1 | `version`           | Format version (`0x01`)                                                           |
|    `6` |    1 | `flags`             | Bit 0: trailing backup superblock frame appended at EOF; Bits 1–7: reserved (`0`) |
|    `7` |    1 | `cell_size`         | Pixel width/height $B$ of each cell in data frames (default `16`)                 |
|    `8` |    2 | `encode_width`      | Original encoded canvas width in pixels (e.g. `1920`)                             |
|   `10` |    2 | `encode_height`     | Original encoded canvas height in pixels (e.g. `1080`)                            |
|   `12` |    1 | `colour_profile`    | Modulation profile ID (`0`=`BW1` .. `4`=`RGB332`)                                 |
|   `13` |    1 | `rs_parity_bytes`   | Reed-Solomon parity bytes $2t$ per codeword, even `0..128` (default `32`)         |
|   `14` |    2 | `bootstrap_frames`  | Count of leading bootstrap frames $`R_{\text{boot}}`$ before Data Frame 0         |
|   `16` |    8 | `squashfs_size`     | Exact byte length of the embedded SquashFS image                                  |
|   `24` |    4 | `total_data_frames` | Total count of data frames in the stream                                          |
|   `28` |    4 | `header_crc32`      | IEEE CRC32 of bytes `0..27`                                                       |

### 4.2 Data Frame Layout, Zero-Padding & Balanced Interleaved FEC

1. **Reed-Solomon Field & Balanced Codeword Partitioning**:

   - Galois field: $`\text{GF}(2^8)`$ with primitive polynomial
     $`p(x) = x^8 + x^4 + x^3 + x^2 + 1`$ (`0x11d`), primitive element
     $`\alpha = 2`$, first consecutive root $`\text{FCR} = 1`$.
   - Given $`C_{\text{raw}}`$ raw bytes per frame and parity length
     $`P = 2t = \text{rs\_parity\_bytes}`$ (when $P > 0$):
     - Codeword count: $`M = \lceil C_{\text{raw}} / 255 \rceil`$.
     - Rather than leaving a short final block with weaker relative error
       tolerance, $`C_{\text{raw}}`$ is split **evenly** across all $M$
       codewords: let $`n_{\text{base}} = \lfloor C_{\text{raw}} / M \rfloor`$
       and $`r = C_{\text{raw}} \bmod M`$; blocks $`0 \dots r-1`$ have shortened
       length $`n_i = n_{\text{base}} + 1`$, and blocks $`r \dots M-1`$ have
       length $`n_i = n_{\text{base}}`$.
     - Each block $i$ encodes $`k_i = n_i - P`$ data bytes and $P$ parity bytes
       (correcting up to $t = P / 2$ byte errors per block).
     - Total data capacity per frame is
       $`K_{\text{total}} = C_{\text{raw}} - M \cdot P`$, giving
       `max_payload_per_frame = K_total - 20`. (When $P = 0$, ECC is disabled
       and $`K_{\text{total}} = C_{\text{raw}}`$.)

1. **Logical Frame Payload (`DataFrameHeader` + Zero-Padded SquashFS Slice)**:

   - The $`K_{\text{total}}`$-byte logical buffer across the $M$ blocks consists
     of a **20-byte `DataFrameHeader`** followed by `max_payload_per_frame`
     bytes of SquashFS data.
   - **Final-Frame Zero-Padding**: If the remaining SquashFS tail is shorter
     than `max_payload_per_frame` (`data_length < max_payload_per_frame`), the
     unused trailing payload bytes are padded with `0x00` to form a complete
     video frame. On decode, only the first `data_length` bytes are exposed to
     the SquashFS reader.
   - Placing `DataFrameHeader` inside the RS-protected buffer ensures range
     metadata and the CRC field itself are repaired by FEC prior to validation.

#### `DataFrameHeader` Binary Layout (20 Bytes, Little-Endian, Packed)

| Offset | Size | Field         | Description                                                                                                        |
| -----: | ---: | ------------- | ------------------------------------------------------------------------------------------------------------------ |
|    `0` |    1 | `frame_magic` | `0xD4` (identifies a valid data frame)                                                                             |
|    `1` |    1 | `flags`       | Bit 0: final data frame (`EOF`); Bits 1–7: reserved (`0`)                                                          |
|    `2` |    2 | `reserved`    | Reserved (`0`, maintains natural 4/8-byte alignment)                                                               |
|    `4` |    4 | `data_length` | Valid SquashFS bytes carried in this frame (`0 .. max_payload_per_frame`)                                          |
|    `8` |    8 | `data_offset` | Starting byte offset within the SquashFS image                                                                     |
|   `16` |    4 | `frame_crc32` | IEEE CRC32 over bytes `0..15` followed by the `data_length` valid SquashFS payload bytes (post-RS integrity check) |

3. **Spatial Byte Interleaving**: Video compression errors occur in spatial
   clusters. Before modulating the $M$ encoded codewords (`cw[0 .. M-1]`) onto
   cells, bytes are interleaved column-by-column:

   ```math
   \text{for } j = 0 \dots n_0 - 1: \quad
   \text{for } i = 0 \dots M - 1: \quad
   \text{if } j < n_i \text{ emit } \text{cw}[i][j]
   ```

   Adjacent bytes belonging to the same RS codeword are thus separated by $M$
   bytes on screen, spreading localised compression artefacts evenly across all
   $M$ codewords.

______________________________________________________________________

## 5. The Encoder (`vhsfs-encode`)

### 5.1 CLI Interface

```text
vhsfs-encode <input-dir-or-sqfs> <output-video> [options]

Options:
  -W, --width <px>          Video width (default: 1920)
  -H, --height <px>         Video height (default: 1080)
  -r, --fps <num>           Constant framerate in Hz (default: 60)
  -b, --block-size <px>     Pixel size per cell (default: 16)
  -p, --profile <name>      bw1 | grey2 | rgb111 | rgb222 | rgb332 (default: rgb111)
  -e, --ecc-bytes <even>    RS parity bytes per codeword, 0..128 (default: 32)
  -c, --codec <name>        FFmpeg video codec (default: libx264)
      --preset <name>       Codec speed/compression preset (default: superfast)
      --crf <val>           Encoder CRF quality (default: 18)
      --gop <frames>        Keyframe interval (default: 15; 1 for all-intra)
      --sqfs-comp <alg>     SquashFS compressor: zstd | xz | lz4 | gzip (default: zstd)
      --sqfs-block <bytes>  SquashFS block size (default: 65536)
  -j, --threads <num>       Worker threads for frame generation & encoding
      --verify              Decode output video immediately after encoding to verify integrity
```

### 5.2 Encoding Pipeline

1. **SquashFS Generation**:
   - If the input path is a directory, build a SquashFS image using
     `libsquashfs` (`squashfs-tools-ng`). If the input is already a valid
     SquashFS file (verified via `hsqs` magic), wrap it directly.
   - **Block Size Tuning**: Default SquashFS block size is set to `64 KiB` (with
     tail-end fragments enabled) rather than 128 KiB–1 MiB. Smaller SquashFS
     blocks substantially reduce random-read amplification when mounted (reading
     a small file requires decoding ~25 frames instead of ~400 frames at 1080p
     `RGB111`).
1. **Parallel Frame Preparation**:
   - Emit $`R_{\text{boot}}`$ Bootstrap Superblock frames.
   - A bounded worker pool slices the SquashFS image into
     `max_payload_per_frame` chunks (zero-padding the final chunk), computes
     `frame_crc32`, encodes balanced `RS(n_i, k_i)` blocks, interleaves bytes,
     and renders solid $`B \times B`$ cells + the 8-cell calibration strip
     directly into `YUV420P` (using exact `BT.709` coefficients) or `RGB24`
     `AVFrame` buffers in sequential frame order.
   - Optionally emit 1 trailing backup Bootstrap Superblock frame at EOF
     (`SuperblockHeader.flags |= 0x01`).
1. **Constant-Framerate (CFR) Video Muxing (`libavcodec` / `libavformat`)**:
   - Configure strict CFR timing (`time_base = {1, fps}`,
     `framerate = {fps, 1}`, monotonic `pts = 0, 1, 2, ...`) so containers never
     drop or coalesce frames.
   - Encode in `yuv420p` with `preset = superfast` (configurable), `bf = 0` (no
     B-frames, avoiding reorder latency on random seeks), explicit `BT.709`
     colour primaries/transfer/matrix tags (`AVCOL_SPC_BT709`,
     `AVCOL_PRI_BT709`, `AVCOL_TRC_BT709`), short configurable GOP (`--gop 15`
     default; high-entropy SquashFS bytes gain negligible compression from long
     P-frame chains while short GOPs accelerate local random seeking), and MP4
     `+faststart` (`movflags=faststart`) so container index tables sit at the
     front of the file for HTTP range streaming.

______________________________________________________________________

## 6. The Decoder (`vhsfs-mount`)

### 6.1 CLI Interface

```text
vhsfs-mount <video-source> <mountpoint> [options] [-- <fuse-options>]

Options:
      --cache-size <MiB>    Decoded frame payload LRU cache size (default: 128)
      --decoders <num>      Concurrent video decoder contexts/cursors (default: 2)
      --prefetch <frames>   Opportunistic forward frames to cache per seek (default: 8)
  -f, --foreground          Run FUSE daemon in foreground
  -d, --debug               Enable FUSE & frame-decode diagnostics
```

### 6.2 Layered On-The-Fly Decode Architecture

1. **`IVideoSource` Abstraction (Pluggable Media Backend)**

   - Clean C++ interface (`open`, `frame_count`, `dimensions`,
     `decode_frame_at`) decoupling media transport/demuxing from frame
     demodulation.
   - **v1 (`LocalFileVideoSource`)**: Backed by `libavformat` + `libavcodec`,
     mapping logical `frame_idx` to stream timestamps via
     `pts = frame_idx * stream_time_base_ticks_per_frame`.
   - **v2 Ready (`HttpStreamVideoSource`)**: `libavformat` natively supports
     HTTP/HTTPS byte-range requests and custom `AVIOContext` callbacks, enabling
     future mounting of remote MP4/WebM URLs or streaming resolvers without
     changing upper layers.

1. **Cursor-Aware GOP Seeking & Multi-Cursor Pool**

   - Re-encoding by video hosts typically imposes GOP sizes of 60–300 frames.
     Calling `av_seek_frame()` on every consecutive frame read would
     catastrophically re-decode from the preceding keyframe each time.
   - Each decoder instance tracks its current decoded `frame_index` cursor:
     - If `target_frame == cursor + 1` or
       `0 < target_frame - cursor <= forward_threshold`, it decodes forward
       sequentially without seeking.
     - Otherwise, it seeks backward to the nearest keyframe (`av_seek_frame`
       with `AVSEEK_FLAG_BACKWARD`), flushes codec buffers, and advances to
       `target_frame`.
   - **Decoder Cursor Pool (default 2–4 contexts)**: SquashFS frequently
     alternates reads between metadata/inode/fragment tables (near the end of
     the SquashFS archive) and file data blocks (earlier in the archive).
     Maintaining multiple independent `AVFormatContext`/`AVCodecContext` cursors
     (assigned by LRU/nearest-cursor affinity) prevents metadata lookups from
     thrashing an active sequential file-read cursor.

1. **Demodulation, FEC Repair & Frame-Drift Recovery**

   - On mount, `vhsfs-mount` scans frames `0 .. R_boot - 1` (falling back to the
     trailing EOF superblock if all leading frames are damaged), validates
     `SuperblockHeader` via `RS(64, 32)` + `header_crc32`, and derives
     `max_payload_per_frame`.
   - To service a SquashFS read `[offset, offset + size)`:
     - Expected frame index is computed in $O(1)$:
       `frame_idx = bootstrap_frames + offset / max_payload_per_frame`.
     - After inner-core sampling, per-frame calibration, de-interleaving, RS
       repair, and `frame_crc32` verification, `DataFrameHeader.data_offset` is
       compared against the expected chunk offset.
     - **Drift Resilience**: If a third-party platform dropped or duplicated
       frames causing `data_offset` to differ from expected,
       `VirtualBlockReader` uses the self-describing `data_offset` in the
       decoded frame header to step or binary-search to the exact target frame
       (skipping any duplicate frames cleanly) and records sparse
       `(offset -> frame_idx)` anchor corrections.
     - Uncorrectable RS failures or post-RS CRC mismatches are logged with frame
       diagnostics and surfaced to FUSE as `-EIO` rather than returning silent
       corrupt data.

1. **Thread-Safe LRU Cache & Opportunistic GOP Caching**

   - Decoded SquashFS frame payloads (`max_payload_per_frame` bytes each) are
     stored in a thread-safe **LRU Cache** (`--cache-size 128` MiB holds ~50,000
     frames of 1080p `RGB111` data, i.e. ~128 MiB of compressed SquashFS image
     data).
   - Single-flight request coalescing ensures concurrent FUSE threads requesting
     overlapping bytes in the same uncached frame await a single decode
     operation.
   - When advancing from keyframe `K` to `K + N`, up to `--prefetch` frames
     immediately preceding/following the target can be opportunistically
     demodulated and inserted into the LRU cache so sequential reads hit memory
     immediately.

1. **Direct Single-Mount SquashFS + FUSE Frontend**

   - `VirtualBlockReader` implements a custom `sqfs_file_t` (`libsquashfs`)
     whose `read_at(file, offset, buffer, size)` callback slices arbitrary
     SquashFS byte reads into cached/decoded video frame lookups (clamped
     cleanly at `squashfs_size`).
   - `libfuse3` read-only filesystem callbacks (`getattr`, `lookup`, `readdir`,
     `open`, `read`, `readlink`, `statfs`, `listxattr`, `getxattr`) query the
     `libsquashfs` superblock, inode reader, directory reader, and data/fragment
     decompressor directly—presenting the mounted archive at `<mountpoint>` in a
     single unprivileged userspace process.

______________________________________________________________________

## 7. Proposed Repository Layout

```text
VHSFS/
├── CMakeLists.txt
├── LICENSE
├── README.md
├── Planning/
│   └── PLANNING.md
├── include/vhsfs/
│   ├── format.hpp            # SuperblockHeader, DataFrameHeader, constants, CRC32
│   ├── modulation.hpp        # Colour profiles, calibration strip, inner-core sampler
│   ├── reed_solomon.hpp      # GF(2^8) RS(255, k) codec + balanced spatial interleaver
│   ├── frame_codec.hpp       # Bootstrap & Data Frame encode/decode orchestration
│   ├── video_source.hpp      # IVideoSource interface + LocalFileVideoSource + cursor pool
│   ├── video_sink.hpp        # FFmpeg libavformat/libavcodec CFR video encoder wrapper
│   ├── block_reader.hpp      # VirtualBlockReader, LRU payload cache, drift index
│   └── squashfs_fuse.hpp     # libsquashfs sqfs_file_t adapter & libfuse3 callbacks
├── src/
│   ├── common/               # Shared libvhsfs_core implementation
│   ├── encoder/
│   │   └── main_encode.cpp   # vhsfs-encode CLI & SquashFS builder pipeline
│   └── decoder/
│       └── main_mount.cpp    # vhsfs-mount CLI & FUSE daemon entrypoint
└── tests/
    ├── test_modulation.cpp   # Unit tests for all 5 colour profiles + guard bands
    ├── test_rs_interleave.cpp# Balanced RS(n,k) burst & random error recovery tests
    ├── test_frame_codec.cpp  # Bootstrap auto-detection, zero-padding & downscale tests
    └── test_e2e_transcode.sh # Full dir -> MP4 -> hostile ffmpeg re-encode -> FUSE diff
```

______________________________________________________________________

## 8. Implementation Roadmap & Verification Plan

### Milestone 1: Core Frame Codec & Error Correction (`libvhsfs_core`)

- Implement `SuperblockHeader` and `DataFrameHeader` serialisation + IEEE CRC32
  verification.
- Implement Reed-Solomon over $`\text{GF}(2^8)`$ (`RS(255, k)`, balanced
  shortened `RS(n_i, k_i)`, and `RS(64, 32)`) and column-wise spatial byte
  interleaving.
- Implement the 5 MSB-first colour profiles (`BW1`, `GREY2`, `RGB111`, `RGB222`,
  `RGB332`), Row 0/17 Bootstrap sync bars, 8-cell dynamic calibration strip,
  exact margin padding, and inner-core cell averaging.
- **Verification**: Unit tests injecting synthetic colour range clamping
  (`16..235`), gamma curves, Gaussian noise, simulated $`2 \times 2`$ `4:2:0`
  chroma subsampling, downscaling
  ($`1920 \times 1080 \rightarrow 1280 \times 720`$), partial final-frame
  zero-padding, and burst symbol erasures.

### Milestone 2: Video Muxing & `vhsfs-encode`

- Integrate `libsquashfs` directory-to-SquashFS builder (with configurable
  compressor and `64 KiB` default block size).
- Implement CFR `VideoSink` using `libavformat` / `libavcodec` (`libx264`,
  `--preset superfast` default, `BT.709`, `+faststart`, `bf=0`, configurable
  GOP/CRF) and multi-threaded solid-cell frame rendering.
- Implement `--verify` round-trip self-check decoding the produced video back
  into a SquashFS stream and verifying byte-for-byte identity.

### Milestone 3: `VirtualBlockReader`, Cursor Pool & `vhsfs-mount`

- Implement `LocalFileVideoSource` with cursor-aware forward decoding, keyframe
  seeking, and multi-cursor pooling.
- Implement `VirtualBlockReader` with single-flight coalescing, thread-safe LRU
  payload caching, and `data_offset` drift recovery.
- Connect `VirtualBlockReader` to `libsquashfs` (`sqfs_file_t`) and `libfuse3`
  read-only filesystem operations (`getattr`, `readdir`, `read`, `readlink`,
  `statfs`, xattrs).
- **Verification**: Mount encoded video via `vhsfs-mount`, run recursive
  `diff -r` / `sha256sum` and parallel random-access stress reads (`fio` /
  concurrent `tar` / `grep`) against the original source directory.

### Milestone 4: Hostile Transcoding Torture Suite & Performance Tuning

- Automated end-to-end tests re-encoding `vhsfs-encode` output through simulated
  video-host pipelines (`ffmpeg -c:v libx264 -crf 26 -pix_fmt yuv420p -g 250`,
  `libvpx-vp9`, `libsvtav1`, `BT.601` colour matrix shifts, `1080p -> 720p`
  scaling, and dropped/duplicated frames) and verifying bit-exact FUSE reads.
- Benchmark mount startup latency, cold random read latency, sequential read
  throughput, and memory footprint; add convenience presets (e.g.
  `--preset-profile youtube`, `--preset-profile local`).

### Milestone 5: Remote Stream Backend (v2 Extension)

- Add `HttpStreamVideoSource` backed by `libavformat` HTTP range requests /
  custom `AVIOContext` caching so `vhsfs-mount` can directly mount remote video
  URLs without downloading the entire video file first.
