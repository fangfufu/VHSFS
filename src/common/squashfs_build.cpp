// SPDX-License-Identifier: GPL-3.0-or-later
// SquashFS 4.0 image builder on top of libsquashfs (squashfs-tools-ng
// 1.3.2 writer API). The writer sequence is a verbatim port of
// lib/common/writer/{init,serialize_fstree,finish}.c plus the inode
// numbering from lib/fstree/post_process.c, operating on an in-memory
// sqfs_file_t. See Planning/SUBPLAN-squashfs-builder.md.

#include "vhsfs/squashfs_build.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <sqfs/block_processor.h>
#include <sqfs/block_writer.h>
#include <sqfs/compressor.h>
#include <sqfs/dir_writer.h>
#include <sqfs/error.h>
#include <sqfs/frag_table.h>
#include <sqfs/id_table.h>
#include <sqfs/inode.h>
#include <sqfs/io.h>
#include <sqfs/meta_writer.h>
#include <sqfs/super.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace vhsfs {

namespace {

// Throwing wrappers -----------------------------------------------------

[[noreturn]] void throw_sqfs(const std::string &op, int ret) {
    throw std::runtime_error(op + " failed: SQFS error " +
                             std::to_string(ret));
}

void check_sqfs(const std::string &op, int ret) {
    if (ret != 0)
        throw_sqfs(op, ret);
}

[[noreturn]] void throw_sys(const std::string &op,
                            const std::string &path) {
    throw std::runtime_error(op + " " + path + ": " +
                             std::strerror(errno));
}

// In-memory sqfs_file_t ---------------------------------------------------

struct MemFile {
    sqfs_file_t file;
    std::vector<std::uint8_t> buf;
};

int mem_read_at(sqfs_file_t *f, sqfs_u64 offset, void *dst, size_t size) {
    const MemFile *self = reinterpret_cast<const MemFile *>(f);
    if (offset > self->buf.size() ||
        size > self->buf.size() - static_cast<size_t>(offset))
        return SQFS_ERROR_OUT_OF_BOUNDS;
    std::memcpy(dst, self->buf.data() + offset, size);
    return 0;
}

int mem_write_at(sqfs_file_t *f, sqfs_u64 offset, const void *src,
                 size_t size) {
    MemFile *self = reinterpret_cast<MemFile *>(f);
    const sqfs_u64 end = offset + static_cast<sqfs_u64>(size);
    if (end > self->buf.size())
        self->buf.resize(static_cast<size_t>(end), 0);
    std::memcpy(self->buf.data() + offset, src, size);
    return 0;
}

sqfs_u64 mem_get_size(const sqfs_file_t *f) {
    const MemFile *self = reinterpret_cast<const MemFile *>(f);
    return self->buf.size();
}

int mem_truncate(sqfs_file_t *f, sqfs_u64 size) {
    MemFile *self = reinterpret_cast<MemFile *>(f);
    self->buf.resize(static_cast<size_t>(size));
    return 0;
}

void mem_destroy(sqfs_object_t *obj) {
    delete reinterpret_cast<MemFile *>(obj);
}

MemFile *open_mem_file() {
    auto *self = new (std::nothrow) MemFile{};
    if (self == nullptr)
        throw std::runtime_error("out of memory (MemFile)");
    self->file.base.destroy = mem_destroy;
    self->file.base.copy = nullptr; // writer files are not copyable
    self->file.read_at = mem_read_at;
    self->file.write_at = mem_write_at;
    self->file.get_size = mem_get_size;
    self->file.truncate = mem_truncate;
    return self;
}

// File-descriptor sqfs_file_t ----------------------------------------------

struct FdFile {
    sqfs_file_t file;
    int fd = -1;
};

int fd_read_at(sqfs_file_t *f, sqfs_u64 offset, void *dst, size_t size) {
    const FdFile *self = reinterpret_cast<const FdFile *>(f);
    auto *out = static_cast<std::uint8_t *>(dst);
    size_t done = 0;
    while (done < size) {
        const ssize_t n = ::pread(
            self->fd, out + done, size - done,
            static_cast<off_t>(offset + static_cast<sqfs_u64>(done)));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return SQFS_ERROR_IO;
        }
        if (n == 0)
            return SQFS_ERROR_OUT_OF_BOUNDS;
        done += static_cast<size_t>(n);
    }
    return 0;
}

