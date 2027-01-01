# Changes

## 0.2.1

- **Check for updates.** Off until you turn it on: Blood Widow asks once, on a card, and the switch
  is in the settings afterwards. When it is on, Blood Widow asks GitHub for the newest release when
  it starts and once a day after. A newer version is offered on a card; "Update" fetches the
  installer, compares its size and SHA-256 with what GitHub says they are, installs it and starts the
  new version, which tells you what it was updated from.
- With the switch off Blood Widow makes no connection of any kind.
- **Source available.** Blood Widow stays freeware, and its source can now be read, built and
  improved; see LICENSE.txt for what is allowed.

## 0.2.0

The feature release.

### New
- **Video recording.** R in a capture, or Win+Shift+F. H.264 and AAC in an MP4, saved to
  Videos\Blood Widow and put on the clipboard as a file.
- **Scrolling capture.** S in a capture stitches a long page into one picture.
- **Click a window to pick it.**
- **Last area again.** Win+Shift+Z, or L in a capture.
- **Hide private info.** Ctrl+H in the editor.
- **Windows' own pointer** during a capture, with the magnifier and colour picker locked to it.

### Speed
- Capture window up in 0.59 ms (1.61 ms in 0.1.1), screen frozen in 0.58 ms, a 4K and a 1440p
  display together.
- "Always ready", on by default: the first capture after a long quiet is as quick as any other.
- "Faster freeze", optional: frozen in about 0.2 ms for about 55 MB more graphics memory.
- Over a game or film: 0.5 to 0.6 ms when the shortcut starts with Ctrl, Alt, Shift or Win.
- A 4K PNG is packed in 20 to 30 ms instead of half a second or more.
- The picture is handed on about 4 ms after you let go (7 ms before).

### Smaller
- Installer 1.9 MB (2.2 MB), program 4.9 MB (5.5 MB).

### Fixed
- Pictures of up to 256 million pixels can be opened again (32 million before).
- BMP, GIF, TIFF and WebP files open through Windows' own codecs.

## 0.1.1

- Notification size: Small, Medium, Large.
- Capture sound, with a switch.
- Follows a change of display scale while running.
- No grey bar on the next display when a window is maximised.

## 0.1.0

The first public release.
