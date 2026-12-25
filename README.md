# Lite Browser (v0.0.4) - dual-screen light no-javascript web browser for BananaOS / PortMaster

The top screen displays content, the bottom screen displays a keyboard. Swap screens to scroll pages. Use Book mode in order to hold it like a book and read web pages. Download files to your device [they go to ports/litebrowser/downloads] and use History to go to previous pages if you want.

## Build and install
1. On Fedora,`./build_litebrowser.sh` (podman, arm64 container; the first run takes a while under emulation).
2. Copy `dist/LiteBrowser.sh` and the whole `dist/litebrowser/` folder into `roms/ports/` (side by side).
3. Run it. Everything is logged to `litebrowser/log.txt`.

If you're zipping it for distribution, just:
`cd litebrowser; zip -r litebrowser.zip *`

## Home page and bookmarks
The home page is just bookmarks. A first run adds a Wikipedia bookmark; it can be removed like any other bookmark. Search uses DuckDuckGo (lite edition).
**Mark** on any page adds or removes a bookmark. They live in `litebrowser/bookmarks.txt` (url, TAB, title). **Help** is linked at the bottom; **Settings** is a button on the main button row.

## Using it
- **Bottom screen:** tap the address bar and type (typing replaces the old address), **Go** opens it. Anything that isn't a URL becomes a DuckDuckGo search.
  Buttons: Back, Fwd, Reload, Home, Mark, Zoom-, Zoom+, Swap, Book, Settings, Quit. Keys: Shift, ?123 symbols, `<`, `>`, `/`, Del.
- **Pad:** D-pad up/down or left stick scroll (D-Pad up/down turns the page in book mode).
  D-pad left/right select the previous/next link or form control (orange box). **A** activates a selection.
  **B** goes back, **X** goes forward, **Y** reloads the page.
  **L/R** does page up/down (and turns the page in book mode). **Select+B** swaps the book pages between screens. **Start** goes to the homepage.
  **Select+L/R** zooms in/out, **Select+Y** turns light mode on/off, **Select+X** cycles the screen modes, **Select+A** takes a screenshot, **Select+Start** quits.

## Screen modes
1. *Normal:* page on the top screen, address bar + keyboard on the touchscreen.
2. *Touch-browse* (**Swap**): page on the touchscreen. Drag to scroll (flick for momentum), tap links, tap a text box to bring up a [half-size] keyboard under the page.
   A button bar sits at the bottom of that screen; **Keys** returns to normal.
3. *Wide* (**Wide** in touch-browse): the page spans both screens as one tall page. **Split** goes back.
4. *Book* (**Book**): hold the device on its side. The text is set in a serif face as two pages, one per screen, with a shaded spine; page breaks fall
   between lines.
   - **Drag up/down** on the touchscreen page to scroll (flick for momentum; the page settles on a whole line). D-pad up/down and the left stick scroll too.
   - **Swipe sideways** (or **L/R**) to turn the spread. Tap a link to open it.
   - Only the touchscreen page takes taps, so **Swap** (toolbar, or **Select+B**) exchanges the two pages between the screens: bring any link under your finger.
   - Turned the device the other way? **Flip** (or Settings > Book mode) switches between clockwise and counter-clockwise.
   The toolbar (Back, Fwd, Home, Mark, Zoom-, Zoom+, Swap, Flip, Exit) is on the touchscreen page, rotated with it. Tapping a text box leaves book mode so you can type.

## Zoom
**Zoom-** / **Zoom+** (50% to 300%), **Select+L/R**, or **pinch** on the touchscreen. It scales all text. The level is remembered - reset it in Settings.

## Screenshots
Pressing Select+A takes a screenshot in .bmp format. Screenshots are saved within the /ports/litebrowser folder. The progress bar lets you know the exact name of the screenshot you take.

## Settings and loading less data (the **Settings** button)
- **Images** on/off, **Page styles** (stylesheets) on/off, **Page size limit** (300 KB / 1 MB / 8 MB; bigger pages are cut off with a notice),
  **Light mode** (images and styles off, 300 KB limit; also **Select+Y**), cookies on/off, and the book-mode direction. The sites are also told
  `Save-Data: on` while light mode is on. Images the browser cannot show (SVG, WebP, AVIF, ICO) are never downloaded.
