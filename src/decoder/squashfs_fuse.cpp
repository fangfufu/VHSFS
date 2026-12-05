// SPDX-License-Identifier: GPL-3.0-or-later
// FUSE low-level callbacks backed by the libsquashfs readers on top
// of the VirtualBlockReader.
#include "squashfs_fuse.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

namespace vhsfs {

namespace {

// Short human-readable names for libsquashfs error codes (the
// library has no sqfs_strerror).
const char *sqfs_err_name(int e) {
    switch (e) {
        case SQFS_ERROR_ALLOC:
            return "allocation failure";
        case SQFS_ERROR_IO:
            return "I/O error";
        case SQFS_ERROR_COMPRESSOR:
            return "compressor error";
        case SQFS_ERROR_INTERNAL:
            return "internal error";
        case SQFS_ERROR_CORRUPTED:
            return "corrupted data";
        case SFQS_ERROR_SUPER_MAGIC:
            return "bad superblock magic";
        case SFQS_ERROR_SUPER_VERSION:
            return "unsupported superblock version";
        case SQFS_ERROR_UNSUPPORTED:
            return "unsupported feature";
        case SQFS_ERROR_OVERFLOW:
            return "overflow";
        case SQFS_ERROR_OUT_OF_BOUNDS:
            return "out of bounds";
        case SQFS_ERROR_SUPER_BLOCK_SIZE:
            return "bad block size";
        case SQFS_ERROR_NOT_DIR:
            return "not a directory";
        case SQFS_ERROR_NO_ENTRY:
            return "no such entry";
        case SQFS_ERROR_LINK_LOOP:
            return "link loop";
        case SQFS_ERROR_NOT_FILE:
            return "not a regular file";
        case SQFS_ERROR_ARG_INVALID:
            return "invalid argument";
        case SQFS_ERROR_SEQUENCE:
            return "bad call sequence";
        default:
            return "unknown error";
    }
}

// Map a libsquashfs error to a FUSE errno.
int to_errno(int sqfs_err) {
    switch (sqfs_err) {
        case SQFS_ERROR_IO:
            return EIO;
        case SQFS_ERROR_NO_ENTRY:
            return ENOENT;
        case SQFS_ERROR_NOT_DIR:
            return ENOTDIR;
        case SQFS_ERROR_NOT_FILE:
            return EISDIR;
        default:
            return EIO;
    }
}

void fill_stat(struct stat *st, const sqfs_inode_generic_t *in,
               sqfs_u32 uid, sqfs_u32 gid, fuse_ino_t ino) {
    std::memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_uid = uid;
    st->st_gid = gid;
    st->st_atime = st->st_mtime = st->st_ctime = in->base.mod_time;

    unsigned type = in->base.type;
    unsigned perms = in->base.mode & 07777;
    switch (type) {
        case SQFS_INODE_DIR:
        case SQFS_INODE_EXT_DIR:
            st->st_mode = S_IFDIR | perms;
            st->st_nlink = (type == SQFS_INODE_DIR)
                               ? in->data.dir.nlink
                               : in->data.dir_ext.nlink;
            st->st_size = 4096;
            break;
        case SQFS_INODE_FILE:
        case SQFS_INODE_EXT_FILE:
            st->st_mode = S_IFREG | perms;
            st->st_nlink = 1;
            st->st_size = (type == SQFS_INODE_FILE)
                              ? in->data.file.file_size
                              : in->data.file_ext.file_size;
            break;
        case SQFS_INODE_SLINK:
        case SQFS_INODE_EXT_SLINK:
            st->st_mode = S_IFLNK | perms;
            st->st_nlink = 1;
            st->st_size = (type == SQFS_INODE_SLINK)
                              ? in->data.slink.target_size
                              : in->data.slink_ext.target_size;
            break;
        case SQFS_INODE_BDEV:
        case SQFS_INODE_CDEV:
            st->st_mode = (type == SQFS_INODE_BDEV)
                              ? S_IFBLK | perms
                              : S_IFCHR | perms;
            st->st_nlink = (type == SQFS_INODE_BDEV)
                               ? in->data.dev.nlink
                               : in->data.dev_ext.nlink;
            st->st_rdev = makedev(
                (type == SQFS_INODE_BDEV)
                    ? (in->data.dev.devno >> 8)
                    : (in->data.dev_ext.devno >> 8),
                (type == SQFS_INODE_BDEV)
                    ? (in->data.dev.devno & 0xFF)
                    : (in->data.dev_ext.devno & 0xFF));
            st->st_size = 0;
            break;
        case SQFS_INODE_FIFO:
        case SQFS_INODE_EXT_FIFO:
            st->st_mode = S_IFIFO | perms;
            st->st_nlink = (type == SQFS_INODE_FIFO)
                               ? in->data.ipc.nlink
                               : in->data.ipc_ext.nlink;
            st->st_size = 0;
            break;
        case SQFS_INODE_SOCKET:
        case SQFS_INODE_EXT_SOCKET:
            st->st_mode = S_IFSOCK | perms;
            st->st_nlink = 1;
            st->st_size = 0;
            break;
        default:
            st->st_mode = S_IFREG | perms;
            st->st_nlink = 1;
            st->st_size = 0;
            break;
    }
    st->st_blksize = 4096;
    st->st_blocks = (st->st_size + 511) / 512;
}

struct fuse_lowlevel_ops kOps;

} // namespace

// C-linkage trampolines registered in kOps; they recover the VhsfsFuse
// instance via fuse_req_userdata and forward to the private callbacks.
void vhsfs_tr_init(void *userdata, struct fuse_conn_info *conn) {
    (void)userdata; // state lives in VhsfsFuse, not per-connection
    (void)conn;
}
void vhsfs_tr_destroy(void *userdata) {
    static_cast<VhsfsFuse *>(userdata)->on_destroy();
}
void vhsfs_tr_lookup(fuse_req_t req, fuse_ino_t parent, const char *name) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_lookup(req, parent,
                                                                name);
}
void vhsfs_tr_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_forget(req, ino,
                                                                (unsigned long)nlookup);
}
void vhsfs_tr_forget_multi(fuse_req_t req, size_t count,
                           struct fuse_forget_data *forgets) {
    (void)count;
    (void)forgets; // static image: cached inodes are kept
    fuse_reply_none(req);
}
void vhsfs_tr_getattr(fuse_req_t req, fuse_ino_t ino,
                      struct fuse_file_info *fi) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_getattr(req, ino,
                                                                 fi);
}
void vhsfs_tr_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                      struct fuse_file_info *fi) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_readdir(req, ino,
                                                                 size, off,
                                                                 fi);
}
void vhsfs_tr_open(fuse_req_t req, fuse_ino_t ino,
                   struct fuse_file_info *fi) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_open(req, ino, fi);
}
void vhsfs_tr_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                   struct fuse_file_info *fi) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_read(req, ino, size,
                                                              off, fi);
}
void vhsfs_tr_release(fuse_req_t req, fuse_ino_t ino,
                      struct fuse_file_info *fi) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_release(req, ino,
                                                                 fi);
}
void vhsfs_tr_readlink(fuse_req_t req, fuse_ino_t ino) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_readlink(req, ino);
}
void vhsfs_tr_statfs(fuse_req_t req, fuse_ino_t ino) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_statfs(req, ino);
}
void vhsfs_tr_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_listxattr(req, ino,
                                                                   size);
}
void vhsfs_tr_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name,
                       size_t size) {
    static_cast<VhsfsFuse *>(fuse_req_userdata(req))->on_getxattr(req, ino,
                                                                  name, size);
}

