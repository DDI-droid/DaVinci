"""Reads what davinci-node printed on a terminal and writes the QR code in it as an image a scanner reads."""
import sys

PIXELS = 8
START, END = "\x1b[30;107m", "\x1b[0m"
TOP, BOTTOM = "\u2588\u2580", "\u2588\u2584"


def main():
    said = sys.stdin.buffer.read().decode("utf-8", errors="replace")
    rows = [line.split(START)[1].split(END)[0] for line in said.splitlines() if START in line]
    modules = [[c in dark for c in row] for row in rows for dark in (TOP, BOTTOM)]
    out = sys.stdout.buffer
    out.write(b"P5 %d %d 255\n" % (len(modules[0]) * PIXELS, len(modules) * PIXELS))
    for row in modules:
        out.write(b"".join((b"\0" if dark else b"\xff") * PIXELS for dark in row) * PIXELS)


if __name__ == "__main__":
    main()