- **Give up on a page after** 30 s / 60 s / 2 min, **Simplify page layout** and **Test big pages first** (both explained below).
- Choices are saved in `litebrowser/settings.txt`. The status line shows what each page really transferred and how long it took
  (e.g. `HTTP 200 - 48 KB transferred - 1.2 s`); Settings shows the session total.

## Loading, progress and not freezing the device
- **Progress:** the status line shows a line like `Loading 42%  -  styles 5/12, images 3/8`, with a bar under it (and a thin line along the top of the page screen).
  Book mode shows it in the footer of the non-touch page.
- **Errors instead of hangs:** a page that takes longer than the time limit, or needs too much memory, stops with an error page that says why.
  Big or risky pages are first laid out in a throwaway child process, which is killed if it runs too long or grows too big; the page loader also
  runs at low priority, the process has a heap cap, and a memory ceiling (about 45% of RAM) stops a job early. Turning **Simplify page layout** off
  re-enables the slow layout (the safety net still catches it, as long as **Test big pages first** is on).

## Forms, logins and uploads
Plain HTML forms work (GET, POST and multipart POST). The same in every mode (tap, or D-pad + **A**).
- **Text boxes / text areas:** a keyboard comes up (**Enter** for new lines in text areas), **Go** submits, **Hide** closes it.
- **Dropdowns:** a list opens (tap, or D-pad + **A**; **B** or **Cancel** closes). **Checkboxes / radio buttons:** tap to toggle.
- **File upload:** the file input opens a file picker (folders first, `..` goes up; start folder: `BR_UPLOAD_DIR`, default the browser folder). Up to 20 MB.
- **Cookies / logins** are kept in `litebrowser/cookies.txt` (delete it to log out everywhere; it holds session tokens, so don't share the folder).

## When a page is blank or refused
- The status line shows the HTTP code. A page with no visible text is replaced by an explanation ("needs JavaScript or was blocked") with a
  **Show the page source** link; an HTTP 4xx/5xx shows a red banner above what the server sent.
- Put `view-source:` in front of any address to read the raw HTML. `BR_UA="..."` changes the User-Agent.
- Sites that need JavaScript to draw themselves or to log in (Reddit and similar) won't work. Plain-HTML sites do.

## Limits
- JavaScript is experimental and off by default (Settings). Classic scripts, ES modules (`import`/`export`, `<script type="module">`, import maps, dynamic `import()`, top-level await) run; custom elements, shadow DOM (flattened into the page when drawn), slots, `<template>`, `TreeWalker` and Lit-style components work. `<template>` written in page markup is dropped by litehtml before scripts see it. No video, SVG or webp. No `<select multiple>`; tapping a `<label>` doesn't toggle its checkbox (tap the box).
- DejaVu fonts only (sans, serif, mono): no CJK, no italics.
- HTTPS needs a sane device clock (otherwise set `BR_INSECURE=1`, or fix the time).
- Page and images load in a background thread; at most 80 images / 30 s per page.

## Tests
`tests/` has an end-to-end test suite (82 tests, including the ES-module and web-component fixtures in `lbtest/`: bookmarks, settings and data saving, zoom, forms and uploads, cookies, book mode, the safety limits and
progress). It runs the real browser headless against its own local test server: `cd tests && bash build_native.sh && python3 run_tests.py`.
See `tests/README.md`.

## Debug knobs
`BR_DEBUG=1` logs touch/pad events. `BR_TOUCH=1|2|3` starts in touch-browse / wide / book mode. `BR_LAYOUT=side|stack`, `BR_PANELS=side|stack`, `BR_SWAP=1`,
`BR_SWAP_AB=1`, `BR_HOME=<url>`, `BR_IMAGES=0`, `BR_COOKIES=0`, `BR_CA=<cacert.pem>`, `BR_MEM_MB=<n>` (heap cap in MB). Desktop test: `SDL_VIDEODRIVER=x11 BR_WINDOW=2048x768 ./litebrowser`.

## Change log
v0.0.4 - added experimental javascript support.
v0.0.3 - added screenshot functionality and portmaster screenshot/gameinfo xml
v0.0.2 - added color options to no-stylesheet browsing, book mode tweak
v0.0.1 - First public release.
