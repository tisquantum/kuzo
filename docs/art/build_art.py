"""Draws Kuzo: the README banner, the launcher's picture and the program icon.

Writes the .svg sources and .png pictures next to this file, and the copies the
program is built with. Needs Chrome or Edge (set BROWSER to use another path)
and Pillow. All of it is drawn here; nothing comes from the game.
"""
import math, os, pathlib, random, subprocess, tempfile

HERE = pathlib.Path(__file__).resolve().parent
LIB = HERE.parents[1] / "ps2xRuntime" / "src" / "lib"
INK, WING, RIM, GOLD, RED, BONE = "#120d13", "#221a25", "#4a3a4c", "#edab3d", "#c9402b", "#f4e6cc"

DEFS = f"""
<linearGradient id="sky" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1b1119"/><stop offset=".55" stop-color="#4b1d20"/><stop offset="1" stop-color="#8a3520"/></linearGradient>
<radialGradient id="moon" cx=".42" cy=".38" r=".7"><stop offset="0" stop-color="#ffd98a"/><stop offset=".6" stop-color="#f0a13c"/><stop offset="1" stop-color="#d2602a"/></radialGradient>
<radialGradient id="amulet" cx=".35" cy=".3" r=".8"><stop offset="0" stop-color="#ffe2a0"/><stop offset=".55" stop-color="#d9942f"/><stop offset="1" stop-color="#8f4a1c"/></radialGradient>
<radialGradient id="jade" cx=".4" cy=".35" r=".7"><stop offset="0" stop-color="#7fe0a8"/><stop offset="1" stop-color="#1c6b50"/></radialGradient>
<linearGradient id="beak" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#6d6168"/><stop offset="1" stop-color="#2c242b"/></linearGradient>
<linearGradient id="gold" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffe0a0"/><stop offset=".55" stop-color="{GOLD}"/><stop offset="1" stop-color="#c8661f"/></linearGradient>
<radialGradient id="glow" cx=".5" cy=".5" r=".5"><stop offset=".55" stop-color="#ffb04a" stop-opacity=".45"/><stop offset="1" stop-color="#ffb04a" stop-opacity="0"/></radialGradient>
"""

def pendant():
    """An old amulet on a cord: worn gold, a chipped rim, a jade spiral."""
    rays = "".join(f'<path d="M0 -45 L5.5 -33 L-5.5 -33Z" transform="rotate({i*30})" fill="#5a2c17"/>' for i in range(12))
    spiral = " ".join(f"{'M' if i == 0 else 'L'}{(2+i*.29)*math.cos(i*.2-1.2):.1f} {(2+i*.29)*math.sin(i*.2-1.2):.1f}" for i in range(62))
    beads = "".join(f'<circle cx="{x}" cy="{y}" r="6" fill="{c}" stroke="{INK}" stroke-width="2"/>' for x, y, c in ((336, 184, RED), (341, 199, BONE), (386, 184, RED), (381, 199, BONE)))
    star = "M0 -22 L4 -4 L22 0 L4 4 L0 22 L-4 4 L-22 0 L-4 -4Z"
    return f"""<path d="M330 142 Q330 190 361 222 Q392 190 366 146" fill="none" stroke="{INK}" stroke-width="8"/><path d="M330 142 Q330 190 361 222 Q392 190 366 146" fill="none" stroke="#8a5a38" stroke-width="4.5"/>{beads}
<g transform="translate(361 276) rotate(-7)"><circle cy="-55" r="9" fill="none" stroke="{INK}" stroke-width="11"/><circle cy="-55" r="9" fill="none" stroke="{GOLD}" stroke-width="6"/>
<path d="M0 -52 A52 52 0 0 1 47 -22 L39 -13 L51 -8 A52 52 0 0 1 20 48 L13 39 L5 52 A52 52 0 1 1 0 -52Z" fill="url(#amulet)" stroke="{INK}" stroke-width="4"/>{rays}
<circle r="28" fill="#5a2c17"/><circle r="25" fill="url(#jade)"/><path d="{spiral}" fill="none" stroke="#d9ffe6" stroke-width="3.6" stroke-linecap="round"/>
<path d="M-46 14 L-33 18 L-28 30 M31 -30 L38 -38" fill="none" stroke="#5a2c17" stroke-width="2.5" stroke-linecap="round"/><path d="M-41 -20 A46 46 0 0 1 -17 -43" fill="none" stroke="#fff1c4" stroke-width="4" stroke-linecap="round"/></g>
<path d="{star}" transform="translate(400 240)" fill="#fff6d8"/>"""

