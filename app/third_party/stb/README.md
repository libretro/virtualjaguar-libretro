# stb_image (vendored)

`stb_image.h` is the single-header image loader from [stb](https://github.com/nothings/stb) by Sean Barrett (public domain, or MIT
at your choice; see `LICENSE`).  The recording overlays (`app/src/record/overlay_image.cpp`) use it to decode PNG, JPEG and GIF
(including animated GIF) files that the user picked as overlay images.

| | |
| --- | --- |
| upstream | https://github.com/nothings/stb |
| commit | `6b5799bae8a1fe3792691ef4b72ae26434c3e799` (master, 2026-11-19) |
| file | `stb_image.h` (v2.34), byte-for-byte unmodified |
| sha256 | `dfc2aadda6295f67f677587773f25e5bf8c8ad427ed0db7c518525c91e72e020` |
| license | public domain / MIT; `LICENSE` is upstream's file |

It is compiled in exactly one translation unit (`overlay_image.cpp`) with `STBI_NO_STDIO` (the app reads the file itself, so the
decoder never opens a path), `STBI_ONLY_PNG`, `STBI_ONLY_JPEG`, `STBI_ONLY_GIF` (no other format parsers are built) and
`STBI_MAX_DIMENSIONS` (a hard limit on width and height).  Warnings from it are silenced in that translation unit only.
