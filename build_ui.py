"""Generate the native FrameOBlack dashboard tiles and the 1:1 preview."""
from functools import lru_cache
from io import BytesIO
from math import cos, radians, sin
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from PIL import Image, ImageDraw, ImageFont

from dashboard import (BUTTONS, CAPTION, DEFAULT, LANGUAGE_BUTTONS, METERS, REFRESH_RATES, Renderer,
                       SHOWCASE, SLIDER, STATE, STATES, STEP, STRENGTH, SWITCH, TRACK)


ROOT = Path(__file__).resolve().parent
ICON = "FrameOBlack-01-contrast"
BG, DEEP, CARD, LINE = "#191E26", "#0E141B", "#232932", "#363E48"
DIM, INK, MUTED, BODY = "#3D4450", "#FFFFFF", "#B8BCBF", "#DCDEDF"
ACCENT, BLUE, PRIMARY, ALERT = "#66C0F4", "#1A9FFF", "#1767BB", "#FF6577"
TEXT = {
    "ru": dict(subtitle="АДАПТИВНЫЙ КОНТРАСТ", light="ПОДСВЕТКА", caption="от исходной",
               mode="Режим Hybrid", help="Учитывает яркость сцены и блики",
               strength="Сила эффекта", reset=f"Сброс до {DEFAULT} %", hz="Гц",
               metrics=("ЯРКОСТЬ СЦЕНЫ", "КОД ПОДСВЕТКИ", "ЧАСТОТА"),
               active="Работает", off="Выключено", pending="Ожидание кадра",
               warming="Пауза 2 с после сна", offline="Служба недоступна",
               error="Ошибка адаптации", save_error="Ошибка сохранения", zero="Сила эффекта 0 %"),
    "en": dict(subtitle="ADAPTIVE CONTRAST", light="BACKLIGHT", caption="of baseline",
               mode="Hybrid mode", help="Adapts to scene brightness and highlights",
               strength="Effect strength", reset=f"Reset to {DEFAULT} %", hz="Hz",
               metrics=("SCENE BRIGHTNESS", "BACKLIGHT CODE", "REFRESH RATE"),
               active="Active", off="Off", pending="Waiting for frames",
               warming="2 s wake delay", offline="Service offline",
               error="Adaptation error", save_error="Could not save", zero="Strength 0 %"),
}


@lru_cache(maxsize=None)
def font(size, weight="SemiBold"):
    return ImageFont.truetype(str(ROOT / f"assets/Inter-{weight}.ttf"), size * 2)


def text(d, x, y, string, size, color=INK, align="lm", limit=None, weight="SemiBold"):
    face = font(size, weight)
    if limit and d.textlength(string, font=face) > 2 * limit:
        raise ValueError(f"Too wide: {string}")
    d.text((x * 2, y * 2), string, color, font=face, anchor=align)


def caps(d, x, y, label, size=16, color=MUTED, spacing=1.2):
    for char in label:
        text(d, x, y, char, size, color)
        x += d.textlength(char, font=font(size)) / 2 + spacing


def box(d, x, y, w, h, r, color):
    d.rounded_rectangle((x*2, y*2, (x+w)*2-1, (y+h)*2-1), r*2, color)


def disc(d, x, y, r, color):
    d.ellipse(((x-r)*2, (y-r)*2, (x+r)*2-1, (y+r)*2-1), color)


def line(d, points, color, width=2):
    d.line([(round(x*2), round(y*2)) for x, y in points], fill=color, width=width*2, joint="curve")


def arc(d, x, y, r, start, end, color, width):
    a, b = 2*r+width, 2*r-width
    d.arc((2*x-a, 2*y-a, 2*x+a-1, 2*y+a-1), start, end, color, a-b)


def polar(x, y, r, angle):
    return x + r*cos(radians(angle)), y + r*sin(radians(angle))


def sun(d, x, y):
    arc(d, x, y, 11, 0, 360, ACCENT, 3)
    for angle in range(0, 360, 45):
        line(d, [polar(x, y, r, angle) for r in (16, 22)], ACCENT, 3)


def gauge(d, value):
    x, y, r = 190, 178, 143
    angle = 135 + 2.7 * (value or 0)
    arc(d, x, y, r, 135, 405, LINE, 18)
    for end in (135, 405):
        disc(d, *polar(x, y, r, end), 9, LINE)
    if value:
        arc(d, x, y, r, 135, angle, BLUE, 18)
        disc(d, *polar(x, y, r, 135), 9, BLUE)
    for tick in range(41):
        a = 135 + tick*6.75
        major = tick % 5 == 0
        color = ACCENT if value and a <= angle else "#67727E" if major else DIM
        line(d, [polar(x, y, k, a) for k in (163, 175 if major else 169)],
             color, 3 if major else 2)
    if value is not None:
        tip = polar(x, y, r, angle)
        disc(d, *tip, 13, BLUE)
        disc(d, *tip, 7, INK)
        width = d.textlength(str(value), font=font(78))/2
        percent = d.textlength("%", font=font(42))/2
        left = x - (width+percent+8)/2
        text(d, left, y+31, str(value), 78, INK, "ls")
        text(d, left+width+8, y+30, "%", 42, INK, "ls")
    else:
        text(d, x, y, "—", 70, MUTED, "mm")
    sun(d, x, y-76)
    text(d, x-100, y+141, "0", 18, MUTED, "mm")
    text(d, x+100, y+141, "100", 18, MUTED, "mm")