def feathers():
    """The folded wing: three rows of rounded feathers, long ones at the tip."""
    out = []
    for row, (count, length, width, x0, y0, x1, y1, a0, a1) in enumerate((
            (6, 178, 34, 168, 226, 236, 268, 146, 128), (6, 118, 34, 152, 190, 232, 232, 142, 122), (6, 70, 34, 158, 166, 226, 198, 138, 116))):
        for i in range(count):
            t = i / (count - 1)
            x, y, a = x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, a0 + (a1 - a0) * t
            n = length * (1 - .32 * t)
            fill = ("#1d1620", "#2a202d", "#372a39")[row]
            out.append(f'<g transform="translate({x:.0f} {y:.0f}) rotate({a:.0f})"><path d="M0 {-width/2} L{n*.72:.0f} {-width/2} Q{n:.0f} {-width/3:.0f} {n:.0f} 0 Q{n*.95:.0f} {width/2:.0f} {n*.6:.0f} {width/2} L0 {width/2}Z" fill="{fill}" stroke="{RIM}" stroke-width="2"/><path d="M6 0H{n*.82:.0f}" stroke="{RIM}" stroke-width="1.6" opacity=".7"/></g>')
    return "".join(out)

def marks():
    """The tattoo on the shoulder: bands of teeth, in gold."""
    out = []
    for r, size, n, colour in ((50, 15, 9, GOLD), (74, 12, 13, RED)):
        for i in range(n):
            a = math.radians(196 + i * 172 / (n - 1))
            x, y = math.cos(a), math.sin(a)
            w = .5 * math.pi * r / n * 1.7
            out.append(f'<path d="M{r*x - w*y:.1f} {r*y + w*x:.1f} L{(r+size)*x:.1f} {(r+size)*y:.1f} L{r*x + w*y:.1f} {r*y - w*x:.1f}Z" fill="{colour}"/>')
    return "".join(out) + f'<path d="M-40 8 A40 40 0 1 1 40 8 M-26 8 A26 26 0 1 1 26 8" fill="none" stroke="{GOLD}" stroke-width="5" stroke-linecap="round"/><circle r="9" cy="4" fill="{GOLD}"/>'

RAVEN = f"""<g id="raven" stroke-linejoin="round">
<path d="M120 286 L-34 404 L6 398 L-10 428 L34 408 L30 436 L72 404 L78 424 L168 330Z" fill="{INK}" stroke="{RIM}" stroke-width="2.5"/>
<g stroke="#0b080c" stroke-width="13" stroke-linecap="round" fill="none"><path d="M186 344 L190 400"/><path d="M232 332 L240 400"/></g>
<path d="M284 92 C262 48 196 44 172 90 C160 118 136 140 118 172 C92 220 92 290 124 330 C160 366 236 362 272 316 C296 284 298 240 290 214 L304 206 L288 196 L302 184 L286 176 L298 160 L282 154 C292 134 292 112 284 92Z" fill="{INK}" stroke="{RIM}" stroke-width="3"/>
<path d="M180 72 L160 52 L186 60 L176 36 L202 54 L200 32 L220 52" fill="{INK}" stroke="{RIM}" stroke-width="3"/>
{feathers()}
<g transform="translate(186 204) rotate(24) scale(.74)"><circle r="96" fill="#2c212f"/><circle r="96" fill="none" stroke="{RIM}" stroke-width="3"/>{marks()}</g>
{pendant()}
<path d="M270 130 C298 136 322 144 340 160 C316 168 288 164 266 152Z" fill="#2a2229" stroke="{INK}" stroke-width="3"/>
<path d="M268 84 C312 74 362 92 378 146 C384 160 376 166 370 156 C358 138 316 134 268 138 C260 120 260 100 268 84Z" fill="url(#beak)" stroke="{INK}" stroke-width="3"/>
<path d="M280 94 C310 88 340 98 356 122" fill="none" stroke="#a8989f" stroke-width="4" stroke-linecap="round" opacity=".8"/><ellipse cx="294" cy="108" rx="8" ry="3.4" fill="{INK}" transform="rotate(8 294 108)"/>
<path d="M264 78 L276 92 L262 96 L276 108 L260 112 L272 126 L256 128 L240 96Z" fill="{INK}"/>
<circle cx="236" cy="102" r="20" fill="{INK}"/><circle cx="236" cy="102" r="17" fill="{GOLD}"/><circle cx="236" cy="102" r="17" fill="none" stroke="#ffe3a3" stroke-width="2.5"/><circle cx="241" cy="101" r="8.5" fill="#0d090d"/><circle cx="244" cy="97" r="3.2" fill="#fff"/>
<path d="M208 86 L262 92 L258 80 L214 72Z" fill="{INK}"/>
<g fill="none" stroke="#5b4a52" stroke-width="7" stroke-linecap="round"><path d="M190 392 L168 404 M190 392 L190 410 M190 392 L212 404"/><path d="M240 392 L218 404 M240 392 L240 410 M240 392 L262 404"/></g>
</g>"""

