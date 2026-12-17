#!/usr/bin/env python3
"""Draw the convergence.csv study as a log-log PNG using Pillow only."""
import csv
import math
import os
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
STUDY = ROOT / "renders" / "2_Cook" / "2_StudyScenes"
CSV = STUDY / "convergence.csv"
OUT = STUDY / "convergence.png"
COLORS = {"independent": (36, 99, 235), "stratified": (22, 163, 74), "halton": (220, 38, 38)}


def main():
    with CSV.open(newline="") as f:
        rows = list(csv.reader(f))
    spp = [float(x) for x in rows[0][1:]]
    values = {row[0]: [float(x) for x in row[1:]] for row in rows[1:]}

    width, height = 1000, 680
    left, right, top, bottom = 100, 48, 58, 100
    plot_w, plot_h = width - left - right, height - top - bottom
    x0, x1 = math.log10(min(spp)), math.log10(max(spp))
    y0, y1 = math.log10(0.001), math.log10(0.2)

    def xy(x, y):
        px = left + (math.log10(x) - x0) / (x1 - x0) * plot_w
        py = top + (y1 - math.log10(y)) / (y1 - y0) * plot_h
        return int(round(px)), int(round(py))

    im = Image.new("RGB", (width, height), "white")
    d = ImageDraw.Draw(im)
    d.text((left, 18), "Convergence by sampler (linear-radiance RMSE)", fill=(20, 20, 20))

    for tick in (1, 4, 16, 64, 256, 1024):
        x, _ = xy(tick, 0.01)
        d.line((x, top, x, top + plot_h), fill=(225, 229, 235), width=1)
        d.text((x - 12, top + plot_h + 12), str(tick), fill=(40, 40, 40))
    for tick in (0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2):
        _, y = xy(1, tick)
        d.line((left, y, left + plot_w, y), fill=(225, 229, 235), width=1)
        d.text((14, y - 7), "%g" % tick, fill=(40, 40, 40))
    d.line((left, top, left, top + plot_h, left + plot_w, top + plot_h), fill=(30, 30, 30), width=2)
    d.text((left + plot_w // 2 - 75, height - 32), "Samples per pixel", fill=(20, 20, 20))
    d.text((12, top - 24), "RMSE", fill=(20, 20, 20))

    lx = [math.log(x) for x in spp]
    mean_x = sum(lx) / len(lx)
    denom = sum((x - mean_x) ** 2 for x in lx)
    slopes = {}
    for name, ys in values.items():
        ly = [math.log(y) for y in ys]
        mean_y = sum(ly) / len(ly)
        slopes[name] = sum((x - mean_x) * (y - mean_y) for x, y in zip(lx, ly)) / denom
    legend_x, legend_y = left + 18, top + 16
    for i, (name, ys) in enumerate(values.items()):
        color = COLORS[name]
        points = [xy(x, y) for x, y in zip(spp, ys)]
        d.line(points, fill=color, width=3)
        for x, y in points:
            d.ellipse((x - 5, y - 5, x + 5, y + 5), fill=color, outline="white", width=1)
    d.rectangle((legend_x - 8, legend_y - 8, legend_x + 215, legend_y + 3 * 25 + 5),
                fill="white", outline=(190, 195, 202))
    for i, name in enumerate(values):
        color = COLORS[name]
        yy = legend_y + i * 25
        d.line((legend_x, yy + 7, legend_x + 28, yy + 7), fill=color, width=3)
        d.text((legend_x + 36, yy), "%s (slope %.2f)" % (name, slopes[name]), fill=(20, 20, 20))

    os.makedirs(STUDY, exist_ok=True)
    im.save(OUT)
    print("wrote", OUT)


if __name__ == "__main__":
    main()
