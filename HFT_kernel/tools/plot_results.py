#!/usr/bin/env python3
# Plots area vs worst-case latency from optimization_results.csv.
# Run: python3 tools/plot_results.py   -> writes optimization_results.png (all versions, log scale)
#                                         and optimization_results_9-13.png (versions 9-13, linear scale)
import csv
import math
import os

from PIL import Image, ImageDraw, ImageFont

SCALE = 2  # draw at 2x for a sharp image
WIDTH, HEIGHT = 960, 600
LEFT, RIGHT, TOP, BOTTOM = 86, WIDTH - 40, 24, HEIGHT - 64

GRID = "#e6e6e6"
GRAY = "#666666"
DOT = "#257de0"


def load_font(size):
    try:
        return ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", size * SCALE)
    except OSError:
        return ImageFont.load_default()


def nice_ticks(low, high):
    raw = (high - low) / 6
    power = 10 ** math.floor(math.log10(raw))
    step = next(m * power for m in (1, 2, 2.5, 5, 10) if raw <= m * power)
    ticks = []
    value = math.floor(low / step) * step
    while value <= math.ceil(high / step) * step + step / 2:
        ticks.append(value)
        value += step
    return ticks



def make_chart(points, png_path, log_scale):
    # x axis: area, linear
    areas = [p["area"] for p in points]
    span = max(areas) - min(areas)
    x_ticks = nice_ticks(min(areas) - span * 0.08, max(areas) + span * 0.12)

    # y axis: latency, log scale (ticks at 1, 2, 5 x 10^n) or linear from 0
    latencies = [p["latency"] for p in points]
    if log_scale:
        steps = [m * 10**e for e in range(0, 8) for m in (1, 2, 5)]
        y_low = max(v for v in steps if v <= min(latencies) / 1.15)
        y_high = min(v for v in steps if v >= max(latencies) * 1.15)
        y_ticks = [v for v in steps if y_low <= v <= y_high]
    else:
        y_ticks = nice_ticks(0, max(latencies) * 1.25)
        y_low, y_high = y_ticks[0], y_ticks[-1]


    def x_of(area):
        return LEFT + (area - x_ticks[0]) / (x_ticks[-1] - x_ticks[0]) * (RIGHT - LEFT)


    def y_of(latency):
        if log_scale:
            fraction = (math.log10(latency) - math.log10(y_low)) / (math.log10(y_high) - math.log10(y_low))
        else:
            fraction = (latency - y_low) / (y_high - y_low)
        return BOTTOM - fraction * (BOTTOM - TOP)


    for p in points:
        p["x"], p["y"] = x_of(p["area"]), y_of(p["latency"])

    # place each label next to its dot where it doesn't cover another label or dot
    font = load_font(12)
    placed = [(p["x"] - 7, p["y"] - 7, p["x"] + 7, p["y"] + 7) for p in points]


    def free(box):
        if box[0] < LEFT or box[2] > RIGHT or box[1] < TOP or box[3] > BOTTOM:
            return False
        return not any(box[0] < b[2] and box[2] > b[0] and box[1] < b[3] and box[3] > b[1] for b in placed)


    def distance(x, y, box):
        nearest_x = min(max(x, box[0]), box[2])
        nearest_y = min(max(y, box[1]), box[3])
        return math.hypot(x - nearest_x, y - nearest_y), (nearest_x, nearest_y)


    # try every spot around the dot, nearest first; far-away labels get a line back to their dot
    for p in points:
        width = font.getlength(p["name"]) / SCALE
        tries = []
        for dy in range(-200, 201, 6):
            for dx in range(-260, 261, 10):
                box = (p["x"] + dx, p["y"] + dy - 13, p["x"] + dx + width + 4, p["y"] + dy + 2)
                tries.append((distance(p["x"], p["y"], box)[0], box))
        tries.sort(key=lambda t: t[0])
        others = [q for q in points if q is not p]

        def clearly_mine(box, gap):
            # nearer to this dot than to any other, so the label can't be read as a neighbour's
            return all(distance(q["x"], q["y"], box)[0] > gap + 6 for q in others)

        mine = [b for d, b in tries if d >= 8 and free(b) and clearly_mine(b, d)]
        p["needs_line"] = not mine
        box = mine[0] if mine else next(b for d, b in tries if d >= 20 and free(b))
        placed.append(box)
        p["box"] = box

    # draw
    image = Image.new("RGB", (WIDTH * SCALE, HEIGHT * SCALE), "white")
    draw = ImageDraw.Draw(image)


    def px(v):
        return round(v * SCALE)


    for v in x_ticks:
        x = x_of(v)
        draw.line([(px(x), px(TOP)), (px(x), px(BOTTOM))], fill=GRID, width=SCALE)
        draw.text((px(x), px(BOTTOM + 18)), f"{v:,.0f}", font=font, fill=GRAY, anchor="ms")
    for v in y_ticks:
        y = y_of(v)
        draw.line([(px(LEFT), px(y)), (px(RIGHT), px(y))], fill=GRID, width=SCALE)
        draw.text((px(LEFT - 8), px(y + 4)), f"{v:,.0f}", font=font, fill=GRAY, anchor="rs")

    title_font = load_font(13)
    draw.text((px((LEFT + RIGHT) / 2), px(HEIGHT - 18)), "Area", font=title_font, fill=GRAY, anchor="ms")
    y_title = Image.new("RGBA", (300, 40), (0, 0, 0, 0))
    ImageDraw.Draw(y_title).text((150, 30), "Latency (ns)", font=title_font, fill=GRAY, anchor="ms")
    y_title = y_title.rotate(90, expand=True)
    image.paste(y_title, (px(8), px((TOP + BOTTOM) / 2) - y_title.height // 2), y_title)

    for p in points:
        gap, (line_x, line_y) = distance(p["x"], p["y"], p["box"])
        if gap > 11 or p["needs_line"]:
            draw.line([(px(p["x"]), px(p["y"])), (px(line_x), px(line_y))], fill="#999999", width=SCALE)
    for p in points:
        r = 5 * SCALE
        draw.ellipse([px(p["x"]) - r - 4, px(p["y"]) - r - 4, px(p["x"]) + r + 4, px(p["y"]) + r + 4], fill="white")
        draw.ellipse([px(p["x"]) - r, px(p["y"]) - r, px(p["x"]) + r, px(p["y"]) + r], fill=DOT)
    for p in points:
        draw.text((px(p["box"][0] + 2), px(p["box"][3] - 2)), p["name"], font=font, fill="black", anchor="ls")

    image.save(png_path)
    print("wrote", os.path.normpath(png_path))


here = os.path.dirname(os.path.abspath(__file__))
rows = list(csv.DictReader(open(os.path.join(here, "..", "optimization_results.csv"))))
points = [{"name": r["version"], "area": float(r["area"]), "latency": float(r["latency_max_ns"])} for r in rows]

# every version, log scale (the baseline is ~50x slower than the rest)
make_chart(points, os.path.join(here, "..", "optimization_results.png"), log_scale=True)

# versions 9-13 only, linear scale
close_up = [p for p in points if 9 <= int(p["name"].split("-")[0]) <= 13]
make_chart(close_up, os.path.join(here, "..", "optimization_results_9-13.png"), log_scale=False)
