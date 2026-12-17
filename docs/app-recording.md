# Recording video

The desktop app can record the game's picture and sound to a video file. There
are two ways it does that, and you do not have to choose:

- **ffmpeg**, a free program you install yourself. Virtual Jaguar does not
  bundle it. It writes every preset and format below.
- **The encoder of the operating system**: the macOS encoder (AVFoundation and
  VideoToolbox) or the Windows encoder (Media Foundation). It needs nothing
  installed. See [Recording without ffmpeg](#recording-without-ffmpeg).

On macOS and Windows, with nothing installed, recording just works. On Linux
recording needs ffmpeg (the Flatpak includes one).

The Mac App Store build records with the macOS encoder only. See
[Mac App Store](#mac-app-store).

## Quick start

1. On Linux, install ffmpeg 5.1 or newer (see
   [Installing ffmpeg](#installing-ffmpeg)). macOS and Windows need nothing.
2. Load a game.
3. Press **F12**, or choose **File > Start Recording**.
4. Press **F12** again, or choose **File > Stop Recording**.

The first start checks ffmpeg and tests any hardware encoder. The indicator on
the picture reads "Checking ffmpeg…" for a moment, then the recording begins.
While you record, the indicator reads `REC 01:42`. When the file is closed a
toast says "Saved <name>" and a **Show in Finder** button (**Show in File
Explorer** on Windows, **Show in file manager** on Linux) appears for a few
seconds. In TV mode there is no file manager to open, so the toast is longer
and names the folder too ("Saved <name> in <folder>"); Settings > Recording
shows the last file under **Last recording**.

| Action | Hotkey | File menu |
| --- | --- | --- |
| start / stop | F12 | Start Recording / Stop Recording |
| pause / resume | Shift+F12 | Pause Recording / Resume Recording |
| settings | | Recording Settings… (opens Settings > Recording) |

F12 and Shift+F12 are the defaults. Settings > Recording > **Keys** rebinds
them: press the button, then the new key (Esc cancels, also in TV mode's More settings). A recording key must be
a function key, or a key held with Ctrl, Alt or Cmd (Win / Super), so a key the
game uses is not taken. The match is exact on modifiers: F12 does not fire on
Ctrl+F12 or Shift+F12. A press that starts or pauses a recording is the app's;
the game does not also receive it, nor its repeats or its release, and the held key is left out of the game's keyboard state. (F12 was passed on to the game before.) Keys the app already uses are refused, with the reason:
F1 to F11, Esc and Tab with any modifier, Alt+Enter, Ctrl/Cmd with O, R, L, N, comma,
0, + or - (with any extra modifier, as the app itself matches them), Ctrl/Cmd+Shift+T,
the native menu's shortcuts, and the other recording key. The choice is saved as
`record.key.toggle` and `record.key.pause` in
`config.ini` (for example `Ctrl+J`, `Shift+Ctrl+Alt+Gui+F12`); a missing or
unusable value means the default. **Use F12 and Shift+F12** puts them back. The
menu items show the keys in use. F12 is also Steam's screenshot key, so inside
Steam the overlay may take it. (The game controls' remapping cannot hold a key
with Shift, so the recording keys are kept apart from it.)

A recording ends with its game. Closing the game, loading another one,
booting a BIOS, or quitting the app stops and saves it.

## What is recorded

Pick the source in Settings > Recording > **Picture**.

| Source | Setting | What you get | Use it for |
| --- | --- | --- | --- |
| The game's picture | `game` (default) | The picture as the core draws it. No shader, no menus, no overlays. | Clean captures, and anything you will edit or upscale later. |
| What you see (with the shader) | `shader` | The picture after the shader chain, at the size it is drawn in the window, up to 1440 lines high. | Recordings that look like your screen: CRT shaders, TV effects. |

Details of the shader source:

- It keeps the size the picture had on screen when the recording started, up to
  1440 lines high (a taller picture, such as a Retina or 4K full screen, is
  scaled down to 1440 lines, its width keeping the aspect). If you resize the
  window later, the recording does not change size.
- It records what the window draws, once per screen refresh. When the game runs
  faster than the window draws (see fast-forward below), the pictures in between
  are never seen by it.
- The file is tagged with the shape the picture has on screen, so a stretched
  picture, or one with an aspect you chose, plays back the way you saw it.
- If the window shows a still picture to the end, that picture is held until
  the end of the sound.
- Menus, toasts and other overlays are not recorded.
- It needs a window with a picture on it. If nothing is drawn for half a
  second of game time, the recording ends with "Nothing was drawn to record".

If the game changes its picture size during a recording (game source), the
recording keeps the size it started with, and a toast tells you.

## Time, pause, fast-forward, mute

Recording follows the game's own clock, not the wall clock.

- **Fast-forward** does not speed up the recording of the game's picture. The
  video plays at normal speed, it just takes less real time to make. With
  **What you see** the video is still as long as the game ran, but it can only
  hold the pictures the window drew: while you fast-forward, several game frames
  pass between two pictures, so the video shows each picture for as long as the
  frames it stands for and looks choppy. Those frames are counted in `N dropped`.
- **Pausing the game** does not leave a gap. No frames run, so none are recorded.
- **Pausing the recording** (Shift+F12) drops the frames and sound made while
  paused. The video and audio stay the same length. The menu item reads
  "Resume Recording" as soon as the pause is asked for, a frame before the core
  applies it; the indicator on the picture changes when it does.
- **Mute** silences your speakers but not the recording. The file gets what
  the game makes.

The indicator adds `N dropped` for frames that did not get a picture of their
own: the encoder's queue was full (the encoder could not keep up), or, with
**What you see**, the window drew nothing new for them (fast-forward, or the
window drew slower than the game ran). The video keeps its length: a lost frame
shows the picture before it.

## Presets

A preset is a bundle of container, encoder, quality, scaling and audio
settings. Choose one in Settings > Recording > **Preset**. These are built in
and cannot be changed:

| Name | Container | Video | Audio | For |
| --- | --- | --- | --- | --- |
| Share (H.264 MP4) | .mp4 | H.264, automatic encoder, quality 20, yuv420p, scaled up in whole steps to at least 1080 lines | AAC 192 kbps | Posting online. The default. |
| High quality (HEVC MP4) | .mp4 | HEVC, automatic encoder, quality 18, yuv420p, scaled up to at least 1080 lines | AAC 256 kbps | Smaller files at high quality, where the player supports HEVC. |
| Lossless (FFV1 + FLAC, MKV) | .mkv | FFV1, bgr0, no scaling | FLAC | Archives and editing from an exact copy. Big files. |
| Editing (ProRes 422 HQ, MOV) | .mov | ProRes 422 HQ (`prores_ks`), yuv422p10le, scaled up to at least 1080 lines | PCM 16-bit | Video editors. |
| Small (AV1 + Opus, MKV) | .mkv | AV1 (`libsvtav1`), quality 30, yuv420p, scaled up to at least 1080 lines | Opus 128 kbps | Smallest files. Needs an ffmpeg with SVT-AV1. |
| Image sequence (PNG + FLAC) | folder | PNG frames (rgb24), no scaling | FLAC | Frame-by-frame work. See [Image sequences](#image-sequences). |

Scaling is nearest-neighbour by whole numbers, so pixels stay sharp. A preset
can instead scale by a fixed factor, or smooth the result.

A WebM preset must use a VP8, VP9 or AV1 encoder and the `libopus` or
`libvorbis` audio codec: the editor says so, and a recording will not start with
a preset that breaks this (the encoder setting counts too).

A preset in `recording-presets.ini` that you edited by hand is checked with the
same rules as one saved in the editor. If it breaks one, it stays in the list,
marked "(needs fixing)" (judged with the Encoder setting applied, as it will be used), with the reasons in red under **Preset**; **Edit** opens
it and **Start recording** stays greyed (and F12 and the menu say the first
reason) until it is fixed. The same goes for `--record-preset` and the encoder
setting: the preset as it will really be used is what is checked, headless runs
too.

To make your own, choose **New**, or **Duplicate** a preset and then **Edit**.
You can set the container (mp4, mkv, mov, webm, images), encoder, quality
(0 best to 63 smallest), bitrate, encoder speed, pixel format, scaling, frame
rate, audio codec and bitrate, image format (png, jpg, webp), and extra
ffmpeg arguments (see below). Your presets are saved in `recording-presets.ini` in the app's
data folder (next to `config.ini`) as `preset.<name>.<field>` lines. MP4 and MOV
files are written in fragments, so a file that was cut off by a crash still plays. The
macOS encoder is always given one picture per frame: a frame the window drew no
picture for (the shader source skips some) gets the one before it again, so a
60-second recording has 60 seconds of pictures, each a frame long.

Share and High quality ask the software encoders for the `veryfast` speed, so
the encode does not compete with the emulation for the CPU.

**Encoder speed.** The words are x264's: `ultrafast`, `superfast`, `veryfast`,
`faster`, `fast`, `medium`, `slow`, `slower`, `veryslow`, `placebo`. Each encoder
takes them its own way, and a word it does not take is refused in the editor
(and when a recording would start) instead of making ffmpeg fail:

| Encoder | What is passed as `-preset` |
| --- | --- |
| libx264, libx265 | the word, as it is. Nothing else is valid. |
| NVENC (`*_nvenc`) | `p1` (fastest) to `p7` are valid as they are, and so are NVENC's older names (`default`, `hq`, `hp`, `bd`, `ll`, `llhq`, `llhp`, `lossless`, `losslesshp`), passed on unchanged for the ffmpeg builds that take them. The x264 words are mapped: ultrafast and superfast `p1`, veryfast `p2`, faster `p3`, slower `p6`, veryslow and placebo `p7`; `fast`, `medium` and `slow` go on as they are. |
| Quick Sync (`*_qsv`) | `veryfast`, `faster`, `fast`, `medium`, `slow`, `slower`, `veryslow`. ultrafast and superfast become `veryfast`, placebo `veryslow`. |
| SVT-AV1 (`libsvtav1`) | a number from 0 (slowest) to 13 (13 needs a recent SVT-AV1 library), or a word: ultrafast 12, superfast 11, veryfast 10, faster 9, fast 8, medium 6, slow 4, slower 2, veryslow 1, placebo 0. |
| VP9 (`libvpx-vp9`) | no `-preset`; the speed goes to `-cpu-used` (-8 to 8): ultrafast and superfast 5, veryfast and faster 4, fast 3, medium 2, slow and slower 1, veryslow and placebo 0; a number from -8 to 8 as it is. **Changed:** a VP9 preset with a speed word now gets `-cpu-used`; before, the word was passed as `-preset`, which libvpx silently ignored. |
| VideoToolbox, VAAPI, AMF, Media Foundation, OpenH264, FFV1, ProRes, PNG | none: the speed is not passed (these have no `-preset`, or ignore it) and is not an error. |
| any other encoder | passed as it is, not checked. |

With an **Automatic** encoder only the words are accepted, since any of the
H.264 or HEVC encoders may be the one used. The x264 / x265 and SVT-AV1 sets were
checked against ffmpeg 9.1; the NVENC and Quick Sync ones are from ffmpeg's
source (the `preset` option tables of `nvenc_h264.c` and `qsvenc.h`), not tried
here (no such encoder on the development machine). The words are
mapped onto each scale as a rough match for speed, not an exact one.

**Extra ffmpeg arguments** are split on blanks, as they always were, with one
addition: `"double quotes"` group, so one argument can hold blanks
(`-metadata title="My Game"` is `-metadata` and `title=My Game`); the quotes are
removed, and `""` inside quotes is one literal `"`. Everything else is literal:
backslashes and single quotes are never special, so Windows paths
(`-i C:\clips\a.png`, `\\srv\share\a.png`) and ffmpeg's own escapes
(`subtitles=C\:/x.srt`, `text=It\'s`) reach ffmpeg as you typed them. A double
quote that is never closed runs to the end of the line; it is not an error.
They go after the preset's own arguments, before the file. Colour is converted
and tagged as BT.709, limited range, for every YUV format; HEVC in MP4 or MOV is
tagged `hvc1` so QuickTime and browsers open it.

## Recording without ffmpeg

Settings > Recording > **Encoder program** (`record.backend` in `config.ini`) picks
who writes the file:

| Setting | Meaning |
| --- | --- |
| `auto` (default) | ffmpeg when a usable one is found, otherwise the macOS or Windows encoder. |
| `ffmpeg` | Always ffmpeg. Without it, recording says so and nothing is written. |
| `os` | Always the macOS or Windows encoder. Settings > Recording does not look for ffmpeg at all (`auto` looks once, because the choice needs the answer). |

The tab says which one will be used and why ("Using the macOS encoder: ffmpeg was
not found."). Linux has no such encoder and shows no setting: ffmpeg is the only
encoder there, and a `record.backend = os` copied into `config.ini` from another
system is treated as `auto` (the tab says so in one line). `--record-backend os` on
such a system is an error. The same holds on a Windows without Media Foundation (the
N editions without the Media Feature Pack, some Windows Server installs).

The macOS encoder is described first; [the Windows encoder](#the-windows-encoder)
follows.

What the macOS encoder writes, per built-in preset:

| Preset | macOS encoder |
| --- | --- |
| Share (H.264 MP4) | yes, H.264 + AAC; hardware when the Mac has it |
| High quality (HEVC MP4) | yes, HEVC + AAC (`hvc1`) |
| Editing (ProRes 422 HQ, MOV) | yes, ProRes + PCM (a preset with a 4:4:4 pixel format writes ProRes 4444) |
| Lossless (FFV1 + FLAC, MKV) | no: macOS has no lossless H.264/HEVC and no MKV. Use ffmpeg, or ProRes |
| Small (AV1 + Opus, MKV) | no: AV1, Opus and MKV are ffmpeg's |
| Image sequence (PNG + FLAC) | no: use ffmpeg |

A preset the macOS encoder cannot write is refused with a plain sentence and the
fix, for example "The macOS encoder cannot write MKV files. Pick MP4 or MOV, or
set the recording backend to ffmpeg." Your own presets are held to the same
rules. Settings the macOS encoder does not use are ignored: the speed word, the
pixel format (the file is 4:2:0, BT.709, limited range, as ffmpeg's is, apart from
ProRes) and extra ffmpeg arguments. The arguments stay in the preset (a preset shared
with an edition that has ffmpeg keeps working there); the tab, and a headless run,
say they are not used. In the Mac App Store edition, which has no ffmpeg, the preset
editor offers to clear them. The built-in presets the macOS encoder cannot write are
labelled "(needs ffmpeg)", and the Store edition does not list them.

H.264 is written as High profile and HEVC as Main (8-bit, 4:2:0, limited range) with
the level chosen by the encoder (a 352x240 picture gets H.264 level 2.1 and HEVC level
2.1; ffprobe prints HEVC levels as 30 times the level, so `level=63` is level 2.1, not
6.3). Without those settings the software HEVC encoder writes 10-bit Main 10 and
full-range colour.

The presets say what they want (a codec, hardware or software, a container, a
quality, a size), not how ffmpeg spells it; an old preset file keeps working and
means the same thing on both. The macOS encoder makes the picture the same size
as ffmpeg's does (whole-number scaling, no smoothing, odd sizes padded with
black), writes the same pixel aspect, and converts colour as BT.709 limited range.
AAC cannot be 48044 Hz, so AAC sound is converted to 48000 Hz (as ffmpeg's AAC is),
each sample kept at the same moment. PCM and ALAC sound is the core's own samples at
the core's own rate (48044 Hz): nothing is resampled, and PCM is bit-for-bit what the
core made.

Checks on a real recording (yarc, 1800 frames, 1600x1200): the file holds all
1800 pictures, the picture is tagged BT.709 limited, 4:2:0 H.264 High, AAC 48000 Hz;
video and sound end within 1 ms of each other (6 ms after a ten-minute recording).

### The Windows encoder

The Windows encoder is Media Foundation, which is part of Windows 10 and 11. It
writes MP4 only:

| Preset | Windows encoder |
| --- | --- |
| Share (H.264 MP4) | yes, H.264 + AAC; a hardware encoder when Windows offers one |
| High quality (HEVC MP4) | yes where this Windows has an HEVC encoder; otherwise starting says it could not find one |
| Editing (ProRes 422 HQ, MOV) | no: Windows has no ProRes and no MOV. Use ffmpeg |
| Lossless (FFV1 + FLAC, MKV) | no: use ffmpeg |
| Small (AV1 + Opus, MKV) | no: use ffmpeg |
| Image sequence (PNG + FLAC) | no: use ffmpeg |

The rules are the macOS encoder's: a preset it cannot write is refused with a
sentence and the fix ("The Windows encoder cannot write MKV files. Pick MP4, or set
the recording backend to ffmpeg."), and the speed word, the pixel format and extra
ffmpeg arguments are not used. The picture is the same size as ffmpeg's (whole-number
scaling, no smoothing, odd sizes padded with black) with the same pixel aspect.
Virtual Jaguar converts the colour itself (BT.709, limited range, 4:2:0) and hands
the encoder finished pictures, so no Windows colour converter is involved. H.264 is
High profile, HEVC is Main.

Where it differs:

- **Sound is AAC at 96, 128, 160 or 192 kbps**, the nearest to the preset's rate: those
  are the rates the Windows AAC encoder has. A 256 kbps preset records at 192. The
  sound is converted to 48000 Hz, each sample kept at the same moment.
- **The file is a plain MP4, not a fragmented one.** Its index is written when the
  recording stops. If the app is closed by force or the encoder stops answering in
  the middle, the file that is left usually does not play. ffmpeg's and the macOS
  encoder's files play up to the last second in that case.
- **A hardware encoder is a preference.** If the graphics card's encoder does not take
  the size or settings, the recording is made by Windows' software encoder. A preset
  that names a software encoder (`libx264`) does not try hardware. The result line
  of a headless run says which was used (`encoder=hardware` or `encoder=software`).
- A file already at the output path is replaced only when the new recording is
  finished; until then the recording is in a work file beside it (`.name.vjpartN-N.mp4`).

The automated test records with the Windows encoder and reads the file back with
Media Foundation: H.264 and AAC streams, the size, every picture present, the
picture's colours and row order, the duration and the resampled sound. It has not
been watched on a display or checked on real graphics-card encoders yet (#1278).

## Choosing an encoder

(ffmpeg only; the macOS encoder picks hardware or software from the preset's
encoder name.) Settings > Recording > **Encoder** overrides the preset's own encoder. The
list shows:

- **Automatic (H.264)** and **Automatic (HEVC)**. These are the default
  choices. Automatic tries, in order, VideoToolbox, NVENC, Quick Sync, AMF,
  VAAPI, then libx264 (H.264) or libx265 (HEVC). For H.264, libopenh264 comes
  after libx264 (Fedora's `ffmpeg-free` has no x264), and Media Foundation
  comes last. It picks the first one that is in your ffmpeg and passed
  its test.
- **Hardware** encoders your ffmpeg has: VideoToolbox (macOS), NVENC (NVIDIA),
  Quick Sync (Intel), AMF (AMD), VAAPI (Linux), Media Foundation (Windows),
  in H.264, HEVC and AV1 where they exist. They are fast and light on the CPU.
- **Software** encoders: libx264, libopenh264, libx265, libsvtav1, libvpx-vp9, FFV1,
  ProRes and PNG. They work on any machine.

VAAPI (Linux) opens a graphics device: by default the first `/dev/dri/renderD*` your
user can open for reading and writing, in numeric order (so a machine with an
integrated and a discrete GPU tries `renderD128` before `renderD129`; where none
can be opened, `/dev/dri/renderD128`). If the VAAPI test fails on that node, the
other nodes are tried in turn and the one that works is used for the recording;
VAAPI is reported unusable only when every node failed. Settings > Recording >
**VAAPI device** (`record.vaapi_device` in `config.ini`, blanks around it ignored; each VAAPI encoder remembers the node its own test passed on)
names one node instead; that one is never second-guessed. The hint in the box
shows what would be tried first. Changing it tests the hardware encoders again.

libopenh264 has no quality setting of its own, so the preset's quality is turned
into a bitrate (the lower the number, the higher the bitrate; every 6 steps halve
it, between 500 kbit/s and 100 Mbit/s). A preset with a bitrate of its own uses that.

A hardware entry marked **(checking…)** has not been tested yet. The app
encodes one test frame with each in the background, with the pixel format a
recording would use (4:2:0, and 4:2:2 10-bit for ProRes). Quitting does not
wait for a test: the ffmpeg running it is stopped. A greyed entry
marked **unavailable** failed that test, and the reason follows it. Entries
cannot be picked while they are greyed. A preset that names an encoder your
ffmpeg does not have shows it as "(not in this ffmpeg)".

If no encoder works, you get "No usable encoder for …" and the Recording tab
opens.

## Where files go

The default folder is, in order:

1. the folder set in Settings > Recording > **Folder** (`record.folder` in
   `config.ini`);
2. `Virtual Jaguar/` inside your system Videos folder;
3. `recordings/` in the app's data folder, in portable mode or when there is
   no Videos folder.

The folder is made when the first recording starts. If the app cannot write to
it, it tells you and opens Settings > Recording. **Show folder** there opens it (a relative folder is resolved against the working directory the recording uses) in
the file manager (making it first if it is not there yet); TV mode has no such
button.

Files are named `<game> YYYY-MM-DD HH.MM.SS.<ext>` in local time. Characters
that file systems do not allow are removed. If the name is taken, ` (2)`,
` (3)` and so on are added.

### Image sequences

With the images container the output is a folder with the same name, without
an extension. It holds numbered pictures, `frame_000001.png`, `frame_000002.png`
and so on (or `.jpg` / `.webp`), and one `audio.flac`. The folder must be new, or hold none of those files:
a recording will not start in a folder that already has `frame_*` pictures of
its format or an `audio.flac`, because a shorter take would leave the end of the
earlier one behind. Nothing is deleted; choose another folder.

## Mac App Store

The Mac App Store build records with the macOS encoder only. It has no ffmpeg, no
child processes, no ffmpeg check and no export that needs ffmpeg
(none of that code is compiled in): `--export*`, `--stream` and
`--record-backend ffmpeg` say so and exit with status 2, and the menus and
Settings show no streaming or export control. `--record*` works, overlays
included (`--record-overlay`), with the presets above; presets the macOS encoder cannot write (MKV, FFV1, AV1,
pictures) are refused with a sentence that does not mention ffmpeg.

Where recordings go:

* By default, the app's own data folder inside its sandbox container. It is
  always writable and needs no permission.
* A folder you choose in Settings > Recording. The folder picker is the Store
  edition's own (`files::openFolder`), so the grant is kept as a security-scoped
  bookmark and survives a relaunch, like the library folders.
* The default is not your Movies folder: the sandbox cannot write there without
  the `com.apple.security.assets.movies.read-write` entitlement, which this
  edition does not ask for.

Measured here (headless, ad-hoc signed with the Store entitlements, in a fresh
container): a 10 second recording to the container's `Documents` folder writes a
playable H.264 + AAC MP4 with every video and audio frame; the same run to a
folder outside the container fails with "you don't have permission", which the
app reports as a recording error. Not measured: a real Store signature, the
folder picker's grant across a relaunch for a recording folder, and App Review.

Open store questions (not decided here): whether to ask for the movies
entitlement so the default can be Movies (it is a review question, and the
data-folder default works without it); whether the system's VideoToolbox
encoders need any entitlement in a sandbox (the hardware H.264 and software
ProRes runs above needed none).

## Installing ffmpeg

On macOS you only need this for the presets the macOS encoder cannot write, or if
you prefer ffmpeg. The app looks for ffmpeg in this order:

1. the file you chose with **Choose ffmpeg…** in Settings > Recording
   (windowed runs only);
2. next to the app's executable (and, on macOS, in the bundle's `Resources`
   folder);
3. your `PATH`;
4. the usual install places: macOS `/opt/homebrew/bin`, `/usr/local/bin`,
   `/opt/local/bin`; Linux `/usr/bin`, `/usr/local/bin`, `/snap/bin`; Windows
   the WinGet, Scoop and Chocolatey folders. For WinGet that is
   `%LOCALAPPDATA%\Microsoft\WinGet\Links` (the alias WinGet makes for
   `winget install Gyan.FFmpeg`), then the `bin` folder of each FFmpeg package
   in `%LOCALAPPDATA%\Microsoft\WinGet\Packages` (`Gyan.FFmpeg_*\ffmpeg-*\bin`,
   `BtbN.FFmpeg*\ffmpeg-*\bin`; ordered by release number across all packages, newest first, builds with no number such as `ffmpeg-master-latest-*` after them) for when the alias was not
   made, and the same two places under `%ProgramFiles%\WinGet` for a machine-wide install.

It must be version 5.1 or newer. Settings > Recording shows the install help
for your system and a **Copy** button for the command. The app never runs it
for you. Run it in a terminal, then choose **Check again**.

The app suggests the first package manager it finds:

| System | Package manager | Command |
| --- | --- | --- |
| macOS | Homebrew | `brew install ffmpeg` |
| macOS | MacPorts | `sudo port install ffmpeg` |
| Windows | winget | `winget install Gyan.FFmpeg` |
| Windows | Scoop | `scoop install ffmpeg` |
| Windows | Chocolatey | `choco install ffmpeg` |
| Linux | apt | `sudo apt install ffmpeg` |
| Linux | dnf | `sudo dnf install ffmpeg-free` |
| Linux | yum | `sudo yum install ffmpeg` |
| Linux | pacman | `sudo pacman -S ffmpeg` |
| Linux | zypper | `sudo zypper install ffmpeg` |

If none is found, download ffmpeg from <https://ffmpeg.org/download.html> and
choose it with **Choose ffmpeg…**. Fedora's `ffmpeg-free` has fewer encoders
than a full build, so some presets may need a different ffmpeg.

### Flatpak

The Flatpak runs in a sandbox and cannot see the ffmpeg on your system, so it
carries its own: ffmpeg 9.1 with x264 and x265, at `/app/bin/ffmpeg`. Nothing
needs installing. It also has VP9, Opus, WebP and SVT-AV1 where the Flatpak
runtime provides them, and VA-API and NVENC hardware encoders if your driver
does.

Recordings go to your Videos folder, which the Flatpak may write to; the rest
of your home folder is read-only to it, so pick a folder inside Videos.

If the app says "This Flatpak includes its own ffmpeg, but it is missing or
unusable.", reinstall it. **Choose ffmpeg…** still works for a program in a
folder the Flatpak can read.

## When something goes wrong

- **ffmpeg not found.** The start is refused and Settings > Recording shows
  how to install it. After you install it, choose **Check again**.
- **ffmpeg too old.** "Your ffmpeg is version X. Version 5.1 or newer is
  needed." Install a newer one or choose another with **Choose ffmpeg…**.
- **The ffmpeg you chose does not work.** A warning names the file. Choose
  another, or **Forget my choice**.
- **ffmpeg stops during a recording**, or the encoder cannot keep up. The
  recording ends with an error toast. The file written so far is kept. Under
  **Last recording** the Recording tab shows the details, with **Copy details**.
- **A full queue.** If the encoder is slow, frames are dropped and counted in
  the indicator. If the sound queue fills, the recording ends as a failure.
  Try a faster preset or a hardware encoder.
- **An encoder that stops reading** in a headless run. The run waits for it
  instead of dropping frames, but for 40 seconds at the most: then the recording
  ends as a failure ("The encoder stopped responding") and the run goes on.

## Overlays

An overlay draws text, live numbers or pictures on top of what is recorded or streamed: a frame counter, the game's name, a logo, a score a tool writes to a file. It is drawn into the recording and the stream only. The game on your screen is not touched. Settings > Recording > Overlays lists the sets, and Edit opens an editor with a live preview.

With no overlay chosen (the default), recording works exactly as before: the same bytes reach the encoder.

### Sets and items

A set is a named list of up to 32 items, stored with the other overlay sets in `recording-overlays.ini` in the data folder (up to 64 sets). Choose one in Settings, or with `--record-overlay NAME` (`--record-overlay none` turns the saved choice off for that run; an empty name is an error). The same choice is used for streaming. A name given on the command line that does not exist is an error; a saved choice whose set is gone records without an overlay and says so.

| Kind | Draws |
| --- | --- |
| Text | Your text, with `${name}` variables, several lines allowed. |
| Stats | One line per value you tick: `fps`, `speed`, `dropped`, `time`, ... |
| Image | A PNG, JPEG, GIF (animated GIFs play) or SVG file. |

Each item has an anchor (nine positions: corners, edge middles, centre), an offset from it and a size, both in percent of the picture (a negative offset moves the item the other way, partly or wholly off the picture; what is outside is cut off), a font (the bundled Cousine, or a TrueType `.ttf` file), a text colour, a background colour, padding, an opacity and an on/off switch. Colours are `#RRGGBB` or `#AARRGGBB`; a background with alpha 0 is none.

### Variables

`${name}` in a Text item is replaced by the value of `name`. Only the names below exist: there is no environment, file or command expansion. `$$` is a literal `$`, an unknown name stays as written (the editor warns about it), and a value is never searched for further variables.

| Name | Value |
| --- | --- |
| `frame` | the recorded frame number, from 1 |
| `time`, `time.ms` | the time recorded so far, `H:MM:SS` or `H:MM:SS.mmm`. This is the recording's own time, not the clock's: the same run always shows the same numbers. |
| `dropped` | pictures the recording dropped so far |
| `fps`, `speed` | the app's measured frame rate and the game's speed in percent |
| `title`, `crc` | the game's name and CRC-32 |
| `date`, `clock` | the wall clock, `YYYY-MM-DD` and `HH:MM:SS` |
| `debug.state`, `debug.target`, `debug.pc` | the debugger's state: running or halted, which processor, its program counter |
| your own | the set's static values (Edit > Values), and the watched file |

Order of precedence: the app's own values, then the watched file, then the set's static values.

### The watched file

A set can name a file the overlay reads about ten times a second. A script, a tracker or another program writes it; the overlay shows the newest values. The file is plain text with one `name=value` per line:

```
# lines starting with # are ignored
score=12500
lives=3
level=Stage 2
```

Names are 1 to 48 of letters, digits, `_`, `.` and `-`. Replacing the file (write a new one and rename it over the old) is always safe. If a program truncates and rewrites it in place, the last values stay for about a second, and a last line that has no line end yet is used only once it stays the same for two reads. A UTF-8 byte order mark at the start is ignored; a file saved as UTF-16 is reported ("save it as UTF-8") and the last values stay. A file bigger than 64 KiB is ignored, a file that does not exist means no values (the text shows `${score}` as written), and at most 256 entries are read.

### Size, fonts and images

The overlay is drawn at the size of the recorded picture, so text stays sharp. When an overlay is on, the game's picture (a small one, such as 352 x 240) is first enlarged by whole steps with no smoothing, by the same rule the preset or the stream uses for its own scaling, and the encoder is told not to scale again; for a preset that scales without smoothing the video is the same as without the overlay, with the overlay on top. A preset with **Smooth scaling** on is the exception: while an overlay is on, the picture is enlarged without smoothing (smooth scaling would blur the overlay's text), and you are told so when the recording starts (a message in the window, an `overlay:` line on stderr when headless). The shader source is treated the same way: its picture is enlarged by the preset's whole step first, then the overlay is drawn, then the encoder gets the finished picture and does not scale it. So with an overlay on, a game or shader recording never has the overlay scaled by ffmpeg, whether the preset scales by a fixed step, to a minimum number of lines, smoothly or not at all. The recorded picture is limited to 8192 pixels on a side and 16 million pixels; the step is lowered until it fits.

An item is drawn again only when what it shows changes (its text, a frame of a GIF), and only the item's rectangle is blended into the picture.

Everything an overlay reads from outside is bounded: a text item holds 2048 bytes and shows 4096 after substitution, at most 64 lines; a variable value is 512 bytes; the sets file over 1 MiB is not read (and is then never rewritten: Save and Delete refuse, so the file is not lost); an image file up to 16 MiB (SVG 2 MiB, at most 10000 shapes, 20000 paths and 200000 points, coordinates within 100000 units; one too detailed to draw in about half a second at its size is left out, and a parsed SVG is charged for what it holds), at most 8192 pixels on a side, a GIF at most 500 frames and 128 MiB decoded (a GIF with no loop count plays once and rests on its last frame, as in a browser; with one it loops that many times or for ever); a font file at most 16 MiB and it must be a plain TrueType file (OpenType with CFF outlines and font collections are refused); a font is checked glyph by glyph, and a glyph whose data is damaged is drawn as an empty box instead of being read; the font size is limited to 2400 pixels. An image or font path must be a regular file: a folder, a pipe or a device is refused at once, not opened. All the images and fonts of one set together may need at most 192 MiB of memory (a file used by several items counts once); an item that would go over is left out and said so. What is drawn at the final size is kept for reuse, up to 48 MiB for an animation's frames, and the finished pictures of all the items together may need at most 128 MiB at the recorded size (an item that would go over is left out and said so). One glyph's bitmap is at most 8 MiB; a larger outline (only a crafted font has one) is drawn as the box. A file that cannot be used is reported when the recording starts, in the editor, and (headless) on stderr as `overlay: ...`; the item is left out and the recording goes on. If drawing an overlay fails while recording, the overlay is dropped for the rest of the recording and the video continues without it.

### Cost

A stream holds pictures only up to a byte budget (64 MiB waiting for the pacer and 96 MiB in the send queue, so about 160 MiB plus a few pictures even at 2160 lines); when a slow network fills it, the oldest pictures are dropped and counted, not kept.

Measured on the development machine (Apple silicon, release build, 4x scale of a 352 x 240 picture, 60 fps): composing one text item takes about 0.9 ms per picture and eight items about 4.2 ms, on the writer thread, not the emulator's. No picture was dropped in either run. An overlay never changes what the emulator computes: the `record_overlay_does_not_change_emulation` test checks the emulator's frame hash with an overlay on.

Third-party code used by overlays: stb_image and stb_truetype (public domain / MIT), NanoSVG (zlib), and the Cousine font (SIL OFL 1.1). Their licences are in `THIRD-PARTY-NOTICES.txt`.

## Batch export

File > Export recordings (also a button in Settings > Recording) re-encodes
recordings you already have, into several formats or presets in one go. It needs
ffmpeg like recording does, and works while a game runs or is being recorded: it
uses its own worker and never touches the recorder.

1. **Add files** (several at once), or drop them on the window.
2. Tick the presets, built-in and your own. A preset this ffmpeg cannot run (no
   such encoder) shows the reason beside its tick; if you export with it anyway,
   its jobs fail with that reason and the other presets go on. The Lossless
   preset's files make the best sources. The window follows Settings > Recording:
   choose another ffmpeg there and the window uses it from the next job on
   (**Check again** looks anew, for an ffmpeg you have just installed).
3. Pick the folder (default: the recording folder) and press **Start export**.

Every file is made once per ticked preset. The table shows each job with a
progress bar, **Cancel** (one job, or **Cancel all**) and, when it is done,
**Show in folder**. A failed job shows ffmpeg's last line; hover for more.
Closing the window does not stop the jobs, and a toast tells you when the batch
ends. Jobs run one at a time, in order.

- **Names.** `<input name> <preset name>.<extension>`, for example
  `Fighter 2026-12-09 20.15.01 Share (H.264 MP4).mp4`. An image sequence is a
  folder with the same name and no extension. A name that is taken (by a file, by
  another job of the batch, or by one of the inputs) gets ` (2)`, ` (3)` before
  the extension. Nothing is ever overwritten, and an output is never its own input.
- **What a preset does.** The same as when recording with it: the encoder, quality
  or bitrate, speed, pixel format, colour tags, the integer scaling (computed
  from the input's height), the frame rate (0 = the input's), the audio codec and
  the container. Differences: the Encoder setting of Settings > Recording does not
  apply (a preset uses its own encoder); an input without sound gives a file
  without sound; MP4 and MOV exports are ordinary files with the index at the
  front (`+faststart`), not the fragmented layout recording uses to survive a crash.
- **Same arguments as recording.** An export goes through the same code as a
  recording, so extra arguments are split the same way (double quotes group), the
  encoder speed is mapped to the encoder's own word, and a VAAPI encoder opens the
  render node set in Settings > Recording. A preset that breaks the preset rules
  (shown as "needs fixing" in Settings) is greyed with its reason in the window;
  exported anyway, its jobs fail with "The preset ... cannot be used: ...", and
  `--export-preset` with such a preset exits 2 with the reason.
- **Input.** Any file ffmpeg can read that has a picture. Its size, frame rate,
  picture shape and length are read first (with ffmpeg; ffprobe is not needed).
  The frame rate is not repeated to the encoder, so the export has the input's
  exact rate (a 60.05445 fps recording stays at 60.05445); a preset with its own
  frame rate sets that rate instead. A file that asks for a quarter turn (a phone
  video with a rotation flag) is exported upright, with its width and height
  swapped, and the preset's scaling is worked out from the turned picture.
- **Failure and cancel.** A job whose encoder this ffmpeg lacks, whose input cannot
  be read, or whose ffmpeg fails, is Failed with a plain reason; the others go on.
  A failed or cancelled job removes the file or folder it was writing, because the
  input is still there and a half-written file would look like a result. (A live
  recording keeps its partial file, as there is no second chance at the game.)
  A job removes only what it made itself: it creates the output exclusively
  (an empty file, or the one folder of an image sequence) before ffmpeg writes onto
  it, so a file or folder that appears at that name from elsewhere makes the job
  fail ("already exists") and is never touched.
- **Quitting.** Quitting while exports run cancels them (ffmpeg is stopped, the
  partial files are removed) and the app exits at once; there is no prompt.

### Shaders on existing recordings

The export window's **Shaders** section runs each recording through shader
presets (the bundled CRT and scanline ones, and the ones in your shader folder)
and encodes the result, so a recording made from the game's own picture can be
published with any look, or compared across shaders, without playing the game
again. It needs the shader runtime (Settings > Video > Shader) like the shader
on screen does, and a window: it is not part of `--headless` runs.

- **Choosing.** Tick one or more shaders in the list (the filter box narrows it).
  **None** keeps the plain re-encodes of the ticked presets above; untick it to
  make only the shaded files. Presets that need OpenGL 4.3 are not listed on a
  system without it (macOS stops at 4.1).
- **One file per pair.** Every file is made once per ticked shader, with the one
  preset chosen under **Encode shaded files with**: `<input name> <shader name>.<extension>`,
  for example `Fighter 2026-12-09 20.15.01 crt-easymode.mp4`. The names follow the
  rules above: ` (2)` when a name is taken, never an overwrite, never an input.
  The job table shows `<shader> + <preset>`.
- **Size.** **A multiple of the picture** (1x to 8x of the file's own size, 4x
  by default) or **A height in lines** (480, 720, 1080 or 1440, as wide as the
  picture's shape says). Sizes are even and at least 16, and nothing is made
  taller than 1440 lines (a larger choice is scaled down to that, keeping its
  shape). The preset's own scaling (scale multiple, minimum lines) is not applied
  on top: the shader already made the picture the size you asked for. The
  picture keeps the shape the input had, so a 4:3 recording stays 4:3.
- **Sound and timing.** The original's first audio stream goes into the new file:
  copied as it is when the container can hold it (FLAC into MKV, AAC into MP4),
  otherwise encoded with the preset's audio codec (FLAC into MP4 becomes AAC). A
  recording without sound gives a file without sound. Pictures keep their order
  and count, one for one, and picture n is shown at n divided by the frame rate
  after the first picture's own time. That keeps the sound in step to the last
  picture **when the recording has a fixed frame rate**, which every recording
  this app makes has. The frame rate is worked out from the file's own picture
  times (the container's times, exact to about a millisecond over the whole file),
  not from the two decimals ffmpeg prints, so a 60.05445 fps recording stays at
  60.05445. A recording whose video starts after its sound (or the sound after the
  video) keeps that gap: the first picture is placed at its own time, and the
  sound is copied with its own times. A recording with a **variable frame rate**
  (pictures at uneven times: paused, dropped or merged from other files) is
  refused with a plain reason instead of being made at one even rate, which would
  drift from the sound; make it without a shader, or export it at a fixed rate first.
  The same goes for a file whose picture times cannot be read at all (the job
  says so instead of guessing). One limit stays: a file whose time base is as
  coarse as the frame period (a tick per picture, as AVI keeps) shows one lost
  picture as a step of two ticks, which is caught; a *hundred* lost pictures in a
  file of steps that are all two ticks would not be. A preset that sets its own
  frame rate keeps a late first picture where it is (the picture rate is
  converted from the first picture on, with no copies filling the gap before it).
  Cover art attached to a file is never exported: the first real video stream is
  the movie, for the shader export and the plain one alike.
- **Where the file is made.** A new file is made beside its final name under a
  hidden work name and moved over the empty placeholder when it is complete, so a
  second window or process never sees a half-made file under the real name, and a
  placeholder someone else replaced meanwhile is left alone (the job fails
  instead of overwriting it). On macOS and Linux the move is one atomic
  exchange of the two names, checked afterwards and undone if the placeholder
  was replaced at the last instant; on Windows, or a filesystem without the
  exchange, that last instant is a plain rename.
- **Limits.** A picture larger than the graphics card takes (its maximum texture
  size, usually 16384 a side) or so large that the pictures in flight would need
  more than 1 GB of memory (roughly: larger than 6K; the shader's own textures are not counted) is refused before anything
  is made. So is a file of more than 4 million pictures (18 hours at 60 a
  second): the job says the recording is too long instead of reading on.
- **How it runs.** The recording is decoded by ffmpeg, each picture goes through a
  chain of its own on the graphics card (the shader on your screen, and the
  game, are not disturbed), is read back, and is encoded by a second ffmpeg that
  also reads the original for its sound. The graphics work happens a few
  milliseconds per window frame, after the window's own drawing, so the app
  and a running game stay smooth; the export runs at the speed the window's
  frames allow. A shader that has not been used yet is compiled when its first
  picture arrives, which can hold the window for a moment (a heavy CRT preset a
  second or so). Each shader runs with the parameter values written in
  its preset file. The parameter tweaks you made for the shader on screen
  (Settings > Video > Shader) and the other shader settings in your config are
  not used, so an export can look different from your screen. A shader that fails, or a decoder or encoder that
  stops, fails that job with the reason and removes its partial file; Cancel and
  Quit end both ffmpegs and the graphics work at once.
- **Speed.** Measured on an Apple M2 Max with no window to draw: a 320x240
  lossless recording through `crt-easymode` into H.264 at 4x (1280x960) runs at
  about 210 pictures a second end to end (600 pictures in 2.8 s, ffmpeg start-up
  included), and the shader plus read-back alone at about 1000 a second. The
  encoder and the pipes are the limit at large sizes. In the window the pace is
  also bounded by its frame rate: each frame lets about three pictures through.

## Command line

| Flag | Meaning |
| --- | --- |
| `--record FILE` | Record to FILE, replacing a file of that name that already exists. The container comes from the preset. If FILE ends in another extension, the app exits with code 2 and says `--record: FILE ends in .x but the preset writes .y`. With no extension, the preset's is added (`clip` becomes `clip.mp4`). A FILE that ends in `/` or `\` names a folder: the app exits with code 2 and says `--record: FILE names a folder; give a file name`. On Windows a FILE whose name is a device name (`NUL`, `con.mp4`, `COM1` ..., also with a drive prefix such as `C:NUL.mp4`; not `COM0` or `LPT0`) is refused too: `--record: NUL is a reserved file name on Windows; pick another name`. For an image-sequence preset FILE is the folder name and is not checked. (The `null` backend takes any name.) |
| `--record-preset NAME` | A built-in preset by its exact name, for example `"Lossless (FFV1 + FLAC, MKV)"`. Default: `Share (H.264 MP4)`. An unknown name is an error. |
| `--record-source game\|shader` | The picture to record. `shader` needs a window and is an error with `--headless`. |
| `--record-overlay NAME\|none` | Draw the overlay set NAME on the recording (or the stream); `none` draws nothing. Needs `--record` or `--stream`. An unknown name is an error. See Overlays. |
| `--record-backend auto\|ffmpeg\|os\|null` | Who writes the file: `auto` (ffmpeg when found, else the macOS or Windows encoder), `ffmpeg`, `os` (the macOS or Windows encoder; on a build without one this fails with a plain message), or `null`, which counts and hashes frames and sound and writes nothing (testing). Default: the `record.backend` setting, `auto`. |
| `--export FILE` | Batch export (see above), with no game and no visible window (headless; with `--export-shader` a hidden graphics context is made): re-encode FILE with each `--export-preset`. An export run **reads** your data folder (your own presets, the ffmpeg path and VAAPI device from Settings > Recording, shader presets; `--data-dir` names another folder to read) and **writes nothing in it**: no `config.ini`, no instance slot (a running window keeps its own), no temporary folder, no subfolders made (if the folder does not exist at all, the OS's empty per-user folder is all that is created): ctrl-C or SIGTERM cancels it, removes the files it was making and exits 1. Repeat it for more files. The app exits 0 when every job is done, 1 when any failed, and 2 for a bad command line. It prints one line per job: `export: OK <file> [<preset>] -> <output>` (stdout) or `export: FAIL <file> [<preset>]: <reason>` (stderr), then `export: N job(s), M failed`. Cannot be combined with a game or `--record*` flags. |
| `--export-preset NAME` | A preset to export with, built-in or one of yours (found in the data folder the run reads: yours, or the one `--data-dir` names, for plain and shader exports alike). Repeat it for more. Default: `Share (H.264 MP4)`. An unknown name exits 2. |
| `--export-dir DIR` | Where the exports go; made if missing. Default: beside each input file. |
| `--export-shader NAME` | Instead of the plain re-encode, run each `--export FILE` through this shader preset (repeatable): a name in the bundled shaders such as `vj-scanlines` or `crt/crt-easymode`, or the path of a `.slangp` file. With shaders, only the shaded files `<input> <shader>.<ext>` are made, encoded with the one `--export-preset` (default `Share (H.264 MP4)`; more than one is an error). Needs a window: with `--headless` the app exits 2 and says `--export-shader needs a window`. The app makes a hidden graphics context for the run (a machine with no OpenGL 3.3 exits 2 and says so; on Windows the bundled software OpenGL is tried first, as at a normal start), shows nothing, and exits as `--export` does. An unknown shader exits 2. |
| `--export-shader-size SIZE` | The shaded picture's size: a multiple of the input such as `4x` (default), or a height in lines such as `1080` (up to 1440). Needs `--export-shader`. |

Headless: each game on the command line is recorded in turn, from its first
frame to the end of the run. After the first game the file gets ` (2)`, ` (3)`
before its extension. The app prints `record: OK <file> <details>` or
`record: FAIL <reason>` and exits non-zero on failure, also when a quit signal
(SIGINT, SIGTERM) ended the run and the recording had failed. Headless runs find
ffmpeg the same way a window does, so the file chosen in Settings (`record.ffmpeg`
in `config.ini`) is used first.

Windowed: recording starts once the game shows its first picture and
stops with the game. Without `--record-preset` the file name is checked against
the preset chosen in Settings, when the recording starts: a toast says so
instead of the app exiting. These flags override Settings > Recording for that run
and are not saved.

```sh
# headless: record 1800 frames of a game to an MP4
virtualjaguar --headless --frames 1800 --record clip.mp4 game.j64

# windowed: record with the shader, lossless, into a folder of your choice
virtualjaguar --record-source shader --record-preset "Lossless (FFV1 + FLAC, MKV)" --record ~/Videos/run.mkv game.j64

# batch export: two lossless masters to H.264 and an image sequence, into ~/Videos/exports
virtualjaguar --export a.mkv --export b.mkv --export-preset "Share (H.264 MP4)" --export-preset "Image sequence (PNG + FLAC)" --export-dir ~/Videos/exports

# the same master through two shaders at 4x into H.264 (a.mkv -> "a vj-scanlines.mp4", "a crt-easymode.mp4")
virtualjaguar --export a.mkv --export-shader vj-scanlines --export-shader crt/crt-easymode --export-shader-size 4x --export-dir ~/Videos/exports
```

## Streaming

Virtual Jaguar can send the game live through the same ffmpeg it records with:
File > Start Streaming (or the stream key, below). It is one session at a time:
a recording and a stream cannot run together, and each refuses to start while the
other runs. Settings > Recording > Streaming holds everything described here.

### Set up a service

You need an ingest address and a stream key from the service. Paste the address
into **Server** and the key into **Stream key**; the key is kept apart from the
address (see "Where the key is kept").

| Service | Address (Server) | Key |
| --- | --- | --- |
| Twitch | `rtmp://<ingest server>/app`, a server from Twitch's ingest list | the stream key from your dashboard |
| YouTube | the stream URL from YouTube Studio > Go live > Stream (the lock icon gives the `rtmps://` form) | the stream key from the same page |
| restream.io | the server URL of an RTMP encoder in your Restream dashboard | its stream key |
| Any RTMP or RTMPS server | `rtmp://host/app` or `rtmps://host:443/app` | the last part of the full URL |
| SRT | `srt://host:port?mode=caller` | what the service gives for `streamid=` and `passphrase=`, as `streamid=...&passphrase=...` |
| WHIP | the `https://` WHIP endpoint (`http://` only for `localhost`, because the key is sent as a bearer token) | the bearer token, if the service wants one |

Only Twitch's address form is written down by the service itself; for the others
the app shows where to copy the address from and does not guess it.
A server address with a user name or password (`user:pass@`), or a query
parameter named like a secret (`key`, `token`, `streamid`, `passphrase`,
`api_key`, `access_token`, `authorization` and the like) is refused. An RTMP
address that ends in a stream name after the application
(`rtmp://host/app/NAME`) cannot be told from a longer path that is meant, so it is
not refused: in Settings the last part is moved into the key file and the address
keeps `rtmp://host/app` (a line under the box says so). On the command line the
address is used as given, with a warning, because a local ingest takes
`rtmp://127.0.0.1:PORT/live/name` legitimately.

Not every ffmpeg can send everything. The app asks ffmpeg which protocols and
containers it has; ones it lacks are listed greyed with the reason, and starting
one says so. RTMP and RTMPS need only a normal ffmpeg. SRT needs ffmpeg built with
libsrt (the Homebrew build on macOS this was tested with has none). WHIP needs
ffmpeg with the `whip` muxer (7.1 or newer) and uses Opus audio.

### What is sent

- H.264 video and AAC audio (Opus for WHIP), 4:2:0, BT.709, constant bit rate
  where the encoder supports it (`-b:v`, `-maxrate` and a two-second `-bufsize`;
  VideoToolbox gets `-constant_bit_rate 1` instead, on macOS 13 or newer where a
  test run at start-up showed it works, because its `-maxrate` made it undershoot
  by about a fifth; with no constant mode it keeps the average rate), a key frame every 2 seconds
  (`-g`, `-keyint_min`, scene-cut detection off), no B-frames, and each encoder
  family's low-latency options. HEVC is offered for SRT only: RTMP services take
  H.264, and ffmpeg's WHIP muxer refused HEVC when this was tried.
- The picture is scaled up by a whole number of times (nearest neighbour), as
  large as fits the preset's height. Presets: 720p60 at 4500 kbit/s (the
  default), 1080p60 at 6000, 720p30 at 3000, 480p30 at 1500; audio 160 kbit/s.
  The bit rates are editable. The audio is always 48 kHz.
- The picture is the game's (not the shader's output), and the stream's frame
  rate is the preset's, whatever the game's own rate. This core runs at 60.05445 Hz
  (NTSC) or 50.08013 Hz (PAL): a 60 fps stream of an NTSC game drops about one
  picture every 18 seconds (the game is a hair faster than the stream), and a 60 fps
  stream of a PAL game repeats a picture about 10 times a second (the stream is
  faster than the game); pick the preset's rate to match the game for the cleanest
  motion.
- The sound is resampled slightly (at most 0.5 %) to follow the stream's clock:
  the game's audio rate and the wall clock never agree exactly (the core's is
  about 48044 Hz, a display-matched run follows the display's), and without this the
  sound would run dry or pile up every half minute, with a gap in the sound and a
  frozen picture each time.
- Mute does not silence the stream, as it does not silence a recording.

### Pause, fast-forward and a bad network

The stream keeps its own steady clock; the game does not drive it.

- **Pause.** While the game is paused (or the debugger has it halted) the stream
  holds the last picture and sends silence, so viewers see a still image, not a
  dropped stream. The recording's pause key does this too ("Hold stream picture").
  Settings > Streaming > While paused can instead end the stream after N seconds.
- **Fast-forward.** The stream stays at normal speed. Pictures the stream has no
  time for are dropped, and the audio that goes with them is dropped too, so
  sound and picture stay together; viewers hear short pieces of the game, not a
  fast-forward squeal.
- **A slow or stalled network.** Pictures and sound wait in a send queue of two
  seconds; when it is full the oldest pictures go first, then the oldest sound,
  and the indicator counts what was dropped ("LIVE 01:42  12 dropped"). The game
  is never made to wait for the network.
- **Lost connection.** When ffmpeg stops reading for the "Lost after" time (5
  seconds; this applies once ffmpeg has been running for 15 seconds: before that
  the limit is at least 15 seconds, because a slow TLS or WHIP handshake is not a
  lost connection, and ffmpeg takes data before the handshake ends), or ffmpeg exits, the stream shows "RECONNECTING... 2/5" and starts
  ffmpeg again, with a growing pause between tries, up to "Reconnect tries" (5)
  in a row. A connection that held for a while counts as fresh. After the last try
  the stream ends with a plain message, for example "The stream ended: the
  connection was lost and 5 reconnect attempts failed. ...", and ffmpeg's last
  error lines. The viewers' player may show a break at each reconnect: a new
  connection is a new publish to the service. If the computer sleeps or the program
  is stopped for more than a few seconds, the stream is restarted the same way
  rather than sending minutes of silence.
- **Stopping.** A normal stop lets ffmpeg finish and say goodbye. If the network
  has stopped taking data, the stop does not wait for it (about a second): it ends
  as your stop, with a note that the end of the stream may not have arrived. The
  same note appears when ffmpeg does not finish in time, or when you stop during a
  short reconnect of a stream that had been up ("the connection was lost N s before
  you stopped"). Pictures and audio still queued at the stop are sent first (up to
  2 seconds); what could not be sent is counted in the same note. A stream that
  never connected, or was stopped before ffmpeg started, is a failure, not an end.

### Where the key is kept

- Settings never writes the key to `config.ini`. It lives in its own file,
  `stream.key`, in the data folder (a key typed after the application name in the
  address is moved there too). On macOS and Linux that file is created readable by
  you alone (mode 0600, from the first byte). On Windows the app does not change the
  file's permissions: it relies on the data folder being inside your own profile.
  **In Windows portable mode** the data folder is next to the program, not in your
  profile, so the file has only the folder's own permissions: keep a portable copy
  on a drive only you can read, or use `VJ_STREAM_KEY`. A key that is hand-written
  into `stream.server` in `config.ini` is used as it stands, and is not protected.
  A key with a control character in it (a second line, a tab) is refused, from the
  file or the variable: paste it again as one line.
- The key box is masked (with a Show tick). It always starts empty: the saved key
  is never read back onto the screen. "Remove the saved key" deletes the file and
  any leftover temporary file. If the key cannot be saved (a folder that cannot be
  written), the box keeps what you typed and says why.
- Nothing in the app prints the key: ffmpeg's messages, toasts, the Details box in
  Settings and the headless output pass through one redaction step that also
  removes rtmp stream names, `user:password@` parts, the values of query
  parameters named like a secret, bearer tokens, and the key itself wherever it
  occurs, in any mix of plain and percent-encoded characters or inside other
  text. It runs before ffmpeg's messages are shortened, so a cut never leaves a
  piece of the key.
- **The key is on ffmpeg's command line while a stream runs.** ffmpeg has no other
  way to take an RTMP key or a WHIP token, so other programs running as you can see
  it in the process list (`ps`). Do not stream on a shared machine you do not trust.
  Virtual Jaguar has no command-line option for the key: for a headless run set
  `VJ_STREAM_KEY` in the environment (it wins over the stored key). Whatever you put
  in `--stream URL` is used as given (a stream name after the application gets a
  warning, not a refusal), and a command line stays in the process list and the
  shell history.

### Keys and menu

File > Start Streaming / Stop Streaming. A key for it can be chosen in Settings >
Recording > Keys ("Start / stop streaming"); there is no default, because no key
is known to be free on every keyboard layout. F12 (record) does not stop a stream;
use the stream key or the menu.

### Command line

```sh
# headless: stream 1800 frames to an RTMP ingest, at the game's own speed
VJ_STREAM_KEY=live_xxxx virtualjaguar --headless --frames 1800 --stream rtmp://live.example.com/app game.j64
```

`--stream URL` takes the address without the key, in a window (starts when the
game shows its first picture) or headless. A headless stream runs in real time, not
as fast as the host can. It prints the ffmpeg command line with the key replaced
by `***`, and at the end `stream: OK streamed N s ...` or `stream: FAIL ...` (exit
1). The other settings (preset, encoder, reconnect limits) come from `config.ini`
(`stream.*`). `--stream` is not in the Mac App Store edition, and does not go with
`--record`.

### Limits

- "Stream and save a copy" (a tee) is not built: record in a second session, or
  have the service record the stream.
- The shader's output is not streamed, only the game's picture.
- One ffmpeg, one destination.
- This is not an ultra-low-latency path: the delay viewers see is mostly the
  service's own player buffer plus the two-second key frame interval.

## Not in this version

These are planned follow-ups, not part of this release:

- an encoder for Linux that needs no ffmpeg (macOS and Windows have one);
- streaming and saving a copy at the same time (see Streaming, above).

## Known limits

- ffmpeg is not bundled (except in the Flatpak). When it is used it must be 5.1
  or newer.
- Fast-forward and pause do not change the recording's speed. Mute does not
  silence it.
- The shader source keeps the size the picture had when the recording
  started, up to 1440 lines high. Menus and overlays are not recorded.
- When the game repeats frames at the very end of a recording, the video can
  end a few frames before the audio.
- If the game changes its picture size, the recording keeps the starting size.


## For developers

`--record-ui-test DIR` (headless, with `--record-backend`) drives the window's
start, pause and stop code without a window. The CTest tests for recording carry
the label `record`: `ctest --preset release -L record`.

Batch export is in `app/src/record/`: `export_queue` (a job queue with one worker;
a job is anything that implements `ExportJob`: run, report progress, watch for a
cancel, return a result), `export_job_ffmpeg` (the re-encode job),
`export_plan` (jobs, names, usable presets, row text: all pure),
`export_session` (queue plus ffmpeg, shared by the window `export_ui.cpp` and
`--export` in `export_cli`), and `ffmpeg_inspect` (the input and progress
parsers). Progress comes from `-progress pipe:1` on ffmpeg's stdout; `Child`
has `spawnReading()` for it. A job that does something else with a recording
only has to implement `ExportJob`.

Shaders on a recording are the second such job: `export_job_shader` (the worker's
half: the decoder and encoder ffmpegs, the pictures in and out), `shader_lane`
(the bounded hand-over between that thread and the thread that owns the GL
context, and the budgeted `ShaderPump` that thread calls once per window frame),
`export_shader_gl` (the GL half: its own `ShaderChain`, the upload, and the
read-back through `ShaderCapture`, the same code the live shader recording uses),
and `export_shader_plan` (size, frame rate and audio-copy rules, all pure).
Tests: `record_export_shader_unit` (no GL, fake ffmpeg), `record_export_shader_gl`
(a hidden GL context: pass-through pixels, order, the frame counter starting at 1,
throughput), `record_export_shader_e2e` (real ffmpeg and the real app binary: codec,
size, picture count and times, audio length and sync, a video that starts late or
early, a variable rate refused, SIGINT / SIGTERM, a scratch data folder whose
`config.ini` is left byte for byte).
