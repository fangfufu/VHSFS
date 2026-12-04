# Sub-plan: SquashFS Image Builder (encoder side)

Goal: produce a valid SquashFS 4.0 image in memory from an input directory using
only `libsquashfs` (squashfs-tools-ng 1.3.2) writer APIs, no root, no loopback.
Output: `std::vector<uint8_t>`.

## In-memory `sqfs_file_t`

Implement a C callback struct over a growable `std::vector<uint8_t>`:

- `read_at`: slice-copy from buffer (return `SQFS_ERROR_IO` on overrun).
- `write_at`: grow buffer if `offset + size > cur` (zero-fill gap), copy in.
- `get_size`: buffer size.
- `truncate`: resize.

Pass with `SQFS_FILE_OPEN_READ_ONLY` cleared (writer mode). Note the struct
extends `sqfs_object_t` (destroy/copy function pointers): set `destroy` to a
no-op that frees nothing (we own it), `copy` to NULL.

## Layout to produce (classic SquashFS 4.0 order)

1. Super block placeholder (96 bytes) at offset 0.
1. Data blocks (via `sqfs_block_processor` + `sqfs_block_writer` on the
   in-memory file, `devblksz` = 4096, alignment on).
1. Inode table: `sqfs_meta_writer` (`imw`) — all file/symlink inodes, then
   directory inodes (dir writer fills the *dir* meta writer `dmw`; dir inodes
   themselves are written to `imw`).
1. Dir table: `dmw` blocks.
1. Fragment table: `sqfs_frag_table_write` (block processor owns the table).
1. ID table: `sqfs_id_table_write`.
1. Super block final fields + `sqfs_super_write`.

## Procedure (mirrors mkfs_squashfs-ng)

1. `sqfs_compressor_config_init(&cfg, id, block_size, 0)` then
   `sqfs_compressor_create(&cfg, &cmp)` (id from `--sqfs-comp`, default
   `SQFS_COMP_ZSTD`).
1. Walk input tree once (sorted, deterministic): assign inode numbers (root = 1,
   then pre-order). Record: path, type, mode, uid, gid, mtime, size; for
   symlinks the target.
1. `sqfs_block_processor_create(block_size, cmp, 0 workers, 0 backlog, bw, frag_tbl)`
   — synchronous processing keeps ordering trivial.
1. `sqfs_block_writer_create(file, 4096, 0)`,
   `sqfs_frag_table_create(SQFS_FRAG_TABLE_ALL_FLAGS?)` — verify flag name
   against header before coding.
1. For each **file** (pre-order): `begin_file(&inode, NULL, 0)`, `append()` in 1
   MiB chunks, `end_file()`. Inode numbers: set `inode->base.inode_number`,
   uid/gid index via `sqfs_id_table_id_to_index`, mode/mtime. Then
   `sqfs_meta_writer_write_inode(imw, inode)` — **capture position *before*
   writing** with `sqfs_meta_writer_get_position` to build the inode reference
   `(block_start << 16) | offset`; record ref for the dir entry.
1. For each **symlink**: build `sqfs_inode_generic_t` manually (type SLINK,
   extra = target bytes, `payload_bytes_used = size`), write inode as above.
1. For each **directory** (pre-order): `sqfs_dir_writer_begin(dwr, 0)`,
   `add_entry` per child (ASCIIbetical — libsquashfs requires sorted names; the
   walk order must match), `end()`,
   `create_inode(dwr, hlinks = nsubdirs+1, 0xFFFFFFFF, parent_ino)`, fill base
   fields, write inode to `imw`, record ref. *Open question*: how the ext-dir
   index bytes reach the inode table in 1.3.2 (docs mention
   `sqfs_dir_writer_write_index`, absent from the 1.3.2 headers). Resolve by
   checking the 1.3.2 source; fallback: write index entries ourselves to `imw`
   immediately after `write_inode` using the index data exposed by the dir
   writer (or keep dirs small enough to avoid ext inodes — NOT acceptable, must
   be robust).