VhsfsFuse::VhsfsFuse(std::unique_ptr<VirtualBlockReader> reader)
    : reader_(std::move(reader)) {
    sqfs_file_t *file = reader_->file();

    int r = sqfs_super_read(&super_, file);
    if (r)
        throw std::runtime_error(
            std::string("vhsfs: reading superblock (code ") +
            std::to_string(r) + "): " + sqfs_err_name(r));

    // A reader-side compressor must decompress: in libsquashfs the
    // SQFS_COMP_FLAG_UNCOMPRESS flag selects the decompression direction
    // for do_block, it has nothing to do with the super block flags.
    sqfs_compressor_config_t cfg;
    sqfs_compressor_config_init(&cfg, (SQFS_COMPRESSOR)super_.compression_id,
                                super_.block_size, SQFS_COMP_FLAG_UNCOMPRESS);
    r = sqfs_compressor_create(&cfg, &cmp_);
    if (r)
        throw std::runtime_error(
            std::string("vhsfs: creating compressor: ") + sqfs_err_name(r));

    idtbl_ = sqfs_id_table_create(0);
    if (idtbl_ == nullptr)
        throw std::runtime_error("vhsfs: id table alloc");
    r = sqfs_id_table_read(idtbl_, file, &super_, cmp_);
    if (r)
        throw std::runtime_error(
            std::string("vhsfs: reading id table: ") + sqfs_err_name(r));

    // Meta readers for the inode and directory tables; bytes_used is
    // a safe read limit for both.
    meta_inode_ = sqfs_meta_reader_create(file, cmp_,
                                          super_.inode_table_start,
                                          super_.bytes_used);
    meta_dir_ = sqfs_meta_reader_create(file, cmp_,
                                        super_.directory_table_start,
                                        super_.bytes_used);
    if (meta_inode_ == nullptr || meta_dir_ == nullptr)
        throw std::runtime_error("vhsfs: meta reader alloc");

    data_ = sqfs_data_reader_create(file, super_.block_size, cmp_, 0);
    if (data_ == nullptr)
        throw std::runtime_error("vhsfs: data reader alloc");
    r = sqfs_data_reader_load_fragment_table(data_, &super_);
    if (r)
        throw std::runtime_error(
            std::string("vhsfs: reading fragment table: ") + sqfs_err_name(r));

    // Pin the SquashFS root to FUSE ino 1 (its inum is arbitrary).
    {
        sqfs_inode_generic_t *root = nullptr;
        r = sqfs_meta_reader_read_inode(
            meta_inode_, &super_, super_.root_inode_ref >> 16,
            (size_t)(super_.root_inode_ref & 0xFFFF), &root);
        if (r)
            throw std::runtime_error(
                std::string("vhsfs: reading root inode (iref ") +
                std::to_string((unsigned long long)super_.root_inode_ref) +
                "): " + sqfs_err_name(r));
        if (root->base.type != SQFS_INODE_DIR &&
            root->base.type != SQFS_INODE_EXT_DIR)
            throw std::runtime_error("vhsfs: root inode is not a directory");
        root_ino_ = root->base.inode_number;
        root_entry_ = &inodes_.emplace(kRootIno, InodeEntry{root, kRootIno})
                          .first->second;
    }
}

