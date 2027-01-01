# Blood's UI library, with a Direct3D 11 renderer

`ui` is `pkg/ui` of the Blood language 0.0.26, copied so that Blood Widow can draw with the
Direct3D 11 device it captures the screen with. A second device, for Direct3D 12, cost a few hundred
megabytes. The licence is Blood's own (MIT); it goes out with the program in
`THIRD-PARTY-LICENSES.txt`.

What is different from the original:

- `ui/win/d3d11_win.c` takes the place of `d3d12_win.c`: the same interface (`ui_win.h`), drawn
  with Direct3D 11 and shown through DirectComposition. All windows share one device.
- `ui/win/shaders_dxbc.inc` takes the place of `shaders_dxil.inc`. It is made from the unchanged
  `shaders.hlsl` by `build-dxbc.c`.
- `ui/win/shell_win.c` and `ui_win.h`: the calls into the renderer, and giving memory back while
  nothing is shown.
- `ui/package.blood` and `ui/render_plan/package.blood`: the list of sources and libraries.
- Left out: parts for other systems and the smoke tests (`android`, `ios`, `web`, `app`, `desktop`,
  `terminal`, `examples`, `win/smoke_*.c`).

To move to a newer Blood, copy its `pkg/ui` here and carry these changes over; a changed `ui_win.h`
shows what the renderer has to learn.

Differences that keep the memory small:

- `ui/win/room_win.h`: memory whose pages can go back to Windows and come again. The letter sheets,
  the letter table and the drawing lists live in it.
- `blood_win_sleep` (`shell_win.c`) has a hidden window give all of that back, together with its
  textures: the driver keeps a copy of every texture in ordinary memory. The next frame makes them
  again.
- `text_win.c` sends only the rows of a letter sheet that hold letters.
- `d3d11_win.c` makes the shaders for ClearType, vibrancy and the last step of a frame when they
  are first needed.
- `ui/window/core.blood`: a new window starts with empty frame buffers, which grow as needed.
