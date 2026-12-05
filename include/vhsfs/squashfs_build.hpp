// SPDX-License-Identifier: GPL-3.0-or-later
// SquashFS 4.0 image builder on top of libsquashfs (squashfs-tools-ng
// 1.3.2 writer API), producing the image in memory. See
// Planning/SUBPLAN-squashfs-builder.md for the resolved recipe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vhsfs {

// Supported compressor names and their SQFS_COMPRESSOR ids.
int squashfs_compressor_id(const std::string &name); // 0 on unknown

struct SquashFSOptions {
    size_t block_size = 65536; // power of two, 4096 .. 1 MiB
    std::string compressor = "zstd"; // zstd | xz | lz4 | gzip
};

// Build a SquashFS image from the directory tree rooted at `root_dir`.
//
// Regular files, directories, symlinks, fifos, sockets and device nodes
// are supported. Hard links (same st_dev/st_ino) are deduplicated: the
// first occurrence in walk order carries the data, later ones become
// aliases. Unreadable or unsupported entries raise std::runtime_error.
//
// Returns the complete image, ready for byte-exact embedding.
std::vector<std::uint8_t> build_squashfs(const std::string &root_dir,
                                         const SquashFSOptions &opts);

// Same as build_squashfs, but writes directly to the open file
// descriptor `fd` (from offset 0) to avoid holding the full image in
// memory. Returns the resulting image size in bytes.
std::uint64_t build_squashfs_fd(const std::string &root_dir,
                                const SquashFSOptions &opts, int fd);

// True if the buffer starts with the SquashFS "hsqs" magic.
bool is_squashfs(const std::uint8_t *data, size_t len);

} // namespace vhsfs
