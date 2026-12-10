#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Put rebuilt kernel modules into a copy of the stock vendor_dlkm image.

    tools/vendor_dlkm.py list  vendor_dlkm.img
    tools/vendor_dlkm.py check vendor_dlkm.img
    tools/vendor_dlkm.py swap  vendor_dlkm.img mtk_gpufreq_mt6789 thermal_interface

list    shows what the image contains.
check   tests every module of the image against the kernel that was built:
        each symbol a stock module imports must be exported, with the same
        CRC, by the new kernel image or by another module.
swap    writes a new image in which the named modules are replaced by the
        ones from the build output. Everything else (files, owners, modes,
        SELinux labels, UUID, build time) is taken over from the stock image.
        A module is only accepted when it fits where the stock one was: same
        name, same dependencies, same symbol CRCs. -n only runs these checks.

The stock image must be a plain (not sparse, not lz4) uncompressed EROFS
image, which is what Samsung ships for the Galaxy A07. Only Python 3 is
needed; llvm-strip from the kernel toolchain is used when the rebuilt modules
carry debug information.

The new image holds the filesystem only. The dm-verity hash tree and the AVB
footer of the stock image are not reproduced, see README.md.
"""

import argparse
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

class Image:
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
        # AVB footer (64 bytes, big endian) at the very end of a partition image
        self.avb = None
        foot = self.raw[-64:]
        if foot[:4] == b'AVBf':
            orig, vb_off, vb_size = struct.unpack_from('>QQQ', foot, 12)
            self.avb = dict(original_size=orig, vbmeta_offset=vb_off, vbmeta_size=vb_size)
        try:
            self.tree = self._node(self.root_nid, set())
        except (struct.error, IndexError, UnicodeError) as e:
            raise Error('%s: damaged or unsupported EROFS image (%s)' % (path, e))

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
        crcs, exported = {}, []
        symtab = next((s for s in secs if s[1] == 2), None)
        if symtab:
            strtab = secs[symtab[6]][4]
            for off in range(symtab[4], symtab[4] + symtab[5], 24):
                st_name, _info, _other, shndx, value, _size = struct.unpack_from('<IBBHQQ', data, off)
                name = cstr(strtab, st_name)
                if name.startswith('__crc_'):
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
    def magic(self):
        """vermagic without the kernel release: kernel/module.c same_magic()
        ignores the release when the module carries CRCs."""
        return self.one('vermagic').partition(' ')[2]


def norm(name):
    name = os.path.basename(name)
    if name.endswith('.ko'):
        name = name[:-3]
    return name.replace('-', '_')


def image_modules(tree):
    """{normalized name: (path, Node, Module)} for every .ko in the image."""
    mods = {}
    for path, node in tree.walk():
        if path.endswith('.ko') and stat.S_ISREG(node.mode):
            mods[norm(path)] = (path, node, Module(node.data, path))
    return mods


def read_symvers(build_dir):
    """What the build produced: ({symbol: crc} exported by vmlinux,
    {symbol: (crc, module)} exported by modules, names of all modules,
    names of all global symbols vmlinux defines)."""
    for sub in ('kernel-5.10', '.'):
        path = os.path.join(build_dir, sub, 'Module.symvers')
        if os.path.isfile(path):
            break
    else:
        raise Error('Module.symvers not found under %s: build the kernel first (./build_kernel.sh) '
                    'or pass --build-dir' % build_dir)
    kernel, modules = {}, {}
    with open(path) as f:
        for line in f:
            part = line.rstrip('\n').split('\t')
            if len(part) < 3:
                continue
            crc, sym, owner = int(part[0], 16), part[1], part[2]
            if owner == 'vmlinux':
                kernel[sym] = crc
            else:
                modules[sym] = (crc, norm(owner))
    if not kernel:
        raise Error('%s lists no kernel symbols' % path)
    names = {owner for _crc, owner in modules.values()}
    names.update(norm(f) for f in os.listdir(build_dir) if f.endswith('.ko'))
    defined = set()                     # global symbols of vmlinux, exported or not
    sysmap = os.path.join(os.path.dirname(path), 'System.map')
    if os.path.isfile(sysmap):
        with open(sysmap) as f:
            for line in f:
                part = line.split()
                if len(part) == 3 and part[1].isupper():
                    defined.add(part[2])
    return kernel, modules, names, defined


def find_built_module(build_dir, name):
    direct = [os.path.join(build_dir, f) for f in os.listdir(build_dir)
              if f.endswith('.ko') and norm(f) == name] if os.path.isdir(build_dir) else []
    if direct:
        return direct[0]
    for top, _dirs, files in os.walk(build_dir):
        for f in files:
            if f.endswith('.ko') and norm(f) == name:
                return os.path.join(top, f)
    return None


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


# ------------------------------------------------------------------ commands

def cmd_list(args):
    img = Image(args.image)
    print('%s: EROFS, %d blocks of %d bytes = %d bytes, %d inodes'
          % (args.image, img.blocks, BLKSZ, img.fs_size, img.inos))
    if img.avb:
        print('AVB footer: filesystem %d bytes, then hash tree and vbmeta up to %d bytes (dm-verity)'
              % (img.avb['original_size'], len(img.raw)))
    for path, node in img.tree.walk():
        kind = 'd' if node.is_dir() else 'l' if stat.S_ISLNK(node.mode) else '-'
        label = node.xattrs.get('security.selinux', b'').decode()
        print('%s%04o %5d %5d %9s  %-28s %s' % (kind, node.mode & 0o7777, node.uid, node.gid,
                                               '' if node.is_dir() else len(node.data), label, path))
    return 0


def check_stock_modules(mods, kernel, built, defined):
    """Test the imports of every stock module of the image.

    Returns:
      problems  {module: [reason]}: the module cannot load on the new kernel
      outside   {module that is not in the image: image modules that need it}
      rebuilt   symbols that have another CRC in the rebuilt copy of such an
                outside module (matters only if that module is replaced too)
      unknown   symbols that only the stock copy of an outside module can
                provide; they cannot be tested without that module
    """
    provided = {}                       # symbol -> (crc, module) inside the image
    for name, (_path, _node, mod) in mods.items():
        for sym, crc in mod.exports.items():
            provided[sym] = (crc, name)
    problems, outside, rebuilt, unknown = {}, {}, [], []
    for name, (_path, _node, mod) in sorted(mods.items()):
        foreign = [d for d in mod.depends if norm(d) not in mods]
        for dep in foreign:
            outside.setdefault(norm(dep), set()).add(name)
        for sym, crc in sorted(mod.imports.items()):
            if sym in kernel:
                if kernel[sym] != crc:
                    what = 'struct module (module_layout)' if sym == 'module_layout' else sym
                    problems.setdefault(name, []).append(
                        '%s has CRC %08x in the new kernel, the module needs %08x' % (what, kernel[sym], crc))
            elif sym in provided:
                pcrc, owner = provided[sym]
                if pcrc is not None and pcrc != crc:
                    problems.setdefault(name, []).append(
                        '%s from %s has CRC %08x, the module needs %08x' % (sym, owner, pcrc, crc))
            elif sym in built:
                if built[sym][0] != crc:
                    rebuilt.append('%s needs %s with CRC %08x, the rebuilt %s has %08x'
                                   % (name, sym, crc, built[sym][1], built[sym][0]))
            elif sym in defined:
                problems.setdefault(name, []).append(
                    'needs %s: the new kernel image contains it but does not export it' % sym)
            elif foreign:
                unknown.append('%s needs %s, which no rebuilt module exports (stock: one of %s)'
                               % (name, sym, ', '.join(foreign)))
            else:
                problems.setdefault(name, []).append('needs %s, which nothing exports' % sym)
    return problems, outside, rebuilt, unknown


def cmd_check(args):
    img = Image(args.image)
    mods = image_modules(img.tree)
    kernel, built, built_names, defined = read_symvers(args.build_dir)
    problems, outside, rebuilt, unknown = check_stock_modules(mods, kernel, built, defined)
    imports = sum(len(m.imports) for _p, _n, m in mods.values())
    print('%d modules in %s, %d of them are also produced by this build'
          % (len(mods), args.image, sum(1 for n in mods if n in built_names)))
    print('%d imported symbols checked against %d kernel exports' % (imports, len(kernel)))
    print('%d modules that are not in this image are needed by modules in it '
          '(they are loaded earlier, from the vendor_boot ramdisk)' % len(outside))
    if args.verbose:
        for owner in sorted(outside):
            print('    %-30s needed by %d' % (owner, len(outside[owner])))
        print('modules of the image that this build does not produce:')
        print('    ' + (' '.join(sorted(n for n in mods if n not in built_names)) or '-'))
    for lines, text in (
            (unknown, 'symbols can only come from the stock copy of a ramdisk module: not tested'),
            (rebuilt, 'symbols have another CRC in the rebuilt copy of a ramdisk module: '
                      'no effect unless that ramdisk module is replaced')):
        if lines:
            print('%d %s' % (len(lines), text))
            if args.verbose:
                for line in lines:
                    print('    ' + line)
    for name in sorted(problems):
        for line in problems[name]:
            print('PROBLEM: %s %s' % (name, line))
    if problems:
        print('result: %d stock module%s cannot load on the kernel that was built'
              % (len(problems), '' if len(problems) == 1 else 's'))
        print('        Either make the kernel export what is missing (KMI symbol lists in '
              'kernel-5.10/android/)\n        or replace the module with a rebuilt one (swap).')
    else:
        print('result: every stock module of this image can load on the kernel that was built')
    return 1 if problems else 0


def check_swap(name, old, new, mods, kernel, built, swapping):
    """Why the rebuilt module `new` may not take the place of the stock `old`."""
    errors = []
    if new.one('name') != old.one('name'):
        errors.append('module name is %r, stock has %r' % (new.one('name'), old.one('name')))
    if new.magic != old.magic:
        errors.append('vermagic "%s" does not match stock "%s"' % (new.magic, old.magic))
    if new.depends != old.depends:
        errors.append('dependencies changed: stock %s, rebuilt %s (modules.dep would have to change)'
                      % (','.join(old.depends) or '-', ','.join(new.depends) or '-'))
    for key, index in (('alias', 'modules.alias'), ('softdep', 'modules.softdep')):
        if sorted(new.info.get(key, [])) != sorted(old.info.get(key, [])):
            errors.append('%s entries changed (%s would have to change)' % (key, index))
    provided = {}
    for other, (_path, _node, mod) in mods.items():
        if other != name:
            source = swapping[other] if other in swapping else mod
            for sym, crc in source.exports.items():
                provided[sym] = (crc, other)
    for sym, crc in sorted(new.imports.items()):
        if sym in kernel:
            want, owner = kernel[sym], 'the new kernel'
        elif sym in provided:
            want, owner = provided[sym]
        elif sym in old.imports:
            want, owner = old.imports[sym], 'a stock module outside this image'
        elif sym in built:
            errors.append('imports %s from %s.ko, which the stock module did not need and which is not in '
                          'this image' % (sym, built[sym][1]))
            continue
        else:
            errors.append('imports %s, which neither the kernel nor a stock module is known to export' % sym)
            continue
        if want is not None and want != crc:
            errors.append('imports %s with CRC %08x, %s has %08x' % (sym, crc, owner, want))
    for other, (_path, _node, mod) in sorted(mods.items()):
        if other == name or other in swapping:
            continue
        for sym, crc in sorted(mod.imports.items()):
            if sym in old.exports and sym not in kernel:
                if sym not in new.exports:
                    errors.append('%s needs %s, which the rebuilt module no longer exports' % (other, sym))
                elif new.exports[sym] is not None and new.exports[sym] != crc:
                    errors.append('%s needs %s with CRC %08x, the rebuilt module has %08x'
                                  % (other, sym, crc, new.exports[sym]))
    return errors


def cmd_swap(args):
    img = Image(args.image)
    mods = image_modules(img.tree)
    kernel, built, _names, _defined = read_symvers(args.build_dir)
    wanted = []
    for arg in args.modules:
        name = norm(arg)
        if name not in mods:
            raise Error('%s.ko is not in %s. Modules that are not in vendor_dlkm are loaded from the '
                        'vendor_boot ramdisk and cannot be replaced here.' % (name, args.image))
        if name not in wanted:
            wanted.append(name)
    if os.path.exists(args.output) and os.path.samefile(args.output, args.image):
        raise Error('the output file is the stock image; choose another name with -o')
    new = {}
    for name in wanted:
        src = find_built_module(args.build_dir, name)
        if not src:
            raise Error('%s.ko not found under %s' % (name, args.build_dir))
        new[name] = (src, stripped(src, args.strip))
    swapping = {name: Module(data, src) for name, (src, data) in new.items()}
    failed = False
    for name in wanted:
        path, node, old = mods[name]
        errors = check_swap(name, old, swapping[name], mods, kernel, built, swapping)
        print('%-28s %8d -> %8d bytes  %s' % (os.path.basename(path), len(node.data), len(new[name][1]),
                                             'REFUSED' if errors else 'ok'))
        for line in errors:
            print('    ' + line)
        failed = failed or bool(errors)
    if failed and not args.force:
        print('nothing written. --force writes the image anyway.')
        return 1
    if args.dry_run:
        print('dry run: nothing written')
        return 1 if failed else 0
    for name in wanted:
        mods[name][1].data = new[name][1]

    out = build_image(img.tree, img.sb, img.raw[:SB_OFF])
    fs_size = len(out)
    # Same size as the stock image when it fits, so that the partition does not
    # have to be resized. The filesystem only uses the first fs_size bytes.
    if fs_size < len(img.raw) and not args.no_pad:
        out += b'\0' * (len(img.raw) - fs_size)
    with open(args.output, 'wb') as f:
        f.write(out)
    # read the result back: it must hold exactly the tree that was written
    if not Image(args.output).tree.same(img.tree):
        os.unlink(args.output)
        raise Error('internal error: the written image does not read back correctly')
    print('%s written: %d bytes, filesystem %d bytes (stock: %d bytes, filesystem %d bytes)'
          % (args.output, len(out), fs_size, len(img.raw), img.fs_size))
    if len(out) > len(img.raw):
        print('NOTE: the new image is larger than the stock image. If %s is a full copy of the '
              'partition, vendor_dlkm must be grown when flashing.' % args.image)
    if img.avb:
        print('NOTE: the stock image is protected by dm-verity (AVB hash tree). The new image has no '
              'hash tree: read "Installing rebuilt modules" in README.md before flashing.')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd')
    p = sub.add_parser('list', help='show the content of the image')
    p.add_argument('image')
    p.set_defaults(func=cmd_list)
    p = sub.add_parser('check', help='test the stock modules against the kernel that was built')
    p.add_argument('image')
    p.add_argument('--build-dir', default=DEFAULT_BUILD_DIR, help='kernel build output (default: %(default)s)')
    p.add_argument('-v', '--verbose', action='store_true', help='list the ramdisk modules that are needed')
    p.set_defaults(func=cmd_check)
    p = sub.add_parser('swap', help='write a new image with rebuilt modules')
    p.add_argument('image', help='stock vendor_dlkm image')
    p.add_argument('modules', nargs='+', help='module names, with or without .ko')
    p.add_argument('-o', '--output', default='vendor_dlkm_new.img', help='image to write (default: %(default)s)')
    p.add_argument('--build-dir', default=DEFAULT_BUILD_DIR, help='kernel build output (default: %(default)s)')
    p.add_argument('--strip', help='llvm-strip to use (default: the one of the kernel toolchain)')
    p.add_argument('-n', '--dry-run', action='store_true', help='run the checks, write nothing')
    p.add_argument('--no-pad', action='store_true',
                   help='write the filesystem only, do not pad the image to the size of the stock image')
    p.add_argument('--force', action='store_true', help='write the image even when a check fails')
    p.set_defaults(func=cmd_swap)
    args = ap.parse_args()
    if not args.cmd:
        ap.print_help()
        return 2
    try:
        return args.func(args)
    except Error as e:
        print('vendor_dlkm.py: error: %s' % e, file=sys.stderr)
        return 1
    except (OSError, subprocess.CalledProcessError, struct.error, ValueError) as e:
        print('vendor_dlkm.py: error: %s' % e, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
