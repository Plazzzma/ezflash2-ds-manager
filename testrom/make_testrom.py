"""Pads the compiled test ROM with the generated filler data it checks at boot."""
import struct, sys

PAD_START, PAD_END = 0x10000, 0x200000
src, dst = sys.argv[1], sys.argv[2]
code = open(src, 'rb').read()
if len(code) > PAD_START:
    sys.exit(f"program is {len(code):#x} bytes, must fit below {PAD_START:#x}")
out = bytearray(code) + bytes(PAD_START - len(code))
out += b''.join(struct.pack('<I', (o * 0x9E3779B1 + 0x12345678) & 0xFFFFFFFF)
                for o in range(PAD_START, PAD_END, 4))
open(dst, 'wb').write(out)
print(f"{dst}: {len(out):#x} bytes")
