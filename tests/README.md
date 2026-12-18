# Lite Browser tests

Headless, end-to-end tests: they run the real browser binary with SDL's "dummy" video driver against a small web server that
`run_tests.py` starts itself, and check what the browser logs, what it writes to disk (`settings.txt`, `bookmarks.txt`,
`cookies.txt`) and what it sends over the network. No device, no internet and no display are needed.

## Run

```
./build_native.sh                 # once: builds a native binary into .build/ (needs g++, cmake, git, SDL2 + libcurl dev packages)
python3 run_tests.py              # all tests
python3 run_tests.py -v -k Book   # only tests whose name contains "book", verbose
python3 run_tests.py --list       # what exists
python3 run_tests.py --keep       # keep each test's temp dir (log output, settings, screenshots shot*.bmp) for debugging
python3 run_tests.py --binary /path/to/litebrowser --fonts /usr/share/fonts/truetype/dejavu
```

The binary must be a **native** build (the aarch64 one for the handheld will not run on your computer). Python 3 standard library
only; Pillow is optional (one pixel check is skipped without it). A full run takes about a minute.

## What is covered

| Area | Checks |
|---|---|
| Basics | page loads, HTTP status shown, empty/JavaScript-only pages explained, `view-source:` |
| Home and bookmarks | only DuckDuckGo (`https://html.duckduckgo.com/html/`) and Wikipedia by default, removable, stay removed, Mark button, Settings button on the main row |
| Settings / data saving | images off, styles off, light mode (and the `Save-Data` header), size limit, SVG/WebP/AVIF never downloaded, image `Accept` header, settings persisted |
| Zoom | Zoom+/Zoom- steps and saving, floor at 50%, zoom scales pixel-sized text and images |
| Forms | typing with the on-screen keyboard (touch and pad), GET/POST/multipart, checkboxes, radios, dropdowns, textareas, file picker + upload, fields sent in page order |
| Cookies | stored, sent, survive a restart, can be turned off |
| Book mode | narrow two-page layout, swipe to turn pages (both ways), drag to scroll and settle on a line, page Swap, Flip, Exit, tapping links on either page, leaving book mode for typing |
| Safety | nested flex/grid pages load quickly (the layout simplification), a hang with that turned off ends in an error page within the time limit, the memory guard, the stylesheet budget, script/SVG stripping |
| Progress | the loading percentage is reported while loading |

## Test hooks in the browser

The tests drive the app through environment variables that are inert unless set:

`BR_TAPS="b:Zoom+,l:3,a:about:set?light=1,k:h,v:-330,s:L,w"` scripted input (button by label `b:`, link by index `l:` or by address
`a:`, key `k:`, chooser item `c:`, page swipe `s:L|R`, vertical page drag `v:N`, wait `w`), `BR_TEST_LOG=1` extra log lines
(`book spread N`, `zoom N`, ...), `BR_SHOT=file.bmp` save a screenshot and exit once the page has loaded and the taps are done,
`BR_SHOT_AT_PCT=45` screenshot and exit while loading, `BR_TEST_MEM_KB=N` pretend the memory limit is N KB, `BR_TOUCH=1|2|3`
start in touch / wide / book mode, `BR_WINDOW=2048x768` window size, `BR_UPLOAD_DIR` where the file picker starts.

## Adding a test

Subclass `Base` in `run_tests.py`, use `self.b.run(url, taps=..., touch=..., env=..., settings via self.b.settings(...))`, then assert on
`run.loaded` (list of loaded pages with their status text), `run.events("book spread")`, `self.b.read("settings.txt")` and
`self.srv.paths()` / `self.srv.find(path)` (what the browser requested from the test server). New fixture pages go in the `Server` class.
