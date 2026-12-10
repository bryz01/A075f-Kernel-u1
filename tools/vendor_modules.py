#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Put rebuilt kernel modules into copies of the stock module images.

The Galaxy A07 keeps its kernel modules in two images: the ramdisk of
vendor_boot (loaded first, and in recovery mode) and vendor_dlkm (loaded
once the partitions are mounted).

    tools/vendor_modules.py list  IMAGE
    tools/vendor_modules.py check vendor_boot.img vendor_dlkm.img
    tools/vendor_modules.py swap  vendor_dlkm.img --other vendor_boot.img MODULE...
    tools/vendor_modules.py swap  vendor_boot.img --other vendor_dlkm.img MODULE...

list    shows what an image contains.
check   tests the modules of the images against the kernel that was built:
        every symbol a module imports must be exported, with the same CRC,
        by the kernel image or by another module that is loaded.
swap    writes a new image in which the named modules come from the build
        output. Everything else is taken over from the stock image. Modules
        that do not fit where the stock ones were are refused: other name,
        dependencies or symbol CRCs. --other names the second image, so that
        the modules there are checked as well. -n only runs the checks.
        --add MODULE puts a module the phone does not have into vendor_dlkm
        and has it loaded at boot.

The images must be plain files (not sparse, not lz4): vendor_dlkm as an
uncompressed EROFS image, vendor_boot with an LZ4 compressed ramdisk, which is
what Samsung ships for the Galaxy A07. Python 3 is enough for vendor_dlkm;
writing vendor_boot also needs lz4 from the kernel toolchain.

