# Virtual Jaguar v3.16.0

The desktop app can record gameplay to video and stream it live, and games on
your own server appear in the library next to your local ones. In the core,
Super Burnout gets its right audio channel back.

## Recording and streaming (desktop app)

Press **F12** to start and stop a recording, **Shift+F12** to pause it, or use
the File menu. The full guide is
[docs/app-recording.md](https://github.com/libretro/virtualjaguar-libretro/blob/master/docs/app-recording.md).

- **Nothing to install on macOS and Windows.** Recording uses the system's own
  encoder (VideoToolbox on macOS, Media Foundation on Windows) when ffmpeg is
  not there. With ffmpeg 5.1 or newer installed, every preset and format is
  available. Linux needs ffmpeg; the Flatpak includes one (#1261, #1271, #1276).
- **Two pictures to choose from:** the game's own frame, or what you see with
  the shader applied.
- **Presets** for sharing (H.264), high quality (HEVC), editing (ProRes), an
  exact lossless copy (FFV1), small files (AV1) and PNG image sequences.
  Duplicate one to edit it. Hardware encoders are tested before they are offered.
- **Recordings follow the game's clock.** Fast-forward, pause and mute do not
  disturb the file, and picture and sound stay the same length.
- **Overlays** on the recording or stream only, never in the window: text,
  images (PNG, JPEG, GIF, SVG), clocks, frame and FPS counters, the buttons
  being pressed, achievements, or a text file you update (#1272).
- **Live streaming** over RTMP/RTMPS, SRT or WHIP through ffmpeg. The stream key
  is kept in its own file, outside `config.ini`, and is removed from logs (#1275).
- **Batch export:** re-encode existing recordings with several presets at once,
  or run them through one or more shader presets, from the app or the command
  line (#1273, #1274).

Limits:

- A recording and a stream cannot run at the same time, and a stream sends the
  game's picture, not the shader's.
- A Windows recording made without ffmpeg usually does not play if the app is
  closed by force before the recording is stopped.
- While a stream runs, its key is on ffmpeg's command line, where other programs
  run by the same user can read it.
- Recording has been tested on Apple silicon hardware. The Windows encoder has
  only run on build machines, and NVIDIA, Intel and AMD encoders and Intel Macs
  have not been tried. Reports are welcome in #1278.

F12 was passed on to the game before. The recording keys no longer are; they can
be changed in Settings > Recording.

## Library and loading (desktop app)

- **Servers are library tabs.** Games on an Emulation Server or RomM server are
  shown with the same tiles, search and covers as local games. The list is saved,
  so it still appears when the server is down. A game can play from the
  download cache or be copied into your library folder (#1294).
- **Slow opens say what they are doing.** Opening, closing and switching games
  name the current step and can be cancelled. If a step inside the core does not
  return, Quit is offered after 10 seconds; it exits without saving (#1297).
  A cancelled switch leaves no game running, because the previous one is closed
  first.

## Emulation

- **Super Burnout plays in stereo.** Its sound program writes the right channel
  with a 16-bit store to the register's own address, which the core ignored, so
  the right channel was silent in every earlier release (#1259).
- **An open cart boot ROM.** Cart BIOS Type has a new choice, Open (budboot), a
  free replacement by Budfolk with no Atari code. The default is still Series K.
  Games that rely on Atari's boot code may misbehave with it (#1305).
- **GPU timing corrected in the experimental modes.** With DRAM Timing on
  Measured, a GPU load from main RAM or the cartridge cost twice what a console
  takes. With GPU/DSP Pipeline Timing on, two external loads could share the
  bus; now they take turns. Games may run at a different speed than in 3.15.0
  with either option on. Both are off by default, and nothing changes then
  (#1306).
- **Bus Profiler,** a new option for homebrew developers, reports what used the
  bus in each frame. It is off by default and does not change emulation (#1302).

## Packaging

- Nightly builds moved to the `nightly-build` tag and release candidates to
  `release-candidate`. The installer scripts and the website already use the new
  names; bookmarks to the old release pages do not work any more (#1257, #1258).

## Compatibility

Existing core options and savestates (v17) carry over from 3.15.0.

The cart boot matrix (155 titles) and the CD boot matrix (28 cases) were
regenerated for this release with default settings, before #1302, #1305 and #1306
were merged: no title moved backward or forward against v3.15.0. Those three
change nothing unless their options are turned on. The sound fix was compared with the build before it on 160 cartridge
images and 35 discs: only Super Burnout's sound changed.

No commercial games are included; supply your own game files.
