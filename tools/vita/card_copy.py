#!/usr/bin/env python3
"""Copy to / compare with the Vita card without trusting the macOS cache.

  card_copy.py copy SRC DST    write DST.part, F_FULLFSYNC, rename, flush the folder
  card_copy.py cmp SRC DST     compare with F_NOCACHE reads (exit 1 when different)
"""
import fcntl, os, sys

F_NOCACHE, F_FULLFSYNC = 48, 51
CHUNK = 1 << 20


def full_sync(fd):
    try:
        fcntl.fcntl(fd, F_FULLFSYNC)
    except OSError:
        os.fsync(fd)


def copy(src, dst):
    part = dst + ".part"
    with open(src, "rb") as i, open(part, "wb") as o:
        while chunk := i.read(CHUNK):
            o.write(chunk)
        o.flush()
        full_sync(o.fileno())
    os.replace(part, dst)
    for path in (dst, os.path.dirname(dst)):
        fd = os.open(path, os.O_RDONLY)
        try:
            full_sync(fd)
        except OSError:
            pass
        finally:
            os.close(fd)


def same(src, dst):
    if os.stat(src).st_size != os.stat(dst).st_size:
        return False
    with open(src, "rb") as a, open(dst, "rb", buffering=0) as b:
        fcntl.fcntl(b.fileno(), F_NOCACHE, 1)
        while True:
            x = a.read(CHUNK)
            y = b""
            while len(y) < len(x):
                more = b.read(len(x) - len(y))
                if not more:
                    break
                y += more
            if x != y:
                return False
            if not x:
                return True


if __name__ == "__main__":
    op, src, dst = sys.argv[1:4]
    if op == "copy":
        copy(src, dst)
    elif op == "cmp":
        sys.exit(0 if same(src, dst) else 1)
    else:
        sys.exit(2)
