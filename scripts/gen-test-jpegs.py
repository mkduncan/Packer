# Generates the synthetic JPEG fixtures in tests/data/jpeg/ (D-0028).
# The images are computed here (gradients and seeded noise), so the fixtures
# carry no third-party content. Requires Pillow; the committed files were
# written by Pillow 12.3.0 (libjpeg-turbo). Regenerating with another Pillow
# may change their bytes, which the tests do not depend on.
#   python scripts/gen-test-jpegs.py tests/data/jpeg
import random
import sys
from pathlib import Path

from PIL import Image


def rgb(w, h, seed):
    r = random.Random(seed)
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            n = r.randrange(24)
            px[x, y] = ((x * 255 // w + n) % 256, (y * 255 // h + n) % 256, ((x + y) * 3 + n) % 256)
    return img


def main(out):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    rgb(64, 48, 1).save(out / "baseline-444.jpg", quality=90, subsampling=0)
    rgb(121, 79, 2).save(out / "baseline-420-odd.jpg", quality=75, subsampling=2)
    rgb(100, 100, 3).convert("L").save(out / "gray.jpg", quality=85)
    rgb(96, 64, 4).save(out / "progressive.jpg", quality=80, progressive=True)
    rgb(80, 80, 5).save(out / "optimized.jpg", quality=70, optimize=True)
    rgb(64, 64, 6).save(out / "restart.jpg", quality=80, restart_marker_blocks=4)
    exif = Image.Exif()
    exif[0x010E] = "synthetic fixture"
    rgb(72, 40, 7).save(out / "exif-comment.jpg", quality=88, exif=exif.tobytes(), comment=b"packer test fixture")
    rgb(48, 48, 8).convert("CMYK").save(out / "cmyk.jpg", quality=85)


if __name__ == "__main__":
    main(sys.argv[1])