def footer(d, labels):
    box(d, 32, 616, 960, 120, 6, CARD)
    for x in (352, 672):
        box(d, x, 639, 1, 74, 0, DIM)
    for x, label in zip((60, 380, 700), labels):
        caps(d, x, 650, label)
    text(d, 460, 693, "/", 27, MUTED, "mm")
    # Scene luminance, display and refresh rate.
    for i, height in enumerate((16, 30, 42, 24, 11)):
        box(d, 274+i*10, 695-height, 6, height, 2, ACCENT)
    box(d, 593, 654, 47, 34, 5, ACCENT)
    box(d, 596, 657, 41, 28, 2, CARD)
    box(d, 615, 686, 3, 10, 0, ACCENT)
    box(d, 605, 695, 23, 3, 1, ACCENT)
    line(d, [(908, 677), (919, 677), (927, 657), (938, 695),
             (946, 671), (950, 677), (961, 677)], ACCENT, 3)


def switch(d, enabled, hover, labels):
    bg = "#2D3844" if hover else CARD
    box(d, 0, 0, SWITCH[2], SWITCH[3], 6, bg)
    box(d, 0, 125, SWITCH[2], 13, 0, bg)
    color = ACCENT if enabled else MUTED
    line(d, [(29, 47), (47, 37), (65, 47), (47, 57), (29, 47)], color, 3)
    for y in (55, 63):
        line(d, [(29, y), (47, y+10), (65, y)], color, 3)
    text(d, 81, 53, labels["mode"], 27, limit=295)
    text(d, 28, 101, labels["help"], 20, BODY, limit=430, weight="Medium")
    box(d, 386, 31, 76, 44, 22, BLUE if enabled else DIM)
    disc(d, 440 if enabled else 408, 53, 21, INK)


def slider(d, value, hover):
    lo, hi = (p-SLIDER[0] for p in TRACK)
    x = lo + round((hi-lo) * value/100)
    y = SLIDER[3] // 2
    box(d, lo, y-5, hi-lo, 10, 5, "#4C5665")
    if value:
        box(d, lo, y-5, x-lo, 10, 5, BLUE)
    for step in range(STEP, 100, STEP):
        k = lo + (hi-lo)*step//100
        disc(d, k, y, 1.5, "#125F9A" if k < x else "#8994A1")
    disc(d, x, y, 22 if hover else 18, BLUE)
    disc(d, x, y, 15 if hover else 13, INK)


def button(d, key, style, w, h, label=None):
    disabled, hover = style == "disabled", style == "hover"
    if key == "reset":
        color = DIM if disabled else "#187DDA" if hover else PRIMARY
    else:
        color = "#303844" if disabled else "#506479" if hover else DIM
    fg = "#8B97A5" if disabled else INK
    box(d, 0, 0, w, h, 5, color)
    x, y = w//2, h//2
    if key == "reset":
        arc(d, x-105, y, 12, 208, 504, fg, 3)
        line(d, [(x-117, y-14), (x-117, y-4), (x-107, y-4)], fg, 3)
        text(d, x+24, y, label, 25, fg, "mm")
    else:
        box(d, x-15, y-2, 30, 4, 2, fg)
        if key == "plus":
            box(d, x-2, y-15, 4, 30, 2, fg)