int fd_write_at(sqfs_file_t *f, sqfs_u64 offset, const void *src,
                size_t size) {
    const FdFile *self = reinterpret_cast<const FdFile *>(f);
    const auto *in = static_cast<const std::uint8_t *>(src);
    size_t done = 0;
    while (done < size) {
        const ssize_t n = ::pwrite(
            self->fd, in + done, size - done,
            static_cast<off_t>(offset + static_cast<sqfs_u64>(done)));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return SQFS_ERROR_IO;
        }
        done += static_cast<size_t>(n);
    }
    return 0;
}

sqfs_u64 fd_get_size(const sqfs_file_t *f) {
    const FdFile *self = reinterpret_cast<const FdFile *>(f);
    struct stat st{};
    if (::fstat(self->fd, &st) != 0)
        return 0;
    return static_cast<sqfs_u64>(st.st_size);
}

int fd_truncate(sqfs_file_t *f, sqfs_u64 size) {
    const FdFile *self = reinterpret_cast<const FdFile *>(f);
    if (::ftruncate(self->fd, static_cast<off_t>(size)) != 0)
        return SQFS_ERROR_IO;
    return 0;
}

void fd_destroy(sqfs_object_t *obj) {
    delete reinterpret_cast<FdFile *>(obj);
}

FdFile *open_fd_file(int fd) {
    auto *self = new (std::nothrow) FdFile{};
    if (self == nullptr)
        throw std::runtime_error("out of memory (FdFile)");
    self->fd = fd;
    self->file.base.destroy = fd_destroy;
    self->file.base.copy = nullptr;
    self->file.read_at = fd_read_at;
    self->file.write_at = fd_write_at;
    self->file.get_size = fd_get_size;
    self->file.truncate = fd_truncate;
    return self;
}

// Input tree ---------------------------------------------------------------

struct TreeNode {
    std::string name; // base name ("" for the root)
    std::string path; // absolute path
    std::uint32_t mode = 0; // full st_mode including S_IFMT
    std::uint32_t uid = 0, gid = 0, mtime = 0, nlink = 1;
    std::uint64_t size = 0;
    std::uint64_t dev_ino_key = 0;
    std::uint64_t dev_id = 0;
    std::string symlink_target;
    std::uint32_t devno = 0;

    std::vector<TreeNode *> children; // sorted by name (strcmp)
    TreeNode *parent = nullptr;
    bool hardlink_resolved = false; // alias, no data of its own
    TreeNode *hardlink_target = nullptr;

    std::uint32_t inode_num = 0;
    std::uint64_t inode_ref = 0;
    sqfs_inode_generic_t *file_inode = nullptr; // block processor output
};

TreeNode *make_node(const std::string &name, const std::string &path,
                    const struct stat &sb, bool from_lstat) {
    TreeNode *n = new TreeNode();
    n->name = name;
    n->path = path;
    n->mode = static_cast<std::uint32_t>(sb.st_mode);
    n->uid = sb.st_uid;
    n->gid = sb.st_gid;
    n->mtime = static_cast<std::uint32_t>(sb.st_mtime);
    n->nlink = static_cast<std::uint32_t>(sb.st_nlink);
    n->size = sb.st_size;
    n->dev_id = sb.st_dev;
    n->dev_ino_key = sb.st_ino;
    (void)from_lstat;
    return n;
}

void read_symlink_target(TreeNode *n) {
    std::string buf(4096, '\0');
    for (;;) {
        ssize_t got = ::readlink(n->path.c_str(), buf.data(), buf.size());
        if (got < 0)
            throw_sys("readlink", n->path);
        if (static_cast<size_t>(got) < buf.size()) {
            n->symlink_target.assign(buf.data(), static_cast<size_t>(got));
            return;
        }
        buf.resize(buf.size() * 2);
    }
}