VhsfsFuse::~VhsfsFuse() {
    for (auto &kv : inodes_)
        free(kv.second.inode);
    if (meta_dir_)
        sqfs_destroy(meta_dir_);
    if (meta_inode_)
        sqfs_destroy(meta_inode_);
    if (data_)
        sqfs_destroy(data_);
    if (idtbl_)
        sqfs_destroy(idtbl_);
    if (cmp_)
        sqfs_destroy(cmp_);
}

VhsfsFuse::InodeEntry *VhsfsFuse::load_inode(sqfs_u64 iref) {
    sqfs_inode_generic_t *inode = nullptr;
    const int r = sqfs_meta_reader_read_inode(
        meta_inode_, &super_, iref >> 16, (size_t)(iref & 0xFFFF), &inode);
    if (r) {
        std::fprintf(stderr, "vhsfs: reading inode (iref %llu): %s\n",
                     (unsigned long long)iref, sqfs_err_name(r));
        return nullptr;
    }
    const fuse_ino_t ino = to_fuse_ino(inode->base.inode_number);
    auto res = inodes_.emplace(ino, InodeEntry{inode});
    if (!res.second)
        free(inode);
    return &res.first->second;
}

VhsfsFuse::InodeEntry *VhsfsFuse::get_entry(fuse_ino_t ino) {
    auto it = inodes_.find(ino);
    if (it != inodes_.end())
        return &it->second;
    if (ino == kRootIno)
        return load_inode(super_.root_inode_ref);
    return nullptr;
}

