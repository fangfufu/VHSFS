// SPDX-License-Identifier: GPL-3.0-or-later
// vhsfs-mount: mount a VHSFS video as a read-only FUSE filesystem.
//
//   vhsfs-mount <video-source> <mountpoint> [options] [-- <fuse-opts>]
//
// The SquashFS image is recovered on demand by demodulating video
// frames (bootstrap superblock + RS-FEC data frames); no temporary
// image file is written.
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "block_reader.hpp"
#include "squashfs_fuse.hpp"
#include "video_source.hpp"

namespace {

void usage(const char *prog) {
    std::fprintf(stderr,
                 "Usage: %s <video-source> <mountpoint> [options] "
                 "[-- <fuse-options>]\n"
                 "\n"
                 "Mounts the SquashFS image encoded in a VHSFS video as a\n"
                 "read-only filesystem (libfuse3, libsquashfs).\n"
                 "\n"
                 "Options:\n"
                 "      --cache-size <MiB>    Decoded frame payload LRU cache "
                 "size (default: 128)\n"
                 "      --decoders <num>      Concurrent video decoder "
                 "contexts/cursors (default: 2)\n"
                 "      --prefetch <frames>   Opportunistic forward frames "
                 "per decode (default: 8)\n"
                 "  -f, --foreground          Run in the foreground\n"
                 "  -d, --debug               Enable FUSE & frame-decode "
                 "diagnostics\n"
                 "  -h, --help                Show this help\n"
                 "\n"
                 "The mountpoint must exist. Unmount with:\n"
                 "  fusermount3 -u <mountpoint>\n",
                 prog);
}

bool arg_int(const char *value, int *out) {
    char *end = nullptr;
    const long v = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || v < 0 || v > 1000000)
        return false;
    *out = (int)v;
    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string video;
    std::string mountpoint;
    int cache_mib = 128;
    int decoders = 2;
    int prefetch = 8;
    bool foreground = false;
    bool debug = false;
    std::vector<std::string> fuse_extra;
    bool passthrough = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char *name) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "vhsfs-mount: %s requires a value\n",
                             name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (passthrough) {
            fuse_extra.push_back(a);
        } else if (a == "--") {
            passthrough = true;
        } else if (a == "-f" || a == "--foreground") {
            foreground = true;
        } else if (a == "-d" || a == "--debug") {
            debug = true;
        } else if (a == "-h" || a == "--help") {
            usage(argv[0]);
            return 0;
        } else if (a == "--cache-size") {
            if (!arg_int(need("--cache-size"), &cache_mib)) {
                std::fprintf(stderr,
                             "vhsfs-mount: invalid --cache-size\n");
                return 2;
            }
        } else if (a == "--decoders") {
            if (!arg_int(need("--decoders"), &decoders) || decoders < 1) {
                std::fprintf(stderr, "vhsfs-mount: invalid --decoders\n");
                return 2;
            }
        } else if (a == "--prefetch") {
            if (!arg_int(need("--prefetch"), &prefetch)) {
                std::fprintf(stderr,
                             "vhsfs-mount: invalid --prefetch\n");
                return 2;
            }
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "vhsfs-mount: unknown option '%s'\n", a.c_str());
            usage(argv[0]);
            return 2;
        } else if (video.empty()) {
            video = a;
        } else if (mountpoint.empty()) {
            mountpoint = a;
        } else {
            std::fprintf(stderr, "vhsfs-mount: too many arguments\n");
            usage(argv[0]);
            return 2;
        }
    }
    if (video.empty() || mountpoint.empty()) {
        usage(argv[0]);
        return 2;
    }

    try {
        vhsfs::VirtualBlockReader::Options bopt;
        bopt.cache_bytes = (size_t)cache_mib << 20;
        bopt.prefetch_frames = prefetch;
        bopt.verbose = debug;

        // Decoder cursor pool (each context demuxes independently).
        auto pool =
            std::make_unique<vhsfs::VideoCursorPool>(video, decoders, 16);

        // Bootstrap scan + virtual SquashFS byte source.
        auto reader =
            vhsfs::VirtualBlockReader::create(*pool, bopt);
        if (debug)
            std::fprintf(stderr,
                         "vhsfs: image %llu bytes, %u data frames, "
                         "%d video frames, grid %ux%u cell=%u profile=%u "
                         "P=%u\n",
                         (unsigned long long)reader->image_size(),
                         reader->header().total_data_frames,
                         reader->total_frames(),
                         reader->grid().gw, reader->grid().gh,
                         reader->header().cell_size,
                         reader->header().colour_profile,
                         reader->header().rs_parity_bytes);

        // Debug aid: materialise the recovered image to a file so it
        // can be inspected with standard squashfs tooling.
        if (const char *dump = std::getenv("VHSFS_DUMP_IMAGE")) {
            const auto sz = reader->image_size();
            std::vector<std::uint8_t> img(sz);
            const long n = reader->read_bytes(0, img.data(), sz);
            if ((unsigned long long)n != sz) {
                std::fprintf(stderr, "vhsfs: dump read failed (%ld)\n", n);
                return 1;
            }
            std::FILE *f = std::fopen(dump, "wb");
            if (f == nullptr || std::fwrite(img.data(), 1, sz, f) != sz) {
                std::fprintf(stderr, "vhsfs: dump write failed\n");
                return 1;
            }
            std::fclose(f);
            std::fprintf(stderr, "vhsfs: dumped %llu bytes -> %s\n",
                         (unsigned long long)sz, dump);
        }

        vhsfs::VhsfsFuse fuse(std::move(reader));
        return fuse.run(mountpoint, foreground, debug, 16, fuse_extra);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "vhsfs-mount: %s\n", e.what());
        return 1;
    }
}
