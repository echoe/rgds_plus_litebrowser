#!/usr/bin/env python3
"""Lite Browser test suite.

Runs the real binary headless (SDL "dummy" video driver) against a small web server that this script starts itself,
drives it with the built-in test hooks (BR_TAPS / BR_TEST_LOG / BR_SHOT), and checks what the browser logged, what it
wrote to disk (settings.txt, bookmarks.txt, cookies.txt) and what it sent to the server.

    python3 tests/run_tests.py --binary tests/.build/litebrowser         # run everything
    python3 tests/run_tests.py --binary ... -k Guards -v                 # only matching tests, verbose
    python3 tests/run_tests.py --binary ... --fonts /usr/share/fonts/truetype/dejavu

Needs only the Python 3 standard library. Pillow is optional (a few pixel checks are skipped without it).
The binary must be a NATIVE build for the machine running the tests (see tests/build_native.sh), not the aarch64 one.
"""
import argparse
import http.server
import json
import os
import re
import shutil
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.parse
import zlib

try:
    from PIL import Image
except Exception:  # pragma: no cover
    Image = None

# --------------------------------------------------------------------------------------------------------------
# fixtures served by the test server
# --------------------------------------------------------------------------------------------------------------


def png_bytes(w=300, h=120, rgb=(200, 60, 60)):
    raw = b"".join(b"\x00" + bytes(rgb) * w for _ in range(h))

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def page_article():
    paras = ['<p>Paragraph %d. The quick brown fox jumps over the lazy dog while the book reader turns the page. This sentence is here '
             'to make the paragraph long enough to wrap onto several lines in a narrow column. <a href="/p%d.html">Link %d</a>.</p>' % (i, i, i)
             for i in range(1, 31)]
    return ('<html><head><title>A Long Article</title></head><body style="margin:0"><h1>A Long Article</h1>' + "".join(paras[:10]) +
            '<img src="/pic.png">' + "".join(paras[10:]) + "</body></html>")


FORM = """<html><head><title>Form test</title></head><body style="font-family:sans-serif;margin:20px">
<h1>Search test</h1>
<form action="/echo" method="get"><p>Search: <input type="text" name="q" placeholder="type here"> <input type="submit" value="Go search"></p>
<input type="hidden" name="src" value="test"></form>
<form action="/post" method="post"><p>Name: <input name="user"> Pass: <input type="password" name="pw"> <button type="submit" name="act" value="login">Log in</button></p></form>
<p><a href="/other">a normal link</a></p></body></html>"""

FORM2 = """<html><head><title>Widgets</title></head><body style="font-family:sans-serif;margin:20px">
<form action="/post" method="post">
<p><textarea name="msg" rows="4">line one
line two</textarea></p>
<p>Color: <select name="color"><option value="r">Red</option><option value="g" selected>Green</option><option value="b">Blue</option></select></p>
<p><input type="checkbox" name="agree" value="yes"> I agree &nbsp; <input type="checkbox" name="news" checked> news</p>
<p><input type="radio" name="size" value="s"> S <input type="radio" name="size" value="m" checked> M <input type="radio" name="size" value="l"> L</p>
<p>File: <input type="file" name="up"></p>
<p><input type="submit" value="Send"></p></form></body></html>"""


def page_flexdeep(depth, external_css):
    body = "<p>deep text</p>"
    for _ in range(depth):
        body = "<div><span>x</span>%s</div>" % body
    css_link = '<link rel="stylesheet" href="/deep.css">' if external_css else "<style>div{display:flex}</style>"
    return "<html><head><title>Deep flex</title>%s</head><body>%s</body></html>" % (css_link, body)


def page_manycss(n=35):
    links = "".join('<link rel="stylesheet" href="/static/css%d.css">' % i for i in range(n))
    return "<html><head><title>Many styles</title>%s</head><body><h1>Many styles</h1><p>hello</p></body></html>" % links


def css_file(i):
    return "\n".join(".k%d_%d{color:#%06x;margin:0 %dpx;padding:%dpx}" % (i, r, (r * 7919 + i) % 0xFFFFFF, r % 9, r % 5) for r in range(800))


def page_big(n=6000):
    return "<html><head><title>Big</title></head><body>" + "".join("<p>line %d of a very long page with filler text filler text filler text</p>" % i for i in range(n)) + "</body></html>"


def page_bloat():
    svg = '<svg width="16" height="16"><path d="M0 0L16 16"/></svg>'
    return ('<html><head><title>Bloat</title><script type="application/json">' + '{"k":"' + "x" * 400000 + '"}</script></head><body>'
            + "".join("<p>icon %s item %d</p>" % (svg, i) for i in range(60)) + "<p>the end</p></body></html>")


def page_svgimg():
    return ('<html><head><title>Images</title></head><body><img src="/a.svg"><img src="/b.webp"><img src="/c.png"><img src="/d.avif"></body></html>')


def page_slow(n=8):
    links = "".join('<link rel="stylesheet" href="/slow/%d.css">' % i for i in range(n))
    return "<html><head><title>Slow</title>%s</head><body><h1>Slow page</h1><p>hello</p></body></html>" % links


