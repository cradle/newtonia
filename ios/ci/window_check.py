#!/usr/bin/env python3
"""One stage of ios/ci/ipad_launch_check.sh: does the game fill its window?

usage: window_check.py <stage> <frames.txt> <game.log> <screenshot.bmp> [window|screen]

frames.txt is what the UI test wrote: the screen and the game's window as
the home screen has them, in points. Three things have to agree with it:

  - the size the game last said it draws at ("Window: WxH px" at start,
    "Window resized: WxH px" after), which has to be the window's;
  - the screenshot: every quarter of the window holds something the game
    drew (the menu is stars and line art on black, so a game that draws
    into a part of its window leaves a quarter of it empty), and the window
    is neither empty nor one flat colour;
  - the optional last argument: "window" wants a window smaller than the
    screen, "screen" one that covers it.
"""
import re
import struct
import sys

stage, frames_path, log_path, bmp_path = sys.argv[1:5]
want = sys.argv[5] if len(sys.argv) > 5 else ''
problems = []

try:
    f = open(frames_path).read().split()
    sw, sh, scale = float(f[1]), float(f[2]), float(f[4])
    wx, wy, ww, wh = (float(v) for v in f[6:10])
except (OSError, IndexError, ValueError):
    sys.exit('%s: the UI test wrote no window frame (%s)' % (stage, frames_path))

full = ww >= sw and wh >= sh
print('%s: screen %dx%d pt, window %dx%d pt at %d,%d (%s)'
      % (stage, sw, sh, ww, wh, wx, wy, 'full screen' if full else 'in a window'))
if want == 'window' and full:
    problems.append('expected a window smaller than the screen')
if want == 'screen' and not full:
    problems.append('expected the window to cover the screen')

sizes = re.findall(r'Window(?: resized)?: (\d+)x(\d+) px', open(log_path, errors='replace').read())
if not sizes:
    problems.append('the game logged no window size')
else:
    gw, gh = (int(v) for v in sizes[-1])
    ew, eh = round(ww * scale), round(wh * scale)
    print('%s: the game draws at %dx%d px, its window is %dx%d px' % (stage, gw, gh, ew, eh))
    if abs(gw - ew) > 2 or abs(gh - eh) > 2:
        problems.append('the game draws at %dx%d px in a window of %dx%d px' % (gw, gh, ew, eh))

try:
    d = open(bmp_path, 'rb').read()
except OSError:
    d = b''
if len(d) < 54:
    problems.append('no screenshot')
else:
    off, = struct.unpack_from('<I', d, 10)
    w, h = struct.unpack_from('<ii', d, 18)
    bpp = struct.unpack_from('<H', d, 28)[0] // 8
    row = (bpp * w + 3) // 4 * 4
    lit_table = bytes(1 if v > 48 else 0 for v in range(256))

    def line(y):  # y counted from the top of the picture
        r = y if h < 0 else h - 1 - y
        return d[off + r * row: off + r * row + bpp * w]

    # The window's rectangle in pixels, pulled in from its rounded corners
    # and the wallpaper beside it.
    inset = 0.05 * min(ww, wh) * scale
    x0, x1 = int(wx * scale + inset), int((wx + ww) * scale - inset)
    y0, y1 = int(wy * scale + inset), int((wy + wh) * scale - inset)
    x0, x1 = max(x0, 0), min(x1, w)
    y0, y1 = max(y0, 0), min(y1, abs(h))
    xm, ym = (x0 + x1) // 2, (y0 + y1) // 2
    quarters = {'top left': 0, 'top right': 0, 'bottom left': 0, 'bottom right': 0}
    for y in range(y0, y1):
        px = line(y)
        left = right = 0
        for c in range(3):
            chan = px[c::bpp].translate(lit_table)
            left = max(left, sum(chan[x0:xm]))
            right = max(right, sum(chan[xm:x1]))
        v = 'top' if y < ym else 'bottom'
        quarters[v + ' left'] += left
        quarters[v + ' right'] += right
    area = max((x1 - x0) * (y1 - y0), 1)
    share = 100.0 * sum(quarters.values()) / area
    print('%s: %.2f%% of the window is lit; by quarter: %s' % (
        stage, share, ', '.join('%s %d px' % kv for kv in quarters.items())))
    for name, n in quarters.items():
        if n == 0:
            problems.append('nothing is drawn in the %s quarter of the window' % name)
    if not 0.02 < share < 90.0:
        problems.append('the window is empty or one flat colour')

for p in problems:
    print('::error::iPad %s: %s' % (stage, p))
sys.exit(1 if problems else 0)