// Recursively fill `dir`'s children (sorted) and deduplicate hard links
// by (st_dev, st_ino). `seen` maps key -> first occurrence.
void walk_dir(TreeNode *dir, std::map<std::pair<std::uint64_t,
                                               std::uint64_t>,
                                      TreeNode *> &seen) {
    std::vector<TreeNode *> entries;
    for (const auto &de : fs::directory_iterator(dir->path)) {
        const std::string cpath = de.path().string();
        const fs::file_status st = de.symlink_status();
        const bool is_link = fs::is_symlink(st);

        struct stat sb{};
        const int rc = is_link ? ::lstat(cpath.c_str(), &sb)
                               : ::stat(cpath.c_str(), &sb);
        if (rc != 0)
            throw_sys("stat", cpath);

        TreeNode *n = make_node(de.path().filename().string(), cpath, sb,
                                is_link);
        n->parent = dir;

        const auto key = std::make_pair(n->dev_id, n->dev_ino_key);
        const bool known = seen.find(key) != seen.end();

        if (S_ISDIR(sb.st_mode)) {
            if (known)
                throw std::runtime_error(
                    "directory hard link (bind mount) not supported: " +
                    cpath);
            seen[key] = n;
            entries.push_back(n);
        } else if (S_ISREG(sb.st_mode)) {
            if (known && sb.st_nlink > 1) {
                n->hardlink_resolved = true;
                n->hardlink_target = seen[key];
            } else {
                seen[key] = n;
            }
            entries.push_back(n);
        } else if (S_ISLNK(sb.st_mode)) {
            read_symlink_target(n);
            entries.push_back(n);
        } else if (S_ISFIFO(sb.st_mode) || S_ISSOCK(sb.st_mode) ||
                   S_ISCHR(sb.st_mode) || S_ISBLK(sb.st_mode)) {
            if (S_ISCHR(sb.st_mode) || S_ISBLK(sb.st_mode))
                n->devno = static_cast<std::uint32_t>(sb.st_rdev);
            entries.push_back(n);
        } else {
            throw std::runtime_error("unsupported file type: " + cpath);
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const TreeNode *a, const TreeNode *b) {
                  return std::strcmp(a->name.c_str(), b->name.c_str()) < 0;
              });
    for (TreeNode *n : entries)
        dir->children.push_back(n);
    for (TreeNode *n : dir->children)
        if (S_ISDIR(n->mode) && !n->hardlink_resolved)
            walk_dir(n, seen);
}

// Inode numbering: port of alloc_inode_num_dfs + map_inodes_dfs +
// reorder_hard_links from lib/fstree/post_process.c. `out_bynum` receives
// the final serialisation table, out_bynum[i] = node with inode_num i+1.
size_t number_inodes(TreeNode *root, std::vector<TreeNode *> &out_bynum) {
    size_t unique = 0;
    std::function<void(TreeNode *)> alloc = [&](TreeNode *d) {
        bool has_subdirs = false;
        for (TreeNode *c : d->children)
            if (S_ISDIR(c->mode)) {
                has_subdirs = true;
                break;
            }
        if (has_subdirs)
            for (TreeNode *c : d->children)
                if (S_ISDIR(c->mode))
                    alloc(c);
        for (TreeNode *c : d->children)
            if (!c->hardlink_resolved)
                c->inode_num = static_cast<std::uint32_t>(++unique);
    };
    alloc(root);
    root->inode_num = static_cast<std::uint32_t>(++unique);

    out_bynum.resize(unique);
    std::function<void(TreeNode *)> map_inodes = [&](TreeNode *n) {
        if (n->hardlink_resolved)
            return;
        out_bynum[n->inode_num - 1] = n;
        if (S_ISDIR(n->mode))
            for (TreeNode *c : n->children)
                map_inodes(c);
    };
    map_inodes(root);

    // Port of reorder_hard_links: move a hard link target ahead of the
    // directory that references it so the target's inode_ref is already
    // captured when the directory entries are serialised.
    for (size_t i = 0; i < out_bynum.size(); ++i) {
        TreeNode *d = out_bynum[i];
        if (!S_ISDIR(d->mode))
            continue;
        for (TreeNode *it : d->children) {
            if (!it->hardlink_resolved)
                continue;
            TreeNode *tgt = it->hardlink_target;
            const size_t tgt_idx = tgt->inode_num - 1;
            if (tgt_idx <= i)
                continue;
            for (size_t j = tgt_idx; j > i; --j) {
                out_bynum[j] = out_bynum[j - 1];
                out_bynum[j]->inode_num += 1;
            }
            out_bynum[i] = tgt;
            tgt->inode_num = static_cast<std::uint32_t>(i + 1);
            ++i;
        }
    }
    return unique;
}

