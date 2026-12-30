"""Small, user-private mailbox shared with the compositor, layout in layer/layer.cpp."""
import mmap
import os
import struct
import time

from settings import IPC

SIZE = 1312
BINS = struct.Struct("<320I")
COUNT = sum((x-31.5)**2 + (y-31.5)**2 < .225625 * 64**2
            for y in range(64) for x in range(64)) * 2


class Bridge:
    def __init__(self, path=IPC):
        fd = os.open(path, os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0), 0o600)
        try:
            if not os.fstat(fd).st_size:
                os.ftruncate(fd, SIZE)
            if os.fstat(fd).st_size != SIZE:
                raise OSError("Invalid shared memory size")
            self.mem = mmap.mmap(fd, SIZE)
        finally:
            os.close(fd)

    def send(self, scale=None):
        value = 0
        # Match the layer's transport guard. Driver codes are rounded to integers.
        if scale is not None and 0.235 <= scale <= 1:
            value = (time.monotonic_ns() // 1_000_000 << 24) | round(scale * 10_000)
        # One aligned 64-bit store on the headset.
        self.mem[0:8] = struct.pack("<Q", value)

    def sample(self):
        # A compositor publish can overlap this copy. Retry without stalling
        # either thread, so a torn read won't flash the backlight to unity.
        for _ in range(3):
            stamp = self.mem[8:16]
            hist = BINS.unpack_from(self.mem, 16)
            if stamp == bytes(8) or stamp != self.mem[8:16]:
                continue
            if sum(hist[:64]) != COUNT or sum(hist[64:]) != COUNT:
                break
            return int.from_bytes(stamp, "little"), (hist[:64], hist[64:])
        return 0, None

    def info(self):
        gpu, method, pid, status = struct.unpack_from("<fIII", self.mem, 16+BINS.size)
        return dict(gpu_ms=round(gpu, 3), method=method, pid=pid, layer=status)

    def close(self):
        self.send()
        self.mem.close()