A new vendor_dlkm image holds the filesystem only: the dm-verity hash tree and
the AVB footer of the stock image are not reproduced. A new vendor_boot image
keeps the AVB footer of the stock image, whose hash no longer matches. See
README.md before flashing.
"""

import argparse
import gzip
import hashlib
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_BUILD_DIR = os.path.join(ROOT_DIR, 'out/target/product/a17/obj/KERNEL_OBJ')
TOOLCHAIN_STRIP = os.path.join(
    ROOT_DIR, 'kernel/prebuilts-master/clang/host/linux-x86/clang-r416183b/bin/llvm-strip')
TOOLCHAIN_LZ4 = os.path.join(ROOT_DIR, 'kernel/prebuilts/kernel-build-tools/linux-x86/bin/lz4')

BLKSZ = 4096
SB_OFF = 1024           # the superblock starts 1024 bytes into block 0
SB_SIZE = 128
ISLOT = 32              # inode numbers (nid) count 32-byte slots
EROFS_MAGIC = 0xE0F5E1E2
COMPAT_SB_CHKSUM = 0x1
FLAT_PLAIN, FLAT_INLINE = 0, 2
FT_REG, FT_DIR, FT_SYMLINK = 1, 2, 7
XATTR_PREFIXES = [(1, 'user.'), (2, 'system.posix_acl_access'),
                  (3, 'system.posix_acl_default'), (4, 'trusted.'), (6, 'security.')]


class Error(Exception):
    pass


def roundup(n, m):
    return (n + m - 1) // m * m


def _crc32c_table():
    table = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
        table.append(c)
    return table


_CRC32C = _crc32c_table()


def sb_checksum(block0):
    """crc32c(~0) over the superblock up to the end of block 0, checksum field
    zeroed: fs/erofs/super.c erofs_superblock_csum_verify()."""
    data = bytearray(block0[SB_OFF:BLKSZ])
    data[4:8] = b'\0\0\0\0'
    crc = 0xFFFFFFFF
    for b in data:
        crc = _CRC32C[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc


# ---------------------------------------------------------------------- AVB

AVB_FOOTER_SIZE = 64


def avb_footer(raw, content_end):
    """The AVB footer at the end of a partition image, or None: the size of
    the image it covers and where the vbmeta data is."""
    footer = raw[-AVB_FOOTER_SIZE:]
    if footer[:4] != b'AVBf' or len(raw) < content_end + AVB_FOOTER_SIZE:
        return None
    original, offset, size = struct.unpack_from('>QQQ', footer, 12)
    if not content_end <= original <= offset or offset + size > len(raw) - AVB_FOOTER_SIZE:
        return None
    return dict(original_size=original, vbmeta_offset=offset, vbmeta_size=size)


def verity_root(data, salt):
    """Root hash of the dm-verity tree AVB builds (sha256, 4096-byte blocks)."""
    while True:
        level = b''.join(hashlib.sha256(salt + data[i:i + BLKSZ].ljust(BLKSZ, b'\0')).digest()
                         for i in range(0, len(data), BLKSZ))
        level += b'\0' * (-len(level) % BLKSZ)
        if len(level) <= BLKSZ:
            return hashlib.sha256(salt + level).digest()
        data = level


def avb_intact(raw, avb):
    """Does the image still have the content its own AVB data describes?
    True, False, or None when that cannot be told."""
    try:
        blob = raw[avb['vbmeta_offset']:avb['vbmeta_offset'] + avb['vbmeta_size']]
        if blob[:4] != b'AVB0':
            return None
        auth_size, = struct.unpack_from('>Q', blob, 12)
        desc_offset, desc_size = struct.unpack_from('>QQ', blob, 96)
        pos = 256 + auth_size + desc_offset
        end = pos + desc_size
        while pos + 16 <= end:
            tag, size = struct.unpack_from('>QQ', blob, pos)
            body = blob[pos + 16:pos + 16 + size]
            pos += 16 + size
            if tag == 2:                # hash descriptor: one hash over the image
                image_size, = struct.unpack_from('>Q', body, 0)
                name_len, salt_len, digest_len = struct.unpack_from('>III', body, 40)
                salt = body[116 + name_len:116 + name_len + salt_len]
                digest = body[116 + name_len + salt_len:116 + name_len + salt_len + digest_len]
                if body[8:40].rstrip(b'\0') != b'sha256' or image_size > len(raw):
                    return None
                return hashlib.sha256(salt + raw[:image_size]).digest() == digest
            if tag == 1:                # hashtree descriptor: dm-verity
                image_size, = struct.unpack_from('>Q', body, 4)
                data_block, hash_block = struct.unpack_from('>II', body, 28)
                name_len, salt_len, digest_len = struct.unpack_from('>III', body, 88)
                salt = body[164 + name_len:164 + name_len + salt_len]
                digest = body[164 + name_len + salt_len:164 + name_len + salt_len + digest_len]
                if body[56:88].rstrip(b'\0') != b'sha256' or data_block != BLKSZ or hash_block != BLKSZ \
                   or image_size > len(raw):
                    return None
                return verity_root(raw[:image_size], salt) == digest
    except struct.error:
        pass
    return None


def intact_text(image):
    state = avb_intact(image.raw, image.avb) if image.avb else None
    if state is None:
        return 'no AVB hash to compare the content with'
    return 'content matches the AVB hash stored in the image' if state else \
        'content does NOT match the AVB hash stored in the image: changed before, or damaged'


# ----------------------------------------------------------------- the tree

class Node:
    """A file, directory or symlink with everything the image stores about it."""

    def __init__(self, mode, uid, gid, xattrs, data=b'', children=None):
        self.mode, self.uid, self.gid = mode, uid, gid
        self.xattrs = xattrs            # {'security.selinux': b'...'}
        self.data = data                # file content or symlink target
        self.children = children        # {name: Node} for directories

    def is_dir(self):
        return stat.S_ISDIR(self.mode)

    def walk(self, path=''):
        yield path or '/', self
        if self.is_dir():
            for name in sorted(self.children):
                yield from self.children[name].walk(path + '/' + name)

    def same(self, other):
        if (self.mode, self.uid, self.gid, self.xattrs) != \
           (other.mode, other.uid, other.gid, other.xattrs):
            return False
        if self.is_dir():
            return (sorted(self.children) == sorted(other.children) and
                    all(c.same(other.children[n]) for n, c in self.children.items()))
        return self.data == other.data


# ---------------------------------------------------------------- read EROFS

class ErofsImage:
    """An uncompressed EROFS partition image (vendor_dlkm)."""

    kind = 'vendor_dlkm'

    def __init__(self, path):
        with open(path, 'rb') as f:
            self.raw = f.read()
        self.path = path
        magic4 = self.raw[:4]
        if magic4 == b'\x3a\xff\x26\xed':
            raise Error('%s is an Android sparse image; convert it first: simg2img in.img out.img' % path)
        if magic4 == b'\x04\x22\x4d\x18':
            raise Error('%s is lz4 compressed; unpack it first: lz4 -d in.img.lz4 out.img' % path)
        if len(self.raw) < BLKSZ or struct.unpack_from('<I', self.raw, SB_OFF)[0] != EROFS_MAGIC:
            raise Error('%s is not an EROFS image' % path)
        self.sb = self.raw[SB_OFF:SB_OFF + SB_SIZE]
        (self.feature_compat, blkszbits, _ext, self.root_nid, self.inos, self.build_time, _ns,
         self.blocks, self.meta_blkaddr, self.xattr_blkaddr) = struct.unpack_from('<IBBHQQIIII', self.sb, 8)
        self.feature_incompat, = struct.unpack_from('<I', self.sb, 80)
        if blkszbits != 12:
            raise Error('block size 2^%d is not supported (only 4096)' % blkszbits)
        if self.feature_incompat or _ext:
            raise Error('%s uses EROFS features this tool does not handle (compression or a newer '
                        'layout, feature_incompat %#x)' % (path, self.feature_incompat))
        if self.feature_compat & COMPAT_SB_CHKSUM and \
           struct.unpack_from('<I', self.sb, 4)[0] != sb_checksum(self.raw[:BLKSZ]):
            raise Error('superblock checksum mismatch: %s is damaged' % path)
        self.fs_size = self.blocks * BLKSZ
        if self.fs_size > len(self.raw):
            raise Error('%s is truncated: the filesystem needs %d bytes' % (path, self.fs_size))
        self.avb = avb_footer(self.raw, self.fs_size)
        try:
            self.tree = self._node(self.root_nid, set())
        except (struct.error, IndexError, UnicodeError) as e:
            raise Error('%s: damaged or unsupported EROFS image (%s)' % (path, e))
        self.files = {p: n for p, n in self.tree.walk() if stat.S_ISREG(n.mode)}

    def get(self, path):
        node = self.files.get(path)
        return None if node is None else node.data

    def put(self, path, data):
        self.files[path].data = data

    def add(self, path, data, like):
        """A new file with the owner, mode and labels of the file `like`."""
        model = self.files[like]
        folder = self.tree
        for part in os.path.dirname(path).strip('/').split('/'):
            folder = folder.children[part]
        node = Node(model.mode, model.uid, model.gid, dict(model.xattrs), data=data)
        folder.children[os.path.basename(path)] = node
        self.files[path] = node

    def append(self, path, lines, like):
        """Lines at the end of a text file, which is created if it is missing."""
        text = self.get(path)
        if text is None:
            self.add(path, b'', like)
            text = b''
        if text and not text.endswith(b'\n'):
            text += b'\n'
        self.put(path, text + ''.join(line + '\n' for line in lines).encode('latin1'))

    def _xattr_entry(self, off):
        nlen, index, vlen = struct.unpack_from('<BBH', self.raw, off)
        prefix = dict(XATTR_PREFIXES).get(index)
        if prefix is None:
            raise Error('unknown xattr name index %d' % index)
        name = prefix + self.raw[off + 4:off + 4 + nlen].decode()
        return name, self.raw[off + 4 + nlen:off + 4 + nlen + vlen], roundup(4 + nlen + vlen, 4)

    def _node(self, nid, seen):
        if nid in seen:
            raise Error('directory loop at nid %d' % nid)
        off = self.meta_blkaddr * BLKSZ + nid * ISLOT
        fmt, xcount, mode = struct.unpack_from('<HHH', self.raw, off)
        layout = (fmt >> 1) & 7
        if fmt & 1:                     # extended, 64 bytes
            size, = struct.unpack_from('<Q', self.raw, off + 8)
            blkaddr, _ino, uid, gid = struct.unpack_from('<IIII', self.raw, off + 16)
            nlink, = struct.unpack_from('<I', self.raw, off + 44)
            isize = 64
        else:                           # compact, 32 bytes
            nlink, size, _r, blkaddr, _ino, uid, gid = struct.unpack_from('<HIIIIHH', self.raw, off + 6)
            isize = 32
        xsize = 12 + 4 * (xcount - 1) if xcount else 0
        xattrs = {}
        if xsize:
            xoff = off + isize
            shared = self.raw[xoff + 4]
            for i in range(shared):
                sid, = struct.unpack_from('<I', self.raw, xoff + 12 + 4 * i)
                name, value, _ = self._xattr_entry(self.xattr_blkaddr * BLKSZ + 4 * sid)
                xattrs[name] = value
            pos, end = xoff + 12 + 4 * shared, xoff + xsize
            while pos + 4 <= end:
                name, value, step = self._xattr_entry(pos)
                xattrs[name] = value
                pos += step
        if layout == FLAT_PLAIN:
            data = self.raw[blkaddr * BLKSZ:blkaddr * BLKSZ + size]
        elif layout == FLAT_INLINE:
            full = size // BLKSZ * BLKSZ
            tail = off + isize + xsize
            data = self.raw[blkaddr * BLKSZ:blkaddr * BLKSZ + full] + self.raw[tail:tail + size - full]
        else:
            raise Error('inode %d uses data layout %d, which this tool does not handle' % (nid, layout))
        if len(data) != size:
            raise Error('inode %d points outside the image' % nid)
        if stat.S_ISDIR(mode):
            children = {}
            for blk in range(0, size, BLKSZ):
                chunk = data[blk:blk + BLKSZ]
                count = struct.unpack_from('<H', chunk, 8)[0] // 12
                ents = [struct.unpack_from('<QHBB', chunk, 12 * i) for i in range(count)]
                for i, (cnid, nameoff, _ft, _) in enumerate(ents):
                    end = ents[i + 1][1] if i + 1 < count else len(chunk)
                    name = chunk[nameoff:end].split(b'\0')[0].decode('utf-8', 'surrogateescape')
                    if name not in ('.', '..'):
                        children[name] = self._node(cnid, seen | {nid})
            return Node(mode, uid, gid, xattrs, children=children)
        if stat.S_ISREG(mode):
            if nlink > 1:
                raise Error('hard links are not supported (nid %d)' % nid)
            return Node(mode, uid, gid, xattrs, data=data)
        if stat.S_ISLNK(mode):
            return Node(mode, uid, gid, xattrs, data=data)
        raise Error('inode %d is a device or other special file, which is not supported' % nid)


# --------------------------------------------------------------- write EROFS

def _split_xattr_name(name):
    for index, prefix in sorted(XATTR_PREFIXES, key=lambda p: -len(p[1])):
        if name.startswith(prefix):
            return index, name[len(prefix):].encode()
    raise Error('xattr %s cannot be stored' % name)


def _xattr_entry_bytes(name, value):
    index, suffix = _split_xattr_name(name)
    raw = struct.pack('<BBH', len(suffix), index, len(value)) + suffix + value
    return raw + b'\0' * (roundup(len(raw), 4) - len(raw))


def _dir_blocks(names):
    """Split the sorted entry names of a directory into blocks: every block is
    a self-contained array of dirents followed by the names."""
    blocks, cur, used = [], [], 0
    for name in names:
        need = 12 + len(name)
        if cur and used + need > BLKSZ:
            blocks.append(cur)
            cur, used = [], 0
        cur.append(name)
        used += need
    blocks.append(cur)
    return blocks


def build_image(tree, template_sb, head):
    """Lay out the tree as an uncompressed EROFS image.

    Block 0 holds the superblock and the shared xattrs; inodes (with their
    xattrs and the inlined tail of their data) follow in metadata blocks at
    the start of the image; the full data blocks come last. This is the same
    on-disk format mkfs.erofs produces for the stock image: compact inodes,
    FLAT_INLINE / FLAT_PLAIN data, shared xattrs.
    """
    nodes = list(tree.walk())                       # sorted, depth first
    # xattrs used by more than one inode are stored once, in block 0
    count = {}
    for _path, node in nodes:
        for item in node.xattrs.items():
            count[item] = count.get(item, 0) + 1
    shared, pos = {}, SB_OFF + SB_SIZE
    for item in sorted(i for i, c in count.items() if c > 1):
        shared[item] = pos // 4
        pos += len(_xattr_entry_bytes(*item))
    shared_end = pos
    if shared_end > BLKSZ:
        raise Error('too many different xattrs for this tool')

    lay = {}                                        # id(node) -> layout record
    for ino, (path, node) in enumerate(nodes):
        if node.uid > 0xFFFF or node.gid > 0xFFFF:
            raise Error('%s: owner id too large for a compact inode' % path)
        ids = sorted(shared[i] for i in node.xattrs.items() if i in shared)
        inline_x = b''.join(_xattr_entry_bytes(*i) for i in sorted(node.xattrs.items())
                            if i not in shared)
        xbody = b''
        if node.xattrs:
            xbody = struct.pack('<IB7x', 0, len(ids)) + b''.join(struct.pack('<I', i) for i in ids) + inline_x
        rec = dict(node=node, ino=ino, path=path, xbody=xbody, nlink=1)
        if node.is_dir():
            names = sorted([b'.', b'..'] + [n.encode('utf-8', 'surrogateescape') for n in node.children])
            rec['dir'] = _dir_blocks(names)
            last = sum(12 + len(n) for n in rec['dir'][-1])
            size = (len(rec['dir']) - 1) * BLKSZ + last
            rec['nlink'] = 2 + sum(1 for c in node.children.values() if c.is_dir())
        else:
            size = len(node.data)
        if size > 0xFFFFFFFF or rec['nlink'] > 0xFFFF:
            raise Error('%s is too large for a compact inode' % path)
        tail = size % BLKSZ
        if tail and 32 + len(xbody) + tail <= BLKSZ:
            rec.update(layout=FLAT_INLINE, nblocks=size // BLKSZ, inline=tail)
        else:
            rec.update(layout=FLAT_PLAIN, nblocks=roundup(size, BLKSZ) // BLKSZ, inline=0)
        rec['size'] = size
        rec['need'] = roundup(32 + len(xbody) + rec['inline'], ISLOT)
        if rec['need'] > BLKSZ:
            raise Error('%s has too many extended attributes for this tool' % path)
        lay[id(node)] = rec

    # Metadata: an inode, its xattrs and its inline tail must sit in one block
    # (fs/erofs/data.c: "inline data cross block boundary"). First fit, largest
    # first; the root goes first because its nid has to fit in 16 bits.
    free = [roundup(shared_end, ISLOT)]             # next free offset per metadata block
    order = sorted(lay.values(), key=lambda r: (r['node'] is not tree, -r['need'], r['ino']))
    for rec in order:
        for blk, off in enumerate(free):
            if off + rec['need'] <= BLKSZ:
                break
        else:
            blk, off = len(free), 0
            free.append(0)
        rec['off'] = blk * BLKSZ + off
        rec['nid'] = rec['off'] // ISLOT
        free[blk] = off + rec['need']
    next_blk = len(free)
    for rec in sorted(lay.values(), key=lambda r: r['ino']):
        rec['blkaddr'] = next_blk if rec['nblocks'] else (0 if rec['layout'] == FLAT_PLAIN else 0xFFFFFFFF)
        next_blk += rec['nblocks']
    if lay[id(tree)]['nid'] > 0xFFFF:
        raise Error('internal error: root inode out of range')

    out = bytearray(next_blk * BLKSZ)
    out[:SB_OFF] = head[:SB_OFF]
    for item, sid in shared.items():
        raw = _xattr_entry_bytes(*item)
        out[sid * 4:sid * 4 + len(raw)] = raw

    def dir_data(rec, parent_nid):
        data = bytearray()
        for names in rec['dir']:
            block = bytearray()
            nameoff = 12 * len(names)
            for name in names:
                if name == b'.':
                    nid, ftype = rec['nid'], FT_DIR
                elif name == b'..':
                    nid, ftype = parent_nid, FT_DIR
                else:
                    child = rec['node'].children[name.decode('utf-8', 'surrogateescape')]
                    nid = lay[id(child)]['nid']
                    ftype = FT_DIR if child.is_dir() else FT_SYMLINK if stat.S_ISLNK(child.mode) else FT_REG
                block += struct.pack('<QHBB', nid, nameoff, ftype, 0)
                nameoff += len(name)
            block += b''.join(names)
            if names is not rec['dir'][-1]:
                block += b'\0' * (BLKSZ - len(block))
            data += block
        return bytes(data)

    def emit(node, parent_nid):
        rec = lay[id(node)]
        data = dir_data(rec, parent_nid) if node.is_dir() else node.data
        assert len(data) == rec['size']
        # bytes that live in data blocks; the rest (the tail) follows the inode
        full = rec['nblocks'] * BLKSZ if rec['layout'] == FLAT_INLINE else rec['size']
        if full:
            out[rec['blkaddr'] * BLKSZ:rec['blkaddr'] * BLKSZ + full] = data[:full]
        inode = struct.pack('<HHHHIIIIHHI', rec['layout'] << 1, (len(rec['xbody']) - 12) // 4 + 1 if rec['xbody'] else 0,
                            node.mode, rec['nlink'], rec['size'], 0, rec['blkaddr'], rec['ino'],
                            node.uid, node.gid, 0)
        blob = inode + rec['xbody'] + data[full:]
        assert len(blob) <= rec['need'] and rec['off'] % BLKSZ + len(blob) <= BLKSZ
        out[rec['off']:rec['off'] + len(blob)] = blob
        if node.is_dir():
            for child in node.children.values():
                emit(child, rec['nid'])

    emit(tree, lay[id(tree)]['nid'])

    sb = bytearray(template_sb)
    struct.pack_into('<H', sb, 14, lay[id(tree)]['nid'])        # root_nid
    struct.pack_into('<Q', sb, 16, len(nodes))                  # inos
    struct.pack_into('<III', sb, 36, next_blk, 0, 0)            # blocks, meta_blkaddr, xattr_blkaddr
    struct.pack_into('<I', sb, 4, 0)
    out[SB_OFF:SB_OFF + SB_SIZE] = sb
    if struct.unpack_from('<I', sb, 8)[0] & COMPAT_SB_CHKSUM:
        struct.pack_into('<I', out, SB_OFF + 4, sb_checksum(out[:BLKSZ]))
    return bytes(out)


# -------------------------------------------------------------- vendor_boot

VNDRBOOT_MAGIC = b'VNDRBOOT'
LZ4_LEGACY_MAGIC = 0x184C2102
LZ4_LEGACY_BLOCK = 8 << 20      # lib/decompress_unlz4.c decodes blocks of at most 8 MiB
CPIO_MAGIC = b'070701'


def lz4_block_decode(src):
    """Decode one LZ4 block."""
    out = bytearray()
    pos, end = 0, len(src)
    while pos < end:
        token = src[pos]
        pos += 1
        literals = token >> 4
        if literals == 15:
            while True:
                more = src[pos]
                pos += 1
                literals += more
                if more != 255:
                    break
        out += src[pos:pos + literals]
        pos += literals
        if pos >= end:                  # the last sequence has literals only
            break
        offset = src[pos] | src[pos + 1] << 8
        pos += 2
        length = token & 15
        if length == 15:
            while True:
                more = src[pos]
                pos += 1
                length += more
                if more != 255:
                    break
        length += 4
        start = len(out) - offset
        if offset == 0 or start < 0:
            raise Error('damaged LZ4 data in the ramdisk')
        if offset >= length:
            out += out[start:start + length]
        else:                           # the match overlaps what it produces
            out += (bytes(out[start:]) * (length // offset + 1))[:length]
    return out


def lz4_legacy_decode(data):
    """Decode an LZ4 stream in the legacy frame format ("lz4 -l"), the LZ4
    format the kernel accepts for a ramdisk."""
    out = bytearray()
    pos = 4
    try:
        while pos < len(data):
            size, = struct.unpack_from('<I', data, pos)
            pos += 4
            if pos + size > len(data):
                raise Error('truncated LZ4 data in the ramdisk')
            block = lz4_block_decode(data[pos:pos + size])
            if len(block) > LZ4_LEGACY_BLOCK:
                raise Error('LZ4 block of more than 8 MiB in the ramdisk: the kernel cannot decode it')
            out += block
            pos += size
    except (IndexError, struct.error):
        raise Error('damaged LZ4 data in the ramdisk')
    return bytes(out)


def lz4_legacy_encode(data, tool):
    """Compress like the stock ramdisk: "lz4 -l" (legacy frame, default level).
    The result is decoded again with the decoder above before it is used."""
    tool = tool or (TOOLCHAIN_LZ4 if os.path.exists(TOOLCHAIN_LZ4) else None) or shutil.which('lz4')
    if not tool:
        raise Error('lz4 not found. It is part of the kernel toolchain '
                    '(kernel/prebuilts/kernel-build-tools/linux-x86/bin/lz4); or pass --lz4 /path/to/lz4')
    with tempfile.TemporaryDirectory() as tmp:
        src, dst = os.path.join(tmp, 'ramdisk.cpio'), os.path.join(tmp, 'ramdisk.cpio.lz4')
        with open(src, 'wb') as f:
            f.write(data)
        try:
            subprocess.run([tool, '-l', '-f', '-q', src, dst], check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            with open(dst, 'rb') as f:
                out = f.read()
        except (OSError, subprocess.CalledProcessError):
            raise Error('%s could not compress the ramdisk ("lz4 -l")' % tool)
    if struct.unpack_from('<I', out + b'\0\0\0\0', 0)[0] != LZ4_LEGACY_MAGIC or lz4_legacy_decode(out) != data:
        raise Error('%s did not produce a legacy LZ4 stream that decodes to the ramdisk' % tool)
    return out


def cpio_parse(data):
    """A cpio archive in the "newc" format -> [[13 header fields, name, content], ...]
    including the trailer entry."""
    entries, pos = [], 0
    try:
        while True:
            if data[pos:pos + 6] != CPIO_MAGIC:
                raise Error('the ramdisk is not a cpio archive in the "newc" format')
            fields = [int(data[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in range(13)]
            name = data[pos + 110:pos + 110 + fields[11] - 1]
            start = roundup(pos + 110 + fields[11], 4)
            content = data[start:start + fields[6]]
            if len(content) != fields[6]:
                raise Error('the cpio archive in the ramdisk is truncated')
            entries.append([fields, name, content])
            pos = roundup(start + fields[6], 4)
            if name == b'TRAILER!!!':
                break
    except ValueError:
        raise Error('damaged cpio header in the ramdisk')
    if any(data[pos:]):
        raise Error('the ramdisk holds more than one cpio archive, which this tool does not handle')
    return entries


def cpio_build(entries, align, upper):
    """The inverse of cpio_parse: sizes are taken from the names and contents,
    every other header field is kept."""
    out = bytearray()
    number = b'%08X' if upper else b'%08x'
    for fields, name, content in entries:
        fields = list(fields)
        fields[6], fields[11] = len(content), len(name) + 1
        out += CPIO_MAGIC + b''.join(number % field for field in fields) + name + b'\0'
        out += b'\0' * (-len(out) % 4)
        out += content
        out += b'\0' * (-len(out) % 4)
    out += b'\0' * (-len(out) % align)
    return bytes(out)


class BootImage:
    """A vendor_boot image, header version 3 or 4. The modules are in a
    ramdisk: a cpio archive, LZ4 compressed in the stock image."""

    kind = 'vendor_boot'

    def __init__(self, path):
        with open(path, 'rb') as f:
            self.raw = f.read()
        self.path = path
        try:
            self._parse()
        except (struct.error, IndexError, UnicodeError) as e:
            raise Error('%s: damaged or unsupported vendor_boot image (%s)' % (path, e))

    def _pages(self, size):
        return roundup(size, self.page)

    def _parse(self):
        raw, path = self.raw, self.path
        self.version, self.page = struct.unpack_from('<II', raw, 8)
        if self.version not in (3, 4) or self.page < 512 or self.page & (self.page - 1):
            raise Error('%s: vendor_boot header version %d is not supported' % (path, self.version))
        self.ramdisk_size, = struct.unpack_from('<I', raw, 24)
        self.cmdline = raw[28:28 + 2048].split(b'\0')[0].decode('latin1')
        self.name = raw[2080:2096].split(b'\0')[0].decode('latin1')
        self.header_size, self.dtb_size = struct.unpack_from('<II', raw, 2096)
        self.table_size = self.table_entries = self.table_entry_size = self.bootconfig_size = 0
        if self.version == 4:
            (self.table_size, self.table_entries, self.table_entry_size,
             self.bootconfig_size) = struct.unpack_from('<IIII', raw, 2112)
        self.off_ramdisk = self._pages(self.header_size)
        self.off_dtb = self.off_ramdisk + self._pages(self.ramdisk_size)
        self.off_table = self.off_dtb + self._pages(self.dtb_size)
        self.off_bootconfig = self.off_table + self._pages(self.table_size)
        self.content_end = self.off_bootconfig + self._pages(self.bootconfig_size)
        if self.content_end > len(raw):
            raise Error('%s is truncated' % path)

        # the ramdisk section is one ramdisk (version 3) or several fragments
        self.fragments = []             # [size, type, name]
        pos = 0
        for i in range(self.table_entries):
            entry = self.off_table + i * self.table_entry_size
            size, offset, rtype = struct.unpack_from('<III', raw, entry)
            if offset != pos:
                raise Error('%s: ramdisk fragments with gaps are not supported' % path)
            self.fragments.append([size, rtype, raw[entry + 12:entry + 44].split(b'\0')[0].decode('latin1')])
            pos += size
        if not self.fragments:
            self.fragments.append([self.ramdisk_size, 1, ''])
        elif pos != self.ramdisk_size:
            raise Error('%s: the ramdisk table does not match the ramdisk size' % path)

        # the fragment with the modules
        self.index = None
        pos = self.off_ramdisk
        for i, (size, _rtype, _name) in enumerate(self.fragments):
            blob = raw[pos:pos + size]
            pos += size
            if blob[:4] == struct.pack('<I', LZ4_LEGACY_MAGIC):
                compression, cpio = 'lz4', lz4_legacy_decode(blob)
            elif blob[:2] == b'\x1f\x8b':
                compression, cpio = 'gzip', gzip.decompress(blob)
            elif blob[:6] == CPIO_MAGIC:
                compression, cpio = 'none', blob
            else:
                continue
            entries = cpio_parse(cpio)
            if any(name.endswith(b'.ko') for _fields, name, _content in entries):
                if self.index is not None:
                    raise Error('%s: modules in more than one ramdisk fragment are not supported' % path)
                self.index, self.compression, self.entries = i, compression, entries
                self.cpio_size = len(cpio)
                # how the archive is padded and how its numbers are written
                for self.cpio_align, self.cpio_upper in ((256, False), (4, False), (512, False),
                                                         (256, True), (4, True), (512, True)):
                    if cpio_build(entries, self.cpio_align, self.cpio_upper) == cpio:
                        break
                else:
                    raise Error('%s: the ramdisk archive has a layout this tool cannot reproduce' % path)
        if self.index is None:
            raise Error('%s: no ramdisk with kernel modules found (unknown compression?)' % path)
        self.files = {'/' + name.decode('utf-8', 'surrogateescape'): entry
                      for entry in self.entries
                      for fields, name, _content in [entry] if stat.S_ISREG(fields[1])}

        # After the image: Samsung's signature block, then the AVB vbmeta data;
        # the AVB footer is at the very end of the partition.
        self.avb = avb_footer(raw, self.content_end)
        if self.avb:
            self.trailer = raw[self.content_end:self.avb['original_size']]
        else:
            self.trailer = raw[self.content_end:].rstrip(b'\0')

    def get(self, path):
        entry = self.files.get(path)
        return None if entry is None else entry[2]

    def put(self, path, data):
        self.files[path][2] = data

    def build(self, lz4_tool=None):
        """The image with the present ramdisk content, as large as the original."""
        raw, page = self.raw, self.page
        if self.compression != 'lz4':
            raise Error('%s: writing a ramdisk with compression "%s" is not supported'
                        % (self.path, self.compression))
        ramdisk, sizes, pos = bytearray(), [], self.off_ramdisk
        for i, (size, _rtype, _name) in enumerate(self.fragments):
            if i == self.index:
                part = lz4_legacy_encode(cpio_build(self.entries, self.cpio_align, self.cpio_upper), lz4_tool)
            else:
                part = raw[pos:pos + size]
            pos += size
            sizes.append(len(part))
            ramdisk += part

        header = bytearray(raw[:self.header_size])
        struct.pack_into('<I', header, 24, len(ramdisk))
        table = bytearray(raw[self.off_table:self.off_table + self.table_size])
        pos = 0
        for i in range(self.table_entries):
            struct.pack_into('<II', table, i * self.table_entry_size, sizes[i], pos)
            pos += sizes[i]
        out = bytearray()
        for part in (header, ramdisk, raw[self.off_dtb:self.off_dtb + self.dtb_size], table,
                     raw[self.off_bootconfig:self.off_bootconfig + self.bootconfig_size]):
            out += part
            out += b'\0' * (-len(out) % page)

        out += self.trailer
        if self.avb:
            original = len(out)
            out += b'\0' * (-len(out) % BLKSZ)
            offset = len(out)
            out += raw[self.avb['vbmeta_offset']:self.avb['vbmeta_offset'] + self.avb['vbmeta_size']]
            footer = bytearray(raw[-AVB_FOOTER_SIZE:])
            struct.pack_into('>QQ', footer, 12, original, offset)
            room = len(raw) - AVB_FOOTER_SIZE - len(out)
            out += b'\0' * max(room, 0) + footer
        else:
            out += b'\0' * max(len(raw) - len(out), 0)
        if len(out) != len(raw):
            raise Error('the new ramdisk does not fit: the image would need %d bytes, vendor_boot has %d'
                        % (len(out), len(raw)))
        return bytes(out)


def open_image(path):
    with open(path, 'rb') as f:
        head = f.read(SB_OFF + 4)
    if head[:8] == VNDRBOOT_MAGIC:
        return BootImage(path)
    if head[:4] == b'\x3a\xff\x26\xed':
        raise Error('%s is an Android sparse image; convert it first: simg2img in.img out.img' % path)
    if head[:4] == b'\x04\x22\x4d\x18':
        raise Error('%s is lz4 compressed; unpack it first: lz4 -d in.img.lz4 out.img' % path)
    if len(head) < SB_OFF + 4 or struct.unpack_from('<I', head, SB_OFF)[0] != EROFS_MAGIC:
        raise Error('%s is neither an EROFS image (vendor_dlkm) nor a vendor_boot image' % path)
    return ErofsImage(path)


# ------------------------------------------------------------ kernel modules

class Module:
    """The facts of a .ko that decide whether the kernel will load it."""

    def __init__(self, data, label):
        self.data, self.label = data, label
        if data[:6] != b'\x7fELF\x02\x01':
            raise Error('%s is not a 64-bit little-endian ELF file' % label)
        shoff, = struct.unpack_from('<Q', data, 40)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 58)
        secs = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]

        def cstr(base, off):
            return data[base + off:data.index(b'\0', base + off)].decode('latin1')

        names = [cstr(secs[shstrndx][4], s[0]) for s in secs]
        byname = dict(zip(names, secs))
        self.has_debug = any(n.startswith('.debug') for n in names)
        self.info = {}
        if '.modinfo' in byname:
            s = byname['.modinfo']
            for item in data[s[4]:s[4] + s[5]].split(b'\0'):
                key, sep, value = item.partition(b'=')
                if sep:
                    self.info.setdefault(key.decode(), []).append(value.decode('latin1'))
        self.imports = {}               # symbol -> CRC, from __versions
        if '__versions' in byname:
            s = byname['__versions']
            for off in range(s[4], s[4] + s[5], 64):
                crc, = struct.unpack_from('<Q', data, off)
                self.imports[data[off + 8:off + 64].split(b'\0')[0].decode()] = crc & 0xFFFFFFFF
        self.exports = {}               # symbol -> CRC (None when the module has no CRCs)
        self.weak = set()               # imports the module can do without (weak, undefined)
        crcs, exported = {}, []
        symtab = next((s for s in secs if s[1] == 2), None)
        if symtab:
            strtab = secs[symtab[6]][4]
            for off in range(symtab[4], symtab[4] + symtab[5], 24):
                st_name, info, _other, shndx, value, _size = struct.unpack_from('<IBBHQQ', data, off)
                name = cstr(strtab, st_name)
                if shndx == 0:
                    if info >> 4 == 2:
                        self.weak.add(name)
                elif name.startswith('__crc_'):
                    if shndx == 0xFFF1:
                        crcs[name[6:]] = value & 0xFFFFFFFF
                    else:
                        crcs[name[6:]] = struct.unpack_from('<I', data, secs[shndx][4] + value)[0]
                elif name.startswith('__ksymtab_'):
                    exported.append(name[10:])
        for name in exported:
            self.exports[name] = crcs.get(name)

    def one(self, key):
        return self.info.get(key, [''])[0]

    @property
    def depends(self):
        return sorted(d for d in self.one('depends').split(',') if d)

    @property
    def release(self):
        """The kernel release the module was built for."""
        return self.one('vermagic').partition(' ')[0]

    @property
    def magic(self):
        """vermagic without the kernel release: kernel/module.c same_magic()
        ignores the release when the module carries CRCs."""
        return self.one('vermagic').partition(' ')[2]


def norm(name):
    name = os.path.basename(name)
    if name.endswith('.ko'):
        name = name[:-3]
    return name.replace('-', '_')


class ModSet:
    """The modules of one image and the lists that say which of them are loaded."""

    def __init__(self, image):
        self.image, self.kind = image, image.kind
        self.mods = {}                  # normalized name -> [path in the image, Module]
        for path in sorted(image.files):
            if path.endswith('.ko'):
                self.mods[norm(path)] = [path, Module(image.get(path), path)]
        if not self.mods:
            raise Error('%s contains no kernel modules' % image.path)
        self.moddir = moddir = os.path.dirname(next(iter(self.mods.values()))[0])
        self.dep = {}                   # name -> all modules it needs, as modules.dep lists them
        self.spelled = {}               # name -> its path as modules.dep writes it
        for line in (image.get(moddir + '/modules.dep') or b'').decode('latin1').splitlines():
            name, _, deps = line.partition(':')
            self.dep[norm(name)] = [norm(d) for d in deps.split()]
            self.spelled[norm(name)] = name.strip()
        # normal: loaded at boot. recovery: loaded when the phone starts in
        # recovery mode, which uses the vendor_boot ramdisk but not vendor_dlkm.
        self.normal = self._loaded(moddir + '/modules.load')
        self.recovery = set()
        if self.kind == 'vendor_boot':
            self.recovery = self._loaded(moddir + '/modules.load.recovery')
            if image.get(moddir + '/modules.load.recovery') is None:
                self.recovery = set(self.normal)

    def spell(self, name):
        """The path of a module as modules.dep writes it."""
        if name not in self.spelled:
            sample = next(iter(self.spelled.values()), self.moddir + '/x')
            self.spelled[name] = sample[:len(sample) - len(os.path.basename(sample))] + \
                os.path.basename(self.mods[name][0])
        return self.spelled[name]

    def dep_line(self, name):
        """The line of a module in modules.dep."""
        return '%s:%s' % (self.spell(name), ''.join(' ' + self.spell(n) for n in self.dep[name]))

    def _loaded(self, path):
        """The modules a load list names, with their dependencies."""
        seen, todo = set(), [norm(n) for n in (self.image.get(path) or b'').decode('latin1').split()]
        while todo:
            name = todo.pop()
            if name in self.mods and name not in seen:
                seen.add(name)
                todo.extend(self.dep.get(name, []))
        return seen


def dep_order(direct, dep):
    """Everything a module with the dependencies `direct` needs, for its line
    in modules.dep: each module before the modules it needs itself, as depmod
    writes it. modprobe loads them from the end of the line."""
    rest = []
    for name in direct:
        for needed in [name] + dep.get(name, []):
            if needed not in rest:
                rest.append(needed)
    order = []
    while rest:
        top = next((n for n in rest if not any(n in dep.get(other, ()) for other in rest if other != n)),
                   rest[0])
        order.append(top)
        rest.remove(top)
    return order


def complete_dependents(mset, names):
    """Stock modules that need one of the added modules `names` could not be
    loaded so far, and modules.dep does not list what they were missing.
    Completes their dependencies and those of the modules that need them.
    Returns the stock modules that were waiting and the modules whose line in
    modules.dep changes."""
    waiting = {n for n, (_path, mod) in mset.mods.items()
               if n not in names and any(norm(d) in names for d in mod.depends)}
    affected = waiting | {n for n in mset.mods if waiting & set(mset.dep.get(n, ()))}
    changed, again = set(), True
    while again:
        again = False
        for name in sorted(affected):
            mod = mset.mods[name][1]
            needs = dep_order([norm(d) for d in mod.depends if norm(d) in mset.mods], mset.dep)
            if set(needs) != set(mset.dep.get(name, ())):
                mset.dep[name] = needs
                changed.add(name)
                again = True
    return waiting, changed


class Build:
    """What the kernel build produced."""

    def __init__(self, build_dir):
        self.dir = build_dir
        for sub in ('kernel-5.10', '.'):
            top = os.path.join(build_dir, sub)
            if os.path.isfile(os.path.join(top, 'Module.symvers')):
                break
        else:
            raise Error('Module.symvers not found under %s: build the kernel first (./build_kernel.sh) '
                        'or pass --build-dir' % build_dir)
        self.kernel, self.modules = {}, {}      # symbol -> crc ; symbol -> (crc, module)
        with open(os.path.join(top, 'Module.symvers')) as f:
            for line in f:
                part = line.rstrip('\n').split('\t')
                if len(part) < 3:
                    continue
                crc, sym, owner = int(part[0], 16), part[1], part[2]
                if owner == 'vmlinux':
                    self.kernel[sym] = crc
                else:
                    self.modules[sym] = (crc, norm(owner))
        if not self.kernel:
            raise Error('%s lists no kernel symbols' % os.path.join(top, 'Module.symvers'))
        self.names = {owner for _crc, owner in self.modules.values()}
        self.names.update(norm(f) for f in os.listdir(build_dir) if f.endswith('.ko'))
        self.defined = set()            # global symbols of vmlinux, exported or not
        if os.path.isfile(os.path.join(top, 'System.map')):
            with open(os.path.join(top, 'System.map')) as f:
                for line in f:
                    part = line.split()
                    if len(part) == 3 and part[1].isupper():
                        self.defined.add(part[2])
        # Modules built for this kernel release are rebuilt ones, all others stock.
        self.release = None
        if os.path.isfile(os.path.join(top, 'include/config/kernel.release')):
            with open(os.path.join(top, 'include/config/kernel.release')) as f:
                self.release = f.read().strip()
        if not self.release:
            raise Error('%s not found: the build output is incomplete'
                        % os.path.join(top, 'include/config/kernel.release'))

    def find(self, name):
        """The .ko of a module in the build output."""
        if os.path.isdir(self.dir):
            for f in sorted(os.listdir(self.dir)):
                if f.endswith('.ko') and norm(f) == name:
                    return os.path.join(self.dir, f)
        for top, _dirs, files in os.walk(self.dir):
            for f in files:
                if f.endswith('.ko') and norm(f) == name:
                    return os.path.join(top, f)
        return None

    def is_rebuilt(self, mod):
        return mod.release == self.release


def stripped(path, strip_tool):
    """The module as it goes into the image: debug sections removed, like the
    stock modules (llvm-strip --strip-debug)."""
    with open(path, 'rb') as f:
        data = f.read()
    if not Module(data, path).has_debug:
        return data
    tool = strip_tool or (TOOLCHAIN_STRIP if os.path.exists(TOOLCHAIN_STRIP) else None) or \
        shutil.which('llvm-strip') or shutil.which('aarch64-linux-gnu-strip')
    if not tool:
        raise Error('%s contains debug information and no strip tool was found; '
                    'pass --strip /path/to/llvm-strip' % path)
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, os.path.basename(path))
        subprocess.run([tool, '--strip-debug', '-o', out, path], check=True)
        with open(out, 'rb') as f:
            return f.read()


# ------------------------------------------------------------------- checks

def normal_boot(boot, dlkm):
    """The copy of every module a normal boot can load: name -> (ModSet, Module).
    The ramdisk is first: a module it loads is not loaded again from vendor_dlkm."""
    live = {}
    if boot:
        for name in boot.normal:
            live[name] = (boot, boot.mods[name][1])
    if dlkm:
        for name, (_path, mod) in dlkm.mods.items():
            live.setdefault(name, (dlkm, mod))
    return live


class Findings:
    def __init__(self):
        self.problems = []      # (module, text): the module cannot be loaded
        self.orphans = {}       # stock module -> modules it needs that are in no image
        self.outside = {}       # module that is not in the one image given -> modules that need it
        self.rebuilt = []       # CRC differences that only matter if an outside module is replaced
        self.unknown = []       # symbols that could not be tested
        self.modules = self.imports = 0


def analyse(boot, dlkm, build, evidence=None):
    """Test the imports of all modules a normal boot loads against the kernel
    that was built and against each other. With both images every import must
    be resolved. With one image, the stock modules may get symbols from
    modules of the other image; those can only be partly tested. `evidence`
    adds symbols that stock modules are known to get from outside."""
    found = Findings()
    live = normal_boot(boot, dlkm)
    complete = bool(boot and dlkm)
    present = set(live)
    if boot:
        present.update(boot.mods)
    provided = {}                       # symbol -> (crc, module)
    for name, (_set, mod) in live.items():
        for sym, crc in mod.exports.items():
            provided[sym] = (crc, name)
    # With one image: what its stock modules take from outside is known to exist there.
    outside = dict(evidence or {})
    if not complete:
        for name, (_set, mod) in live.items():
            if not build.is_rebuilt(mod):
                for sym, crc in mod.imports.items():
                    if sym not in build.kernel and sym not in provided and sym not in build.defined:
                        outside.setdefault(sym, crc)
    for name in sorted(live):
        mod = live[name][1]
        found.modules += 1
        found.imports += len(mod.imports)
        foreign = [d for d in mod.depends if norm(d) not in present]
        if not complete:
            for dep in foreign:
                found.outside.setdefault(norm(dep), set()).add(name)
        for sym, crc in sorted(mod.imports.items()):
            if sym in build.kernel:
                if build.kernel[sym] != crc:
                    what = 'struct module (module_layout)' if sym == 'module_layout' else sym
                    found.problems.append((name, '%s has CRC %08x in the new kernel, the module needs %08x'
                                           % (what, build.kernel[sym], crc)))
            elif sym in provided:
                pcrc, owner = provided[sym]
                if pcrc is not None and pcrc != crc:
                    found.problems.append((name, '%s from %s has CRC %08x, the module needs %08x'
                                           % (sym, owner, pcrc, crc)))
            elif sym in mod.weak:
                pass                    # the kernel loads a module without its weak symbols
            elif sym in build.defined:
                found.problems.append((name, 'needs %s: the new kernel image contains it but does not export it'
                                       % sym))
            elif build.is_rebuilt(mod):
                if complete:
                    owner = ' (%s.ko has it, which is in neither image)' % build.modules[sym][1] \
                        if sym in build.modules else ''
                    found.problems.append((name, 'needs %s, which nothing exports%s' % (sym, owner)))
                elif sym in outside:
                    if outside[sym] != crc:
                        found.problems.append((name, 'needs %s with CRC %08x, the stock modules use it with %08x'
                                               % (sym, crc, outside[sym])))
                elif sym in build.modules:
                    found.problems.append((name, 'needs %s from %s.ko, which is not in this image and which '
                                                 'no stock module here uses' % (sym, build.modules[sym][1])))
                else:
                    found.problems.append((name, 'needs %s, which nothing is known to export' % sym))
            elif complete:
                if foreign:             # not loadable on this phone, whatever the kernel
                    found.orphans[name] = foreign
                else:
                    found.problems.append((name, 'needs %s, which nothing exports' % sym))
            elif sym in build.modules:
                if build.modules[sym][0] != crc:
                    found.rebuilt.append('%s needs %s with CRC %08x, the rebuilt %s has %08x'
                                         % (name, sym, crc, build.modules[sym][1], build.modules[sym][0]))
            elif foreign:
                found.unknown.append('%s needs %s, which no rebuilt module exports (stock: one of %s)'
                                     % (name, sym, ', '.join(foreign)))
            else:
                found.problems.append((name, 'needs %s, which nothing exports' % sym))
    return found


def stock_kernel_exports(boot, dlkm, build):
    """What the stock kernel exports, as far as the stock modules show it:
    the symbols they import that no stock module exports -> CRC."""
    present = set(boot.mods if boot else ()) | set(dlkm.mods if dlkm else ())
    stock = [mod for mset in (boot, dlkm) if mset for _path, mod in mset.mods.values()
             if not build.is_rebuilt(mod) and all(norm(d) in present for d in mod.depends)]
    exported = {sym for mod in stock for sym in mod.exports}
    kernel = {}
    for mod in stock:
        for sym, crc in mod.imports.items():
            if sym not in exported and sym not in mod.weak:
                kernel.setdefault(sym, crc)
    return kernel


def analyse_recovery(boot, build, stock_kernel):
    """Recovery mode loads the ramdisk modules with the kernel of the recovery
    image, the stock kernel. Returns the problems of rebuilt modules in the
    ramdisk: symbols the stock kernel is not known to export, other CRCs."""
    problems = []
    if not boot:
        return problems
    live = {name: boot.mods[name][1] for name in boot.recovery}
    provided = {sym: (crc, name) for name, mod in live.items() for sym, crc in mod.exports.items()}
    for name in sorted(live):
        mod = live[name]
        missing = []
        for sym, crc in sorted(mod.imports.items()):
            if sym in provided:
                pcrc, owner = provided[sym]
                if pcrc is not None and pcrc != crc and \
                   (build.is_rebuilt(mod) or build.is_rebuilt(live[owner])):
                    problems.append((name, 'in recovery mode: %s from %s has CRC %08x, the module needs %08x'
                                     % (sym, owner, pcrc, crc)))
            elif not build.is_rebuilt(mod) or sym in mod.weak:
                pass
            elif sym not in stock_kernel:
                missing.append(sym)
            elif stock_kernel[sym] != crc:
                problems.append((name, 'recovery mode loads this module with the stock kernel: it needs %s '
                                       'with CRC %08x, the stock kernel has %08x' % (sym, crc, stock_kernel[sym])))
        if missing:
            problems.append((name, 'recovery mode loads this module with the stock kernel, which may not export '
                                   '%s%s: no stock module uses %s'
                             % (', '.join(missing[:6]), ' and %d more' % (len(missing) - 6) if len(missing) > 6 else '',
                                'it' if len(missing) == 1 else 'them')))
    return problems


def misfit(old, new):
    """Why the rebuilt module cannot stand in for the stock one without
    changes to the index files of the image."""
    reasons = []
    if new.one('name') != old.one('name'):
        reasons.append('module name is %r, stock has %r' % (new.one('name'), old.one('name')))
    if new.magic != old.magic:
        reasons.append('vermagic "%s" does not match stock "%s"' % (new.magic, old.magic))
    if new.depends != old.depends:
        reasons.append('dependencies changed: stock %s, rebuilt %s (modules.dep would have to change)'
                       % (','.join(old.depends) or '-', ','.join(new.depends) or '-'))
    for key, index in (('alias', 'modules.alias'), ('softdep', 'modules.softdep')):
        if sorted(new.info.get(key, [])) != sorted(old.info.get(key, [])):
            reasons.append('%s entries changed (%s would have to change)' % (key, index))
    return reasons


def module_file(path):
    with open(path, 'rb') as f:
        return Module(f.read(), path)


def file_of(name, mset):
    return os.path.basename(mset.mods[name][0])


class Addition:
    """A module from the build output that the phone does not have, for a
    vendor_dlkm image: the file, its line in modules.dep and its place at the
    end of modules.load, which is what loads it at boot. `reasons` says why it
    cannot be added."""

    def __init__(self, name, src, build, target, boot, strip_tool):
        self.name, self.file = name, os.path.basename(src)
        self.data = stripped(src, strip_tool)
        self.mod = mod = Module(self.data, src)
        self.path = target.moddir + '/' + self.file
        self.sibling, model = next((path, m) for path, m in target.mods.values()
                                   if os.path.dirname(path) == target.moddir)
        self.reasons, self.notes, inside = [], [], []
        image = target.image
        for index in ('modules.load', 'modules.dep'):
            if image.get(target.moddir + '/' + index) is None:
                self.reasons.append('the image has no %s: nothing would load the module' % index)
        if norm(mod.one('name') or name) != name:
            self.reasons.append('the file is %s, but the module calls itself %s' % (self.file, mod.one('name')))
        if mod.magic != model.magic:
            self.reasons.append('vermagic "%s" does not match the modules of the image "%s"'
                                % (mod.magic, model.magic))
        if mod.info.get('softdep'):
            self.reasons.append('it has soft dependencies (modules.softdep would have to change)')
        for dep in mod.depends:
            if norm(dep) in target.mods:
                inside.append(norm(dep))
            elif not boot:
                self.reasons.append('it needs %s.ko, which is not in this image: name the vendor_boot '
                                    'image with --other, the ramdisk may load it' % dep)
            elif norm(dep) not in boot.normal:
                self.reasons.append('it needs %s.ko, which is not on the phone: add that as well' % dep
                                    if norm(dep) not in boot.mods else
                                    'it needs %s.ko, which only recovery mode loads' % dep)
        # The kernel refuses a module that exports a symbol somebody else exports.
        owners = {sym: 'the kernel' for sym in mod.exports if sym in build.kernel}
        for mset in (boot, target):
            for path, other in (mset.mods.values() if mset else ()):
                for sym in other.exports:
                    owners.setdefault(sym, os.path.basename(path))
        for sym in sorted(mod.exports):
            if sym in owners:
                self.reasons.append('it exports %s, which %s exports already' % (sym, owners[sym]))
        self.needs = dep_order(inside, target.dep)
        for dep in self.needs:
            if dep not in target.normal:
                self.notes.append('this also loads %s, which the image did not load at boot so far'
                                  % os.path.basename(target.mods[dep][0]))
        if not self.reasons:
            files = [os.path.basename(target.mods[n][0]) for n in self.needs]
            self.notes.append('loaded at boot, at the end of modules.load' + (
                '; uses %s of the image' % (' '.join(files) if len(files) <= 6 else '%d modules' % len(files))
                if files else ''))
        self.aliases = ['alias %s %s' % (alias, name) for alias in mod.info.get('alias', [])]


# ------------------------------------------------------------------ commands

def cmd_list(args):
    img = open_image(args.image)
    if img.kind == 'vendor_dlkm':
        print('%s: EROFS, %d blocks of %d bytes = %d bytes, %d inodes'
              % (args.image, img.blocks, BLKSZ, img.fs_size, img.inos))
        if img.avb:
            print('AVB footer: filesystem %d bytes, then hash tree and vbmeta up to %d bytes (dm-verity)'
                  % (img.avb['original_size'], len(img.raw)))
        print(intact_text(img))
        for path, node in img.tree.walk():
            kind = 'd' if node.is_dir() else 'l' if stat.S_ISLNK(node.mode) else '-'
            label = node.xattrs.get('security.selinux', b'').decode()
            print('%s%04o %5d %5d %9s  %-28s %s' % (kind, node.mode & 0o7777, node.uid, node.gid,
                                                   '' if node.is_dir() else len(node.data), label, path))
        return 0
    print('%s: vendor_boot, header version %d, page size %d, %d bytes'
          % (args.image, img.version, img.page, len(img.raw)))
    print('name "%s", cmdline "%s", dtb %d bytes' % (img.name, img.cmdline, img.dtb_size))
    for i, (size, rtype, name) in enumerate(img.fragments):
        print('ramdisk %d: %d bytes, type %d%s%s' % (
            i, size, rtype, ', name "%s"' % name if name else '',
            ', %s compressed cpio of %d bytes, holds the modules' % (img.compression, img.cpio_size)
            if i == img.index else ''))
    if img.avb:
        print('AVB footer: image %d bytes (%d bytes after the last section), vbmeta at %d'
              % (img.avb['original_size'], len(img.trailer), img.avb['vbmeta_offset']))
    print(intact_text(img))
    for fields, name, content in img.entries[:-1]:
        mode = fields[1]
        kind = 'd' if stat.S_ISDIR(mode) else 'l' if stat.S_ISLNK(mode) else '-'
        print('%s%04o %5d %5d %9s  /%s' % (kind, mode & 0o7777, fields[2], fields[3],
                                          '' if stat.S_ISDIR(mode) else len(content),
                                          name.decode('utf-8', 'surrogateescape')))
    return 0


def load_sets(paths):
    """The images named on the command line -> (vendor_boot ModSet or None, vendor_dlkm ModSet or None)."""
    sets = {}
    for path in paths:
        img = open_image(path)
        if img.kind in sets:
            raise Error('%s and %s are both %s images' % (sets[img.kind].image.path, path, img.kind))
        sets[img.kind] = ModSet(img)
    return sets.get('vendor_boot'), sets.get('vendor_dlkm')


def print_problems(problems):
    for name, text in problems:
        print('PROBLEM: %s: %s' % (name, text))


def cmd_check(args):
    if len(args.images) > 2:
        raise Error('name one image or the two images: vendor_boot and vendor_dlkm')
    boot, dlkm = load_sets(args.images)
    build = Build(args.build_dir)
    found = analyse(boot, dlkm, build)
    recovery = analyse_recovery(boot, build, stock_kernel_exports(boot, dlkm, build))
    live = normal_boot(boot, dlkm)

    if boot:
        print('%s: %d modules in the ramdisk, %d loaded in a normal boot, %d in recovery mode'
              % (boot.image.path, len(boot.mods), len(boot.normal), len(boot.recovery)))
        print('    ' + intact_text(boot.image))
    if dlkm:
        print('%s: %d modules, %d loaded at boot' % (dlkm.image.path, len(dlkm.mods), len(dlkm.normal)))
        print('    ' + intact_text(dlkm.image))
    if boot and dlkm:
        both = sorted(set(boot.mods) & set(dlkm.mods))
        early = [n for n in both if n in boot.normal]
        print('%d modules are in both images: a normal boot takes %d of them from the ramdisk and %d from '
              'vendor_dlkm' % (len(both), len(early), len(both) - len(early)))
        if args.verbose:
            print('    ' + ' '.join(both))
    print('%d modules checked, %d of them are also produced by this build'
          % (found.modules, sum(1 for n in live if n in build.names)))
    print('%d imported symbols checked against %d kernel exports and the exports of the other modules'
          % (found.imports, len(build.kernel)))
    if args.verbose:
        print('modules that this build does not produce:')
        print('    ' + (' '.join(sorted(n for n in live if n not in build.names)) or '-'))
    if found.outside:
        print('%d modules that are not in this image are needed by modules in it%s'
              % (len(found.outside), ' (vendor_boot ramdisk)' if dlkm else ''))
        if args.verbose:
            for owner in sorted(found.outside):
                print('    %-30s needed by %d' % (owner, len(found.outside[owner])))
    for lines, text in (
            (found.unknown, 'symbols can only come from the stock copy of a module outside this image: '
                            'not tested; name both images to test them'),
            (found.rebuilt, 'symbols have another CRC in the rebuilt copy of a module outside this image: '
                            'no effect unless that module is replaced')):
        if lines:
            print('%d %s' % (len(lines), text))
            if args.verbose:
                for line in lines:
                    print('    ' + line)
    for name in sorted(found.orphans):
        print('%s.ko needs %s, which is in neither image: the phone cannot load it with any kernel'
              % (name, ', '.join(d + '.ko' for d in found.orphans[name])))
    print_problems(found.problems + recovery)
    bad = sorted({name for name, _text in found.problems})
    if bad:
        print('result: %d module%s cannot load on the kernel that was built: %s'
              % (len(bad), '' if len(bad) == 1 else 's', ' '.join(bad)))
        print('        Either make the kernel export what is missing (KMI symbol lists in '
              'kernel-5.10/android/)\n        or replace the module with a rebuilt one (swap).')
    elif recovery:
        print('result: rebuilt modules in the ramdisk cannot load in recovery mode')
    else:
        print('result: every module can load on the kernel that was built')
    return 1 if found.problems or recovery else 0


def cmd_swap(args):
    img = open_image(args.image)
    other = open_image(args.other) if args.other else None
    if other and other.kind == img.kind:
        raise Error('--other must name the other image: %s is a %s image too' % (args.other, img.kind))
    output = args.output or img.kind + '_new.img'
    for path in (args.image, args.other):
        if path and os.path.exists(output) and os.path.samefile(output, path):
            raise Error('the output file %s is one of the input images; choose another name with -o' % output)
    if img.kind == 'vendor_boot' and not other and not args.force:
        raise Error('modules in vendor_dlkm use the ramdisk modules: name the vendor_dlkm image '
                    'with --other so that they are checked')
    for image in (img, other):
        if image and image.avb and avb_intact(image.raw, image.avb) is False:
            print('NOTE: %s: %s' % (image.path, intact_text(image)))
    target, companion = ModSet(img), ModSet(other) if other else None
    boot, dlkm = (target, companion) if img.kind == 'vendor_boot' else (companion, target)
    build = Build(args.build_dir)

    wanted, extra = [], []
    for arg in args.modules:
        name = norm(arg)
        if name not in target.mods:
            where = 'it is in %s' % args.other if companion and name in companion.mods else \
                'modules that are in neither image are not on the phone (--add puts one into vendor_dlkm)'
            raise Error('%s.ko is not in %s: %s' % (name, args.image, where))
        if name not in wanted:
            wanted.append(name)
    for arg in args.add:
        name = norm(arg)
        if img.kind != 'vendor_dlkm':
            raise Error('--add puts a module into a vendor_dlkm image; the ramdisk is not supported')
        if name in target.mods or (companion and name in companion.mods):
            raise Error('%s.ko is on the phone already: name it without --add to replace it' % name)
        if name not in extra:
            extra.append(name)
    if not wanted and not extra:
        raise Error('name a module to replace, or one to add with --add')

    # The state before the change. The stock modules that are about to be
    # replaced are evidence too: for what the stock kernel exports, and (with
    # one image only) for what the modules of the other image export.
    stock_kernel = stock_kernel_exports(boot, dlkm, build)
    before = set(analyse(boot, dlkm, build).problems + analyse_recovery(boot, build, stock_kernel))
    evidence = {}
    if not (boot and dlkm):
        for _path, mod in target.mods.values():
            if not build.is_rebuilt(mod):
                for sym, crc in mod.imports.items():
                    evidence.setdefault(sym, crc)

    new, failed = {}, False
    for name in wanted:
        src = build.find(name)
        if not src:
            raise Error('%s.ko not found under %s' % (name, args.build_dir))
        data = stripped(src, args.strip)
        path, old = target.mods[name]
        mod = Module(data, src)
        reasons, notes = misfit(old, mod), []
        if img.kind == 'vendor_dlkm' and boot and name in boot.normal:
            reasons.append('a normal boot loads this module from the vendor_boot ramdisk, not from '
                           'vendor_dlkm: replace it there')
        elif img.kind == 'vendor_dlkm' and boot and name in boot.mods:
            notes.append('the ramdisk has a copy that recovery mode loads; it stays as it is')
        elif img.kind == 'vendor_boot' and name not in target.normal and dlkm and name in dlkm.mods:
            notes.append('a normal boot loads the copy in vendor_dlkm; this copy is only used in recovery mode')
        print('%-28s %8d -> %8d bytes  %s' % (os.path.basename(path), len(old.data), len(data),
                                             'REFUSED' if reasons else 'ok'))
        for line in reasons:
            print('    ' + line)
        for line in notes:
            print('    note: ' + line)
        failed = failed or bool(reasons)
        new[name] = (path, data)
        target.mods[name][1] = mod

    # Modules the phone does not have yet, each after the ones it needs.
    added = []
    sources = {}
    for name in extra:
        sources[name] = build.find(name)
        if not sources[name]:
            raise Error('%s.ko not found under %s' % (name, args.build_dir))
    while extra:
        name = next((n for n in extra if not any(
            norm(d) in extra for d in module_file(sources[n]).depends)), extra[0])
        extra.remove(name)
        plan = Addition(name, sources[name], build, target, boot, args.strip)
        print('%-28s %8s -> %8d bytes  %s' % (plan.file, 'new', len(plan.data),
                                             'REFUSED' if plan.reasons else 'ok'))
        for line in plan.reasons:
            print('    ' + line)
        for line in plan.notes:
            print('    note: ' + line)
        failed = failed or bool(plan.reasons)
        target.mods[name] = [plan.path, plan.mod]
        target.dep[name] = plan.needs
        target.normal.add(name)
        added.append(plan)
    waiting, relisted = complete_dependents(target, {plan.name for plan in added})

    after = analyse(boot, dlkm, build, evidence).problems + analyse_recovery(boot, build, stock_kernel)
    fresh = [p for p in after if p not in before]
    if fresh:
        print('with these changes:' if added else 'with these modules replaced:')
        print_problems(fresh)
        failed = True
    if not failed:
        for name in sorted(waiting):
            print('note: the stock %s gets a module it was missing. It could not be loaded on this '
                  'phone so far; now it can be, if something loads it.' % file_of(name, target))
    if failed and not args.force:
        print('nothing written. --force writes the image anyway.')
        return 1
    if args.dry_run:
        print('dry run: nothing written')
        return 1 if failed else 0

    for path, data in new.values():
        img.put(path, data)
    folder = target.moddir + '/'
    if relisted:
        lines = img.get(folder + 'modules.dep').decode('latin1').split('\n')
        for i, line in enumerate(lines):
            if line and norm(line.partition(':')[0]) in relisted:
                lines[i] = target.dep_line(norm(line.partition(':')[0]))
        img.put(folder + 'modules.dep', '\n'.join(lines).encode('latin1'))
    for plan in added:
        img.add(plan.path, plan.data, like=plan.sibling)
        img.append(folder + 'modules.dep', [target.dep_line(plan.name)], like=plan.sibling)
        img.append(folder + 'modules.load', [plan.file], like=plan.sibling)
        if plan.aliases:
            img.append(folder + 'modules.alias', plan.aliases, like=plan.sibling)
    if img.kind == 'vendor_dlkm':
        out = build_image(img.tree, img.sb, img.raw[:SB_OFF])
        fs_size = len(out)
        # Same size as the stock image when it fits, so that the partition does not
        # have to be resized. The filesystem only uses the first fs_size bytes.
        if fs_size < len(img.raw) and not args.no_pad:
            out += b'\0' * (len(img.raw) - fs_size)
        with open(output, 'wb') as f:
            f.write(out)
        # read the result back: it must hold exactly the tree that was written
        if not ErofsImage(output).tree.same(img.tree):
            os.unlink(output)
            raise Error('internal error: the written image does not read back correctly')
        print('%s written: %d bytes, filesystem %d bytes (before: %d bytes, filesystem %d bytes)'
              % (output, len(out), fs_size, len(img.raw), img.fs_size))
        if len(out) > len(img.raw):
            print('NOTE: the new image is larger than the stock image. If %s is a full copy of the '
                  'partition, vendor_dlkm must be grown when flashing.' % args.image)
        if img.avb:
            print('NOTE: the stock image is protected by dm-verity (AVB hash tree). The new image has no '
                  'hash tree: read "Installing rebuilt modules" in README.md before flashing.')
    else:
        out = img.build(args.lz4)
        with open(output, 'wb') as f:
            f.write(out)
        # read the result back with the decoders of this tool
        back = BootImage(output)
        same = [[f[:6] + f[7:], n, c] for f, n, c in back.entries] == \
               [[f[:6] + f[7:], n, c] for f, n, c in img.entries]
        if not same or back.index != img.index or back.cmdline != img.cmdline or \
           out[back.off_dtb:back.off_dtb + back.dtb_size] != img.raw[img.off_dtb:img.off_dtb + img.dtb_size]:
            os.unlink(output)
            raise Error('internal error: the written image does not read back correctly')
        print('%s written: %d bytes, ramdisk %d bytes (before: %d bytes)'
              % (output, len(out), back.fragments[back.index][0], img.fragments[img.index][0]))
        if img.avb:
            print('NOTE: the AVB hash of the stock image no longer matches the content: read '
                  '"Installing rebuilt modules" in README.md before flashing.')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd')
    p = sub.add_parser('list', help='show the content of an image')
    p.add_argument('image')
    p.set_defaults(func=cmd_list)
    p = sub.add_parser('check', help='test the modules of the images against the kernel that was built')
    p.add_argument('images', nargs='+', metavar='image', help='vendor_boot image, vendor_dlkm image, or both')
    p.add_argument('--build-dir', default=DEFAULT_BUILD_DIR, help='kernel build output (default: %(default)s)')
    p.add_argument('-v', '--verbose', action='store_true', help='list the details')
    p.set_defaults(func=cmd_check)
    p = sub.add_parser('swap', help='write a new image with rebuilt modules')
    p.add_argument('image', help='the image to change: vendor_dlkm or vendor_boot')
    p.add_argument('modules', nargs='*', metavar='module', help='modules to replace, with or without .ko')
    p.add_argument('--add', action='append', default=[], metavar='MODULE',
                   help='vendor_dlkm: also put this module, which the phone does not have, into the image '
                        'and have it loaded at boot (can be given several times)')
    p.add_argument('--other', metavar='IMAGE', help='the second image, as it will be on the phone; '
                                                    'its modules are checked together with the new ones')
    p.add_argument('-o', '--output', help='image to write (default: vendor_dlkm_new.img or vendor_boot_new.img)')
    p.add_argument('--build-dir', default=DEFAULT_BUILD_DIR, help='kernel build output (default: %(default)s)')
    p.add_argument('--strip', help='llvm-strip to use (default: the one of the kernel toolchain)')
    p.add_argument('--lz4', help='lz4 to use for the ramdisk (default: the one of the kernel toolchain)')
    p.add_argument('-n', '--dry-run', action='store_true', help='run the checks, write nothing')
    p.add_argument('--no-pad', action='store_true',
                   help='vendor_dlkm: write the filesystem only, do not pad the image to the size of the '
                        'stock image')
    p.add_argument('--force', action='store_true', help='write the image even when a check fails')
    p.set_defaults(func=cmd_swap)
    args, rest = ap.parse_known_args()
    if rest:
        # argparse stops taking module names at the first option: the names
        # that follow one arrive here
        if args.cmd != 'swap' or any(r.startswith('-') for r in rest):
            ap.error('unrecognized arguments: ' + ' '.join(rest))
        args.modules += rest
    if not args.cmd:
        ap.print_help()
        return 2
    try:
        return args.func(args)
    except Error as e:
        print('vendor_modules.py: error: %s' % e, file=sys.stderr)
        return 1
    except (OSError, subprocess.CalledProcessError, struct.error, ValueError) as e:
        print('vendor_modules.py: error: %s' % e, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