// Directory nlink = 2 + number of subdirectories.
std::uint32_t dir_nlink(const TreeNode *d) {
    std::uint32_t n = 2;
    for (const TreeNode *c : d->children)
        if (S_ISDIR(c->mode) && !c->hardlink_resolved)
            ++n;
    return n;
}

} // namespace

int squashfs_compressor_id(const std::string &name) {
    if (name == "zstd")
        return SQFS_COMP_ZSTD;
    if (name == "xz")
        return SQFS_COMP_XZ;
    if (name == "lz4")
        return SQFS_COMP_LZ4;
    if (name == "gzip")
        return SQFS_COMP_GZIP;
    return 0;
}

bool is_squashfs(const std::uint8_t *data, size_t len) {
    if (len < 4)
        return false;
    return std::memcmp(data, "hsqs", 4) == 0;
}

void build_squashfs_into(const std::string &root_dir,
                         const SquashFSOptions &opts, sqfs_file_t *file) {
    const int comp_id = squashfs_compressor_id(opts.compressor);
    if (comp_id == 0)
        throw std::runtime_error("unknown SquashFS compressor: " +
                                 opts.compressor);
    if (opts.block_size < SQFS_MIN_BLOCK_SIZE ||
        opts.block_size > SQFS_MAX_BLOCK_SIZE ||
        (opts.block_size & (opts.block_size - 1)) != 0)
        throw std::runtime_error("invalid SquashFS block size");

    // 1. Walk the input tree.
    struct stat sb{};
    if (::stat(root_dir.c_str(), &sb) != 0)
        throw_sys("stat", root_dir);
    if (!S_ISDIR(sb.st_mode))
        throw std::runtime_error("not a directory: " + root_dir);

    TreeNode root;
    root.path = fs::absolute(root_dir).string();
    root.mode = static_cast<std::uint32_t>(sb.st_mode);
    root.uid = sb.st_uid;
    root.gid = sb.st_gid;
    root.mtime = static_cast<std::uint32_t>(sb.st_mtime);
    root.dev_id = sb.st_dev;
    root.dev_ino_key = sb.st_ino;

    std::map<std::pair<std::uint64_t, std::uint64_t>, TreeNode *> seen;
    seen[std::make_pair(root.dev_id, root.dev_ino_key)] = &root;
    walk_dir(&root, seen);

    std::vector<TreeNode *> bynum;
    const size_t unique_count = number_inodes(&root, bynum);

    // 2. Writer init (mirrors sqfs_writer_init).

    struct Clean {
        sqfs_compressor_t *cmp = nullptr, *uncmp = nullptr;
        sqfs_block_writer_t *bw = nullptr;
        sqfs_frag_table_t *ft = nullptr;
        sqfs_block_processor_t *bp = nullptr;
        sqfs_id_table_t *it = nullptr;
        sqfs_meta_writer_t *im = nullptr, *dm = nullptr;
        sqfs_dir_writer_t *dw = nullptr;
    } clean;

    sqfs_compressor_config_t ccfg{};
    check_sqfs("sqfs_compressor_config_init",
               sqfs_compressor_config_init(&ccfg,
                                          static_cast<SQFS_COMPRESSOR>(comp_id),
                                          opts.block_size, 0));
    check_sqfs("sqfs_compressor_create",
               sqfs_compressor_create(&ccfg, &clean.cmp));
    ccfg.flags |= SQFS_COMP_FLAG_UNCOMPRESS;
    check_sqfs("sqfs_compressor_create (uncmp)",
               sqfs_compressor_create(&ccfg, &clean.uncmp));

    sqfs_super_t super{};
    check_sqfs("sqfs_super_init",
               sqfs_super_init(&super, opts.block_size, root.mtime,
                               static_cast<SQFS_COMPRESSOR>(comp_id)));
    check_sqfs("sqfs_super_write", sqfs_super_write(&super, file));

    const int wopt = clean.cmp->write_options(clean.cmp, file);
    if (wopt < 0)
        throw_sqfs("compressor write_options", wopt);
    if (wopt > 0)
        super.flags |= SQFS_FLAG_COMPRESSOR_OPTIONS;

    clean.bw = sqfs_block_writer_create(file, SQFS_DEVBLK_SIZE, 0);
    if (clean.bw == nullptr)
        throw std::runtime_error("sqfs_block_writer_create failed");
    clean.ft = sqfs_frag_table_create(0);
    if (clean.ft == nullptr)
        throw std::runtime_error("sqfs_frag_table_create failed");

    sqfs_block_processor_desc_t bpd{};
    bpd.size = sizeof(bpd);
    bpd.max_block_size = static_cast<sqfs_u32>(opts.block_size);
    bpd.num_workers = 0; // synchronous: deterministic ordering
    bpd.max_backlog = 0;
    bpd.cmp = clean.cmp;
    bpd.wr = clean.bw;
    bpd.tbl = clean.ft;
    bpd.file = file;
    bpd.uncmp = clean.uncmp;
    check_sqfs("sqfs_block_processor_create_ex",
               sqfs_block_processor_create_ex(&bpd, &clean.bp));

    clean.it = sqfs_id_table_create(0);
    if (clean.it == nullptr)
        throw std::runtime_error("sqfs_id_table_create failed");

    clean.im = sqfs_meta_writer_create(file, clean.cmp, 0);
    if (clean.im == nullptr)
        throw std::runtime_error("sqfs_meta_writer_create (inode) failed");
    clean.dm = sqfs_meta_writer_create(file, clean.cmp,
                                       SQFS_META_WRITER_KEEP_IN_MEMORY);
    if (clean.dm == nullptr)
        throw std::runtime_error("sqfs_meta_writer_create (dir) failed");
    clean.dw = sqfs_dir_writer_create(clean.dm, 0);
    if (clean.dw == nullptr)
        throw std::runtime_error("sqfs_dir_writer_create failed");

    // 3. Pack regular files (pre-order DFS, like file_list_dfs).
    std::function<void(TreeNode *)> pack_files = [&](TreeNode *n) {
        if (S_ISREG(n->mode) && !n->hardlink_resolved) {
            std::ifstream in(n->path, std::ios::binary);
            if (!in)
                throw_sys("open", n->path);
            // The block processor keeps a pointer to this slot and may
            // reallocate the inode behind it whenever it processes a
            // queued block (set_block_size() in backend.c writes the new
            // address back through **blk->inode). That can still happen
            // during sqfs_block_processor_finish(), so the slot must out-
            // live the processor: pass the node's own field, not a local.
            check_sqfs("sqfs_block_processor_begin_file",
                       sqfs_block_processor_begin_file(clean.bp,
                                                       &n->file_inode,
                                                       nullptr, 0));
            char buf[1 << 20];
            for (;;) {
                in.read(buf, sizeof(buf));
                const std::streamsize got = in.gcount();
                if (got > 0) {
                    check_sqfs("sqfs_block_processor_append",
                               sqfs_block_processor_append(clean.bp, buf,
                                                           static_cast<size_t>(got)));
                }
                if (!in)
                    break;
            }
            check_sqfs("sqfs_block_processor_end_file",
                       sqfs_block_processor_end_file(clean.bp));
        }
        if (S_ISDIR(n->mode))
            for (TreeNode *c : n->children)
                pack_files(c);
    };
    pack_files(&root);
    check_sqfs("sqfs_block_processor_finish",
               sqfs_block_processor_finish(clean.bp));

    // 4. Serialise inodes + directories (port of sqfs_serialize_fstree).
    super.inode_count = static_cast<sqfs_u32>(unique_count);
    super.inode_table_start = file->get_size(file);

    std::function<void(TreeNode *)> serialise_node = [&](TreeNode *n) {
        sqfs_inode_generic_t *inode = nullptr;

        if (S_ISDIR(n->mode)) {
            check_sqfs("sqfs_dir_writer_begin",
                       sqfs_dir_writer_begin(clean.dw, 0));
            for (TreeNode *c : n->children) {
                const TreeNode *tgt = c->hardlink_resolved
                                          ? c->hardlink_target
                                          : c;
                check_sqfs(
                    "sqfs_dir_writer_add_entry",
                    sqfs_dir_writer_add_entry(
                        clean.dw, c->name.c_str(), tgt->inode_num,
                        tgt->inode_ref,
                        static_cast<sqfs_u16>(tgt->mode & 0xFFFF)));
            }
            check_sqfs("sqfs_dir_writer_end",
                       sqfs_dir_writer_end(clean.dw));
            inode = sqfs_dir_writer_create_inode(
                clean.dw, 0, 0xFFFFFFFF,
                n->parent == nullptr ? 0 : n->parent->inode_num);
            if (inode == nullptr)
                throw std::runtime_error(
                    "sqfs_dir_writer_create_inode failed");
            if (inode->base.type == SQFS_INODE_DIR)
                inode->data.dir.nlink = dir_nlink(n);
            else
                inode->data.dir_ext.nlink = dir_nlink(n);
        } else if (S_ISREG(n->mode)) {
            inode = n->file_inode;
            n->file_inode = nullptr;
            if (inode->base.type == SQFS_INODE_FILE && n->nlink > 1)
                check_sqfs("sqfs_inode_make_extended",
                           sqfs_inode_make_extended(inode));
            inode->data.file_ext.nlink = n->nlink;
        } else {
            const size_t extra = n->symlink_target.size();
            inode = static_cast<sqfs_inode_generic_t *>(
                std::calloc(1, sizeof(*inode) + extra));
            if (inode == nullptr)
                throw std::runtime_error("out of memory (inode)");
            inode->base.type = SQFS_INODE_SLINK;
            inode->data.slink.nlink = 1;
            inode->data.slink.target_size =
                static_cast<sqfs_u32>(extra);
            std::memcpy(inode->extra, n->symlink_target.data(), extra);
            if (S_ISFIFO(n->mode) || S_ISSOCK(n->mode)) {
                inode->base.type = S_ISFIFO(n->mode) ? SQFS_INODE_FIFO
                                                     : SQFS_INODE_SOCKET;
                inode->data.ipc.nlink = 1;
            } else if (S_ISCHR(n->mode) || S_ISBLK(n->mode)) {
                inode->base.type = S_ISCHR(n->mode) ? SQFS_INODE_CDEV
                                                    : SQFS_INODE_BDEV;
                inode->data.dev.nlink = 1;
                inode->data.dev.devno = n->devno;
            }
        }

        inode->base.mode = static_cast<sqfs_u16>(n->mode & 0xFFFF);
        inode->base.mod_time = n->mtime;
        inode->base.inode_number = n->inode_num;
        check_sqfs("sqfs_inode_set_xattr_index",
                   sqfs_inode_set_xattr_index(inode, 0xFFFFFFFF));
        if (!S_ISDIR(n->mode))
            check_sqfs("sqfs_inode_make_basic",
                       sqfs_inode_make_basic(inode));
        check_sqfs("sqfs_id_table_id_to_index (uid)",
                   sqfs_id_table_id_to_index(clean.it, n->uid,
                                             &inode->base.uid_idx));
        check_sqfs("sqfs_id_table_id_to_index (gid)",
                   sqfs_id_table_id_to_index(clean.it, n->gid,
                                             &inode->base.gid_idx));

        sqfs_u64 blk = 0;
        sqfs_u32 off = 0;
        sqfs_meta_writer_get_position(clean.im, &blk, &off);
        n->inode_ref = (blk << 16) | off;
        check_sqfs("sqfs_meta_writer_write_inode",
                   sqfs_meta_writer_write_inode(clean.im, inode));
        free(inode);
    };

    // Inode number order == serialisation order (bynum was reordered by
    // number_inodes so hard link targets precede their referencing dirs).
    for (TreeNode *n : bynum)
        serialise_node(n);

    check_sqfs("sqfs_meta_writer_flush (inode)",
               sqfs_meta_writer_flush(clean.im));
    check_sqfs("sqfs_meta_writer_flush (dir)",
               sqfs_meta_writer_flush(clean.dm));

    super.root_inode_ref = root.inode_ref;
    super.directory_table_start = file->get_size(file);
    check_sqfs("sqfs_meta_write_write_to_file",
               sqfs_meta_write_write_to_file(clean.dm));

    // 5. Tables and final super block (port of sqfs_writer_finish).
    check_sqfs("sqfs_frag_table_write",
               sqfs_frag_table_write(clean.ft, file, &super, clean.cmp));
    check_sqfs("sqfs_id_table_write",
               sqfs_id_table_write(clean.it, file, &super, clean.cmp));

    super.bytes_used = file->get_size(file);
    check_sqfs("sqfs_super_write (final)", sqfs_super_write(&super, file));

    // Pad to a multiple of the device block size (mkfs default).
    const sqfs_u64 used = super.bytes_used;
    if (used % SQFS_DEVBLK_SIZE != 0) {
        const size_t pad =
            static_cast<size_t>(SQFS_DEVBLK_SIZE - used % SQFS_DEVBLK_SIZE);
        std::vector<std::uint8_t> zeros(pad, 0);
        check_sqfs("pad write", file->write_at(file, used, zeros.data(),
                                               zeros.size()));
    }

    // 6. Tear down (order does not matter; caller owns `file`).
    free(root.file_inode);
    std::function<void(TreeNode *)> destroy_tree = [&](TreeNode *n) {
        free(n->file_inode);
        for (TreeNode *c : n->children)
            destroy_tree(c);
        delete n;
    };
    // The root was allocated on the stack; children are heap.
    for (TreeNode *c : root.children)
        destroy_tree(c);

    if (clean.dw != nullptr)
        sqfs_destroy(clean.dw);
    if (clean.dm != nullptr)
        sqfs_destroy(clean.dm);
    if (clean.im != nullptr)
        sqfs_destroy(clean.im);
    if (clean.it != nullptr)
        sqfs_destroy(clean.it);
    if (clean.bp != nullptr)
        sqfs_destroy(clean.bp);
    if (clean.ft != nullptr)
        sqfs_destroy(clean.ft);
    if (clean.bw != nullptr)
        sqfs_destroy(clean.bw);
    if (clean.uncmp != nullptr)
        sqfs_destroy(clean.uncmp);
    if (clean.cmp != nullptr)
        sqfs_destroy(clean.cmp);
}

std::vector<std::uint8_t> build_squashfs(const std::string &root_dir,
                                         const SquashFSOptions &opts) {
    MemFile *mf = open_mem_file();
    try {
        build_squashfs_into(root_dir, opts, &mf->file);
    } catch (...) {
        sqfs_destroy(mf);
        throw;
    }
    std::vector<std::uint8_t> out = std::move(mf->buf);
    sqfs_destroy(mf);
    return out;
}

std::uint64_t build_squashfs_fd(const std::string &root_dir,
                                const SquashFSOptions &opts, int fd) {
    if (::ftruncate(fd, 0) != 0)
        throw_sys("ftruncate", "temp squashfs");
    FdFile *ff = open_fd_file(fd);
    try {
        build_squashfs_into(root_dir, opts, &ff->file);
    } catch (...) {
        sqfs_destroy(ff);
        throw;
    }
    const std::uint64_t size = ff->file.get_size(&ff->file);
    sqfs_destroy(ff);
    return size;
}

} // namespace vhsfs