1. `sqfs_block_processor_finish(proc)`.
1. Finalise super: `inode_count`, `fragment_entry_count`, `id_count`,
   `bytes_used` = file size, table starts captured as each writer finished
   (`imw`/`dmw` block start positions, frag/id table return values);
   `sqfs_super_write`.
1. Sanity: read back with the *reader* APIs (`sqfs_super_read`,
   `sqfs_dir_reader_get_root_inode`, walk) inside `--verify` path.

## Verification strategy

- Unit-level: build small trees (empty dir, one file, nested dirs, symlink,
  > 256 entries to force ext dir inode + index, file > block size, empty file)
  > and diff-mount with system `unsquashfs-ng`/`unsquashfs` to confirm
  > byte-identical extraction.
- Full round-trip is covered by `vhsfs-encode --verify` + e2e test.

## RESOLVED — exact recipe from squashfs-tools-ng 1.3.2 source (verified)

Reference files (tarball v1.3.2, repo AgentD/squashfs-tools-ng):
`lib/common/writer/{init,serialize_fstree,finish}.c`,
`lib/common/data_writer.c`, `bin/gensquashfs/mkfs.c`,
`lib/fstree/post_process.c`, `lib/sqfs/unix/io_file.c` (in-mem file semantics).
Cross-checked against the installed Debian 1.3.2-1 headers and `nm -D` on
`libsquashfs.so.1`: `sqfs_dir_writer_write_index` does NOT exist in 1.3.2 (doc
comment only) — the ext-dir index is written internally by
`sqfs_meta_write_write_to_file(dm)`. Open question closed.

Init order:

1. `sqfs_compressor_config_init(&cfg, id, block_size, 0)`,
   `sqfs_compressor_create(&cfg, &cmp)`; then
   `cfg.flags |= SQFS_COMP_FLAG_UNCOMPRESS; sqfs_compressor_create(&cfg, &uncmp)`.
1. `sqfs_super_init(&super, block_size, mtime, id)` →
   `sqfs_super_write(&super, file)` (placeholder at offset 0).
1. `cmp->write_options(cmp, file)`: ret>0 →
   `super.flags |= SQFS_FLAG_COMPRESSOR_OPTIONS`.
1. `sqfs_block_writer_create(file, 4096, 0)`; `sqfs_frag_table_create(0)`.
1. `sqfs_block_processor_create_ex(&desc, &proc)`, desc fields:
   `size, max_block_size, num_workers, max_backlog, cmp, wr, tbl, file, uncmp`
   (sync: workers=0, backlog=0).
1. `sqfs_id_table_create(0)`; `sqfs_meta_writer_create(file, cmp, 0)` → im;
   `sqfs_meta_writer_create(file, cmp, SQFS_META_WRITER_KEEP_IN_MEMORY)` → dm;
   `sqfs_dir_writer_create(dm, 0)`.

File packing: `begin_file(proc, &inode, NULL, 0)` (processor allocates the
inode, type FILE), `append()` chunks, `end_file()`. Last partial block becomes a
fragment automatically (default flags).

Inode numbering (post_process.c `alloc_inode_num_dfs`, exact): per directory D —
(1) if D has any subdir child, recurse into each subdir child (in sorted
child-list order), which numbers that child's subtree but NOT the child itself;
(2) then number ALL of D's direct children (subdirs and non-dirs interleaved) in
sorted child-list (strcmp) order, skipping hard-link-resolved nodes. The root is
numbered after its whole subtree, i.e. last (highest number =
unique_inode_count). Net invariant: every descendant has a smaller number than
its ancestor, so `inode_ref` is set before the parent's `add_entry` runs.
Children must be passed to `sqfs_dir_writer_add_entry` in strcmp order (the dir
writer stores them in the order given; the reader binary-searches).

