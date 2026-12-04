// SPDX-License-Identifier: GPL-3.0-or-later
// Read-only FUSE frontend for a VHSFS video (PLANNING.md section
// 6.2, item 5). Uses the libfuse3 low-level (inode-based) API and
// queries the reference libsquashfs readers directly.
//
// Inode numbering: the FUSE root must be nodeid 1 (FUSE_ROOT_ID), but
// the SquashFS root is not guaranteed to have inum 1 (mksquashfs-ng
// numbers inodes in walk order; the root is often last). Reporting
// the raw inums would let a regular file (inum 1) collide with
// FUSE_ROOT_ID: the kernel then treats the root inode as stale
// (type mismatch), marks it bad and EIOs everything below. We
// therefore expose FUSE ino = sqfs_inum + 1 for all non-root
// inodes and pin the SquashFS root to FUSE ino 1.
#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
#define FUSE_USE_VERSION 35
#include <fuse3/fuse.h>
#include <fuse3/fuse_lowlevel.h>
#include <sqfs/compressor.h>
#include <sqfs/data_reader.h>
#include <sqfs/dir.h>
#include <sqfs/error.h>
#include <sqfs/id_table.h>
#include <sqfs/inode.h>
#include <sqfs/meta_reader.h>
#include <sqfs/super.h>
}

#include "block_reader.hpp"

namespace vhsfs {

class VhsfsFuse {
  public:
    explicit VhsfsFuse(std::unique_ptr<VirtualBlockReader> reader);
    ~VhsfsFuse();

    VhsfsFuse(const VhsfsFuse &) = delete;
    VhsfsFuse &operator=(const VhsfsFuse &) = delete;

    // Mount and serve until unmounted/SIGINT. Returns a process exit
    // code. `extra` holds verbatim libfuse options (after `--`).
    int run(const std::string &mountpoint, bool foreground, bool debug,
            int nthreads, const std::vector<std::string> &extra = {});

  private:
    // Owns the cached copy of an sqfs inode.
    struct InodeEntry {
        sqfs_inode_generic_t *inode; // heap-allocated, owned
        // FUSE ino of the parent directory (0 = unknown/root).
        // Learned when the entry is first discovered via LOOKUP or
        // REaddir; used to fill the ".." dirent.
        fuse_ino_t parent = 0;
    };

    static constexpr fuse_ino_t kRootIno = 1;

    // SquashFS inum of the root inode (learned in the constructor).
    sqfs_u32 root_ino_ = 0;

    // Ino mapping between the FUSE nodeid space and the SquashFS
    // inum space (see file header). Pure functions; safe without
    // mutex_ (root_ino_ is immutable after construction).
    fuse_ino_t to_fuse_ino(sqfs_u32 inum) const {
        return inum == root_ino_ ? kRootIno : (fuse_ino_t)inum + 1;
    }
    sqfs_u32 from_fuse_ino(fuse_ino_t ino) const {
        return ino == kRootIno ? root_ino_ : (sqfs_u32)ino - 1;
    }

    // C-linkage trampolines (squashfs_fuse.cpp) reach the private
    // on_* callbacks.
    friend void vhsfs_tr_init(void *, struct fuse_conn_info *);
    friend void vhsfs_tr_destroy(void *);
    friend void vhsfs_tr_lookup(fuse_req_t, fuse_ino_t, const char *);
    friend void vhsfs_tr_forget(fuse_req_t, fuse_ino_t, uint64_t);
    friend void vhsfs_tr_forget_multi(fuse_req_t, size_t,
                                      struct fuse_forget_data *);
    friend void vhsfs_tr_getattr(fuse_req_t, fuse_ino_t,
                                 struct fuse_file_info *);
    friend void vhsfs_tr_readdir(fuse_req_t, fuse_ino_t, size_t, off_t,
                                 struct fuse_file_info *);
    friend void vhsfs_tr_open(fuse_req_t, fuse_ino_t,
                              struct fuse_file_info *);
    friend void vhsfs_tr_read(fuse_req_t, fuse_ino_t, size_t, off_t,
                              struct fuse_file_info *);
    friend void vhsfs_tr_release(fuse_req_t, fuse_ino_t,
                                 struct fuse_file_info *);
    friend void vhsfs_tr_readlink(fuse_req_t, fuse_ino_t);
    friend void vhsfs_tr_statfs(fuse_req_t, fuse_ino_t);
    friend void vhsfs_tr_listxattr(fuse_req_t, fuse_ino_t, size_t);
    friend void vhsfs_tr_getxattr(fuse_req_t, fuse_ino_t, const char *,
                                  size_t);

    // Low-level FUSE callbacks (trampoline targets).
    void on_destroy();
    void on_lookup(fuse_req_t req, fuse_ino_t parent, const char *name);
    void on_forget(fuse_req_t req, fuse_ino_t ino, unsigned long nlookup);
    void on_getattr(fuse_req_t req, fuse_ino_t ino,
                    struct fuse_file_info *fi);
    void on_readdir(fuse_req_t req, fuse_ino_t ino, size_t bufsize,
                    off_t offset, struct fuse_file_info *fi);
    void on_open(fuse_req_t req, fuse_ino_t ino,
                 struct fuse_file_info *fi);
    void on_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                 struct fuse_file_info *fi);
    void on_release(fuse_req_t req, fuse_ino_t ino,
                    struct fuse_file_info *fi);
    void on_readlink(fuse_req_t req, fuse_ino_t ino);
    void on_statfs(fuse_req_t req, fuse_ino_t ino);
    void on_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size);
    void on_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name,
                     size_t size);

    // --- state guarded by mutex_ -------------------------------
    // Cached inodes (FUSE ino -> entry); the map is bounded by the
    // archive's inode count (static image).
    std::unordered_map<fuse_ino_t, InodeEntry> inodes_;

    // The (preloaded) root inode, cached under kRootIno.
    InodeEntry *root_entry_ = nullptr;

    // Read the (cached) inode for the FUSE ino `ino`.
    // Returns nullptr if unknown. Caller holds mutex_.
    InodeEntry *get_entry(fuse_ino_t ino);
    // Read the inode at `iref` from the inode table and cache it
    // under its mapped FUSE ino. Caller holds mutex_ (or the
    // constructor before any FUSE operation).
    InodeEntry *load_inode(sqfs_u64 iref);

    // Resolve name in directory `parent_ino`: returns the cached
    // entry, or nullptr (with `err` set). Caller holds mutex_.
    InodeEntry *lookup_name(fuse_ino_t parent_ino, const char *name,
                            int *err);

    // Attribute timeout for the static image (seconds).
    static constexpr double kAttrTimeout = 3600.0;

    std::unique_ptr<VirtualBlockReader> reader_;
    std::mutex mutex_; // guards all libsquashfs objects + inodes_
    sqfs_super_t super_{};
    sqfs_compressor_t *cmp_ = nullptr;
    sqfs_id_table_t *idtbl_ = nullptr;
    sqfs_meta_reader_t *meta_inode_ = nullptr; // inode table
    sqfs_meta_reader_t *meta_dir_ = nullptr; // directory table
    sqfs_data_reader_t *data_ = nullptr; // data blocks + fragments
};

} // namespace vhsfs
