#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Frame observer: takes QMP screen dumps of a guest as fast as it can and
checks each for partial frames of the test window the guest says is on
screen. The guest names phases on its serial console:

    echo "PHASE <name> <kind>" > /dev/dprintf

kind is one of
  flat   directbmp/viewbmp: content 480x360 at (300,150), one of four flat
         colours per frame below a 16 row frame counter. More than one of
         the colours in a dump is a partial frame.
  fill   drawbench fill-window-sync: an 800x600 view filled with one random
         colour per frame; more than one colour inside is a partial frame.
  win    winloop: a 400x300 magenta window; a dump in which the magenta
         bounding box is neither absent nor 400x300 is a partial frame.
  drag   like win, while this script drags the window with the pointer.
  resize <x> <y>  checks every dump for unpainted black areas while this
         script drags the resize corner at (x,y) back and forth.
  black  the same check without input.
  any    only counted (and checked for changing at all).
  end    stop.
usage: check_frames.py <run-directory>
"""
import json, os, socket, sys, time, threading
import numpy as np

D = sys.argv[1]
SPICE = os.path.exists(D + '/spice.sock')
SHOT = '/dev/shm/%s.ppm' % os.path.basename(D.rstrip('/'))
COLORS = np.array([[255, 0, 0], [0, 255, 0], [0, 0, 255], [255, 255, 0]])

class QMP:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(path)
        self.f = self.s.makefile('rw'); self.lock = threading.Lock()
        self.f.readline(); self.cmd('qmp_capabilities')
    def cmd(self, name, **args):
        with self.lock:
            self.f.write(json.dumps({'execute': name, 'arguments': args}) + '\n'); self.f.flush()
            while True:
                line = self.f.readline()
                if not line: raise EOFError
                r = json.loads(line)
                if 'return' in r or 'error' in r: return r

def load(path):
    b = open(path, 'rb').read()
    p = b.split(b'\n', 3)
    w, h = map(int, p[1].split())
    return np.frombuffer(p[3], np.uint8, w * h * 3).reshape(h, w, 3)

def near(a, c, tol=40):
    c = np.array(c)
    lo = np.clip(c - tol, 0, 255).astype(np.uint8); hi = np.clip(c + tol, 0, 255).astype(np.uint8)
    return ((a >= lo) & (a <= hi)).all(axis=2)

def check_flat(a):
    h, w, _ = a.shape
    if h < 510 or w < 780: return 'absent', None
    r = a[168:508, 302:778]
    R, G, B = r[..., 0], r[..., 1], r[..., 2]
    Rh, Gh, Bh = R > 215, G > 215, B > 215
    Rl, Gl, Bl = R < 40, G < 40, B < 40
    counts = [int((Rh & Gl & Bl).sum()), int((Rl & Gh & Bl).sum()), int((Rl & Gl & Bh).sum()),
        int((Rh & Gh & Bl).sum())]
    total = r.shape[0] * r.shape[1]
    present = [i for i, n in enumerate(counts) if n > 0]
    if sum(counts) < total // 50: return 'absent', None
    if len(present) == 1 and counts[present[0]] == total:
        code = a[150 + 8, 300 + 15:780:30]
        n = sum((1 << i) for i in range(16) if code[i].astype(int).sum() > 384) - 1
        return 'whole', n
    if len(present) >= 2 and sorted(counts)[-2] > 16: return 'partial', None
    return 'mixed', None

def check_fill(a, origin):
    h, w, _ = a.shape
    x, y = origin
    if h < y + 600 or w < x + 800: return 'absent', None
    r = np.ascontiguousarray(a[y + 2:y + 598, x + 2:x + 798])
    if (r == r[0, 0]).all(): return 'whole', None
    d = np.abs(r.astype(np.int16) - r[0, 0].astype(np.int16)).max(axis=2) <= 8
    if d.all(): return 'whole', None
    # one colour above another, each a full-width band: a frame half shown
    rows = d.all(axis=1)
    rows2 = (np.abs(r.astype(np.int16) - r[-1, -1].astype(np.int16)).max(axis=2) <= 8).all(axis=1)
    if (rows | rows2).all() and rows.any() and rows2.any(): return 'partial', None
    return 'mixed', None

def check_win(a):
    m = (a[..., 0] > 225) & (a[..., 2] > 225) & (a[..., 1] < 30)
    if m.sum() < 200: return 'absent', None
    ys = np.where(m.any(axis=1))[0]; xs = np.where(m.any(axis=0))[0]
    box = (int(xs[-1] - xs[0] + 1), int(ys[-1] - ys[0] + 1))
    if box == (400, 300): return 'whole', (int(xs[0]), int(ys[0]))
    return 'partial', box

def check_black(a):
    # unpainted (black) area: at least 3 adjacent columns with a vertical
    # run of 40 black pixels. Text and borders don't make such runs.
    m = ((a[..., 0] < 10) & (a[..., 1] < 10) & (a[..., 2] < 10)).astype(np.int32)
    c = np.cumsum(m, axis=0)
    run = (c[40:] - c[:-40]) == 40
    cols = run.any(axis=0)
    wide = cols[:-2] & cols[1:-1] & cols[2:]
    if not wide.any(): return 'whole', None
    xs = np.where(cols)[0]; ys = np.where(run.any(axis=1))[0]
    return 'partial', (int(xs[0]), int(ys[0]), int(xs[-1]), int(ys[-1]) + 40, int(m.sum()))

def drag(q, stop, log, start=(230, 140), amp=(150, 60)):
    # drag the winloop "hold" window by its tab, back and forth
    def move(x, y):
        q.cmd('input-send-event', events=[
            {'type': 'abs', 'data': {'axis': 'x', 'value': int(x * 32767 / W[0])}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': int(y * 32767 / W[1])}}])
    def button(down):
        q.cmd('input-send-event', events=[{'type': 'btn', 'data': {'down': down, 'button': 'left'}}])
    time.sleep(2.5)
    x, y = start
    if x < 0 and LAST[0] is not None:
        # the bottom right corner of the only large light area: the window
        a = LAST[0]
        m = (a[..., 0] > 200) & (a[..., 1] > 200) & (a[..., 2] > 200)
        m[0:110, a.shape[1] - 150:] = False
        ys = np.where(m.sum(axis=1) > 100)[0]; xs = np.where(m.sum(axis=0) > 100)[0]
        if len(xs) and len(ys): x, y = int(xs[-1]) - 6, int(ys[-1]) - 6
        print('resize corner at', x, y, flush=True)
    move(x, y); time.sleep(0.2); button(True); time.sleep(0.2)
    t = 0
    while not stop.is_set():
        dx = int(amp[0] * (1 - abs((t % 120) - 60) / 60.0))
        dy = int(amp[1] * (1 - abs((t % 80) - 40) / 40.0))
        move(x + dx, y + dy); log.append((time.monotonic(), dx, dy))
        t += 1; time.sleep(1 / 60.0)
    button(False); move(W[0] - 5, W[1] - 5)

def park(q):
    # the pointer, out of every test window
    for v in (32000, 32700):
        q.cmd('input-send-event', events=[
            {'type': 'abs', 'data': {'axis': 'x', 'value': v}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': v}}])
        time.sleep(0.05)

class Spice:
    """Every display event of the guest, from capture-unix on its SPICE socket."""
    def __init__(self):
        import subprocess, queue
        self.q = queue.Queue(maxsize=3); self.swap = None; self.flip = False; self.dropped = 0; self.frames = 0
        env = dict(os.environ, COMPOSITOR_RENDER_NODE='/dev/dri/by-path/pci-0000:da:00.0-render')
        self.p = subprocess.Popen([os.path.dirname(os.path.abspath(__file__)) + '/capture-unix',
            D + '/spice.sock', '86400000'], stdout=subprocess.PIPE, stderr=open(D + '/capture.err', 'w'), env=env)
        threading.Thread(target=self.read, daemon=True).start()
    def read(self):
        size = 8 + 1280 * 800 * 4
        f = self.p.stdout
        while True:
            b = f.read(size)
            if len(b) < size: self.q.put(None); return
            self.frames += 1
            try: self.q.put_nowait(b)
            except Exception: self.dropped += 1
    def get(self):
        import queue
        try: b = self.q.get(timeout=0.3)
        except queue.Empty: return 'none', None
        if b is None: return 'eof', None
        a = np.frombuffer(b, np.uint8, 1280 * 800 * 4, 8).reshape(800, 1280, 4)
        if self.swap is None and (a[300, 3:8, 0] != a[300, 3:8, 2]).any():
            # the desktop's blue, at the left edge: which byte is red?
            self.swap = bool(a[300, 5, 0] > a[300, 5, 2])
        # A GL scanout may come bottom row first: Deskbar is in the top right.
        if a[8, 1200:1270, 0:3].min() > 170: self.flip = False
        elif a[791, 1200:1270, 0:3].min() > 170: self.flip = True
        if self.flip: a = a[::-1]
        return 'frame', (a[:, :, 2::-1] if self.swap else a[:, :, 0:3])

W = [1280, 800]
LAST = [None]
def main():
    q = QMP(D + '/qmp.sock')
    spice = Spice() if SPICE else None
    serial = open(D + '/serial.log', 'rb')
    phase, kind = 'boot', 'any'
    stats = {}; samples = 0; fillorigin = (100, 80)
    out = open(D + '/observe.jsonl', 'a')
    dragstop = None; draglog = []
    def st(name):
        return stats.setdefault(name, {'kind': kind, 'observations': 0, 'absent': 0, 'whole': 0,
            'partial': 0, 'mixed': 0, 'distinct': 0, 'numbers': [], 'times': [], 'backward': 0,
            'start': time.monotonic(), 'last': None, 'positions': 0})
    buf = b''
    while True:
        chunk = serial.read()
        if chunk:
            buf += chunk
            *lines, buf = buf.split(b'\n')
            for l in lines:
                if b'PHASE ' in l:
                    f = l[l.index(b'PHASE ') + 6:].decode('ascii', 'replace').split()
                    if dragstop: dragstop.set(); dragstop = None
                    if phase in stats: stats[phase]['end'] = time.monotonic()
                    phase, kind = f[0], (f[1] if len(f) > 1 else 'any')
                    if kind == 'fill' and len(f) > 3: fillorigin = (int(f[2]), int(f[3]))
                    print(time.strftime('%H:%M:%S'), 'phase', phase, kind, flush=True)
                    if kind not in ('drag', 'resize', 'end'):
                        try: park(q)
                        except Exception: pass
                    if kind in ('drag', 'resize'):
                        dragstop = threading.Event()
                        a2 = (q, dragstop, draglog)
                        if kind == 'resize': a2 += ((int(f[2]), int(f[3])), (260, 160))
                        threading.Thread(target=drag, args=a2, daemon=True).start()
        if kind == 'end': break
        if spice:
            what, a = spice.get()
            if what == 'eof': break
            if what == 'none': continue
            now = time.monotonic()
        else:
            try:
                r = q.cmd('screendump', filename=SHOT)
            except (EOFError, OSError, ValueError): break
            if 'error' in r: time.sleep(0.05); continue
            now = time.monotonic()
            try: a = load(SHOT)
            except Exception: continue
        W[0], W[1] = a.shape[1], a.shape[0]
        LAST[0] = a
        s = st(phase); s['observations'] += 1
        if kind == 'flat': res, info = check_flat(a)
        elif kind == 'fill': res, info = check_fill(a, fillorigin)
        elif kind in ('win', 'drag'): res, info = check_win(a)
        elif kind in ('resize', 'black'): res, info = check_black(a)
        else:
            res, info = 'whole', None
        s[res] += 1
        key = a[::16, ::16].tobytes() if kind in ('any', 'resize', 'black') else (info if kind != 'fill' else a[fillorigin[1] + 300, fillorigin[0] + 400].tobytes())
        if res == 'whole' and key != s['last']:
            if kind == 'flat' and s['last'] is not None and info is not None and info < s['last']: s['backward'] += 1
            s['last'] = key; s['distinct'] += 1; s['times'].append(now)
        if kind == 'resize' and s['observations'] % 70 == 35 and s['observations'] < 300:
            from PIL import Image
            Image.fromarray(np.ascontiguousarray(a)).save('%s/sample-%s-%d.png' % (D, phase, s['observations']))
        if res in ('partial', 'mixed') and samples < 12:
            samples += 1
            from PIL import Image
            Image.fromarray(np.ascontiguousarray(a)).save('%s/%s-%s-%d.png' % (D, res, phase, s['observations']))
            out.write(json.dumps({'phase': phase, 'result': res, 'info': info, 'n': s['observations']}) + '\n'); out.flush()
    summary = {}
    for name, s in stats.items():
        t = np.diff(np.array(s['times'])) * 1000 if len(s['times']) > 2 else np.array([])
        dur = (s.get('end', time.monotonic()) - s['start'])
        summary[name] = {k: s[k] for k in ('kind', 'observations', 'absent', 'whole', 'partial', 'mixed', 'distinct', 'backward')}
        summary[name].update(seconds=round(dur, 1), dumps_per_s=round(s['observations'] / max(dur, 0.001), 1))
        if len(t):
            summary[name].update(interval_ms_median=round(float(np.median(t)), 2), interval_ms_p95=round(float(np.percentile(t, 95)), 2),
                interval_ms_max=round(float(t.max()), 2))
    if spice: summary['_capture'] = {'kind': 'spice', 'frames': spice.frames, 'dropped_by_observer': spice.dropped}
    json.dump(summary, open(D + '/observe.json', 'w'), indent=1)
    print(json.dumps(summary, indent=1))
    try: os.unlink(SHOT)
    except OSError: pass
main()
