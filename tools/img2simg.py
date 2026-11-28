#!/usr/bin/env python3
"""Convert a raw disk image to an Android sparse image, or check one.

  img2simg.py RAW.img OUT.simg        convert
  img2simg.py --sha256 FILE.simg      sha256 of the raw image it expands to

Why: fastboot (37.0.1) reads a raw image that is smaller than its partition
completely into memory to look for an AVB footer, and dies on a 16 GiB root
image with "Failed reading from userdata" before sending anything. A sparse
input skips that step, and fastboot splits it to the phone's download limit.

Like AOSP img2simg: 4096-byte blocks, all-zero blocks become FILL chunks
(the phone WRITES zeros there; a DONT_CARE chunk would leave the partition's
old content in place, which is wrong for zeroed filesystem metadata), every
other block is RAW. No checksum chunk.
"""
import hashlib, os, struct, sys

BLK = 4096
MAGIC = 0xED26FF3A
RAW, FILL, DONT_CARE, CRC32 = 0xCAC1, 0xCAC2, 0xCAC3, 0xCAC4
STEP = 1024                     # blocks read per step (4 MiB)
MAX_RAW = 16 * 1024 * 1024 // BLK   # blocks per RAW chunk (16 MiB)
ZERO = bytes(BLK)
ZEROS = bytes(BLK * STEP)


def convert(src, dst):
    size = os.path.getsize(src)
    if size == 0 or size % BLK:
        sys.exit(f'{src}: size {size} is not a multiple of {BLK}')
    total = size // BLK
    chunks = raw_blocks = 0
    with open(src, 'rb') as f, open(dst, 'wb') as o:
        o.write(bytes(28))      # header, rewritten at the end
        pending = []            # RAW data not yet written
        pending_blocks = 0
        zero_run = 0

        def flush_raw():
            nonlocal pending, pending_blocks, chunks, raw_blocks
            if pending_blocks:
                o.write(struct.pack('<HHII', RAW, 0, pending_blocks, 12 + pending_blocks * BLK))
                for b in pending:
                    o.write(b)
                chunks += 1
                raw_blocks += pending_blocks
                pending, pending_blocks = [], 0

        def flush_zero():
            nonlocal zero_run, chunks
            if zero_run:
                o.write(struct.pack('<HHII', FILL, 0, zero_run, 16) + bytes(4))
                chunks += 1
                zero_run = 0

        done = 0
        while done < total:
            buf = f.read(min(STEP, total - done) * BLK)
            if len(buf) % BLK or not buf:
                sys.exit(f'{src}: short read at block {done}')
            n = len(buf) // BLK
            if buf == ZEROS[:len(buf)]:
                flush_raw()
                zero_run += n
            else:
                for i in range(n):
                    blk = buf[i * BLK:(i + 1) * BLK]
                    if blk == ZERO:
                        flush_raw()
                        zero_run += 1
                    else:
                        flush_zero()
                        pending.append(blk)
                        pending_blocks += 1
                        if pending_blocks == MAX_RAW:
                            flush_raw()
            done += n
        flush_raw()
        flush_zero()
        o.seek(0)
        o.write(struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BLK, total, chunks, 0))
    print(f'{dst}: {total} blocks, {chunks} chunks, {raw_blocks * BLK / 2**30:.2f} GiB of data, '
          f'{(total - raw_blocks) * BLK / 2**30:.2f} GiB of zeros')


def expand_sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        magic, major, minor, fhs, chs, blk, total, chunks, _ = struct.unpack('<IHHHHIIII', f.read(28))
        if magic != MAGIC or major != 1 or fhs != 28 or chs != 12:
            sys.exit(f'{path}: not an Android sparse image')
        seen = 0
        for _ in range(chunks):
            kind, _, n, tot = struct.unpack('<HHII', f.read(12))
            if kind == RAW:
                assert tot == 12 + n * blk
                left = n * blk
                while left:
                    d = f.read(min(left, 4 << 20))
                    assert d, 'truncated'
                    h.update(d)
                    left -= len(d)
            elif kind == FILL:
                assert tot == 16
                pat = f.read(4) * (blk // 4)
                big = pat * 1024
                left = n
                while left >= 1024:
                    h.update(big)
                    left -= 1024
                h.update(pat * left)
            elif kind == DONT_CARE:
                sys.exit(f'{path}: has DONT_CARE chunks, the expansion is not defined')
            elif kind == CRC32:
                f.read(4)
                continue
            else:
                sys.exit(f'{path}: unknown chunk type {kind:#x}')
            seen += n
        assert seen == total, (seen, total)
        assert f.read(1) == b'', 'data after the last chunk'
    print(h.hexdigest())


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--sha256':
        expand_sha256(sys.argv[2])
    elif len(sys.argv) == 3:
        if os.path.exists(sys.argv[2]):
            sys.exit(f'refusing to overwrite {sys.argv[2]}')
        convert(sys.argv[1], sys.argv[2])
    else:
        sys.exit(__doc__)