def perch(x0, x1, y):
    """A spear shaft with bindings."""
    out = [f'<rect x="{x0}" y="{y}" width="{x1-x0}" height="22" rx="8" fill="#3b2219"/><rect x="{x0}" y="{y+3}" width="{x1-x0}" height="5" rx="2" fill="#7b4a2c"/>']
    for x in range(x0 + 46, x1 - 30, 118):
        out.append("".join(f'<path d="M{x+i*9} {y-2} l6 26" stroke="{GOLD if i % 2 else RED}" stroke-width="6" stroke-linecap="round"/>' for i in range(4)))
    return "".join(out)

def teeth(width, y, size, colour, up=False):
    return f'<path d="M0 {y} ' + " ".join(f"L{x + size/2} {y + (-size if up else size)} L{x + size} {y}" for x in range(0, width, size)) + f'Z" fill="{colour}"/>'

def hills(width, y, seed, colour, height):
    rnd = random.Random(seed)
    points = [(x, y - rnd.random() * height) for x in range(0, width + 80, 80)]
    return f'<path d="M0 2000 L' + " L".join(f"{x} {h:.0f}" for x, h in points) + f' L{width} 2000Z" fill="{colour}"/>'

def birds(spots):
    return "".join(f'<path d="M{x-12*s} {y-5*s} Q{x-5*s} {y-9*s} {x} {y} Q{x+5*s} {y-9*s} {x+12*s} {y-5*s}" fill="none" stroke="{INK}" stroke-width="{3*s}" stroke-linecap="round"/>' for x, y, s in spots)

LETTERS = {  # on a 100 x 140 grid, cut like carved wood
    "K": "M0 0 L34 6 L34 52 L70 0 L108 0 L64 62 L112 140 L72 140 L40 84 L34 92 L34 134 L0 140Z",
    "U": "M0 0 L34 6 L34 92 Q34 110 52 110 Q70 110 70 92 L70 6 L104 0 L104 96 Q104 142 52 142 Q0 142 0 96Z",
    "Z": "M4 0 L104 0 L100 30 L46 108 L104 104 L100 140 L0 140 L2 112 L58 32 L0 36Z",
    "O": "M52 -2 L104 34 L104 106 L52 142 L0 106 L0 34Z M52 36 L34 50 L34 90 L52 104 L70 90 L70 50Z",
}

def word(x, y, scale, fill="url(#gold)"):
    out = []
    for i, letter in enumerate("KUZO"):
        out.append(f'<g transform="translate({x + i*122*scale:.0f} {y}) scale({scale})"><path d="{LETTERS[letter]}" transform="translate(5 7)" fill="{INK}" fill-rule="evenodd"/><path d="{LETTERS[letter]}" fill="{fill}" stroke="{INK}" stroke-width="3" fill-rule="evenodd"/></g>')
    return "".join(out)

def svg(width, height, body):
    return f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}"><defs>{DEFS}</defs>{body}</svg>'