VhsfsFuse::InodeEntry *VhsfsFuse::lookup_name(fuse_ino_t parent_ino,
                                              const char *name, int *err) {
    InodeEntry *parent = get_entry(parent_ino);
    if (parent == nullptr) {
        *err = ENOENT;
        return nullptr;
    }
    sqfs_readdir_state_t st;
    const int r0 = sqfs_readdir_state_init(&st, &super_, parent->inode);
    if (r0) {
        *err = to_errno(r0);
        return nullptr;
    }
    for (;;) {
        sqfs_dir_entry_t *ent = nullptr;
        sqfs_u32 inum = 0;
        sqfs_u64 iref = 0;
        const int r =
            sqfs_meta_reader_readdir(meta_dir_, &st, &ent, &inum, &iref);
        if (r > 0) { // EOF
            *err = ENOENT;
            return nullptr;
        }
        if (r < 0) {
            *err = to_errno(r);
            return nullptr;
        }
        const int cmp = std::strcmp((const char *)ent->name, name);
        const bool match = cmp == 0;
        free(ent);
        if (match) {
            InodeEntry *entry = load_inode(iref);
            if (entry == nullptr)
                *err = EIO;
            return entry;
        }
    }
}

void VhsfsFuse::on_destroy() {}

void VhsfsFuse::on_lookup(fuse_req_t req, fuse_ino_t parent,
                          const char *name) {
    std::lock_guard<std::mutex> lock(mutex_);
    int err = 0;
    InodeEntry *e = lookup_name(parent, name, &err);
    if (e == nullptr) {
        fuse_reply_err(req, err);
        return;
    }
    struct stat st;
    sqfs_u32 uid = 0, gid = 0;
    sqfs_id_table_index_to_id(idtbl_, e->inode->base.uid_idx, &uid);
    sqfs_id_table_index_to_id(idtbl_, e->inode->base.gid_idx, &gid);
    const fuse_ino_t ino = to_fuse_ino(e->inode->base.inode_number);
    if (e->parent == 0)
        e->parent = parent;
    fill_stat(&st, e->inode, uid, gid, ino);
    struct fuse_entry_param out;
    std::memset(&out, 0, sizeof(out));
    out.ino = ino;
    out.attr_timeout = kAttrTimeout;
    out.entry_timeout = kAttrTimeout;
    out.attr = st;
    fuse_reply_entry(req, &out);
}

void VhsfsFuse::on_forget(fuse_req_t req, fuse_ino_t ino,
                          unsigned long nlookup) {
    (void)ino;
    (void)nlookup; // static image: cached inodes are kept
    fuse_reply_none(req);
}

void VhsfsFuse::on_getattr(fuse_req_t req, fuse_ino_t ino,
                           struct fuse_file_info *fi) {
    (void)fi;
    std::lock_guard<std::mutex> lock(mutex_);
    InodeEntry *e = get_entry(ino);
    if (e == nullptr) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    struct stat st;
    sqfs_u32 uid = 0, gid = 0;
    sqfs_id_table_index_to_id(idtbl_, e->inode->base.uid_idx, &uid);
    sqfs_id_table_index_to_id(idtbl_, e->inode->base.gid_idx, &gid);
    fill_stat(&st, e->inode, uid, gid, ino);
    fuse_reply_attr(req, &st, kAttrTimeout);
}

