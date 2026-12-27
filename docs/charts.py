"""Draws the diagram and the graphs of the README (data: docs/data), for light and dark pages.

usage: python3 docs/charts.py"""
import csv, os
HERE = os.path.dirname(os.path.abspath(__file__))
THEMES = {
    'light': dict(bg='#ffffff', ink='#191919', soft='#666666', grid='#e4e4e4', s=['#257de0', '#f47230', '#00b894'], on=['#ffffff', '#191919', '#191919']),
    'dark': dict(bg='#191919', ink='#efefef', soft='#9c9c9c', grid='#383838', s=['#338ced', '#e76624', '#00a888'], on=['#191919', '#191919', '#191919']),
}
FONT = "font-family=\"system-ui,-apple-system,'Segoe UI',Helvetica,Arial,sans-serif\""
ROWS = [('in step', 'Line by line, in step', 'default'), ('no-sync', 'Line by line, 57.4 Hz', '--no-sync'), ('classic', 'Hidden page', '--classic')]

def read(name):
    return list(csv.DictReader(open(os.path.join(HERE, 'data', name))))

def mean(rows, key):
    return sum(float(r[key]) for r in rows) / len(rows)

class Svg:
    def __init__(self, t, w, h, title, sub, alt):
        self.t, self.w, self.h = t, w, h
        self.o = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" role="img" aria-label="{alt}" {FONT}>',
                  f'<rect width="{w}" height="{h}" rx="8" fill="{t["bg"]}"/>']
        self.text(24, 34, title, size=17, weight=600)
        self.text(24, 55, sub, size=13, color=t['soft'])

    def text(self, x, y, s, size=13, weight=400, color=None, anchor='start'):
        self.o.append(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" font-weight="{weight}" fill="{color or self.t["ink"]}" text-anchor="{anchor}">{s}</text>')

    def line(self, x1, y1, x2, y2, color, width=1):
        self.o.append(f'<line x1="{x1:.1f}" y1="{y1:.1f}" x2="{x2:.1f}" y2="{y2:.1f}" stroke="{color}" stroke-width="{width}"/>')

    def bar(self, x, y, w, h, color, rounded):  # only the end of the data is round
        r = 4 if rounded else 0
        self.o.append(f'<path d="M{x:.1f} {y}h{w - r:.1f}q{r} 0 {r} {r}v{h - 2 * r}q0 {r} {-r} {r}h{-(w - r):.1f}z" fill="{color}"/>')

    def dot(self, x, y, color):
        self.o.append(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="6" fill="{color}" stroke="{self.t["bg"]}" stroke-width="2"/>')

    def save(self, name):
        open(os.path.join(HERE, 'images', name), 'w').write('\n'.join(self.o) + '\n</svg>\n')

def names(g, y0, step):
    for i, (_, name, option) in enumerate(ROWS):
        g.text(24, y0 + i * step - 1, name, weight=600)
        g.text(24, y0 + i * step + 15, option, size=12, color=g.t['soft'])

def axis(g, x0, x1, top, bottom, ticks, scale, unit):
    for v in ticks:
        g.line(scale(v), top, scale(v), bottom, g.t['grid'])
        g.text(scale(v), bottom + 18, f'{v}{unit if v == ticks[-1] else ""}', size=12, color=g.t['soft'], anchor='middle')

def parts(mode, t, data):
    g = Svg(t, 760, 300, 'Where the delay comes from', 'Mean of 8 runs with the test picture, in milliseconds. Less is better.', 'Delay of three methods in parts')
    x = lambda v: 200 + v * 14
    keys = [('picture_ms', 'Test picture'), ('app_ms', 'Mac app'), ('radio_ms', 'USB and radio')]
    lx = 200
    for i, (_, name) in enumerate(keys):
        g.o.append(f'<rect x="{lx}" y="74" width="12" height="12" rx="3" fill="{t["s"][i]}"/>')
        g.text(lx + 18, 84.5, name)
        lx += 40 + len(name) * 7.4
    axis(g, 200, 740, 104, 258, [0, 10, 20, 30], x, ' ms')
    names(g, 128, 52)
    for i, (method, *_rest) in enumerate(ROWS):
        rows = [r for r in data if r['method'] == method]
        at, y = 0, 118 + i * 52
        for k, (key, _) in enumerate(keys):
            v = mean(rows, key)
            left = x(at) + (2 if k else 0)
            g.bar(left, y, x(at + v) - left, 22, t['s'][k], k == 2)
            if v > 2.9: g.text(left + 8, y + 15.5, f'{v:.1f}', size=12, weight=600, color=t['on'][k])
            at += v
        g.text(x(at) + 8, y + 16, f'{mean(rows, "delay_ms"):.0f} ms', size=14, weight=600)
    g.save(f'delay-parts-{mode}.svg')

def spread(mode, t, data):
    g = Svg(t, 760, 290, 'How steady the delay is', 'Mean delay, and the delay that 95% of the pictures stay below. Closer dots are steadier.', 'Mean delay and 95 percent delay of three methods')
    x = lambda v: 200 + v * 11
    g.dot(206, 78, t['s'][0]); g.text(218, 82.5, 'Mean'); g.dot(284, 78, t['s'][1]); g.text(296, 82.5, '95% of the pictures are below')
    axis(g, 200, 740, 100, 248, [0, 10, 20, 30, 40], x, ' ms')
    names(g, 124, 50)
    for i, (method, *_rest) in enumerate(ROWS):
        rows = [r for r in data if r['method'] == method]
        a, b, y = mean(rows, 'delay_ms'), mean(rows, 'delay_95_ms'), 125 + i * 50
        if b - a > .5:
            g.line(x(a), y, x(b), y, t['soft'], 2)
            g.dot(x(b), y, t['s'][1]); g.dot(x(a), y, t['s'][0])
            g.text(x(a) - 12, y + 5, f'{a:.0f}', weight=600, anchor='end'); g.text(x(b) + 12, y + 5, f'{b:.0f} ms', weight=600)
        else:  # the same: side by side, so that both can be seen
            g.dot(x(a) - 5, y, t['s'][0]); g.dot(x(b) + 5, y, t['s'][1])
            g.text(x(b) + 18, y + 5, f'both {b:.0f} ms', weight=600)
    g.save(f'delay-spread-{mode}.svg')

def long_run(mode, t, data):
    g = Svg(t, 760, 300, 'Frame rate in one long run', f'New pictures on the display in each second, for {len(data)} seconds. Default method, test picture.', 'Frame rate in each second of a long run')
    x = lambda s: 64 + (s - 1) * 660 / (len(data) - 1)
    y = lambda f: 250 - f * 2.6
    for f in (0, 20, 40, 60):
        g.line(64, y(f), 724, y(f), t['grid']); g.text(54, y(f) + 4, f'{f}', size=12, color=t['soft'], anchor='end')
    for s in range(10, len(data) + 1, 10): g.text(x(s), 270, f'{s} s', size=12, color=t['soft'], anchor='middle')
    pts = [(x(int(r['second'])), y(float(r['fps']))) for r in data]
    path = ' '.join(f'{a:.1f},{b:.1f}' for a, b in pts)
    g.o.append(f'<polyline points="{path}" fill="none" stroke="{t["s"][0]}" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"/>')
    low = min(data, key=lambda r: float(r['fps'])); a, b = x(int(low['second'])), y(float(low['fps']))
    g.dot(a, b, t['s'][0]); g.text(a + 12, b + 14, f'{float(low["fps"]):.0f} fps in the first second', size=12)
    rest = sorted(float(r['fps']) for r in data[1:]); g.text(724, y(60) - 12, f'then {sum(rest) / len(rest):.1f} fps on average', size=12, anchor='end')
    g.save(f'frame-rate-{mode}.svg')

def diagram(mode, t):
    g = Svg(t, 760, 432, 'How it operates', 'The path of a picture, and the path of the joystick data.', 'The path of a picture from the Mac to the display of the radio')
    X, W, H = [40, 218, 396, 574], 146, 44
    def group(y, name):
        g.o.append(f'<rect x="24" y="{y}" width="712" height="92" rx="8" fill="none" stroke="{t["grid"]}"/>')
        g.text(40, y + 21, name, weight=600, color=t['soft'])
    def box(x, y, s, color):
        g.o.append(f'<rect x="{x}" y="{y}" width="{W}" height="{H}" rx="6" fill="{t["bg"]}" stroke="{color}" stroke-width="2"/>')
        g.text(x + W / 2, y + H / 2 + 4.5, s, anchor='middle')
    def arrow(points, dash=''):  # with its head at the last point
        (x0, y0), (x, y) = points[-2:]
        dx, dy = (x > x0) - (x < x0), (y > y0) - (y < y0)
        path = ' '.join(f'{a},{b}' for a, b in points[:-1] + [(x - 6 * dx, y - 6 * dy)])
        g.o.append(f'<polyline points="{path}" fill="none" stroke="{t["soft"]}" stroke-width="1.5"{dash}/>')
        g.o.append(f'<path d="M{x} {y}l{-8 * dx - 4 * dy} {-8 * dy - 4 * dx}l{8 * dy} {8 * dx}z" fill="{t["soft"]}"/>')
    rows = [(76, 'Mac', t['s'][1], ['Screen', 'Find the changes', 'JPEG compression', 'Wait for the time']),
            (224, 'Radio', t['s'][2], ['JPEG decoder', 'Color converter', 'Display memory', 'Display'])]
    for y, name, color, steps in rows:
        group(y, name)
        for i, step in enumerate(steps):
            box(X[i], y + 34, step, color)
            if i: arrow([(X[i - 1] + W + 2, y + 56), (X[i] - 3, y + 56)])
    arrow([(610, 156), (610, 196), (113, 196), (113, 255)])
    g.text(361, 189, 'Pictures: USB, 12 Mbit/s', size=12, color=t['soft'], anchor='middle')
    arrow([(684, 256), (684, 157)], ' stroke-dasharray="5 4"')
    g.text(676, 211, 'Position', size=12, color=t['soft'], anchor='end')
    box(X[0], 364, 'Sticks of the radio', t['s'][2]); box(X[3], 364, 'Simulator', t['s'][1])
    arrow([(X[0] + W + 2, 386), (X[3] - 3, 386)])
    g.text(380, 378, 'USB joystick, 500 reports each second', size=12, color=t['soft'], anchor='middle')
    g.save(f'diagram-{mode}.svg')

for mode, theme in THEMES.items():
    diagram(mode, theme)
    parts(mode, theme, read('methods.csv')); spread(mode, theme, read('methods.csv')); long_run(mode, theme, read('long_run.csv'))
