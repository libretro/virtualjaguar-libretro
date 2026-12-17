# NanoSVG (vendored)

`nanosvg.h` (parser) and `nanosvgrast.h` (rasteriser) are from [NanoSVG](https://github.com/memononen/nanosvg) by Mikko Mononen
(zlib license; see `LICENSE.txt`).  The recording overlays (`app/src/record/overlay_image.cpp`) use them to draw SVG files the user
picked as overlay images, at the size the overlay is drawn at.

| | |
| --- | --- |
| upstream | https://github.com/memononen/nanosvg |
| commit | `239e102ec2c691f2902e20ace2ed36ee4a35cfe6` (master, 2026-07-09) |
| files | `src/nanosvg.h`, `src/nanosvgrast.h`, byte-for-byte unmodified |
| sha256 | `nanosvg.h` `e34fd5d084be106cea972d19ce5d27fd96d17ba89f8d06bdceee058420c8b2b0`, `nanosvgrast.h` `79a9c5f4db19debf9f3a648a1589e96d92854f245a5cb4f3d823f263785234d8` |
| license | zlib; `LICENSE.txt` is upstream's file |

Compiled in exactly one translation unit (`overlay_image.cpp`); the app never calls `nsvgParseFromFile` (it reads the file itself and
passes a bounded buffer), and NanoSVG loads no other files.  Warnings from it are silenced in that translation unit only.