void VhsfsFuse::on_readdir(fuse_req_t req, fuse_ino_t ino, size_t bufsize,
                           off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    std::lock_guard<std::mutex> lock(mutex_);
    InodeEntry *e = get_entry(ino);
    if (e == nullptr) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    if (e->inode->base.type != SQFS_INODE_DIR &&
        e->inode->base.type != SQFS_INODE_EXT_DIR) {
        fuse_reply_err(req, ENOTDIR);
        return;
    }
    sqfs_readdir_state_t st;
    const int r0 = sqfs_readdir_state_init(&st, &super_, e->inode);
    if (r0) {
        fuse_reply_err(req, to_errno(r0));
        return;
    }

    char *buf = (char *)std::calloc(1, bufsize);
    if (buf == nullptr) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    size_t used = 0;
    size_t idx = 0; // real entries already emitted (this call)
    int r = 0;

    // POSIX requires "." and ".."; FUSE low-level expects them in the
    // reply. Each entry's off is (1-based position + 1), so the
    // kernel's next `offset` equals the number of entries received so
    // far (synthetic ones included). Note: fuse_add_direntry() returns
    // the bytes *needed*, which exceeds the remaining buffer when full.
    if (offset == 0) {
        struct stat dot;
        std::memset(&dot, 0, sizeof(dot));
        dot.st_ino = ino;
        dot.st_mode = S_IFDIR;
        const size_t a0 =
            fuse_add_direntry(req, buf, bufsize, ".", &dot, (off_t)1);
        if (a0 > bufsize) {
            fuse_reply_err(req, EINVAL);
            std::free(buf);
            return;
        }
        used += a0;
    }
    if (offset <= 1) {
        InodeEntry *pe = (e->parent != 0) ? get_entry(e->parent) : nullptr;
        struct stat dotdot;
        std::memset(&dotdot, 0, sizeof(dotdot));
        dotdot.st_ino =
            pe ? to_fuse_ino(pe->inode->base.inode_number) : kRootIno;
        dotdot.st_mode = S_IFDIR;
        const size_t a1 = fuse_add_direntry(req, buf + used, bufsize - used,
                                            "..", &dotdot, (off_t)2);
        if (a1 > bufsize - used) {
            if (used == 0)
                fuse_reply_err(req, EINVAL);
            else
                fuse_reply_buf(req, buf, used);
            std::free(buf);
            return;
        }
        used += a1;
        idx = 0;
    } else {
        // Resume past the synthetic entries.
        idx = (size_t)offset - 2;
    }

    // Resume: skip `idx` real entries.
    size_t skip = idx;
    while (skip > 0) {
        sqfs_dir_entry_t *ent = nullptr;
        r = sqfs_meta_reader_readdir(meta_dir_, &st, &ent, nullptr, nullptr);
        if (r != 0)
            break;
        free(ent);
        --skip;
    }
    if (r == 0) {
        while (used < bufsize) {
            sqfs_dir_entry_t *ent = nullptr;
            sqfs_u32 inum = 0;
            sqfs_u64 eref = 0;
            r = sqfs_meta_reader_readdir(meta_dir_, &st, &ent, &inum, &eref);
            if (r != 0)
                break;
            // fuse_add_direntry needs a valid stbuf (it dereferences
            // st_ino/st_mode); load the entry's inode for the type bits.
            struct stat est;
            std::memset(&est, 0, sizeof(est));
            est.st_ino = to_fuse_ino(inum);
            est.st_mode = S_IFREG;
            InodeEntry *ee = load_inode(eref);
            if (ee != nullptr) {
                if (ee->parent == 0)
                    ee->parent = ino;
                sqfs_u32 uid = 0, gid = 0;
                sqfs_id_table_index_to_id(idtbl_, ee->inode->base.uid_idx,
                                          &uid);
                sqfs_id_table_index_to_id(idtbl_, ee->inode->base.gid_idx,
                                          &gid);
                fill_stat(&est, ee->inode, uid, gid,
                          to_fuse_ino(ee->inode->base.inode_number));
            }
            const size_t added = fuse_add_direntry(
                req, buf + used, bufsize - used, (const char *)ent->name,
                &est, (off_t)(3 + idx));
            free(ent);
            if (added > bufsize - used) {
                if (used == 0) {
                    fuse_reply_err(req, EINVAL);
                    std::free(buf);
                    return;
                }
                break;
            }
            used += added;
            ++idx;
        }
    }
    if (r < 0 && used == 0) {
        fuse_reply_err(req, to_errno(r));
        std::free(buf);
        return;
    }
    fuse_reply_buf(req, buf, used);
    std::free(buf);
}

