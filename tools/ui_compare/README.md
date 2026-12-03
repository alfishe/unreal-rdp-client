# ui_compare: the drawn windows against the web pages, pixel by pixel

The connection manager and the login form are drawn natively (`src/app/drawn_ui.cpp`) to look
exactly like the HTML pages (`src/app/ui/`). On Linux both can run side by side: the drawn GTK
window and, with `URDPC_NO_NATIVE_DIALOGS=1`, the page in WebKitGTK. These scripts shoot both
after the same input and compare them.

```sh
# on the Mac (or any machine), the Linux host built with this repo:
tools/ui_compare/run.sh user@linux-host tools/ui_compare/steps/edit.txt
# the login form: a server as the argument, the dialog's title
ARGS=login.example TITLE=urdpc tools/ui_compare/run.sh user@linux-host tools/ui_compare/steps/states.txt
python3 tools/ui_compare/compare.py light-edit --boxes   # in tools/ui_compare: where they differ
```

- `shoot.sh MODE THEME STEPS` (on the Linux host): a private Xvfb, urdpc with `profiles.json` as its
  saved connections, Adwaita light or dark, a shot of the window after each step. Steps are
  `name=xdotool arguments` separated by `;`, `$W` the window: `edit=mousemove --window $W 60 60 click 3`.
  Popup windows (a select's list) are composited into the shot (Xvfb's root image leaves them black).
- `run.sh HOST STEPS-FILE [MODES] [THEMES]`: copies shoot.sh, shoots, fetches, compares every pair.
- `compare.py NAME [--boxes]`: the share of pixels differing by more than 24, `shots/sbs-NAME.png`
  (web | native | difference x4), and with `--boxes` the clusters of difference.
- `steps/`: the scenarios used (main window, menus, edit sheet and its tabs, select popup,
  delete sheet, hover and Tab states, keyboard focus through the edit sheet).

What is left at the end is text: WebKitGTK draws glyphs with Skia, the drawn windows with Pango and
cairo, and positions along a long line drift by 1-2 pixels. Typical results: main window 0.1-0.2%,
edit sheet 0.6%, login form 1%; anything else showing in the boxes is a real difference.

## What WebKitGTK does (measured, for the drawn windows to do the same)
- `<select>` popup: a GTK popup window at the select's bottom left, at least its width; rows 25 px,
  a 1 px frame (light `#cdc7c2`, dark `#1b1b1b`), the hovered row Adwaita's selection colour
  (`#3584e4` / `#15539e`) with white text; text in GTK's default font (Sans 10 pt = 13.33 px), 4 px in.
  A focused select (or one with its list open) gets the CSS `:focus` border and no focus ring.
- Text selection: Adwaita's accent at .3 alpha; placeholders darkGray (169) in both themes.
  Focus put by script (`focus()`) leaves the caret, by Tab the whole text selected; a field left by
  the keys inside the window shows no selection, one left with the window keeps it.
- Overlay scrollbars (Adwaita painter): a 21 px strip; a 3 px thumb 6 px from the edge, 7 px from
  each end; with the pointer over it an 8 px trough (ink alpha 25) and thumb (51, hovered 102,
  pressed 153); a rim of white 102 (light) or black 51 (dark); thumb length max(40, track x view /
  content). They show at once, stay 2 s after the last movement and fade over 3 s (ease-out cubic);
  shown again over 1 s. A wheel click scrolls floor(view height ^ (2/3)) px.
- Tab: each machine of the list is a stop; after the last stop the focus leaves the page once
  (nothing focused) before the first again (manager, login page; the sheets keep Tab in by script).
  A click focuses a button or control without a visible ring (`:focus-visible` comes from keys);
  a press on empty space blurs the list and the tool buttons.
