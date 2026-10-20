import hashlib
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib

HEADER = struct.Struct('>4sI4sIIIII')
MAGIC = b'PSAR'
ENTRY_SIZE = 30


class Psarc:
    def __init__(self, path):
        self.path = Path(path)
        with self.path.open('rb') as f:
            head = f.read(HEADER.size)
            if len(head) < HEADER.size:
                raise ValueError(f'{path}: truncated PSARC header')
            (magic, self.version, self.compression, self.toc_length, self.entry_size, self.count,
             self.block_size, self.flags) = HEADER.unpack(head)
            if magic != MAGIC or self.compression != b'zlib' or self.entry_size != ENTRY_SIZE:
                raise ValueError(f'{path}: not a zlib PSARC')
            toc = f.read(self.toc_length - HEADER.size)
        self.size_bytes = 1
        while 256 ** self.size_bytes < self.block_size:
            self.size_bytes += 1
        self.entries = []
        for i in range(self.count):
            e = toc[i * ENTRY_SIZE:(i + 1) * ENTRY_SIZE]
            self.entries.append((e[:16], struct.unpack('>I', e[16:20])[0], int.from_bytes(e[20:25], 'big'),
                                 int.from_bytes(e[25:30], 'big')))
        table = toc[self.count * ENTRY_SIZE:]
        self.block_sizes = [int.from_bytes(table[i:i + self.size_bytes], 'big')
                            for i in range(0, len(table) - self.size_bytes + 1, self.size_bytes)]
        self.names = self.read_entry(0).decode('utf-8').split('\n') if self.count else []

    def block_count(self, index):
        size = self.entries[index][2]
        return (size + self.block_size - 1) // self.block_size

    def raw_blocks(self, index):
        _, first, size, offset = self.entries[index]
        blocks = []
        with self.path.open('rb') as f:
            f.seek(offset)
            for k in range(self.block_count(index)):
                stored = self.block_sizes[first + k]
                blocks.append(f.read(stored or self.block_size))
        return blocks

    def read_entry(self, index):
        size = self.entries[index][2]
        out = bytearray()
        for k, raw in enumerate(self.raw_blocks(index)):
            want = min(self.block_size, size - k * self.block_size)
            if len(raw) == want:
                out += raw
                continue
            out += zlib.decompress(raw)
        if len(out) != size:
            raise ValueError(f'{self.path}: entry {index} decodes to {len(out)} bytes, expected {size}')
        return bytes(out)

    def index_of(self, name):
        wanted = name.upper()
        for i, n in enumerate(self.names, 1):
            if n.upper() == wanted:
                return i
        raise KeyError(f'{self.path}: no {name}')

    def read(self, name):
        return self.read_entry(self.index_of(name))


def encode_blocks(data, block_size):
    blocks = []
    for start in range(0, len(data), block_size):
        chunk = data[start:start + block_size]
        packed = zlib.compress(chunk, 9)
        blocks.append(packed if len(packed) < len(chunk) else chunk)
    return blocks


def stored_size(raw, block_size):
    return 0 if len(raw) == block_size else len(raw)


def write(src, out_path, replace):
    by_index = {src.index_of(name): data for name, data in replace.items()}
    parts = []
    for i in range(src.count):
        if i in by_index:
            parts.append((len(by_index[i]), encode_blocks(by_index[i], src.block_size)))
        else:
            parts.append((src.entries[i][2], src.raw_blocks(i)))
    total_blocks = sum(len(blocks) for _, blocks in parts)
    toc_length = HEADER.size + src.count * ENTRY_SIZE + total_blocks * src.size_bytes
    entries, table, data = bytearray(), bytearray(), bytearray()
    block_index = 0
    for i, (size, blocks) in enumerate(parts):
        entries += src.entries[i][0] + struct.pack('>I', block_index)
        entries += size.to_bytes(5, 'big') + (toc_length + len(data)).to_bytes(5, 'big')
        for raw in blocks:
            table += stored_size(raw, src.block_size).to_bytes(src.size_bytes, 'big')
            data += raw
        block_index += len(blocks)
    header = HEADER.pack(MAGIC, src.version, b'zlib', toc_length, ENTRY_SIZE, src.count, src.block_size, src.flags)
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=out_path.parent, prefix=out_path.name + '.')
    with os.fdopen(fd, 'wb') as f:
        f.write(header + entries + table + data)
    check = Psarc(tmp)
    for i in range(1, src.count):
        want = by_index[i] if i in by_index else src.read_entry(i)
        if check.read_entry(i) != want:
            os.unlink(tmp)
            raise ValueError(f'{out_path}: verification failed for {src.names[i - 1]}')
    os.replace(tmp, out_path)


def build(names_and_data, block_size=65536, flags=2, version=0x00010004):
    names = [n for n, _ in names_and_data]
    manifest = '\n'.join(names).encode('utf-8')
    contents = [manifest] + [d for _, d in names_and_data]
    digests = [bytes(16)] + [hashlib.md5(n.upper().encode('utf-8')).digest() for n in names]
    size_bytes = 1
    while 256 ** size_bytes < block_size:
        size_bytes += 1
    encoded = [encode_blocks(c, block_size) for c in contents]
    total_blocks = sum(len(b) for b in encoded)
    toc_length = HEADER.size + len(contents) * ENTRY_SIZE + total_blocks * size_bytes
    entries, table, data = bytearray(), bytearray(), bytearray()
    block_index = 0
    for digest, content, blocks in zip(digests, contents, encoded):
        entries += digest + struct.pack('>I', block_index)
        entries += len(content).to_bytes(5, 'big') + (toc_length + len(data)).to_bytes(5, 'big')
        for raw in blocks:
            table += stored_size(raw, block_size).to_bytes(size_bytes, 'big')
            data += raw
        block_index += len(blocks)
    header = HEADER.pack(MAGIC, version, b'zlib', toc_length, ENTRY_SIZE, len(contents), block_size, flags)
    return bytes(header + entries + table + data)


def main(argv):
    if len(argv) >= 3 and argv[2] == '--list':
        archive = Psarc(argv[1])
        for i, name in enumerate(archive.names, 1):
            print(name, archive.entries[i][2])
        return 0
    if len(argv) == 4 and argv[2] == '--cat':
        sys.stdout.buffer.write(Psarc(argv[1]).read(argv[3]))
        return 0
    if len(argv) >= 4:
        replace = {}
        for spec in argv[3:]:
            name, local = spec.split('=', 1)
            replace[name] = Path(local).read_bytes()
        write(Psarc(argv[1]), argv[2], replace)
        print(f'{argv[2]}: {len(replace)} replaced, verified')
        return 0
    print('usage: psarc.py IN.PSARC --list | --cat /PATH | OUT.PSARC /PATH=local_file...', file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
