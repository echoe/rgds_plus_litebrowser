# Lite Browser (v0.2) - dual-screen web browser for BananaOS / PortMaster

Top screen = the page. Bottom (touch) screen = address bar, nav buttons and an on-screen keyboard (or the page itself, see *Screen modes*).
SDL2 + litehtml (HTML/CSS layout, **no JavaScript**) + libcurl (HTTPS) + stb_truetype/stb_image.

## Build and install
1. On the Fedora box: `./build_litebrowser.sh` (podman, arm64 container; the first run takes a while under emulation).
   Set `IMAGE=...` to use the same base image as your other ports. The default (Debian bullseye) is archived, so the script points apt at archive.debian.org.
2. Copy `dist/LiteBrowser.sh` and the whole `dist/litebrowser/` folder into `roms/ports/` (side by side). `chmod +x LiteBrowser.sh`.
3. Run it. Everything is logged to `litebrowser/log.txt`: send that file if anything misbehaves.

`LiteBrowser.sh` reuses `Fmvoice.sh`'s two-panel setup (evdev + SDL_BANANA_PANELS=side, one 2048x768 window, bottom backlight on).
If the page and keyboard are on the wrong screens, run with `BR_SWAP=1`.

## Home page and bookmarks
The home page is just your bookmarks. A first run adds DuckDuckGo and Wikipedia; every bookmark (those two included) has a **remove** link next to it.
**Mark** on any page adds or removes a bookmark. They live in `litebrowser/bookmarks.txt` (url, TAB, title). **Help** is linked at the bottom; **Settings** is a button on the main button row.

## Using it
- **Bottom screen:** tap the address bar and type (typing replaces the old address), **Go** opens it. Anything that isn't a URL becomes a DuckDuckGo search.
  Buttons: Back, Fwd, Reload, Home, Mark, Zoom-, Zoom+, Swap, Book, Settings, Quit. Keys: Shift, ?123 symbols, `.com`, `/`, Del (hold to repeat).
- **Pad:** D-pad up/down or left stick scroll; D-pad left/right select the previous/next link or form control (orange box), **A** activates it;
  **B** back, **X** forward, **Y** reload, **L/R** page up/down (turn the page in book mode), **Select+B** swap the book pages, **Start** home.
  **Select+L/R** zoom, **Select+Y** light mode on/off, **Select+X** cycle the screen modes, **Select+Start** quit.

## Screen modes
1. *Normal:* page on the top screen, address bar + keyboard on the touchscreen.
2. *Touch-browse* (**Swap**): page on the touchscreen. Drag to scroll (flick for momentum), tap links, tap a text box to bring up a keyboard under the page.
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
**Zoom-** / **Zoom+** (50% to 300%), **Select+L/R**, or **pinch** on the touchscreen (if the panel reports two fingers). It scales all text, including
pixel-sized text, and images that use their natural size. The level is remembered. Reset it in Settings.

## Settings and loading less data (the **Settings** button)
- **Images** on/off, **Page styles** (stylesheets) on/off, **Page size limit** (300 KB / 1 MB / 8 MB; bigger pages are cut off with a notice),
  **Light mode** (images and styles off, 300 KB limit; also **Select+Y**), cookies on/off, and the book-mode direction. The sites are also told
  `Save-Data: on` while light mode is on. Images the browser cannot show (SVG, WebP, AVIF, ICO) are never downloaded.
- **Give up on a page after** 30 s / 60 s / 2 min, **Simplify page layout** and **Test big pages first** (both explained below).
- Choices are saved in `litebrowser/settings.txt`. The status line shows what each page really transferred and how long it took
  (e.g. `HTTP 200 - 48 KB transferred - 1.2 s`); Settings shows the session total.

## Loading, progress and not freezing the device
- **Progress:** the status line shows `Loading 42%  -  styles 5/12, images 3/8`, with a bar under it (and a thin line along the top of the page screen).
  Book mode shows it in the footer of the non-touch page.
- **Why some big sites (GitHub, ...) used to take forever:** litehtml's flexbox layout takes exponentially longer with every level of nested
  `display:flex` (about 3-4x per level: 0.5 s, 1.3 s, 5 s, then minutes), and modern sites nest those boxes dozens deep. By default Lite Browser
  turns `flex` and `grid` into plain blocks (the page reads as one column, which suits a small screen anyway). Sites also ship megabytes of
  scripts and inline SVG icons the browser cannot use; those are dropped before parsing, and each page gets a style budget (16 stylesheets / 600 KB)
  and an image budget (40 images / 24 MB of decoded pixels, no image above 6 megapixels).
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
- No JavaScript, video, SVG or webp. No `<select multiple>`; tapping a `<label>` doesn't toggle its checkbox (tap the box).
- DejaVu fonts only (sans, serif, mono): no CJK, no italics.
- HTTPS needs a sane device clock (otherwise set `BR_INSECURE=1`, or fix the time).
- Page and images load in a background thread; at most 80 images / 30 s per page.

## Tests
`tests/` has an end-to-end test suite (51 tests: bookmarks, settings and data saving, zoom, forms and uploads, cookies, book mode, the safety limits and
progress). It runs the real browser headless against its own local test server: `cd tests && bash build_native.sh && python3 run_tests.py`.
See `tests/README.md`.

## Debug knobs
`BR_DEBUG=1` logs touch/pad events. `BR_TOUCH=1|2|3` starts in touch-browse / wide / book mode. `BR_LAYOUT=side|stack`, `BR_PANELS=side|stack`, `BR_SWAP=1`,
`BR_SWAP_AB=1`, `BR_HOME=<url>`, `BR_IMAGES=0`, `BR_COOKIES=0`, `BR_CA=<cacert.pem>`, `BR_MEM_MB=<n>` (heap cap in MB). Desktop test: `SDL_VIDEODRIVER=x11 BR_WINDOW=2048x768 ./litebrowser`.