void VhsfsFuse::on_open(fuse_req_t req, fuse_ino_t ino,
                        struct fuse_file_info *fi) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        InodeEntry *e = get_entry(ino);
        if (e == nullptr) {
            fuse_reply_err(req, ENOENT);
            return;
        }
        const unsigned type = e->inode->base.type;
        const bool is_file = type == SQFS_INODE_FILE ||
                             type == SQFS_INODE_EXT_FILE;
        if (!is_file && type != SQFS_INODE_DIR &&
            type != SQFS_INODE_EXT_DIR) {
            fuse_reply_err(req, EACCES);
            return;
        }
        if (fi->flags & (O_WRONLY | O_RDWR)) {
            fuse_reply_err(req, EROFS);
            return;
        }
    }
    // The image is immutable: let the kernel page-cache the data.
    fi->keep_cache = 1;
    fuse_reply_open(req, fi);
}

void VhsfsFuse::on_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                        struct fuse_file_info *fi) {
    (void)fi;
    char *buf = (char *)std::malloc(size ? size : 1);
    if (buf == nullptr) {
        fuse_reply_err(req, ENOMEM);
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    InodeEntry *e = get_entry(ino);
    if (e == nullptr) {
        std::free(buf);
        fuse_reply_err(req, ENOENT);
        return;
    }
    const unsigned type = e->inode->base.type;
    if (type != SQFS_INODE_FILE && type != SQFS_INODE_EXT_FILE) {
        std::free(buf);
        fuse_reply_err(req, EISDIR);
        return;
    }
    const sqfs_s32 n =
        sqfs_data_reader_read(data_, e->inode, (sqfs_u64)off, buf,
                              (sqfs_u32)size);
    if (n < 0) {
        std::free(buf);
        fuse_reply_err(req, EIO);
        return;
    }
    fuse_reply_buf(req, buf, (size_t)n);
    std::free(buf);
}

void VhsfsFuse::on_release(fuse_req_t req, fuse_ino_t ino,
                           struct fuse_file_info *fi) {
    (void)ino;
    (void)fi;
    // Kernel >= 5.x sends RELEASE/RELEASEDIR as background requests
    // that DO expect a reply (FR_ISREPLY). A no-op reply_none leaks
    // the request: after fc->max_background (12) leaked replies the
    // kernel sets fc->blocked and every later background request
    // hangs in fuse_get_req. Reply an empty success instead.
    fuse_reply_err(req, 0);
}

void VhsfsFuse::on_readlink(fuse_req_t req, fuse_ino_t ino) {
    std::lock_guard<std::mutex> lock(mutex_);
    InodeEntry *e = get_entry(ino);
    if (e == nullptr) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    const unsigned type = e->inode->base.type;
    if (type != SQFS_INODE_SLINK && type != SQFS_INODE_EXT_SLINK) {
        fuse_reply_err(req, EINVAL);
        return;
    }
    const size_t len = (type == SQFS_INODE_SLINK)
                           ? e->inode->data.slink.target_size
                           : e->inode->data.slink_ext.target_size;
    std::vector<char> target(len + 1, '\0');
    std::memcpy(target.data(), e->inode->extra, len);
    fuse_reply_readlink(req, target.data());
}

void VhsfsFuse::on_statfs(fuse_req_t req, fuse_ino_t ino) {
    (void)ino;
    struct statvfs sfs;
    std::memset(&sfs, 0, sizeof(sfs));
    sfs.f_type = 0x73717368; // "hsqs"
    sfs.f_bsize = 4096;
    sfs.f_frsize = 4096;
    sfs.f_blocks = reader_->image_size() / 4096;
    sfs.f_bfree = 0;
    sfs.f_bavail = 0;
    sfs.f_files = super_.inode_count;
    sfs.f_ffree = 0;
    sfs.f_namemax = 255;
    fuse_reply_statfs(req, &sfs);
}

void VhsfsFuse::on_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size) {
    (void)ino;
    // The encoder does not store xattrs.
    if (size == 0) {
        // Size query: reply with the total list length (0).
        fuse_reply_xattr(req, 0);
    } else {
        // Name-list query: the reply payload is the raw list of
        // NUL-terminated names; empty means an empty reply. (Reusing
        // fuse_reply_xattr here would inject a 16-byte header that the
        // kernel's fuse_verify_xattr_list rejects with -EIO.)
        fuse_reply_buf(req, nullptr, 0);
    }
}