def banner():
    font = "font-family=\"'Segoe UI','Helvetica Neue',Arial,sans-serif\""
    return svg(1280, 480, f"""<clipPath id="card"><rect width="1280" height="480" rx="22"/></clipPath><g clip-path="url(#card)"><rect width="1280" height="480" fill="url(#sky)"/>
<circle cx="330" cy="222" r="290" fill="url(#glow)"/><circle cx="330" cy="222" r="186" fill="url(#moon)"/>
{hills(1280, 408, 5, "#3a161a", 74)}{hills(1280, 440, 9, "#25111a", 44)}{birds([(700, 74, 1.1), (742, 96, .8), (668, 104, .7)])}
{perch(-20, 1300, 404)}<g transform="translate(140 10) scale(.98)">{RAVEN}</g>
{word(690, 128, 1.12)}
<text x="692" y="330" {font} font-size="28" font-weight="600" fill="{BONE}">The Mark of Kri, recompiled for your PC</text>
<text x="692" y="366" {font} font-size="20" fill="#d9b99a">You bring the disc. Kuzo scouts the way.</text>
{teeth(1280, 480, 20, GOLD, True)}{teeth(1280, 0, 20, INK)}</g>""")

def launcher():
    return svg(800, 1200, f"""<rect width="800" height="1200" fill="url(#sky)"/><circle cx="400" cy="520" r="470" fill="url(#glow)"/><circle cx="400" cy="520" r="300" fill="url(#moon)"/>
{hills(800, 930, 5, "#3a161a", 130)}{hills(800, 1010, 9, "#25111a", 80)}{birds([(150, 170, 1.8), (222, 210, 1.3), (108, 236, 1.1)])}
{perch(-20, 860, 804)}<g transform="translate(96 208) scale(1.5)">{RAVEN}</g>
{teeth(800, 1200, 40, GOLD, True)}{teeth(800, 0, 40, INK)}
<rect x="792" width="8" height="1200" fill="{GOLD}"/>""")

def icon():
    return svg(256, 256, f"""<clipPath id="round"><rect width="256" height="256" rx="56"/></clipPath><g clip-path="url(#round)"><rect width="256" height="256" fill="url(#sky)"/><circle cx="128" cy="126" r="108" fill="url(#moon)"/>
<g transform="translate(-118 -10) scale(.8)">{RAVEN}</g></g>""")

def render(source, width, height, target):
    browser = os.environ.get("BROWSER") or next(p for p in (
        r"C:\Program Files\Google\Chrome\Application\chrome.exe", r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
        "/usr/bin/google-chrome", "/usr/bin/chromium") if os.path.exists(p))
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        page = pathlib.Path(folder) / "page.html"
        page.write_text(f"<body style='margin:0;background:transparent'>{source}</body>", encoding="utf-8")
        subprocess.run([browser, "--headless=new", "--disable-gpu", "--hide-scrollbars", f"--user-data-dir={folder}/profile", "--default-background-color=00000000",
                        "--force-device-scale-factor=1", f"--window-size={width},{height}", f"--screenshot={target}", page.as_uri()], check=True, capture_output=True, timeout=60)

def include(data, target):
    target.write_text("\n".join(",".join(map(str, data[i:i + 32])) + "," for i in range(0, len(data), 32)) + "\n", encoding="ascii", newline="\n")

def main():
    from PIL import Image
    for name, source, size in (("kuzo-banner", banner(), (1280, 480)), ("launcher", launcher(), (800, 1200)), ("kuzo-icon", icon(), (256, 256))):
        (HERE / f"{name}.svg").write_text(source, encoding="utf-8", newline="\n")
        render(source, *size, HERE / f"{name}.png")
        with Image.open(HERE / f"{name}.png") as picture:
            picture = picture.crop((0, 0, *size))
            if name == "launcher":
                picture = picture.convert("RGB")
            picture.save(HERE / f"{name}.png", optimize=True)
            if name == "kuzo-icon":
                picture.save(HERE / "kuzo.ico", sizes=[(n, n) for n in (16, 24, 32, 48, 64, 128, 256)])
    include((HERE / "launcher.png").read_bytes(), LIB / "ps2_launcher_art.inc")
    include((HERE / "kuzo-icon.png").read_bytes(), LIB / "ps2_launcher_icon.inc")

if __name__ == "__main__":
    main()