class Server:
    """Threaded local web server that records every request it receives."""

    def __init__(self):
        self.requests = []
        self.lock = threading.Lock()
        outer = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *a):
                pass

            def send(self, body, ctype="text/html; charset=utf-8", status=200, extra=()):
                b = body.encode() if isinstance(body, str) else body
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(b)))
                for k, v in extra:
                    self.send_header(k, v)
                self.end_headers()
                self.wfile.write(b)

            def record(self, body=b""):
                u = urllib.parse.urlparse(self.path)
                with outer.lock:
                    outer.requests.append({"method": self.command, "path": u.path, "query": u.query, "body": body,
                                           "headers": {k.lower(): v for k, v in self.headers.items()}})
                return u

            def do_GET(self):
                u = self.record()
                p, q = u.path, urllib.parse.parse_qs(u.query)
                if p.startswith("/lbtest/") and ".." not in p:      # the JS fixtures in ../lbtest, served as real files
                    fp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", p[1:])
                    if os.path.isfile(fp):
                        ct = "text/javascript" if fp.endswith(".js") else ("application/json" if fp.endswith(".json") else "text/html; charset=utf-8")
                        return self.send(open(fp, "rb").read(), ct)
                    return self.send("not found", "text/plain", status=404)
                if p == "/article.html": return self.send(page_article())
                if p == "/form.html": return self.send(FORM)
                if p == "/form2.html": return self.send(FORM2)
                if p == "/pic.png": return self.send(png_bytes(), "image/png")
                if p == "/c.png": return self.send(png_bytes(40, 40), "image/png")
                if p == "/s.css": return self.send("body{background:#fffbe6} h1{color:#06c}", "text/css")
                if p == "/imgpage.html":
                    return self.send('<html><head><title>Img</title><link rel="stylesheet" href="/s.css"></head><body><h1>Pic page</h1>'
                                     '<p style="font-size:16px">sixteen px text</p><img src="/pic.png"><p>after</p></body></html>')
                if p == "/svgimg.html": return self.send(page_svgimg())
                if p == "/flexdeep.html": return self.send(page_flexdeep(int(q.get("depth", ["16"])[0]), q.get("css", [""])[0] == "ext"))
                if p == "/deep.css": return self.send("div{display:flex}", "text/css")
                if p == "/manycss.html": return self.send(page_manycss())
                if p.startswith("/static/css"): return self.send(css_file(int(re.findall(r"\d+", p)[0])), "text/css")
                if p == "/big": return self.send(page_big())
                if p == "/bloat.html": return self.send(page_bloat())
                if p == "/shell": return self.send('<html><head><title>Shell</title><script>var big="' + "a" * 400 + '";</script></head><body><div id="app"></div><script src="/app.js"></script></body></html>')
                if p == "/blocked": return self.send("<html><body>blocked by network security</body></html>", status=403)
                if p == "/slowpage.html": return self.send(page_slow())
                if p.startswith("/slow/"):
                    time.sleep(0.6)
                    return self.send("p{color:#036}", "text/css")
                if p == "/setc": return self.send('<html><body><h1>cookie set</h1><p><a href="/showc">see it</a></p></body></html>',
                                                  extra=[("Set-Cookie", "sid=abc123; Max-Age=3600; Path=/")])
                if p == "/showc": return self.send("<html><head><title>C</title></head><body><h1>Cookie</h1><p>cookie=%s</p></body></html>" % self.headers.get("Cookie"))
                return self.send("<html><head><title>Echo</title></head><body><h1>GET echo</h1><p>path=%s</p><p>query=%s</p></body></html>" % (u.path, u.query))

            def do_POST(self):
                n = int(self.headers.get("Content-Length", 0))
                body = self.rfile.read(n)
                self.record(body)
                self.send("<html><head><title>Echo</title></head><body><h1>POST echo</h1><p>received %d bytes</p></body></html>" % len(body))

        class TS(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True

            def handle_error(self, request, client_address):   # the harness kills browsers mid-request on purpose
                pass

        self.httpd = TS(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def url(self, path):
        return "http://127.0.0.1:%d%s" % (self.port, path)

    def reset(self):
        with self.lock:
            self.requests = []

    def paths(self):
        with self.lock:
            return [r["path"] for r in self.requests]

    def find(self, path, method=None):
        with self.lock:
            return [r for r in self.requests if r["path"] == path and (method is None or r["method"] == method)]


# --------------------------------------------------------------------------------------------------------------
# harness
# --------------------------------------------------------------------------------------------------------------
LOADED = re.compile(r"loaded (\S+) \((\d+)x(\d+), (\d+) links, (\d+) fields\) \[(.*)\]")


class Run:
    def __init__(self, proc, log, elapsed, timed_out, shot):
        self.proc, self.log, self.elapsed, self.timed_out, self.shot = proc, log, elapsed, timed_out, shot
        self.loaded = [dict(url=m.group(1), w=int(m.group(2)), h=int(m.group(3)), links=int(m.group(4)),
                            fields=int(m.group(5)), info=m.group(6)) for m in LOADED.finditer(log)]

    def events(self, prefix):
        """values of test-log lines like 'book spread 1234' -> [1234, ...]"""
        return [int(m.group(1)) for m in re.finditer(r"^" + re.escape(prefix) + r" (-?\d+)\s*$", self.log, re.M)]


class Browser:
    """One installed copy of the browser in a private temp dir, so settings/cookies/bookmarks are isolated per test."""

    def __init__(self, binary, fonts=None, keep=False):
        self.dir = tempfile.mkdtemp(prefix="litebrowser-test-")
        self.keep = keep
        shutil.copy(binary, os.path.join(self.dir, "litebrowser"))
        os.chmod(os.path.join(self.dir, "litebrowser"), 0o755)
        src_fonts = os.path.join(os.path.dirname(os.path.abspath(binary)), "fonts")
        if os.path.isdir(src_fonts):
            shutil.copytree(src_fonts, os.path.join(self.dir, "fonts"))
        self.fonts = fonts
        self.n = 0

    def close(self):
        if not self.keep:
            shutil.rmtree(self.dir, ignore_errors=True)

    def write(self, name, text):
        with open(os.path.join(self.dir, name), "w") as f:
            f.write(text)

    def read(self, name):
        p = os.path.join(self.dir, name)
        return open(p).read() if os.path.exists(p) else None

    def remove(self, name):
        p = os.path.join(self.dir, name)
        if os.path.exists(p):
            os.remove(p)

    def settings(self, **kw):
        self.write("settings.txt", "".join("%s=%s\n" % (k, v) for k, v in kw.items()))

    def run(self, url, taps="", touch=None, env=None, timeout=60, shot=True, window="2048x768"):
        self.n += 1
        shot_path = os.path.join(self.dir, "shot%d.bmp" % self.n)
        e = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", BR_WINDOW=window, BR_TEST_LOG="1")
        e.pop("BR_DEBUG", None)
        if shot:
            e["BR_SHOT"] = shot_path
        if taps:
            e["BR_TAPS"] = taps
        if touch is not None:
            e["BR_TOUCH"] = str(touch)
        if self.fonts:
            e["BR_FONTDIR"] = self.fonts
        e["BR_UPLOAD_DIR"] = os.path.join(self.dir, "upload")
        e.update(env or {})
        t = time.time()
        timed_out = False
        try:
            p = subprocess.run([os.path.join(self.dir, "litebrowser"), url], env=e, capture_output=True, text=True, timeout=timeout, cwd=self.dir)
            log, proc = p.stderr, p
        except subprocess.TimeoutExpired as ex:
            timed_out, proc = True, None
            log = (ex.stderr.decode(errors="replace") if isinstance(ex.stderr, bytes) else (ex.stderr or ""))
        return Run(proc, log, time.time() - t, timed_out, shot_path if os.path.exists(shot_path) else None)


BINARY = None
FONTS = None
KEEP = False
SERVER = None


class Base(unittest.TestCase):
    def setUp(self):
        self.srv = SERVER
        self.srv.reset()
        self.b = Browser(BINARY, FONTS, KEEP)
        self.addCleanup(self.b.close)
        up = os.path.join(self.b.dir, "upload")
        os.makedirs(os.path.join(up, "sub"))
        with open(os.path.join(up, "hello.txt"), "w") as f:
            f.write("hello upload")

    def url(self, path):
        return self.srv.url(path)

    def ok(self, run, what="run"):
        self.assertFalse(run.timed_out, "%s timed out after %.0f s. Log tail:\n%s" % (what, run.elapsed, run.log[-800:]))
        self.assertTrue(run.loaded, "%s never loaded a page. Log:\n%s" % (what, run.log[-1200:]))


# --------------------------------------------------------------------------------------------------------------
# tests
# --------------------------------------------------------------------------------------------------------------
class TestBasics(Base):
    def test_plain_page_loads(self):
        r = self.b.run(self.url("/article.html"))
        self.ok(r)
        self.assertEqual(r.loaded[-1]["links"], 30)
        self.assertIn("HTTP 200", r.loaded[-1]["info"])
        self.assertIn("transferred", r.loaded[-1]["info"])

    def test_http_error_shows_status(self):
        r = self.b.run(self.url("/blocked"))
        self.ok(r)
        self.assertIn("HTTP 403", r.loaded[-1]["info"])

    def test_empty_page_is_explained(self):
        r = self.b.run(self.url("/shell"))
        self.ok(r)
        self.assertIn("page is empty", r.loaded[-1]["info"])
        self.assertEqual(r.loaded[-1]["links"], 1)   # the "show page source" link

    def test_view_source(self):
        r = self.b.run("view-source:" + self.url("/shell"))
        self.ok(r)
        self.assertTrue(r.loaded[-1]["url"].startswith("view-source:"))
        self.assertIn("(source)", r.loaded[-1]["info"])

    def test_empty_page_links_to_source(self):
        r = self.b.run(self.url("/shell"), touch=1, taps="a:view-source:,w,w,w")
        self.ok(r)
        self.assertTrue(any(l["url"].startswith("view-source:") for l in r.loaded))


class TestHomeAndBookmarks(Base):
    def test_default_bookmarks(self):
        r = self.b.run("about:home")
        self.ok(r)
        self.assertEqual(self.b.read("bookmarks.txt").splitlines(),
                         ["https://html.duckduckgo.com/html/\tDuckDuckGo", "https://en.wikipedia.org/\tWikipedia"])

    def test_home_has_no_settings_link_or_quick_links(self):
        r = self.b.run("about:home")
        self.ok(r)
        # 2 bookmarks x (link + remove) + Help; Settings lives on the button row now
        self.assertEqual(r.loaded[-1]["links"], 5)

    def test_remove_bookmark(self):
        r = self.b.run("about:home", touch=1, taps="a:about:remove,w,w,w")
        self.ok(r)
        self.assertEqual(self.b.read("bookmarks.txt").splitlines(), ["https://en.wikipedia.org/\tWikipedia"])

    def test_removed_defaults_stay_removed(self):
        self.b.run("about:home", touch=1, taps="a:about:remove,w,w,w")
        self.b.run("about:home", touch=1, taps="a:about:remove,w,w,w")
        self.b.run("about:home")
        self.assertEqual((self.b.read("bookmarks.txt") or "").strip(), "")

    def test_mark_button_adds_bookmark(self):
        r = self.b.run(self.url("/article.html"), taps="b:Mark,w")
        self.ok(r)
        self.assertIn(self.url("/article.html") + "\tA Long Article", self.b.read("bookmarks.txt"))

    def test_settings_button_is_on_main_row(self):
        r = self.b.run(self.url("/article.html"), taps="b:Settings,w,w,w")
        self.ok(r)
        self.assertEqual(r.loaded[-1]["url"], "about:settings")


class TestSettingsAndDataSaving(Base):
    def test_settings_page(self):
        r = self.b.run("about:settings")
        self.ok(r)
        self.assertGreaterEqual(r.loaded[-1]["links"], 14)

    def test_light_mode_link_saves_settings(self):
        r = self.b.run("about:settings", touch=1, taps="a:light=1,w,w,w")
        self.ok(r)
        s = self.b.read("settings.txt")
        self.assertIn("images=0", s)
        self.assertIn("css=0", s)
        self.assertIn("maxkb=300", s)

    def test_images_and_styles_load_by_default(self):
        r = self.b.run(self.url("/imgpage.html"))
        self.ok(r)
        self.assertIn("/pic.png", self.srv.paths())
        self.assertIn("/s.css", self.srv.paths())

    def test_images_off_blocks_image_requests(self):
        self.b.settings(images=0)
        r = self.b.run(self.url("/imgpage.html"))
        self.ok(r)
        self.assertNotIn("/pic.png", self.srv.paths())
        self.assertIn("/s.css", self.srv.paths())

    def test_styles_off_blocks_stylesheet_requests(self):
        self.b.settings(css=0)
        r = self.b.run(self.url("/imgpage.html"))
        self.ok(r)
        self.assertNotIn("/s.css", self.srv.paths())
        self.assertIn("/pic.png", self.srv.paths())

    def test_light_mode_asks_for_less(self):
        self.b.settings(images=0, css=0, maxkb=300)
        r = self.b.run(self.url("/imgpage.html"))
        self.ok(r)
        self.assertEqual(self.srv.paths(), ["/imgpage.html"])
        self.assertEqual(self.srv.find("/imgpage.html")[0]["headers"].get("save-data"), "on")

    def test_unsupported_image_types_are_not_downloaded(self):
        r = self.b.run(self.url("/svgimg.html"))
        self.ok(r)
        p = self.srv.paths()
        self.assertIn("/c.png", p)
        for bad in ("/a.svg", "/b.webp", "/d.avif"):
            self.assertNotIn(bad, p)

    def test_image_requests_say_what_they_accept(self):
        self.b.run(self.url("/imgpage.html"))
        acc = self.srv.find("/pic.png")[0]["headers"].get("accept", "")
        self.assertIn("image/png", acc)
        self.assertNotIn("webp", acc)

    def test_page_size_limit_cuts_the_download(self):
        self.b.settings(maxkb=300)
        r = self.b.run(self.url("/big"))
        self.ok(r)
        kb = int(re.search(r"(\d+) KB transferred", r.loaded[-1]["info"]).group(1))
        self.assertLessEqual(kb, 330)
        self.assertGreater(kb, 250)

    def test_settings_are_remembered(self):
        self.b.settings(zoom=130, images=0, timeout=45, safe=1)
        r = self.b.run("about:settings", touch=1, taps="a:about:set?cookies=0,w,w,w")
        self.ok(r)
        s = self.b.read("settings.txt")
        for line in ("zoom=130", "images=0", "timeout=45", "cookies=0", "safe=1"):
            self.assertIn(line, s)


class TestZoom(Base):
    def test_zoom_button_steps_and_saves(self):
        r = self.b.run(self.url("/imgpage.html"), taps="b:Zoom+,w,w,b:Zoom+,w,w")
        self.ok(r)
        self.assertEqual(r.events("zoom"), [115, 130])
        self.assertIn("zoom=130", self.b.read("settings.txt"))

    def test_zoom_out_has_a_floor(self):
        self.b.settings(zoom=50)
        r = self.b.run(self.url("/imgpage.html"), taps="b:Zoom-,w,w")
        self.ok(r)
        self.assertEqual(r.events("zoom"), [])

    def test_zoom_scales_pixel_sized_text_and_images(self):
        self.b.settings(zoom=100)
        h100 = self.b.run(self.url("/imgpage.html")).loaded[-1]["h"]
        self.b.settings(zoom=200)
        h200 = self.b.run(self.url("/imgpage.html")).loaded[-1]["h"]
        self.assertGreater(h200, 1.6 * h100)


class TestForms(Base):
    def test_get_search_form_with_keyboard(self):
        r = self.b.run(self.url("/form.html"), touch=1, taps="l:0,w,k:h,k:i,k:Go,w,w,w")
        self.ok(r)
        q = self.srv.find("/echo")
        self.assertEqual(len(q), 1)
        self.assertEqual(urllib.parse.parse_qs(q[0]["query"]), {"q": ["hi"], "src": ["test"]})

    def test_get_search_form_with_submit_button(self):
        r = self.b.run(self.url("/form.html"), touch=1, taps="l:0,w,k:a,k:b,k:Hide,w,l:1,w,w,w")
        self.ok(r)
        self.assertEqual(urllib.parse.parse_qs(self.srv.find("/echo")[0]["query"])["q"], ["ab"])

    def test_post_form(self):
        r = self.b.run(self.url("/form.html"), touch=1, taps="l:2,w,k:a,k:b,k:Hide,w,l:3,w,k:x,k:y,k:Hide,w,l:4,w,w,w")
        self.ok(r)
        body = self.srv.find("/post", "POST")[0]["body"].decode()
        self.assertEqual(urllib.parse.parse_qs(body), {"user": ["ab"], "pw": ["xy"], "act": ["login"]})

    def test_normal_mode_typing_with_pad_focus(self):
        r = self.b.run(self.url("/form.html"), taps="n,o,w,k:s,k:o,k:Go,w,w,w")
        self.ok(r)
        self.assertEqual(urllib.parse.parse_qs(self.srv.find("/echo")[0]["query"])["q"], ["so"])

    def test_widgets_and_multipart_upload(self):
        taps = "l:2,l:6,w,l:1,w,c:2,w,l:0,w,k:Enter,k:x,k:y,k:Hide,w,l:7,w,c:2,w,l:8,w,w,w"
        r = self.b.run(self.url("/form2.html"), touch=1, taps=taps)
        self.ok(r)
        req = self.srv.find("/post", "POST")
        self.assertEqual(len(req), 1)
        self.assertTrue(req[0]["headers"]["content-type"].startswith("multipart/form-data; boundary="))
        body = req[0]["body"].decode(errors="replace")
        def part(name):
            m = re.search(r'name="%s"[^\r]*\r\n(?:Content-Type: [^\r]*\r\n)?\r\n(.*?)\r\n--' % name, body, re.S)
            return m.group(1) if m else None
        self.assertEqual(part("agree"), "yes")                      # checkbox toggled on
        self.assertEqual(part("news"), "on")                        # checked by default
        self.assertEqual(part("size"), "l")                         # radio switched
        self.assertEqual(part("color"), "b")                        # dropdown choice
        self.assertEqual(part("msg"), "line one\r\nline two\r\nxy")  # textarea with a typed Enter
        self.assertIn('filename="hello.txt"', body)
        self.assertEqual(part("up"), "hello upload")
        # fields arrive in page order
        order = [body.index('name="%s"' % n) for n in ("msg", "color", "agree", "news", "size", "up")]
        self.assertEqual(order, sorted(order))

    def test_file_picker_lists_folders_first(self):
        r = self.b.run(self.url("/form2.html"), touch=1, taps="l:7,w,c:1,w")   # entry 1 is the sub/ folder (0 is "..")
        self.ok(r)
        self.assertEqual(r.events("chooser pick"), [1])


class TestCookies(Base):
    def test_cookie_is_stored_and_sent(self):
        r = self.b.run(self.url("/setc"), touch=1, taps="l:0,w,w,w")
        self.ok(r)
        self.assertIn("sid=abc123", self.srv.find("/showc")[0]["headers"].get("cookie", ""))
        self.assertIn("abc123", self.b.read("cookies.txt"))

    def test_cookie_survives_restart(self):
        self.b.run(self.url("/setc"))
        self.srv.reset()
        self.b.run(self.url("/showc"))
        self.assertIn("sid=abc123", self.srv.find("/showc")[0]["headers"].get("cookie", ""))

    def test_cookies_can_be_disabled(self):
        self.b.settings(cookies=0)
        self.b.run(self.url("/setc"))
        self.srv.reset()
        self.b.run(self.url("/showc"))
        self.assertNotIn("cookie", self.srv.find("/showc")[0]["headers"])


class TestBookMode(Base):
    def book(self, path="/article.html", taps="", **kw):
        r = self.b.run(self.url(path), touch=3, taps=taps, **kw)
        self.ok(r)
        return r

    def test_book_mode_lays_text_out_in_a_narrow_column(self):
        r = self.book()
        self.assertIn("layout: book", r.log)
        self.assertEqual(r.loaded[-1]["w"], 700)

    def test_swipe_turns_pages_both_ways(self):
        r = self.book(taps="s:L,w,s:L,w,s:R,w")
        spreads = r.events("book spread")
        self.assertEqual(len(spreads), 3)
        self.assertGreater(spreads[0], 0)
        self.assertGreater(spreads[1], spreads[0])
        self.assertEqual(spreads[2], spreads[0])          # swiping back returns to the same spread

    def test_dragging_scrolls_and_settles_on_a_line(self):
        r = self.book(taps="v:-330,w,w")
        scrolls = r.events("book scroll")
        self.assertEqual(len(scrolls), 1)
        self.assertTrue(200 <= scrolls[0] <= 330, scrolls)   # moved about as far as the finger, snapped up to a line top

    def test_swap_puts_the_other_page_under_the_finger(self):
        r = self.book(taps="b:Swap,w,l:2,w,w,w")            # link 3 lives on the first page, normally the non-touch one
        self.assertEqual(r.events("book swap"), [1])
        self.assertTrue(r.loaded[-1]["url"].endswith("/p3.html"), r.loaded)

    def test_link_on_touch_page_opens_without_swap(self):
        r = self.book(taps="l:8,w,w,w")                      # link 9 is on the second page (touch side by default)
        self.assertTrue(r.loaded[-1]["url"].endswith("/p9.html"), r.loaded)

    def test_flip_changes_direction_and_is_saved(self):
        r = self.book(taps="b:Flip,w")
        self.assertEqual(r.events("book flip"), [1])
        self.assertIn("orient=cw", self.b.read("settings.txt"))

    def test_exit_goes_back_to_normal_layout(self):
        r = self.book(taps="b:Exit,w,w")
        self.assertIn("layout: normal", r.log)
        self.assertEqual(r.loaded[-1]["w"], 1024)

    def test_tapping_a_text_box_leaves_book_mode(self):
        r = self.book("/form.html", taps="l:0,w,w")
        self.assertIn("layout: touch-browse", r.log)

    @unittest.skipIf(Image is None, "Pillow not installed")
    def test_pages_are_drawn_on_paper(self):
        r = self.book()
        im = Image.open(r.shot).convert("RGB")
        px = im.load()
        paper = sum(1 for x in range(0, 1024, 8) for y in range(0, 768, 8) if px[x, y] == (0xf4, 0xec, 0xd8))
        self.assertGreater(paper, 0.3 * (1024 // 8) * (768 // 8))


class TestSafetyAndLimits(Base):
    def test_deeply_nested_flex_loads_fast_by_default(self):
        r = self.b.run(self.url("/flexdeep.html?depth=18"), timeout=30)
        self.ok(r)
        self.assertEqual(r.loaded[-1]["url"], self.url("/flexdeep.html?depth=18"))
        self.assertLess(r.elapsed, 10)

    def test_flex_in_an_external_stylesheet_is_neutralised_too(self):
        r = self.b.run(self.url("/flexdeep.html?depth=18&css=ext"), timeout=30)
        self.ok(r)
        self.assertEqual(r.loaded[-1]["url"], self.url("/flexdeep.html?depth=18&css=ext"))
        self.assertLess(r.elapsed, 10)

    def test_a_hanging_layout_becomes_an_error_page_not_a_freeze(self):
        self.b.settings(safe=0, timeout=8)                  # the simplification is off, so layout really would hang
        r = self.b.run(self.url("/flexdeep.html?depth=18"), timeout=40)
        self.ok(r)
        self.assertEqual(r.loaded[-1]["url"], "about:error")
        self.assertIn("job stopped: time limit", r.log)
        self.assertLess(r.elapsed, 25)

    def test_memory_guard_stops_a_page(self):
        r = self.b.run(self.url("/article.html"), env={"BR_TEST_MEM_KB": "20000"}, timeout=30)
        self.ok(r)
        self.assertEqual(r.loaded[-1]["url"], "about:error")
        self.assertIn("job stopped: memory", r.log)

    def test_stylesheet_budget(self):
        r = self.b.run(self.url("/manycss.html"), timeout=60)
        self.ok(r)
        fetched = [p for p in self.srv.paths() if p.startswith("/static/css")]
        self.assertLessEqual(len(set(fetched)), 16)
        self.assertGreater(len(set(fetched)), 5)
        self.assertIn("stylesheets skipped", r.loaded[-1]["info"])

    def test_scripts_and_svg_are_stripped_before_parsing(self):
        r = self.b.run(self.url("/bloat.html"), env={"BR_DEBUG": "1"})
        self.ok(r)
        m = re.search(r"html (\d+) -> (\d+) bytes after clean-up", r.log)
        self.assertTrue(m, r.log[-600:])
        self.assertLess(int(m.group(2)), int(m.group(1)) / 10)

    def test_time_limit_is_a_setting(self):
        self.b.settings(timeout=45)
        r = self.b.run("about:settings", touch=1, taps="a:timeout=120,w,w,w")
        self.ok(r)
        self.assertIn("timeout=120", self.b.read("settings.txt"))


class TestProgress(Base):
    def test_percentage_reported_while_loading(self):
        r = self.b.run(self.url("/slowpage.html"), env={"BR_SHOT_AT_PCT": "45"}, timeout=60)
        self.assertFalse(r.timed_out)
        m = re.search(r"screenshot while loading at (\d+)%", r.log)
        self.assertTrue(m, r.log[-500:])
        self.assertTrue(45 <= int(m.group(1)) <= 90)

    def test_loading_finishes_cleanly(self):
        r = self.b.run(self.url("/slowpage.html"), timeout=60)
        self.ok(r)
        self.assertIn("HTTP 200", r.loaded[-1]["info"])


class TestJavaScriptModules(Base):
    """ES modules (lbtest/mod.html and lbtest/mod/*): imports, import maps, import(), top-level await, nomodule."""

    def run_mod(self, **kw):
        self.b.settings(js=1)
        r = self.b.run(self.url("/lbtest/mod.html"), taps="w,w,w", **kw)
        self.ok(r)
        return r

    def marks(self, r):
        return re.findall(r"^\[js\] log: MODTEST (.*)$", r.log, re.M)

    def test_static_and_relative_imports(self):
        m = self.marks(self.run_mod())
        self.assertIn("inline module: add=5", m)
        self.assertIn("default+named: b:2 bee", m)          # ../a.js from lib/b.js, default + named
        self.assertIn("live binding: counter=2", m)

    def test_import_map_exact_prefix_and_alias(self):
        m = self.marks(self.run_mod())
        self.assertIn("importmap exact: vendor-main", m)
        self.assertIn("importmap prefix: helper-from-prefix", m)
        self.assertIn("importmap @app/: 42", m)

    def test_module_instances_are_shared_and_cycles_work(self):
        r = self.run_mod()
        m = self.marks(r)
        self.assertEqual(m.count("shared.js evaluated once"), 1)
        self.assertIn("cycle: A>B>leaf", m)
        self.assertEqual(r.log.count("/mod/shared.js ("), 1)  # fetched once

    def test_dynamic_import_and_top_level_await(self):
        m = self.marks(self.run_mod())
        self.assertIn("dynamic import: dyn-loaded shared=2", m)   # same shared.js instance as the static import
        self.assertIn("top-level await done", m)

    def test_import_meta_and_strict_mode(self):
        m = self.marks(self.run_mod())
        self.assertIn("import.meta.url ends with test: true", m)
        self.assertIn("module this is undefined: undefined", m)
        self.assertIn("strict mode: true", m)

    def test_external_module_script_runs_with_class_features(self):
        self.assertIn("external module ok 42", self.marks(self.run_mod()))

    def test_nomodule_scripts_are_skipped_and_classic_still_run(self):
        m = self.marks(self.run_mod())
        self.assertIn("classic ran", m)
        self.assertFalse([x for x in m if x.startswith("FAIL")], m)

    def test_failed_import_is_isolated(self):
        r = self.run_mod()
        self.assertIn("could not load module", r.log)
        self.assertIn("does-not-exist.js", r.log)
        self.assertNotIn("should not run", r.log)
        self.assertIn("external module ok 42", self.marks(r))   # later scripts unaffected

    def test_modules_are_not_fetched_when_js_is_off(self):
        self.b.settings(js=0)
        r = self.b.run(self.url("/lbtest/mod.html"))
        self.ok(r)
        self.assertEqual([p for p in self.srv.paths() if p.startswith("/lbtest/mod/")], [])


class TestWebComponents(Base):
    """Custom elements, shadow DOM, slots, <template>, TreeWalker, comments (lbtest/wc.html)."""

    def marks(self):
        self.b.settings(js=1)
        r = self.b.run(self.url("/lbtest/wc.html"), taps="w,w,w,w")
        self.ok(r)
        self.assertIn("JS: 2 script(s), 0 error(s)", r.log)
        return re.findall(r"^\[js\] log: WCTEST (.*)$", r.log, re.M)

    def test_current_script(self):
        self.assertIn("currentScript: src=[] tag=SCRIPT", self.marks())

    def test_custom_elements_upgrade_and_attributes(self):
        m = self.marks()
        self.assertIn("upgrade existing: ctor,attr:title-text=Pre-parsed,attr:data-n=3", m)  # parsed attrs reach the element
        self.assertIn("instance: true htmlelement=true shadow=true title=Pre-parsed", m)
        self.assertIn("createElement upgraded: true connected=false", m)
        self.assertIn("whenDefined resolved", m)

    def test_lifecycle_callbacks(self):
        m = self.marks()
        self.assertIn("isConnected after append: true", m)
        self.assertIn("disconnected fired: true", m)
        self.assertTrue(any(x.startswith("events: ") and "connected" in x for x in m))

    def test_shadow_dom_slots_and_composed_events(self):
        m = self.marks()
        self.assertIn("slot assigned: 1 default=1", m)
        self.assertIn("composed event crossed shadow: host:ping", m)

    def test_template_content_import_and_comments(self):
        m = self.marks()
        self.assertIn("template content kids=1 firstChild=LI comment=8 data= keep ", m)
        self.assertIn("template not in light dom: true", m)
        self.assertIn("rows=3 textContent=rowrowrow", m)
        self.assertIn("fragment emptied: true", m)
        self.assertIn("PI as comment: nodeType=8 data=?marker$1$", m)

    def test_webcomponents_loader_feature_detection(self):
        m = self.marks()                                    # the exact checks webcomponents-loader.js makes before deciding no polyfill is needed
        self.assertIn("document.dispatchEvent: 1", m)
        self.assertIn("native detection: true content=true", m)
        self.assertIn("template clone ok: true", m)

    def test_style_text_is_not_entity_escaped(self):
        self.assertIn("style serialized raw: true", self.marks())

    def test_compat_surface(self):
        m = self.marks()
        self.assertIn("compat: function,function,function,function,object,function,function,function,function,object", m)
        self.assertIn("compat2: true 2 true:1 true false", m)
        self.assertIn("window.dispatchEvent: 1", m)

    def test_anchor_url_properties_and_url_dots(self):
        m = self.marks()
        self.assertIn("anchor props: /x/y|?q=1|#h|true|true|true", m)
        self.assertIn("anchor dot: /lbtest/", m)
        self.assertIn("url dots: /c/ /c/ /c/", m)
        self.assertIn("document.getRootNode: true shadow host: true", m)

    def test_unhandled_rejections_are_logged(self):
        self.b.settings(js=1)
        r = self.b.run(self.url("/lbtest/rej.html"), taps="w,w")
        self.ok(r)
        self.assertIn("unhandled rejection: Error: unhandled-marker-xyz", r.log)
        self.assertIn("unhandled rejection: TypeError: async-marker-123", r.log)
        self.assertNotIn("handled-marker-abc", r.log)

    def test_document_queries_see_only_the_light_dom(self):
        self.assertIn("light-dom queries: slots=0 shadowSlots=3 h3=0 detached=0 rows=3 byId=true", self.marks())

    def test_component_css_is_translated_for_litehtml(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/cssdiet.html"), taps="w,w")
        self.ok(r)
        dom = self.b.read("last_js_dom.html")
        self.assertIn("body{margin:0}", dom)                       # the page's own <style> survives the re-render
        self.assertIn("css-host{display:block;color:#0a6}", dom)   # :host -> tag, var() resolved from the page's :root
        self.assertIn("css-host.big{font-size:2em}", dom)
        self.assertIn(".a > .b{margin:4px}", dom)                  # var() with a defined value; child combinator not entity-escaped
        self.assertIn(".c{padding:7px}", dom)                      # var() fallback
        self.assertIn("css-host span{color:blue}", dom)            # ::slotted scoped to its host
        for gone in ("@keyframes", "@font-face", ":host", "::part", "var("):
            self.assertNotIn(gone, dom)
        self.assertEqual(dom.count("css-host{display:block"), 1)   # five instances, one copy of the component CSS

    def test_flex_and_grid_are_translated_for_litehtml(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/layout.html"), taps="w,w,w")
        self.ok(r)
        dom = self.b.read("last_js_dom.html")
        self.assertIn(".row > *{display:inline-block", dom)            # carousel children flow sideways ...
        self.assertIn("white-space:nowrap", dom)                       # ... in one clipped row
        self.assertIn(".row > .tile{height:120px;background:#ddd;width:180px}", dom)   # flex: 0 0 180px -> width
        self.assertIn(".wrapgrid > *{display:inline-block;vertical-align:top;margin-right:10px;margin-bottom:10px;width:160px}", dom)
        self.assertIn("width:23%", dom)                                # repeat(4, 1fr) -> 4 per line
        self.assertIn(".stack > *{display:block}", dom)                # flex-direction:column stays stacked
        self.assertIn("x-row-host div{width:100px", dom)               # ::slotted scoped to its host
        for gone in ("display:flex", "display:grid", "<slot", "grid-template", "flex:0"):
            self.assertNotIn(gone, dom)
        m = re.search(r"loaded \S+layout\.html \((\d+)x(\d+)", r.log)
        self.assertLess(int(m.group(2)), 4000)                         # was ~5200 tall and 5400 wide before the translation
        self.assertEqual(int(m.group(1)), 1024)

    def test_events_have_composed_path(self):
        self.assertIn("composedPath: true", self.marks())

    def test_treewalker_and_text_content(self):
        m = self.marks()
        self.assertIn("treewalker: p,#c1,i,#c2", m)
        self.assertIn("textContent skips comments: ab", m)


class TestObserversAndGeometry(Base):
    """IntersectionObserver and layout rectangles after JS re-renders (lbtest/infinite.html)."""

    def test_load_more_marker_only_fires_when_scrolled_into_view(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/infinite.html"), taps=",".join(["w"] * 90))
        self.ok(r)
        m = re.findall(r"^\[js\] log: INFTEST (.*)$", r.log, re.M)
        # element rectangles are attached to the right elements after a re-render (a re-render job used to mis-map every one of them)
        self.assertIn("rects: list{top=8,h=1600} sentinel{top=1608,h=12} firstRow=8/40 lastRow=1568/40", m)
        # the marker is far below the viewport: nothing may load while idle (it used to load forever), then exactly one batch once it is reached
        self.assertIn("idle loads=0 rows=40", m)
        self.assertIn("after scrolling to the bottom loads=1 rows=80", m)


class TestScriptedSearchBox(Base):
    """A search box with no <form> (archive.org's top bar): the page listens for Enter / the button itself (lbtest/search.html)."""

    def test_enter_reaches_the_page_through_nested_shadow_roots(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/search.html"), touch=1, taps="l:0,w,k:h,k:i,k:Go,w,w,w,w")
        self.ok(r)
        self.assertIn("/lbtest/search-result.html?query=hi", r.log)
        self.assertNotIn("isn't inside a form", r.log)

    def test_the_search_button_reads_the_typed_text(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/search.html"), touch=1, taps="l:0,w,k:h,k:i,k:Hide,w,l:1,w,w,w,w")
        self.ok(r)
        self.assertIn("/lbtest/search-result.html?query=hi", r.log)


class TestLegacyScriptedPages(Base):
    """Server-rendered pages that also run old-style scripts (archive.org's advancedsearch.php): lbtest/legacy.html, broken.html."""

    def test_old_style_scripts_work_and_do_not_wipe_the_page(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/legacy.html"), taps="w,w,w")
        self.ok(r)
        m = re.findall(r"^\[js\] log: LEGACY (.*)$", r.log, re.M)
        self.assertIn("script anchor ok", m)                    # an analytics snippet anchors on the first <script> element
        self.assertIn("createHTMLDocument ok forms=2", m)       # jQuery-style scratch document (it used to be the live document!)
        self.assertIn("options in DOM=5200", m)                 # a huge <select> is not cut off by the snapshot cap
        loaded = re.findall(r"loaded \S+legacy\.html \((\d+)x(\d+), (\d+) links, (\d+) fields\).*?(\d+) error", r.log)
        self.assertTrue(loaded)
        for _w, _h, links, fields, errors in loaded:
            self.assertGreaterEqual(int(links), 80); self.assertGreaterEqual(int(fields), 41); self.assertEqual(int(errors), 0)
        self.assertNotIn("a polyfill bundle that must never run", r.log)   # webcomponents polyfills are skipped: the browser has the real thing

    def test_a_page_its_own_scripts_wrecked_is_shown_as_delivered(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/broken.html"), taps="w,w,w,w,w")
        self.ok(r)
        self.assertIn("keeping the page as delivered", r.log)
        loaded = re.findall(r"loaded \S+broken\.html \((\d+)x(\d+), (\d+) links", r.log)
        self.assertTrue(loaded)
        for _w, _h, links in loaded:                           # including later automatic re-renders: the wrecked JS copy must never replace it
            self.assertEqual(int(links), 120)


class TestScrollAndHiddenDiagnostics(Base):
    """A scroll handler that restores the DOM must not cause re-renders; hidden elements are explained in the log."""

    def test_scroll_handlers_that_leave_the_page_unchanged_cause_no_rerender(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/scrollloop.html"), taps=",".join(["w"] * 50))
        self.ok(r)
        # one initial render is reported twice (worker + main thread); five scrolls must add nothing (they used to add one 3-4 s re-layout each)
        self.assertLessEqual(len(re.findall(r"^loaded \S+scrollloop\.html", r.log, re.M)), 2)

    def test_a_hidden_search_box_is_explained_with_the_rule_that_hides_it(self):
        self.b.settings(js=1, css=1)
        r = self.b.run(self.url("/lbtest/hidden.html"), taps="w,w,w,w")
        self.ok(r)
        self.assertIn("boxes: input#search-input: NO BOX", r.log)
        self.assertIn("input#search-input < li < ul.search-menu < nav.hide-search < div.wrap", r.log)
        self.assertIn("nav.hide-search .search-menu{display:none}", r.log)


# --------------------------------------------------------------------------------------------------------------
def main():
    global BINARY, FONTS, KEEP, SERVER
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), ".build", "litebrowser"))
    ap.add_argument("--fonts", help="directory with DejaVuSans*.ttf / DejaVuSerif*.ttf (default: the system's)")
    ap.add_argument("-k", dest="pattern", help="only run tests whose name contains this")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--keep", action="store_true", help="keep the per-test temp dirs (logs, settings, screenshots)")
    ap.add_argument("--list", action="store_true", help="list tests and exit")
    a = ap.parse_args()
    BINARY, FONTS, KEEP = os.path.abspath(a.binary), a.fonts, a.keep
    if not a.list and not os.path.exists(BINARY):
        sys.exit("binary not found: %s\nBuild one first: tests/build_native.sh (or pass --binary)" % BINARY)
    loader = unittest.TestLoader()
    suite = unittest.TestSuite()
    for cls in (TestBasics, TestHomeAndBookmarks, TestSettingsAndDataSaving, TestZoom, TestForms, TestCookies, TestBookMode, TestSafetyAndLimits, TestProgress, TestJavaScriptModules, TestWebComponents, TestObserversAndGeometry, TestScriptedSearchBox, TestLegacyScriptedPages, TestScrollAndHiddenDiagnostics):
        for name in loader.getTestCaseNames(cls):
            if not a.pattern or a.pattern.lower() in (cls.__name__ + "." + name).lower():
                suite.addTest(cls(name))
    if a.list:
        for t in suite:
            print(t.id().replace("__main__.", ""))
        return
    SERVER = Server()
    res = unittest.TextTestRunner(verbosity=2 if a.verbose else 1).run(suite)
    sys.exit(0 if res.wasSuccessful() else 1)


if __name__ == "__main__":
    main()