def assets():
    def tile(w, h, bg=BG):
        nonlocal image
        image = Image.new("RGBA", (w*2, h*2), bg)
        return ImageDraw.Draw(image)

    def rgba():
        return image.resize((image.width//2, image.height//2), Image.Resampling.LANCZOS).tobytes()

    image = None
    with Image.open(ROOT / f"icons/{ICON}-80.png") as icon:
        yield "icon", icon.convert("RGBA").tobytes()
    for language, labels in TEXT.items():
        d = tile(1024, 768)
        with Image.open(ROOT / f"icons/{ICON}-mark.png") as mark:
            image.alpha_composite(mark, (64, 52))
        text(d, 96, 50, "FrameOBlack", 34, limit=230)
        box(d, 338, 33, 1, 34, 0, DIM)
        caps(d, 358, 51, labels["subtitle"], 15, spacing=1.2)
        box(d, 675, 39, 1, 22, 0, DIM)
        box(d, 32, 99, 960, 1, 0, LINE)

        box(d, 32, 124, 448, 470, 6, DEEP)
        box(d, 60, 158, 12, 12, 1, ACCENT)
        caps(d, 86, 164, labels["light"], 18, ACCENT, 2.2)
        box(d, 502, 124, 490, 470, 6, CARD)
        box(d, 530, 262, 434, 1, 0, DIM)
        text(d, 530, 308, labels["strength"], 26)
        for x, label in zip(TRACK, ("0 %", "100 %")):
            text(d, x, 448, label, 17, MUTED, "mm")
        footer(d, labels["metrics"])
        yield f"{language}/base", rgba()
        for key, (_, _, w, h) in LANGUAGE_BUTTONS.items():
            for hover in (0, 1):
                d = tile(w, h)
                if hover:
                    box(d, 2, 4, w-4, h-8, 5, "#2D3844")
                if key == language:
                    box(d, w//2-16, h-10, 32, 3, 1, BLUE)
                text(d, w//2, h//2, key.upper(), 20, ACCENT if key == language else INK if hover else MUTED, "mm")
                yield f"{language}/{key}-{hover}", rgba()
        d = tile(*CAPTION[2:], DEEP)
        text(d, CAPTION[2]//2, CAPTION[3]//2, labels["caption"], 21, MUTED, "mm", weight="Medium")
        yield f"{language}/caption", rgba()

        for enabled in (0, 1):
            for hover in (0, 1):
                switch(tile(*SWITCH[2:]), enabled, hover, labels)
                yield f"{language}/switch-{enabled}-{hover}", rgba()
        for hz in (0, *REFRESH_RATES):
            d = tile(*METERS["hz"][2:], CARD)
            text(d, 0, 25, f"{hz} {labels['hz']}" if hz else "—", 32, INK if hz else MUTED)
            yield f"{language}/hz-{hz}", rgba()
        for key in STATES:
            d = tile(*STATE[2:])
            color = {"active": ACCENT, "error": ALERT, "offline": ALERT, "save_error": ALERT}.get(key, MUTED)
            disc(d, 236, 32, 7, BLUE if key == "active" else color)
            text(d, 214, 32, labels[key], 19, color, "rm", limit=211)
            yield f"{language}/state-{key}", rgba()
        w, h = BUTTONS["reset"][2:]
        for style in ("ready", "hover", "disabled"):
            button(tile(w, h, CARD), "reset", style, w, h, labels["reset"])
            yield f"{language}/reset-{style}", rgba()

    for value in range(0, 101, STEP):
        for hover in (0, 1):
            slider(tile(*SLIDER[2:], CARD), value, hover)
            yield f"slider-{value}-{hover}", rgba()
    for key, (_, _, w, h) in BUTTONS.items():
        if key == "reset":
            continue
        for style in ("ready", "hover", "disabled"):
            button(tile(w, h, CARD), key, style, w, h)
            yield f"{key}-{style}", rgba()

    for value in (*range(101), None):
        gauge(tile(*METERS["scale"][2:], DEEP), value)
        yield f"scale-{value}", rgba()
        label = "—" if value is None else f"{value} %"
        d = tile(*METERS["scene"][2:], CARD)
        text(d, 0, 25, label, 32, MUTED if value is None else INK)
        yield f"scene-{value}", rgba()
        if value is not None:
            d = tile(*STRENGTH[2:], CARD)
            text(d, STRENGTH[2]-1, 33, label, 34, ACCENT, "rm", limit=129)
            yield f"strength-{value}", rgba()
    for n in (*range(460), None):
        d = tile(*METERS["current"][2:], CARD)
        text(d, 32, 25, "—" if n is None else str(n), 31,
             MUTED if n is None else INK, "mm", limit=64)
        yield f"code-{n}", rgba()


def add_ui(archive):
    def add(name, data):
        archive.writestr(ZipInfo(name), data, compress_type=ZIP_DEFLATED, compresslevel=9)

    bridge = (ROOT / "out/contrast_texture.so").read_bytes()
    if bridge[:6] != b"\x7fELF\x02\x01" or bridge[16:20] != b"\x03\x00\xb7\x00":
        raise ValueError("Build the Linux ARM64 shared library using build_texture.sh")
    for name in ("dashboard.py", "vr.py"):
        add(name, (ROOT / name).read_bytes())
    add("native/contrast_texture.so", bridge)
    add("LICENSE_OPENVR", (ROOT / "licenses/OpenVR.txt").read_bytes())
    add("LICENSE_INTER", (ROOT / "assets/Inter.txt").read_bytes())
    for name, pixels in assets():
        add("ui/" + name, pixels)


if __name__ == "__main__":
    data = BytesIO()
    with ZipFile(data, "w") as archive:
        add_ui(archive)
    with ZipFile(data) as archive:
        renderer = Renderer(archive)
        for language, path in (("ru", "preview.png"), ("en", "preview.en.png")):
            frame = renderer.compose(SHOWCASE, language=language)
            Image.frombytes("RGBA", (1024, 768), bytes(frame)).save(ROOT / path)