void VhsfsFuse::on_getxattr(fuse_req_t req, fuse_ino_t ino,
                            const char *name, size_t size) {
    (void)ino;
    (void)name;
    (void)size;
    fuse_reply_err(req, ENODATA);
}

int VhsfsFuse::run(const std::string &mountpoint, bool foreground,
                   bool debug, int nthreads,
                   const std::vector<std::string> &extra) {
    kOps.init = vhsfs_tr_init;
    kOps.destroy = vhsfs_tr_destroy;
    kOps.lookup = vhsfs_tr_lookup;
    kOps.forget = vhsfs_tr_forget;
    kOps.forget_multi = vhsfs_tr_forget_multi;
    kOps.getattr = vhsfs_tr_getattr;
    kOps.readdir = vhsfs_tr_readdir;
    kOps.open = vhsfs_tr_open;
    kOps.opendir = vhsfs_tr_open;
    kOps.read = vhsfs_tr_read;
    kOps.release = vhsfs_tr_release;
    kOps.releasedir = vhsfs_tr_release;
    kOps.readlink = vhsfs_tr_readlink;
    kOps.statfs = vhsfs_tr_statfs;
    kOps.listxattr = vhsfs_tr_listxattr;
    kOps.getxattr = vhsfs_tr_getxattr;

    struct fuse_args args = FUSE_ARGS_INIT(0, nullptr);
    (void)fuse_opt_add_arg(&args, "vhsfs-mount");
    (void)fuse_opt_add_arg(&args, "-o");
    (void)fuse_opt_add_arg(&args, "ro");
    if (debug) {
        (void)fuse_opt_add_arg(&args, "-o");
        (void)fuse_opt_add_arg(&args, "debug");
    }
    for (const auto &arg : extra)
        (void)fuse_opt_add_arg(&args, arg.c_str());

    struct fuse_session *se =
        fuse_session_new(&args, &kOps, sizeof(kOps), this);
    if (se == nullptr) {
        std::fprintf(stderr, "vhsfs: fuse_session_new failed\n");
        fuse_opt_free_args(&args);
        return 1;
    }
    if (fuse_set_signal_handlers(se) != 0) {
        std::fprintf(stderr, "vhsfs: fuse_set_signal_handlers failed\n");
        fuse_session_destroy(se);
        fuse_opt_free_args(&args);
        return 1;
    }
    if (fuse_session_mount(se, mountpoint.c_str()) != 0) {
        std::fprintf(stderr, "vhsfs: cannot mount %s (is it created and "
                             "writable by your user?)\n",
                     mountpoint.c_str());
        fuse_remove_signal_handlers(se);
        fuse_session_destroy(se);
        fuse_opt_free_args(&args);
        return 1;
    }
    // Daemonise only after mounting so relative mountpoints resolve
    // against the caller's working directory and mount errors surface.
    if (fuse_daemonize(foreground ? 1 : 0) != 0) {
        std::fprintf(stderr, "vhsfs: fuse_daemonize failed\n");
        fuse_session_unmount(se);
        fuse_remove_signal_handlers(se);
        fuse_session_destroy(se);
        fuse_opt_free_args(&args);
        return 1;
    }
    struct fuse_loop_config lc = {};
    lc.max_idle_threads = (unsigned)nthreads;
    const int rc = fuse_session_loop_mt(se, &lc);
    fuse_session_unmount(se);
    fuse_remove_signal_handlers(se);
    fuse_session_destroy(se);
    fuse_opt_free_args(&args);
    return rc == 0 ? 0 : 1;
}

} // namespace vhsfs
