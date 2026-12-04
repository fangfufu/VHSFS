// SPDX-License-Identifier: GPL-3.0-or-later
#include "vhsfs/format.hpp"

#include <cstring>
#include <zlib.h>

namespace vhsfs {

std::uint32_t crc32_ieee(const std::uint8_t *data, size_t len,
                         std::uint32_t crc) {
    return static_cast<std::uint32_t>(crc32(crc, data, static_cast<uInt>(len)));
}

std::uint16_t le16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(p[1]) << 8;
}
std::uint32_t le32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) |
           static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 |
           static_cast<std::uint32_t>(p[3]) << 24;
}
std::uint64_t le64(const std::uint8_t *p) {
    return static_cast<std::uint64_t>(le32(p)) |
           static_cast<std::uint64_t>(le32(p + 4)) << 32;
}
void put_le16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}
void put_le32(std::uint8_t *p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}
void put_le64(std::uint8_t *p, std::uint64_t v) {
    put_le32(p, static_cast<std::uint32_t>(v));
    put_le32(p + 4, static_cast<std::uint32_t>(v >> 32));
}

void SuperblockHeader::serialise(std::uint8_t out[kSize]) const {
    std::memcpy(out, magic.data(), 5);
    out[5] = version;
    out[6] = flags;
    out[7] = cell_size;
    put_le16(out + 8, encode_width);
    put_le16(out + 10, encode_height);
    out[12] = colour_profile;
    out[13] = rs_parity_bytes;
    put_le16(out + 14, bootstrap_frames);
    put_le64(out + 16, squashfs_size);
    put_le32(out + 24, total_data_frames);
    put_le32(out + 28, crc32_ieee(out, kCrcCovered));
}

bool SuperblockHeader::magic_ok(const std::uint8_t in[kSize]) {
    return std::memcmp(in, "VHSFS", 5) == 0;
}

bool SuperblockHeader::deserialise(const std::uint8_t in[kSize],
                                   SuperblockHeader *out) {
    if (!magic_ok(in))
        return false;
    SuperblockHeader h;
    std::memcpy(h.magic.data(), in, 5);
    h.version = in[5];
    h.flags = in[6];
    h.cell_size = in[7];
    h.encode_width = le16(in + 8);
    h.encode_height = le16(in + 10);
    h.colour_profile = in[12];
    h.rs_parity_bytes = in[13];
    h.bootstrap_frames = le16(in + 14);
    h.squashfs_size = le64(in + 16);
    h.total_data_frames = le32(in + 24);
    h.header_crc32 = le32(in + 28);
    if (h.header_crc32 != crc32_ieee(in, kCrcCovered))
        return false;
    *out = h;
    return true;
}

void DataFrameHeader::serialise(std::uint8_t out[kSize]) const {
    out[0] = frame_magic;
    out[1] = flags;
    put_le16(out + 2, reserved);
    put_le32(out + 4, data_length);
    put_le64(out + 8, data_offset);
    put_le32(out + 16, frame_crc32);
}

void DataFrameHeader::deserialise(const std::uint8_t in[kSize],
                                  DataFrameHeader *out) {
    out->frame_magic = in[0];
    out->flags = in[1];
    out->reserved = le16(in + 2);
    out->data_length = le32(in + 4);
    out->data_offset = le64(in + 8);
    out->frame_crc32 = le32(in + 16);
}

void DataFrameHeader::set_crc(const std::uint8_t *payload, size_t len) {
    std::uint8_t tmp[kSize];
    serialise(tmp);
    tmp[16] = tmp[17] = tmp[18] = tmp[19] = 0;
    frame_crc32 = crc32_ieee(tmp, kCrcCovered);
    frame_crc32 = crc32_ieee(payload, len, frame_crc32);
    (void)tmp;
}

bool DataFrameHeader::crc_ok(const std::uint8_t *payload, size_t len) const {
    std::uint8_t tmp[kSize];
    tmp[0] = frame_magic;
    tmp[1] = flags;
    put_le16(tmp + 2, reserved);
    put_le32(tmp + 4, data_length);
    put_le64(tmp + 8, data_offset);
    std::uint32_t c = crc32_ieee(tmp, kCrcCovered);
    c = crc32_ieee(payload, len, c);
    return c == frame_crc32;
}

} // namespace vhsfs
