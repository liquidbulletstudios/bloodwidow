<p align="center">
  <img src="docs/img/logo.png" width="128" alt="Blood Widow">
</p>

<h1 align="center">Blood Widow</h1>

<p align="center">
  A screenshot tool for Windows, written in <a href="https://blood-lang.org">Blood</a>.<br>
  Two displays frozen in 0.58 ms, the capture window up in 0.59 ms.
</p>

<p align="center">
  <a href="https://github.com/liquidbulletstudios/bloodwidow/releases/latest"><b>Download for Windows</b></a>
  ·
  <a href="https://liquidbulletstudios.com/bloodwidow">Website</a>
  ·
  <a href="CHANGELOG.md">Changes</a>
</p>

![Blood Widow's main window](docs/img/home.png)

## What it does

Press **Win + Shift + X**, drag, let go. It is on your clipboard.

- **Aim to the pixel.** A magnifier and colour picker locked to the Windows pointer, guides, and
  arrow keys that move by one pixel. Click a window to pick exactly that window.
- **An editor that is all there.** Arrows, lines, boxes, pen, highlighter, text, numbered steps,
  blur, pixelate, erase, spotlight, measuring, layers and a backdrop. **Ctrl + H** hides private
  info.
- **Text and QR codes.** **T** copies the text in a capture, **Q** reads a QR code.
- **Video.** **R** in a capture, or **Win + Shift + F**, records an area to MP4.
- **Scrolling capture.** **S** stitches a long page into one picture.
- **Pin it.** Keep a capture floating on top of everything else.
- **Out of your way.** It waits in the tray, with its own threads doing nothing, and hands its
  memory back to Windows.

| Capture | Editor |
|---|---|
| ![Selecting an area](docs/img/capture.png) | ![The editor](docs/img/editor.png) |

## The benchmark

Timed by Blood Widow's own benchmark, which runs the real capture path unseen and starts the clock
the moment a capture begins. A 3840 × 2160 and a 2560 × 1440 display are frozen together in every
run: 12 million pixels.

| Scenario | Screen frozen | Capture window up |
|---|---|---|
| One capture after another | **0.58 ms** (0.47 to 0.89) | **0.59 ms** (0.48 to 0.90) |
| Displays just connected | 0.65 ms (0.53 to 0.80) | 0.66 ms (0.54 to 0.81) |
| Left alone for a while | 0.66 ms (0.59 to 0.79) | 0.67 ms (0.60 to 0.80) |
| After a rest | 0.66 ms (0.53 to 1.26) | 0.67 ms (0.54 to 1.29) |
| After a long quiet, "Always ready" on (the default) | 0.78 ms (0.64 to 5.19) | 0.79 ms (0.65 to 5.20) |
| After a long quiet, "Always ready" off | 1.87 ms (1.71 to 2.31) | 1.93 ms (1.76 to 2.37) |
| A game or film on every display, no warning | 5.14 ms (1.80 to 7.37) | 5.15 ms (1.81 to 7.38) |

The figure is the median of 24 runs, with the fastest and slowest in brackets. "Screen frozen" is
when the picture of both displays is held; "capture window up" is when the window with that picture
has been handed to Windows, which draws it with its next frame. Version 0.2.0, 31 December 2026,
on an RTX 4070 and an i7-10700F under Windows 11. The benchmark does not time the key press itself
or saving a file.

Some more, measured the same evening:

| | |
|---|---|
| "Faster freeze" on (optional) | frozen in about 0.2 ms, window up in about 0.3 ms, for about 55 MB more graphics memory |
| A game on the display, shortcut starting with Ctrl, Alt, Shift or Win | 0.5 to 0.6 ms: it gets ready as you press |
| Picture handed to the clipboard after you let go | about 4 ms |
| Packing a 4K PNG | 20 to 30 ms |
| RAM in use at rest | about 6 MB, or about 0.2 MB with "Always ready" off |
| Installer / program | 1.9 MB / 4.9 MB |

Your numbers will differ with your displays and graphics card. Run it yourself: set
`BLOODWIDOW_TRIAL=1` and `BLOODWIDOW_HOME` to an empty folder, then `blood-widow.exe --bench 24`.

## Yours alone

No account, no adverts, no telemetry.

**Check for updates is off until you turn it on.** Blood Widow asks once, on a card, and the switch
is in the settings afterwards. With it off, Blood Widow makes no connection to the internet of any
kind: the only code that can reach a network runs in a separate short-lived copy of the program,
and that copy is never started while the switch is off.

With it on, a separate short-lived copy of the program asks GitHub for the newest release when Blood
Widow starts and once a day after. Nothing is sent along. If you accept a newer version, its
installer is fetched from this repository's releases, its size and SHA-256 are compared with what
GitHub says they are, and only then is it run.

![The update cards](docs/img/update.png)

## Install

Get `BloodWidowSetup.exe` from the [latest release](https://github.com/liquidbulletstudios/bloodwidow/releases/latest)
or from [the website](https://liquidbulletstudios.com/bloodwidow). It installs for you only, with
no administrator prompt, on 64-bit Windows 11 and on Windows 10 from version 1809.

The installer is not code-signed yet, so Windows SmartScreen may ask first: "More info", then "Run
anyway". Every release lists the installer's SHA-256; compare it with
`Get-FileHash BloodWidowSetup.exe`.

## Build it

You need, all in `%USERPROFILE%\.blood`: Blood 0.0.26 and its source, and LLVM 21; the C++ build
tools of Visual Studio 2022 with a Windows SDK; and NSIS 3 for the installer.

```powershell
powershell -ExecutionPolicy Bypass -File packaging\build-installer.ps1
```

That makes `dist\Blood Widow\` (the program as it is installed) and `dist\BloodWidowSetup.exe`.

| Where | What |
|---|---|
| `src/` | the program, in Blood |
| `win/` | a thin layer of C that talks to Windows |
| `vendor/ui/` | Blood's UI library with a Direct3D 11 renderer, see `vendor/README.md` |
| `packaging/` | the installer |

## Thanks

Blood is made by [Anomaly](https://blood-lang.org). The capture sound is the generated click of
[Bloodshot](https://github.com/eduardozf/bloodshot) by eduardozf (MIT). The fonts are JetBrains
Mono (OFL). See `THIRD-PARTY-LICENSES.txt` in the installed program.

## Contributing

Fixes and improvements are welcome as pull requests. By sending one you allow LIQUIDBULLET Studios to
ship it as part of Blood Widow (section 5 of the licence).

## Licence

Blood Widow is freeware, and its source is here to read: **source available, not open source**. In
short:

- The program is free to use, at home and at work, and the official installer may be passed on.
- You may read the source, build it and change it for your own use, and send changes back.
- You may not publish the source or your own version of Blood Widow, under this or any other name.

[LICENSE.txt](LICENSE.txt) is what counts. The parts made by others keep their own licences, listed
in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

Blood Widow and the language it is written in are experimental: expect bugs, which we keep fixing.
