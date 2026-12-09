sudo python3 - <<'PY'
import os

path = "/dev/hidraw0"
fd = os.open(path, os.O_RDONLY)

prev = None
print(f"Listening on {path}. Press the button.")
while True:
    data = os.read(fd, 64)
    b = bytes(data)
    print("report:", b.hex(' '))
    if prev is not None and len(prev) == len(b):
        diffs = []
        for i, (a, c) in enumerate(zip(prev, b)):
            if a != c:
                diffs.append(f"byte {i}: {a:02x} -> {c:02x}")
        if diffs:
            print(" changed:", ", ".join(diffs))
    prev = b
