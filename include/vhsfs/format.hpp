// SPDX-License-Identifier: GPL-3.0-or-later
// VHSFS on-disk/on-frame binary structures (little-endian, packed).
#pragma once

#include <cstdint>
#include <cstddef>
#include <array>

namespace vhsfs {

// IEEE CRC32 (as in zlib). `crc` seeds the running value.
std::uint32_t crc32_ieee(const std::uint8_t *data, size_t len,
                         std::uint32_t crc = 0);

// 32-byte bootstrap header, PLANNING.md section 4.1.
struct SuperblockHeader {
    std::array<std::uint8_t, 5> magic{'V', 'H', 'S', 'F', 'S'};
    std::uint8_t version = 1;
    std::uint8_t flags = 0; // bit 0: trailing backup frame at EOF
    std::uint8_t cell_size = 16;
    std::uint16_t encode_width = 3840;
    std::uint16_t encode_height = 2160;
    std::uint8_t colour_profile = 2; // 0..4
    std::uint8_t rs_parity_bytes = 32; // even, 0..128
    std::uint16_t bootstrap_frames = 4;
    std::uint64_t squashfs_size = 0;
    std::uint32_t total_data_frames = 0;
    std::uint32_t header_crc32 = 0;

    static constexpr size_t kSize = 32;
    static constexpr size_t kCrcCovered = 28; // bytes 0..27

    // Serialises all fields including the trailing CRC.
    void serialise(std::uint8_t out[kSize]) const;
    // Returns false if the magic does not match or the CRC is invalid.
    static bool deserialise(const std::uint8_t in[kSize],
                            SuperblockHeader *out);
    // Magic only (used as a pre-filter before CRC).
    static bool magic_ok(const std::uint8_t in[kSize]);
};

// 20-byte per-data-frame header, PLANNING.md section 4.2.
struct DataFrameHeader {
    std::uint8_t frame_magic = 0xD4;
    std::uint8_t flags = 0; // bit 0: final data frame (EOF)
    std::uint16_t reserved = 0;
    std::uint32_t data_length = 0;
    std::uint64_t data_offset = 0;
    std::uint32_t frame_crc32 = 0;

    static constexpr std::uint8_t kMagic = 0xD4;
    static constexpr size_t kSize = 20;
    static constexpr size_t kCrcCovered = 16; // bytes 0..15 + payload

    void serialise(std::uint8_t out[kSize]) const;
    static void deserialise(const std::uint8_t in[kSize],
                            DataFrameHeader *out);
    // CRC over bytes 0..15 followed by `len` payload bytes.
    void set_crc(const std::uint8_t *payload, size_t len);
    bool crc_ok(const std::uint8_t *payload, size_t len) const;
};

// Endian helpers (explicit, portability over x86 assumption).
std::uint16_t le16(const std::uint8_t *p);
std::uint32_t le32(const std::uint8_t *p);
std::uint64_t le64(const std::uint8_t *p);
void put_le16(std::uint8_t *p, std::uint16_t v);
void put_le32(std::uint8_t *p, std::uint32_t v);
void put_le64(std::uint8_t *p, std::uint64_t v);

} // namespace vhsfs