Serialize (after `sqfs_block_processor_finish(proc)`), from
`serialize_fstree.c`. First `super.inode_count = N` (set in `finish.c` before
the call) and `super.inode_table_start = get_size()`. Then, per node in
`fs->inodes` (number) order:

- file → use the inode pointer the block processor filled; set
  `base.mode/mod_time/inode_number`; if `type==SQFS_INODE_FILE && nlink>1` call
  `sqfs_inode_make_extended` (grows FILE→EXT_FILE, copies fields); then
  `data.file_ext.nlink = nlink` (for a basic FILE with nlink==1 this writes dead
  union padding, harmless — port verbatim).
- symlink → `calloc(sizeof(generic) + target_len)`, `base.type=SLINK`,
  `data.slink.nlink`, `data.slink.target_size=target_len`,
  `memcpy(extra, target, target_len)`.
- dir → `sqfs_dir_writer_begin(dwr, 0)`, `add_entry(name, ino, ref, mode)` per
  sorted child (child ino/ref from the walk), `end()`,
  `create_inode(dwr, 0, 0xFFFFFFFF, parent_ino)` — returns a DIR or DIR_EXT
  inode already referencing the dir-table location (and, for DIR_EXT, the index
  payload); then set `data.dir.nlink` or `data.dir_ext.nlink = nlink`.
- For ALL nodes after the type-specific step:
  `sqfs_inode_set_xattr_index(inode, 0xFFFFFFFF)` (no xattrs);
  `if (xattr_idx==0xFFFFFFFF && !S_ISDIR) sqfs_inode_make_basic(inode)`;
  `sqfs_id_table_id_to_index(idtbl, uid, &base.uid_idx)` and gid likewise;
  `sqfs_meta_writer_get_position(im, &blk, &off)` **before** writing;
  `node_ref = (blk << 16) | off`; `sqfs_meta_writer_write_inode(im, inode)`;
  `free(inode)` (processor-allocated inodes are freed here too). After the loop:
  `flush(im)`, `flush(dm)`; `super.root_inode_ref = root->ref`;
  `super.directory_table_start = get_size()`;
  `sqfs_meta_write_write_to_file(dm)` (note the double-write in the API name;
  this is also what emits the ext-dir index bytes).
- `sqfs_frag_table_write(fragtbl, file, &super, cmp)`;
  `sqfs_id_table_write(idtbl, file, &super, cmp)` (both patch super fields).
- `super.bytes_used = get_size()`; `sqfs_super_write` again. Then pad the
  in-memory file up to a multiple of `devblksize` (4096) — this matches `mkfs`
  default (`no_pad` unset). Padding bytes are NOT counted in `bytes_used`, so
  the reader ignores them.

In-mem `sqfs_file_t`: growable vector; `write_at` zero-fills gaps and grows size
past end (mirrors pwrite semantics of io_file.c); `read_at` returns
`SQFS_ERROR_OUT_OF_BOUNDS` on overrun; `truncate` resizes; `base.destroy` frees
the wrapper; `base.copy` returns NULL.

Hard links: dedup by (st_dev, st_ino) during the walk; the second (and later)
occurrence becomes a "hard-link-resolved" marker pointing at the first node
(skipped by numbering and the file list). Port `reorder_hard_links` verbatim:
iterate the inodes table i = 0..N-1; for each directory slot, for each
hard-link-resolved child, let tgt be its target and tgt_idx its table index; if
tgt_idx > i, shift `inodes[tgt_idx..]` one right (incrementing each shifted
node's inode_num), place tgt at slot i, set `tgt->inode_num = i+1`, continue
with i+1. Guarantees the target is serialised (ref captured) before any
directory referencing it.

Risks retired: inode-ref capture (`get_position` before `write_inode`), sorted
`add_entry`, uid/gid via `sqfs_id_table_id_to_index` — all confirmed against
reference source.
